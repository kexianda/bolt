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

#include "bolt/type/Type.h"

namespace bytedance::bolt::tuple {

// Persisted in BTUPLES2. Keep the numeric values stable.
enum class TupleComplexFormat : uint8_t {
  kNormal = 0,
  kDenseRow = 1,
};

struct TupleOptions {
  struct Accumulator {
    uint32_t size;
    uint32_t alignment;
  };

  uint32_t numKeys{0};
  // Empty means all input columns are nullable.
  std::vector<bool> nullable;
  std::vector<Accumulator> accumulators;
  bool hasProbedFlag{false};
  bool hasNext{false};
  TupleComplexFormat complexFormat{TupleComplexFormat::kNormal};
};

struct TupleBit {
  uint32_t offset{0};
  uint8_t mask{0};

  bool test(const char* row) const {
    return (row[offset] & mask) != 0;
  }

  void set(char* row) const {
    row[offset] |= mask;
  }
};

struct TupleField {
  uint32_t offset;
  TupleBit null;
};

struct HeapRef {
  uint32_t offset; // Relative to the heap block, not the part.
  uint32_t size;
};

struct TupleLayout {
  TupleLayout(const RowType& type, const TupleOptions& options);

  // Indexed by logical input column, even when states precede dependents.
  std::vector<TupleField> columns;
  // Non-null only for inline ROW fields. Collection children live on heap.
  std::vector<std::shared_ptr<const TupleLayout>> childLayouts;
  TupleComplexFormat complexFormat;
  bool hasComplex{false};
  bool hasStringPointers{false};
  std::vector<TupleField> accumulators;
  std::vector<uint32_t> variableColumns;
  TupleBit freeFlag;
  TupleBit probedFlag;
  std::optional<uint32_t> nextOffset;
  std::optional<uint32_t> rowHeapSizeOffset;
  uint32_t alignment{1};
  uint32_t rowStride;

 private:
  TupleLayout(const RowType& type, const TupleOptions& options, bool nested);
};

struct TupleMetadata {
  explicit TupleMetadata(RowTypePtr type, TupleOptions options = {});

  const RowTypePtr type;
  const TupleOptions options;
  const TupleLayout layout;
};

} // namespace bytedance::bolt::tuple
