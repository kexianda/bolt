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

#pragma once

#include <functional>

#include "bolt/tuple/TupleSegment.h"
#include "bolt/tuple/TupleString.h"

namespace bytedance::bolt::tuple::detail {

// ArrayVector sizes are non-negative int32_t values. The high bit of the
// count word indicates that an element null bitmap follows.
constexpr uint32_t kArrayHasNulls = 1u << 31;
constexpr uint32_t kArrayHeaderSize = sizeof(uint32_t);
// MAP packs the key and value bitmap flags into bits 30 and 31. The
// second word is the full byte offset of the values column.
constexpr uint32_t kMapCountBits = 30;
constexpr uint32_t kMapCountMask = (1u << kMapCountBits) - 1;
constexpr uint32_t kMapHeaderSize = 2 * sizeof(uint32_t);

// Decode nested wrappers once per append. Indices into children refer to
// the decoded parent's base, not the outer dictionary.
struct NestedInput {
  explicit NestedInput(const DecodedVector& parent);

  std::vector<DecodedVector> columns;
  std::vector<NestedInput> children;
};

// Positions are offsets so a growing row scratch buffer may move. A null
// base without a grow callback performs exactly the same walk for sizing.
struct HeapWriter {
  char* base;
  uint32_t position;
  uint32_t limit;
  std::function<void(HeapWriter&)> grow{};

  uint32_t reserve(uint64_t size);

  void put(uint32_t at, uint32_t value);
};

void encodeNested(
    const DecodedVector& input,
    const NestedInput& nested,
    vector_size_t index,
    const TupleField& field,
    const TupleLayout* child,
    char* row,
    HeapWriter& heap);

void gatherNested(
    BaseVector& output,
    vector_size_t index,
    const TupleField& field,
    const TupleLayout* child,
    const char* row,
    const char* heapBase);

void validateCollection(const Type& type, std::string_view bytes);

// Collection payloads contain no native pointers. Only descend into
// inline ROWs, observing nulls at every level.
template <typename Visitor>
void visitReferences(
    const TupleLayout& layout,
    const RowType& type,
    char* row,
    const Visitor& visitor) {
  for (auto c : layout.variableColumns) {
    const auto& field = layout.columns[c];
    if (field.null.test(row)) {
      continue;
    }
    auto* slot = row + field.offset;
    const auto& column = type.childAt(c);
    if (column->isRow()) {
      visitReferences(*layout.childLayouts[c], column->asRow(), slot, visitor);
    } else {
      visitor(*column, slot);
    }
  }
}

} // namespace bytedance::bolt::tuple::detail
