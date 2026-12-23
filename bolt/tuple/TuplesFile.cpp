/*
 * Copyright (c) ByteDance Ltd. and/or its affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "bolt/tuple/TuplesFile.h"

#include "bolt/tuple/TupleString.h"

#include <fstream>

namespace bytedance::bolt::tuple {
namespace {

constexpr uint64_t kMagicVersion = 0x3153454c50555442; // BTUPLES1

template <typename T>
void put(std::ostream& out, T value) {
  static_assert(std::is_integral_v<T>);
  out.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

template <typename T>
T get(std::istream& in) {
  static_assert(std::is_integral_v<T>);
  T value;
  in.read(reinterpret_cast<char*>(&value), sizeof(T));
  return value;
}

void writeFooter(std::ostream& out, const TuplesFileFooter& footer) {
  const uint64_t start = out.tellp();
  put(out, kMagicVersion);
  const auto& meta = *footer.metadata;
  const auto& options = meta.options;
  put(out, meta.layout.rowStride);
  put(out, options.numKeys);
  put<uint8_t>(out, options.hasProbedFlag);
  put<uint8_t>(out, options.hasNext);
  put(out, meta.type->size());
  for (uint32_t i = 0; i < meta.type->size(); ++i) {
    put<uint8_t>(out, static_cast<uint8_t>(meta.type->childAt(i)->kind()));
    put<uint8_t>(out, options.nullable.empty() || options.nullable[i]);
    const auto& name = meta.type->nameOf(i);
    put<uint64_t>(out, name.size());
    out.write(name.data(), name.size());
  }
  put<uint64_t>(out, options.accumulators.size());
  for (const auto& state : options.accumulators) {
    put(out, state.size);
    put(out, state.alignment);
  }
  for (auto* offsets : {&footer.rowBlockOffsets, &footer.heapBlockOffsets}) {
    put<uint64_t>(out, offsets->size());
    for (auto offset : *offsets) {
      put(out, offset);
    }
  }
  put<uint64_t>(out, footer.chunks.size());
  for (const auto& chunk : footer.chunks) {
    put(out, chunk.firstPart);
    put(out, chunk.numParts);
    put(out, chunk.numRows);
  }
  put<uint64_t>(out, footer.parts.size());
  for (const auto& part : footer.parts) {
    put(out, part.rowBlockIdx);
    put(out, part.rowBlockOffset);
    put(out, part.count);
    put(out, part.heapBlockIdx);
    put(out, part.heapBlockOffset);
    put(out, part.heapSize);
  }
  put(out, start);
}

TuplesFileFooter readFooter(std::istream& in, uint64_t end) {
  TuplesFileFooter footer;
  BOLT_USER_CHECK_EQ(
      get<uint64_t>(in), kMagicVersion, "Unsupported TuplesFile");
  const auto stride = get<uint32_t>(in);
  TupleOptions options;
  options.numKeys = get<uint32_t>(in);
  options.hasProbedFlag = get<uint8_t>(in);
  options.hasNext = get<uint8_t>(in);
  std::vector<std::string> names;
  std::vector<TypePtr> types;
  const auto columns = get<uint32_t>(in);
  for (uint32_t i = 0; i < columns; ++i) {
    const auto kind = get<uint8_t>(in);
    BOLT_USER_CHECK_LE(kind, static_cast<uint8_t>(TypeKind::HUGEINT));
    types.push_back(createScalarType(static_cast<TypeKind>(kind)));
    options.nullable.push_back(get<uint8_t>(in));
    const auto length = get<uint64_t>(in);
    const uint64_t pos = in.tellg();
    BOLT_USER_CHECK(
        pos <= end && length <= end - pos, "Invalid tuple column name");
    auto& name = names.emplace_back(length, char{0});
    in.read(name.data(), length);
  }
  for (auto n = get<uint64_t>(in); n; --n) {
    options.accumulators.push_back({get<uint32_t>(in), get<uint32_t>(in)});
  }
  footer.metadata = std::make_shared<TupleMetadata>(
      ROW(std::move(names), std::move(types)), std::move(options));
  BOLT_USER_CHECK_EQ(stride, footer.metadata->layout.rowStride);
  for (auto* offsets : {&footer.rowBlockOffsets, &footer.heapBlockOffsets}) {
    for (auto n = get<uint64_t>(in); n; --n) {
      offsets->push_back(get<uint64_t>(in));
    }
  }
  for (auto n = get<uint64_t>(in); n; --n) {
    footer.chunks.push_back(
        {get<uint32_t>(in), get<uint32_t>(in), get<vector_size_t>(in)});
  }
  for (auto n = get<uint64_t>(in); n; --n) {
    footer.parts.push_back(
        {get<uint32_t>(in),
         get<uint32_t>(in),
         get<uint32_t>(in),
         get<uint32_t>(in),
         get<uint32_t>(in),
         get<uint64_t>(in)});
  }
  BOLT_USER_CHECK_EQ(uint64_t(in.tellg()), end, "Invalid tuple footer size");
  return footer;
}

// Require an exact partition of the file. This rules out overlapping slices,
// gaps, duplicate parts and integer wrap before any block is allocated.
struct BlockCursor {
  const std::vector<uint64_t>& offsets;
  size_t next{0};
  uint64_t used{0};

  void consume(uint32_t id, uint32_t offset, uint64_t size) {
    if (offset == 0) {
      BOLT_USER_CHECK_LT(next, offsets.size());
      if (next) {
        BOLT_USER_CHECK_EQ(offsets[next] - offsets[next - 1], used);
      }
      ++next;
      used = 0;
    }
    BOLT_USER_CHECK_EQ(uint64_t(id) + 1, next);
    BOLT_USER_CHECK_EQ(offset, used);
    BOLT_USER_CHECK_LE(size, UINT32_MAX - used);
    used += size;
  }

  uint64_t finish(uint64_t start) const {
    BOLT_USER_CHECK_EQ(next, offsets.size());
    if (next == 0) {
      return start;
    }
    BOLT_USER_CHECK_EQ(offsets.front(), start);
    BOLT_USER_CHECK_LE(used, UINT64_MAX - offsets.back());
    return offsets.back() + used;
  }
};

void validate(const TuplesFileFooter& footer, uint64_t dataSize) {
  BlockCursor rows{footer.rowBlockOffsets};
  BlockCursor heaps{footer.heapBlockOffsets};
  const uint64_t stride = footer.metadata->layout.rowStride;
  size_t index = 0;
  for (const auto& chunk : footer.chunks) {
    BOLT_USER_CHECK_EQ(chunk.firstPart, index);
    BOLT_USER_CHECK_LE(chunk.numParts, footer.parts.size() - index);
    uint64_t count = 0;
    for (uint32_t i = 0; i < chunk.numParts; ++i) {
      const auto& part = footer.parts[index++];
      BOLT_USER_CHECK_GT(part.count, 0);
      count += part.count;
      rows.consume(part.rowBlockIdx, part.rowBlockOffset, part.count * stride);
      if (part.heapSize) {
        heaps.consume(part.heapBlockIdx, part.heapBlockOffset, part.heapSize);
      } else {
        BOLT_USER_CHECK_EQ(part.heapBlockIdx, kNoBlock);
        BOLT_USER_CHECK_EQ(part.heapBlockOffset, 0);
      }
    }
    BOLT_USER_CHECK_GE(chunk.numRows, 0);
    BOLT_USER_CHECK_EQ(count, chunk.numRows);
  }
  BOLT_USER_CHECK_EQ(index, footer.parts.size());
  BOLT_USER_CHECK_EQ(heaps.finish(rows.finish(0)), dataSize);
}

// The file stores offsets from the part slice, whereas runtime pointers
// include the block base and slice offset. Never follow a file address.
void convertPart(
    const TupleLayout& layout,
    const TupleChunkPart& part,
    char* rows,
    uintptr_t from,
    uintptr_t to) {
  uint64_t cursor = 0;
  for (uint32_t i = 0; i < part.count; ++i, rows += layout.rowStride) {
    const auto start = cursor;
    for (const auto c : layout.variableColumns) {
      const auto& field = layout.columns[c];
      if (field.null.test(rows)) {
        continue;
      }
      auto* value = rows + field.offset;
      const auto size = folly::loadUnaligned<uint32_t>(value);
      if (StringView::isInline(size)) {
        continue;
      }
      BOLT_USER_CHECK_LE(size, INT32_MAX);
      BOLT_USER_CHECK_LE(
          size, part.heapSize - cursor, "String outside tuple heap");
      const auto stored =
          folly::loadUnaligned<uintptr_t>(value + detail::kPointerOffset);
      BOLT_USER_CHECK_EQ(stored, from + cursor, "Invalid tuple string offset");
      detail::relocateString(value, from, to);
      cursor += size;
    }
    if (layout.rowHeapSizeOffset) {
      BOLT_USER_CHECK_EQ(
          folly::loadUnaligned<uint32_t>(rows + *layout.rowHeapSizeOffset),
          cursor - start);
    }
  }
  BOLT_USER_CHECK_EQ(cursor, part.heapSize);
}

} // namespace

void TuplesFile::write(const std::string& path, const TupleSegment& segment) {
  std::ofstream out;
  out.exceptions(std::ios::badbit | std::ios::failbit);
  out.open(path, std::ios::binary | std::ios::trunc);
  TuplesFileFooter footer{
      segment.metadata_, {}, {}, segment.chunks_, segment.parts_};
  const auto& layout = footer.metadata->layout;
  std::vector<char> scratch;
  for (const auto& part : footer.parts) {
    if (!part.rowBlockOffset) {
      footer.rowBlockOffsets.push_back(out.tellp());
    }
    auto pin = segment.manager_->Pin(segment.rowBlock(part.rowBlockIdx));
    const auto* data = pin.Ptr() + part.rowBlockOffset;
    const auto bytes = part.count * layout.rowStride;
    if (part.heapSize) {
      // Pins might be held by readers. Only rewrite the scratch copy.
      scratch.assign(data, data + bytes);
      convertPart(
          layout,
          part,
          scratch.data(),
          part.baseHeapPtr + part.heapBlockOffset,
          0);
      data = scratch.data();
    }
    out.write(data, bytes);
  }
  for (const auto& block : segment.heapBlocks_) {
    footer.heapBlockOffsets.push_back(out.tellp());
    auto pin = segment.manager_->Pin(block.handle);
    out.write(pin.Ptr(), block.used);
  }
  writeFooter(out, footer);
  out.close();
}

std::unique_ptr<TupleSegment> TuplesFile::read(
    const std::string& path,
    std::shared_ptr<memory::bm::BufferManager> manager,
    TupleBlockSizes sizes) {
  std::ifstream in;
  in.exceptions(std::ios::badbit | std::ios::failbit);
  in.open(path, std::ios::binary | std::ios::ate);
  const uint64_t length = in.tellg();
  BOLT_USER_CHECK_GE(length, sizeof(uint64_t));
  const auto end = length - sizeof(uint64_t);
  in.seekg(end);
  const auto start = get<uint64_t>(in);
  BOLT_USER_CHECK_LT(start, end);
  in.seekg(start);
  auto footer = readFooter(in, end);
  validate(footer, start);
  auto segment =
      std::make_unique<TupleSegment>(manager, footer.metadata, sizes);
  segment->chunks_ = std::move(footer.chunks);
  segment->parts_ = std::move(footer.parts);
  in.seekg(0);
  auto readBlocks =
      [&](const std::vector<uint64_t>& offsets, uint64_t limit, auto& blocks) {
        for (size_t i = 0; i < offsets.size(); ++i) {
          const uint32_t size =
              (i + 1 == offsets.size() ? limit : offsets[i + 1]) - offsets[i];
          auto pin = manager->Allocate(size, memory::bm::MemoryTag::kExchange);
          in.read(pin.Ptr(), size);
          blocks.push_back({pin.block(), size});
        }
      };
  readBlocks(
      footer.rowBlockOffsets,
      footer.heapBlockOffsets.empty() ? start : footer.heapBlockOffsets.front(),
      segment->rowBlocks_);
  readBlocks(footer.heapBlockOffsets, start, segment->heapBlocks_);
  for (auto& part : segment->parts_) {
    auto rows = manager->Pin(segment->rowBlock(part.rowBlockIdx));
    memory::bm::BufferHandle heap;
    if (part.heapSize) {
      heap = manager->Pin(segment->heapBlock(part.heapBlockIdx));
      manager->MarkDirty(rows.block());
      part.baseHeapPtr = reinterpret_cast<uintptr_t>(heap.Ptr());
    }
    convertPart(
        footer.metadata->layout,
        part,
        rows.Ptr() + part.rowBlockOffset,
        0,
        part.baseHeapPtr + part.heapBlockOffset);
  }
  return segment;
}

} // namespace bytedance::bolt::tuple
