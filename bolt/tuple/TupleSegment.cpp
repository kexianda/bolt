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

#include "bolt/tuple/TupleSegment.h"
#include "bolt/tuple/TupleComplex.h"

#include "bolt/vector/DecodedVector.h"
#include "bolt/vector/FlatVector.h"

#include <folly/ScopeGuard.h>
#include <folly/lang/Bits.h>

namespace bytedance::bolt::tuple {
namespace {
using namespace memory::bm;

template <TypeKind Kind>
void scatter(
    const DecodedVector& input,
    std::span<const vector_size_t> indices,
    const TupleField& field,
    char* row,
    uint32_t stride,
    std::vector<char*>& cursors) {
  using T = typename TypeTraits<Kind>::NativeType;
  for (size_t i = 0; i < indices.size(); ++i, row += stride) {
    const auto index = indices[i];
    if (input.isNullAt(index)) {
      BOLT_USER_CHECK(field.null.mask, "Null in non-nullable tuple field");
      field.null.set(row);
      continue;
    }
    auto value = input.valueAt<T>(index);
    if constexpr (std::is_same_v<T, StringView>) {
      if (!value.isInline()) {
        auto& cursor = cursors[i];
        memcpy(cursor, value.data(), value.size());
        value = StringView(cursor, value.size());
        cursor += value.size();
      }
    }
    memcpy(row + field.offset, &value, sizeof(T));
  }
}

template <TypeKind Kind, typename RowAt>
void gather(
    BaseVector& output,
    vector_size_t first,
    uint32_t count,
    const TupleField& field,
    const RowAt& rowAt) {
  using T = typename TypeTraits<Kind>::NativeType;
  auto* flat = output.asFlatVector<T>();
  for (uint32_t i = 0; i < count; ++i) {
    const auto* row = rowAt(i);
    if (field.null.test(row)) {
      flat->setNull(first + i, true);
    } else if constexpr (Kind == TypeKind::BOOLEAN) {
      flat->set(first + i, row[field.offset] != 0);
    } else {
      T value;
      memcpy(&value, row + field.offset, sizeof(T));
      flat->set(first + i, value);
    }
  }
}

struct Tail {
  size_t size;
  uint32_t used;
};

} // namespace

PinnedTuplePart::PinnedTuplePart(
    std::shared_ptr<BufferManager> manager,
    TupleChunkPart part,
    BufferHandle rows,
    BufferHandle heap)
    : manager_(std::move(manager)),
      part_(part),
      rows_(std::move(rows)),
      heap_(std::move(heap)) {}

TupleSegment::TupleSegment(
    std::shared_ptr<BufferManager> manager,
    std::shared_ptr<const TupleMetadata> metadata,
    TupleBlockSizes sizes,
    TupleWriteMode mode)
    : manager_(std::move(manager)),
      metadata_(std::move(metadata)),
      sizes_(sizes),
      mode_(mode) {
  BOLT_CHECK_NOT_NULL(manager_);
  BOLT_CHECK_NOT_NULL(metadata_);
  BOLT_USER_CHECK(
      !metadata_->layout.hasComplex ||
          metadata_->layout.complexFormat == TupleComplexFormat::kNormal,
      "DenseRow tuple encoding is not implemented");
  BOLT_USER_CHECK_GT(sizes_.row, 0);
  BOLT_USER_CHECK_GT(sizes_.heap, 0);
  BOLT_USER_CHECK_LE(
      metadata_->layout.alignment,
      manager_->defaultAllocationPool()->alignment());
}

BufferHandle TupleSegment::writableBlock(
    std::vector<Block>& blocks,
    uint32_t minimum,
    uint32_t defaultSize) {
  if (blocks.empty() || blocks.back().available() < minimum) {
    BOLT_CHECK_LT(blocks.size(), kNoBlock);
    auto pin = manager_->Allocate(
        std::max(minimum, defaultSize), MemoryTag::kExchange);
    blocks.push_back({pin.block()});
    return pin;
  }
  auto pin = manager_->Pin(blocks.back().handle);
  manager_->MarkDirty(pin.block());
  return pin;
}

void TupleSegment::append(const RowVector& input) {
  append(input, SelectivityVector(input.size()));
}

void TupleSegment::append(
    const RowVector& input,
    const SelectivityVector& rows) {
  BOLT_USER_CHECK(
      metadata_->type->equivalent(*input.type()), "Tuple schema mismatch");
  BOLT_USER_CHECK_LE(rows.end(), input.size());
  const auto& layout = metadata_->layout;
  std::vector<vector_size_t> indices;
  indices.reserve(rows.countSelected());
  rows.applyToSelected([&](vector_size_t i) {
    BOLT_USER_CHECK(!input.isNullAt(i), "Null top-level tuple");
    indices.push_back(i);
  });

  std::vector<DecodedVector> decoded(layout.columns.size());
  for (uint32_t c = 0; c < decoded.size(); ++c) {
    BOLT_USER_CHECK_NOT_NULL(input.childAt(c), "Missing tuple column {}", c);
    decoded[c].decode(*input.childAt(c), rows);
  }
  // An unpublished append may have written past the old tails. Only the
  // committed prefixes are visible, so rolling back needs no data copies.
  auto save = [](const std::vector<Block>& v) {
    return Tail{v.size(), v.empty() ? 0 : v.back().used};
  };
  const auto oldRows = save(rowBlocks_);
  const auto oldHeap = save(heapBlocks_);
  const auto firstPart = parts_.size();
  auto rollback = folly::makeGuard([&] {
    auto restore = [](std::vector<Block>& v, Tail tail) {
      v.resize(tail.size);
      if (!v.empty()) {
        v.back().used = tail.used;
      }
    };
    restore(rowBlocks_, oldRows);
    restore(heapBlocks_, oldHeap);
    parts_.resize(firstPart);
  });

  if (!indices.empty()) {
    if (mode_ == TupleWriteMode::kRow) {
      appendRows(decoded, indices);
    } else {
      appendColumns(decoded, indices);
    }
  }
  chunks_.push_back(
      {uint32_t(firstPart),
       uint32_t(parts_.size() - firstPart),
       vector_size_t(indices.size())});
  rollback.dismiss();
}

void TupleSegment::appendColumns(
    const std::vector<DecodedVector>& decoded,
    std::span<const vector_size_t> indices) {
  const auto& layout = metadata_->layout;
  std::vector<detail::NestedInput> nested;
  if (layout.hasComplex) {
    nested.reserve(decoded.size());
    for (const auto& column : decoded) {
      nested.emplace_back(column);
    }
  }
  std::vector<uint32_t> heapSizes(
      layout.rowHeapSizeOffset ? indices.size() : 0, 0);
  for (auto c : layout.variableColumns) {
    const auto& column = decoded[c];
    if (!metadata_->type->childAt(c)->isPrimitiveType()) {
      for (size_t i = 0; i < indices.size(); ++i) {
        detail::HeapWriter heap{nullptr, heapSizes[i], UINT32_MAX};
        detail::encodeNested(
            column,
            nested[c],
            indices[i],
            layout.columns[c],
            layout.childLayouts[c].get(),
            nullptr,
            heap);
        heapSizes[i] = heap.position;
      }
      continue;
    }
    for (size_t i = 0; i < indices.size(); ++i) {
      if (!column.isNullAt(indices[i])) {
        const auto value = column.valueAt<StringView>(indices[i]);
        if (!value.isInline()) {
          BOLT_USER_CHECK_LE(
              value.size(), UINT32_MAX - heapSizes[i], "Tuple heap overflow");
          heapSizes[i] += value.size();
        }
      }
    }
  }

  const auto stride = layout.rowStride;
  std::vector<char*> cursors;
  for (size_t first = 0; first < indices.size();) {
    auto rowPin = writableBlock(rowBlocks_, stride, sizes_.row);
    auto& rowBlock = rowBlocks_.back();
    const auto limit =
        std::min<size_t>(indices.size() - first, rowBlock.available() / stride);
    TupleChunkPart part{
        uint32_t(rowBlocks_.size() - 1),
        rowBlock.used,
        layout.rowHeapSizeOffset ? 0 : uint32_t(limit)};
    BufferHandle heapPin;
    uint32_t available =
        heapBlocks_.empty() ? 0 : heapBlocks_.back().available();
    // Leading inline rows can share the part with the first external value.
    // Do not allocate a heap if this entire row block prefix is inline.
    while (part.count < limit && heapSizes[first + part.count] == 0) {
      ++part.count;
    }
    if (part.count < limit && heapSizes[first + part.count] > available) {
      heapPin = writableBlock(
          heapBlocks_, heapSizes[first + part.count], sizes_.heap);
      available = heapBlocks_.back().available();
    }
    while (part.count < limit && heapSizes[first + part.count] <= available) {
      const auto bytes = heapSizes[first + part.count++];
      part.heapSize += bytes;
      available -= bytes;
    }
    BOLT_CHECK_GT(part.count, 0);
    char* heap = nullptr;
    if (part.heapSize) {
      if (!heapPin.valid()) {
        heapPin = writableBlock(heapBlocks_, part.heapSize, sizes_.heap);
      }
      part.heapBlockIdx = heapBlocks_.size() - 1;
      part.heapBlockOffset = heapBlocks_.back().used;
      part.baseHeapPtr = reinterpret_cast<uintptr_t>(heapPin.Ptr());
      heap = heapPin.Ptr() + part.heapBlockOffset;
      heapBlocks_.back().used += part.heapSize;
    }

    char* data = rowPin.Ptr() + rowBlock.used;
    BOLT_CHECK_EQ(reinterpret_cast<uintptr_t>(data) % layout.alignment, 0);
    const auto bytes = part.count * stride;
    memset(data, 0, bytes);
    rowBlock.used += bytes;
    if (layout.rowHeapSizeOffset) {
      cursors.resize(part.count);
    }
    uint32_t offset = 0;
    for (uint32_t i = 0; i < part.count; ++i) {
      auto* row = data + i * stride;
      for (const auto& state : layout.accumulators) {
        state.null.set(row);
      }
      if (layout.rowHeapSizeOffset) {
        folly::storeUnaligned(
            row + *layout.rowHeapSizeOffset, heapSizes[first + i]);
        cursors[i] = heap ? heap + offset : nullptr;
        offset += heapSizes[first + i];
      }
    }
    for (uint32_t c = 0; c < decoded.size(); ++c) {
      if (!metadata_->type->childAt(c)->isPrimitiveType()) {
        auto* base = heap ? heapPin.Ptr() : nullptr;
        for (uint32_t i = 0; i < part.count; ++i) {
          uint32_t start = heap ? cursors[i] - base : 0;
          detail::HeapWriter writer{
              base, start, uint32_t(part.heapBlockOffset + part.heapSize)};
          detail::encodeNested(
              decoded[c],
              nested[c],
              indices[first + i],
              layout.columns[c],
              layout.childLayouts[c].get(),
              data + i * stride,
              writer);
          if (heap) {
            cursors[i] = base + writer.position;
          }
        }
        continue;
      }
      BOLT_DYNAMIC_SCALAR_TYPE_DISPATCH(
          scatter,
          metadata_->type->childAt(c)->kind(),
          decoded[c],
          indices.subspan(first, part.count),
          layout.columns[c],
          data,
          stride,
          cursors);
    }
    if (layout.rowHeapSizeOffset) {
      offset = 0;
      for (uint32_t i = 0; i < part.count; ++i) {
        offset += heapSizes[first + i];
        BOLT_CHECK_EQ(cursors[i], heap ? heap + offset : nullptr);
      }
      BOLT_CHECK_EQ(offset, part.heapSize);
    }
    first += part.count;
    BOLT_CHECK_LT(parts_.size(), UINT32_MAX);
    parts_.push_back(part);
  }
}

PinnedTuplePart TupleSegment::pinPart(uint32_t index) {
  auto& part = parts_.at(index);
  auto rows = manager_->Pin(rowBlock(part.rowBlockIdx));
  BufferHandle heap;
  if (part.heapSize) {
    heap = manager_->Pin(heapBlock(part.heapBlockIdx));
    const auto base = reinterpret_cast<uintptr_t>(heap.Ptr());
    if (part.baseHeapPtr != base) {
      const auto& layout = metadata_->layout;
      if (layout.hasStringPointers) {
        bool dirty = false;
        auto* row = rows.Ptr() + part.rowBlockOffset;
        for (uint32_t i = 0; i < part.count; ++i, row += layout.rowStride) {
          detail::visitReferences(
              layout, *metadata_->type, row, [&](const Type& type, char* slot) {
                if (type.isPrimitiveType() &&
                    !StringView::isInline(
                        folly::loadUnaligned<uint32_t>(slot))) {
                  if (!dirty) {
                    manager_->MarkDirty(rows.block());
                    dirty = true;
                  }
                  detail::relocateString(slot, part.baseHeapPtr, base);
                }
              });
        }
      }
      part.baseHeapPtr = base;
    }
  }
  return PinnedTuplePart(manager_, part, std::move(rows), std::move(heap));
}

RowVectorPtr TupleSegment::readChunk(uint32_t index, memory::MemoryPool* pool) {
  return toVector(index, pool);
}

RowVectorPtr TupleSegment::toVector(
    uint32_t index,
    memory::MemoryPool* pool,
    const SelectivityVector* rows,
    std::span<const uint32_t> columns) {
  const auto& chunk = chunks_.at(index);
  if (rows) {
    BOLT_USER_CHECK_EQ(
        rows->size(), chunk.numRows, "Invalid tuple selection size");
    if (rows->isAllSelected()) {
      rows = nullptr;
    }
  }

  RowTypePtr type = metadata_->type;
  if (!columns.empty()) {
    std::vector<std::string> names;
    std::vector<TypePtr> types;
    names.reserve(columns.size());
    types.reserve(columns.size());
    for (auto c : columns) {
      BOLT_USER_CHECK_LT(c, type->size(), "Invalid tuple column");
      names.push_back(type->nameOf(c));
      types.push_back(type->childAt(c));
    }
    type = ROW(std::move(names), std::move(types));
  }

  auto result = BaseVector::create<RowVector>(
      type, rows ? rows->countSelected() : chunk.numRows, pool);
  const auto& layout = metadata_->layout;
  vector_size_t inputOffset = 0;
  vector_size_t outputOffset = 0;
  std::vector<uint32_t> selected;
  for (uint32_t p = 0; p < chunk.numParts && outputOffset < result->size();
       ++p) {
    const auto id = chunk.firstPart + p;
    const auto count = parts_[id].count;
    if (rows) {
      // Resolve each selected row once for all projected columns. Parts
      // with no matching rows need neither a row pin nor a heap pin.
      selected.clear();
      bits::forEachSetBit(
          rows->allBits(),
          inputOffset,
          inputOffset + count,
          [&](vector_size_t i) { selected.push_back(i - inputOffset); });
      inputOffset += count;
      if (selected.empty()) {
        continue;
      }
    }
    auto pin = pinPart(id);
    auto gatherPart = [&](uint32_t n, const auto& rowAt) {
      for (uint32_t out = 0; out < type->size(); ++out) {
        const auto c = columns.empty() ? out : columns[out];
        auto& output = *result->childAt(out);
        if (output.type()->isPrimitiveType()) {
          BOLT_DYNAMIC_SCALAR_TYPE_DISPATCH(
              gather,
              output.typeKind(),
              output,
              outputOffset,
              n,
              layout.columns[c],
              rowAt);
        } else {
          for (uint32_t i = 0; i < n; ++i) {
            detail::gatherNested(
                output,
                outputOffset + i,
                layout.columns[c],
                layout.childLayouts[c].get(),
                rowAt(i),
                pin.heapBase());
          }
        }
      }
      outputOffset += n;
    };
    const auto* base = pin.rows();
    if (!rows || selected.size() == count) {
      gatherPart(
          count, [&](uint32_t i) { return base + i * layout.rowStride; });
    } else {
      gatherPart(selected.size(), [&](uint32_t i) {
        return base + selected[i] * layout.rowStride;
      });
    }
  }
  BOLT_CHECK_EQ(outputOffset, result->size());
  return result;
}

} // namespace bytedance::bolt::tuple
