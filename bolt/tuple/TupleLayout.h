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

struct TupleLayout {
  TupleLayout(const RowType& type, const TupleOptions& options);

  // Indexed by logical input column, even when states precede dependents.
  std::vector<TupleField> columns;
  std::vector<TupleField> accumulators;
  std::vector<uint32_t> variableColumns;
  TupleBit freeFlag;
  TupleBit probedFlag;
  std::optional<uint32_t> nextOffset;
  std::optional<uint32_t> rowHeapSizeOffset;
  uint32_t alignment{1};
  uint32_t rowStride;
};

struct TupleMetadata {
  explicit TupleMetadata(RowTypePtr type, TupleOptions options = {});

  const RowTypePtr type;
  const TupleOptions options;
  const TupleLayout layout;
};

} // namespace bytedance::bolt::tuple
