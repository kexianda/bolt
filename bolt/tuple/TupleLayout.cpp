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

#include "bolt/tuple/TupleLayout.h"

#include <algorithm>
#include <bit>
#include <span>

namespace bytedance::bolt::tuple {
namespace {

const RowType& checkedType(const RowTypePtr& type) {
  BOLT_USER_CHECK_NOT_NULL(type);
  return *type;
}

struct Field {
  uint32_t size;
  uint32_t alignment;
  bool nullable;
  TupleField* output;
};

uint32_t checkedOffset(uint64_t offset) {
  BOLT_USER_CHECK_LE(offset, UINT32_MAX, "Tuple layout too large");
  return offset;
}

uint32_t alignOffset(uint64_t offset, uint32_t alignment) {
  return checkedOffset((offset + alignment - 1) & ~uint64_t(alignment - 1));
}

// Leading padding belongs to the current group. Prefer a free byte there
// or between fields before considering any insertion that moves values.
uint32_t layoutGroup(std::span<const Field> fields, uint32_t begin) {
  const auto n = fields.size();
  const bool nullable = std::any_of(
      fields.begin(), fields.end(), [](auto& f) { return f.nullable; });
  auto best = std::tuple{UINT64_MAX, UINT32_MAX, UINT32_MAX};
  // The first pass has no insertion. Subsequent passes try each boundary.
  for (int insertion = -1; insertion <= static_cast<int>(n); ++insertion) {
    std::array<uint32_t, 8> offsets;
    uint64_t end = begin;
    for (int i = 0; i < n; ++i) {
      offsets[i] = alignOffset(end + (i == insertion), fields[i].alignment);
      end = uint64_t(offsets[i]) + fields[i].size;
    }
    end += insertion == static_cast<int>(n);
    checkedOffset(end);
    // Clamp the lower median into each available interval.
    uint32_t start = begin;
    for (size_t i = 0; i <= n; ++i) {
      const uint32_t limit = i == n ? end : offsets[i];
      if (!nullable || start < limit) {
        const auto byte =
            nullable ? std::clamp(offsets[(n - 1) / 2], start, limit - 1) : 0;
        uint64_t distance = 0;
        for (size_t j = 0; j < n; ++j) {
          distance += std::abs(int64_t(offsets[j]) - byte);
        }
        const auto score = std::tuple{distance, uint32_t(end), byte};
        if (score < best) {
          best = score;
          for (size_t j = 0; j < n; ++j) {
            *fields[j].output = {
                offsets[j], {byte, uint8_t(fields[j].nullable ? 1 << j : 0)}};
          }
        }
      }
      if (!nullable) {
        return end;
      }
      if (i < n) {
        start = offsets[i] + fields[i].size;
      }
    }
    if (insertion < 0 && std::get<0>(best) != UINT64_MAX) {
      break;
    }
  }
  return std::get<1>(best);
}

void checkType(const Type& type, uint32_t depth) {
  BOLT_USER_CHECK_LE(depth, 64, "Tuple nesting too deep");
  if (type.isRow() || type.isMap() || type.isArray()) {
    for (uint32_t i = 0; i < type.size(); ++i) {
      checkType(*type.childAt(i), depth + 1);
    }
    return;
  }
  BOLT_USER_CHECK(
      type.isPrimitiveType() && type.kind() <= TypeKind::HUGEINT,
      "Unsupported tuple type {}",
      type.toString());
}

} // namespace

TupleLayout::TupleLayout(const RowType& type, const TupleOptions& options)
    : TupleLayout(type, options, false) {}

TupleLayout::TupleLayout(
    const RowType& type,
    const TupleOptions& options,
    bool nested)
    : columns(type.size()),
      childLayouts(type.size()),
      complexFormat(options.complexFormat),
      accumulators(options.accumulators.size()) {
  if (!nested) {
    BOLT_USER_CHECK(
        complexFormat == TupleComplexFormat::kNormal ||
            complexFormat == TupleComplexFormat::kDenseRow,
        "Unknown tuple complex format");
    checkType(type, 0);
  }
  BOLT_USER_CHECK_LE(options.numKeys, type.size());
  BOLT_USER_CHECK(
      options.nullable.empty() || options.nullable.size() == type.size());
  uint32_t cursor = 0;
  std::vector<Field> fields;
  auto addColumn = [&](uint32_t i) {
    const auto& child = type.childAt(i);
    const auto kind = child->kind();
    uint32_t width;
    if (childLayouts[i]) {
      width = childLayouts[i]->rowStride;
    } else if (!child->isPrimitiveType()) {
      width = sizeof(HeapRef);
    } else {
      width = kind == TypeKind::BOOLEAN ? sizeof(bool) : sizeOfTypeKind(kind);
    }
    fields.push_back(
        {width,
         1,
         options.nullable.empty() || options.nullable[i],
         &columns[i]});
  };
  auto placeGroups = [&]() {
    std::span<const Field> remaining(fields);
    while (!remaining.empty()) {
      auto group = remaining.first(std::min<size_t>(8, remaining.size()));
      cursor = layoutGroup(group, cursor);
      remaining = remaining.subspan(group.size());
    }
    fields.clear();
  };
  for (uint32_t i = 0; i < type.size(); ++i) {
    const auto& child = type.childAt(i);
    hasComplex |= !child->isPrimitiveType();
    if (child->isRow() && complexFormat == TupleComplexFormat::kNormal) {
      childLayouts[i] = std::shared_ptr<const TupleLayout>(
          new TupleLayout(child->asRow(), {}, true));
      hasStringPointers |= childLayouts[i]->hasStringPointers;
      if (!childLayouts[i]->variableColumns.empty()) {
        variableColumns.push_back(i);
      }
    } else if (!child->isPrimitiveType()) {
      variableColumns.push_back(i);
    } else if (child->isVarchar() || child->isVarbinary()) {
      hasStringPointers = true;
      variableColumns.push_back(i);
    }
    if (nested || i < options.numKeys) {
      addColumn(i);
    }
  }
  placeGroups();

  if (nested) {
    rowStride = cursor;
    return;
  }

  // Only unused high bits of the last key group are eligible for flags.
  uint32_t bit = options.numKeys % 8;
  uint32_t flagByte = 0;
  bool share = false;
  if (bit && bit + 1 + options.hasProbedFlag <= 8) {
    for (auto i = options.numKeys - bit; i < options.numKeys; ++i) {
      if (columns[i].null.mask) {
        flagByte = columns[i].null.offset;
        share = true;
        break;
      }
    }
  }
  if (!share) {
    flagByte = cursor;
    cursor = checkedOffset(uint64_t(cursor) + 1);
    bit = 0;
  }
  freeFlag = {flagByte, uint8_t(1 << bit)};
  if (options.hasProbedFlag) {
    probedFlag = {flagByte, uint8_t(2 << bit)};
  }
  if (options.hasNext) {
    nextOffset = cursor;
    cursor = checkedOffset(cursor + sizeof(uintptr_t));
  }
  if (!variableColumns.empty()) {
    rowHeapSizeOffset = cursor;
    cursor = checkedOffset(cursor + sizeof(uint32_t));
  }
  for (size_t i = 0; i < accumulators.size(); ++i) {
    const auto& state = options.accumulators[i];
    BOLT_USER_CHECK_GT(state.size, 0);
    BOLT_USER_CHECK(std::has_single_bit(state.alignment));
    alignment = std::max(alignment, state.alignment);
    fields.push_back({state.size, state.alignment, true, &accumulators[i]});
  }
  for (auto i = options.numKeys; i < type.size(); ++i) {
    addColumn(i);
  }
  placeGroups();
  rowStride = alignOffset(cursor, alignment);
}

TupleMetadata::TupleMetadata(RowTypePtr schema, TupleOptions opts)
    : type(std::move(schema)),
      options(std::move(opts)),
      layout(checkedType(type), options) {}

} // namespace bytedance::bolt::tuple
