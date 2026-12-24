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

#include "bolt/common/memory/bm/BufferManager.h"
#include "bolt/tuple/TupleLayout.h"
#include "bolt/vector/ComplexVector.h"
#include "bolt/vector/DecodedVector.h"

namespace bytedance::bolt::tuple {

inline constexpr uint32_t kNoBlock = UINT32_MAX;

struct TupleChunkPart {
  uint32_t rowBlockIdx;
  uint32_t rowBlockOffset;
  uint32_t count;
  uint32_t heapBlockIdx{kNoBlock};
  uint32_t heapBlockOffset{0};
  uint64_t heapSize{0};
  // The block base encoded in resident or spilled rows, never dereferenced.
  uintptr_t baseHeapPtr{0};
};

struct TupleChunk {
  uint32_t firstPart;
  uint32_t numParts;
  vector_size_t numRows;
};

// Row-wise staging (A) or column-wise scatter with a heap size pass (B).
enum class TupleWriteMode { kRow, kColumn };

class TupleRowWriter;

struct TupleBlockSizes {
  uint32_t row{256 << 10};
  uint32_t heap{256 << 10};
};

// Borrowed Normal-format column within a collection. Keep the pin alive.
// ARRAY has column 0, MAP has keys (0) and values (1).
class TupleColumnView {
 public:
  static TupleColumnView fromCollection(
      const Type& type,
      std::string_view payload,
      uint32_t column = 0);

  const Type& type() const {
    return *type_;
  }

  uint32_t size() const {
    return size_;
  }

  bool isNullAt(uint32_t index) const;

  // Materialize just this column, including nested children. The returned
  // vector owns its storage and can outlive the pin.
  VectorPtr toVector(memory::MemoryPool* pool) const;

  // Project an inline child column from ARRAY(ROW(...)) or a MAP column.
  TupleColumnView childAt(uint32_t column) const;

  // For nested ARRAY or MAP elements, after checking isNullAt().
  TupleColumnView collectionAt(uint32_t index, uint32_t column = 0) const;

  // Returns the packed fixed-width value or the string/binary bytes.
  // Check isNullAt() first. Fixed values may be unaligned.
  std::string_view bytesAt(uint32_t index) const;

 private:
  TupleColumnView(
      const TypePtr& type,
      std::string_view bytes,
      uint32_t size,
      uint32_t flags);
  std::string_view slice(uint32_t index) const;

  TypePtr type_;
  uint32_t size_;
  uint32_t width_{0};
  std::string_view bitmap_;
  std::string_view table_;
  std::string_view data_;
};

// Row and string pointers are valid only while this object is alive.
class PinnedTuplePart {
 public:
  const char* rows() const {
    return rows_.Ptr() + part_.rowBlockOffset;
  }

  // HeapRef offsets include the part offset.
  const char* heapBase() const {
    return heap_.valid() ? heap_.Ptr() : nullptr;
  }

  TupleColumnView
  collectionColumn(const Type& type, HeapRef ref, uint32_t column = 0) const;

  const char* heap() const {
    return heap_.valid() ? heap_.Ptr() + part_.heapBlockOffset : nullptr;
  }

 private:
  friend class TupleSegment;
  PinnedTuplePart(
      std::shared_ptr<memory::bm::BufferManager> manager,
      TupleChunkPart part,
      memory::bm::BufferHandle rows,
      memory::bm::BufferHandle heap);

  // Destroy pins before releasing the last reference to the manager.
  const std::shared_ptr<memory::bm::BufferManager> manager_;
  TupleChunkPart part_;
  memory::bm::BufferHandle rows_;
  memory::bm::BufferHandle heap_;
};

// Single-owner, like BufferManager. Serialize append, pin and file access
// with other operations on the same manager, including reclamation.
class TupleSegment {
 public:
  TupleSegment(
      std::shared_ptr<memory::bm::BufferManager> manager,
      std::shared_ptr<const TupleMetadata> metadata,
      TupleBlockSizes sizes = {},
      TupleWriteMode mode = TupleWriteMode::kColumn);

  TupleSegment(const TupleSegment&) = delete;
  TupleSegment& operator=(const TupleSegment&) = delete;

  void append(const RowVector& input);
  void append(const RowVector& input, const SelectivityVector& rows);
  PinnedTuplePart pinPart(uint32_t index);

  // Convert a chunk to an owning RowVector. Selection indices are relative
  // to the whole chunk. Rows are compacted in input order. An empty column
  // list means all fields, otherwise output follows the requested order.
  RowVectorPtr toVector(
      uint32_t index,
      memory::MemoryPool* pool,
      const SelectivityVector* rows = nullptr,
      std::span<const uint32_t> columns = {});

  RowVectorPtr readChunk(uint32_t index, memory::MemoryPool* pool);

  const TupleMetadata& metadata() const {
    return *metadata_;
  }

  const std::vector<TupleChunk>& chunks() const {
    return chunks_;
  }

  const std::vector<TupleChunkPart>& parts() const {
    return parts_;
  }

  const auto& rowBlock(uint32_t index) const {
    return rowBlocks_.at(index).handle;
  }

  const auto& heapBlock(uint32_t index) const {
    return heapBlocks_.at(index).handle;
  }

  size_t numHeapBlocks() const {
    return heapBlocks_.size();
  }

 private:
  void appendRows(
      const std::vector<DecodedVector>& decoded,
      std::span<const vector_size_t> indices);
  void appendColumns(
      const std::vector<DecodedVector>& decoded,
      std::span<const vector_size_t> indices);

  friend class TuplesFile;
  friend class TupleTest;
  struct Block {
    std::shared_ptr<memory::bm::BlockHandle> handle;
    uint32_t used{0};

    uint32_t available() const {
      return handle->size() - used;
    }
  };

  memory::bm::BufferHandle writableBlock(
      std::vector<Block>& blocks,
      uint32_t minimum,
      uint32_t defaultSize);

  std::shared_ptr<memory::bm::BufferManager> manager_;
  std::shared_ptr<const TupleMetadata> metadata_;
  TupleBlockSizes sizes_;
  TupleWriteMode mode_;
  std::shared_ptr<TupleRowWriter> rowWriter_;
  std::vector<TupleChunk> chunks_;
  std::vector<TupleChunkPart> parts_;
  std::vector<Block> rowBlocks_;
  std::vector<Block> heapBlocks_;
};

} // namespace bytedance::bolt::tuple
