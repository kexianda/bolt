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

#include "bolt/tuple/TupleComplex.h"
#include "bolt/vector/FlatVector.h"

namespace bytedance::bolt::tuple::detail {

NestedInput::NestedInput(const DecodedVector& parent) {
  const auto* base = parent.base();
  if (!base || base->isConstantEncoding()) {
    return; // Null complex constant or empty input.
  }
  columns.reserve(base->type()->size());
  if (base->type()->isRow()) {
    for (const auto& child : base->as<RowVector>()->children()) {
      BOLT_USER_CHECK_NOT_NULL(child);
      columns.emplace_back(*child);
    }
  } else if (base->type()->isArray()) {
    columns.emplace_back(*base->as<ArrayVector>()->elements());
  } else if (base->type()->isMap()) {
    const auto* map = base->as<MapVector>();
    columns.emplace_back(*map->mapKeys());
    columns.emplace_back(*map->mapValues());
  }
  children.reserve(columns.size());
  for (const auto& column : columns) {
    children.emplace_back(column);
  }
}

uint32_t HeapWriter::reserve(uint64_t size) {
  BOLT_USER_CHECK_LE(size, UINT32_MAX - position, "Tuple heap overflow");
  const auto start = position;
  position += size;
  if (position > limit) {
    BOLT_CHECK(grow);
    grow(*this);
  }
  return start;
}

void HeapWriter::put(uint32_t at, uint32_t value) {
  if (base) {
    folly::storeUnaligned(base + at, value);
  }
}

namespace {

uint32_t widthOf(const Type& type) {
  return type.isBoolean() ? 1 : sizeOfTypeKind(type.kind());
}

uint64_t bitmapSize(uint32_t n, uint32_t alignment) {
  return bits::roundUp((uint64_t(n) + 7) / 8, uint64_t(alignment));
}

// A child of a dictionary-wrapped ROW inherits the parent's mapping.
// Array and map offsets, in contrast, address their children directly.
struct Range {
  const DecodedVector& input;
  vector_size_t start;
  vector_size_t count;
  const Range* parent = nullptr;

  vector_size_t index(vector_size_t i) const {
    return parent ? parent->input.index(parent->index(i)) : start + i;
  }

  bool mayHaveNulls() const {
    return input.mayHaveNulls() || (parent && parent->mayHaveNulls());
  }

  bool isNull(vector_size_t i) const {
    return (parent && parent->isNull(i)) || input.isNullAt(index(i));
  }
};

template <TypeKind Kind>
void writeFixed(const Range& range, char* data) {
  using T = typename TypeTraits<Kind>::NativeType;
  for (vector_size_t i = 0; i < range.count; ++i) {
    T value{};
    if (!range.isNull(i)) {
      value = range.input.valueAt<T>(range.index(i));
    }
    memcpy(data, &value, sizeof(T));
    data += sizeof(T);
  }
}

void writeCollection(
    const DecodedVector&,
    const NestedInput&,
    vector_size_t,
    HeapWriter&);

// Returns the column's has-null-bitmap bit. All backpatch locations are
// offsets, including while recursively writing variable-length children.
uint32_t writeColumn(
    const Type& type,
    const Range& range,
    const NestedInput& nested,
    HeapWriter& heap) {
  const auto n = range.count;
  const auto start = heap.position;
  const bool fixed =
      type.isPrimitiveType() && !type.isVarchar() && !type.isVarbinary();
  bool hasNulls = false;
  const auto toCheck = range.mayHaveNulls() ? n : 0;
  for (vector_size_t i = 0; i < toCheck; ++i) {
    if (!range.isNull(i)) {
      continue;
    }
    if (!hasNulls) {
      auto size = bitmapSize(n, fixed ? widthOf(type) : 1);
      heap.reserve(size);
      if (heap.base) {
        memset(heap.base + start, 0, size);
      }
      hasNulls = true;
    }
    if (!heap.base) {
      break; // Sizing needs only the presence of a bitmap.
    }
    heap.base[start + i / 8] |= 1u << (i % 8);
  }
  if (fixed) {
    auto pos = heap.reserve(uint64_t(n) * widthOf(type));
    if (heap.base && n) {
      BOLT_DYNAMIC_SCALAR_TYPE_DISPATCH(
          writeFixed, type.kind(), range, heap.base + pos);
    }
  } else if (type.isRow()) {
    auto table = heap.reserve((uint64_t(type.size()) + 1) * 4);
    for (uint32_t c = 0; c < type.size(); ++c) {
      heap.put(table + c * 4, heap.position - start);
      auto flag = heap.reserve(4);
      // A null constant ROW has no physical children. Inherit the
      // all-null range and emit empty child slots from the schema.
      const bool missing = nested.columns.empty();
      const auto& input = missing ? range.input : nested.columns.at(c);
      auto flags = writeColumn(
          *type.childAt(c),
          {input, 0, n, &range},
          missing ? nested : nested.children[c],
          heap);
      heap.put(flag, flags);
    }
    heap.put(table + type.size() * 4, heap.position - start);
  } else {
    auto table = heap.reserve((uint64_t(n) + 1) * 4);
    const auto data = heap.position;
    for (vector_size_t i = 0; i < n; ++i) {
      heap.put(table + i * 4u, heap.position - data);
      if (range.isNull(i)) {
        continue;
      }
      const auto index = range.index(i);
      if (type.isPrimitiveType()) {
        auto value = range.input.valueAt<StringView>(index);
        auto pos = heap.reserve(value.size());
        if (heap.base && value.size()) {
          memcpy(heap.base + pos, value.data(), value.size());
        }
      } else {
        writeCollection(range.input, nested, index, heap);
      }
    }
    heap.put(table + n * 4u, heap.position - data);
  }
  return hasNulls;
}

void writeCollection(
    const DecodedVector& input,
    const NestedInput& nested,
    vector_size_t index,
    HeapWriter& heap) {
  const auto* base = input.base()->as<ArrayVectorBase>();
  const auto row = input.index(index);
  const auto n = base->sizeAt(row);
  BOLT_USER_CHECK_GE(n, 0, "Negative tuple collection size");
  const auto offset = n ? base->offsetAt(row) : 0;
  auto writeChild = [&](uint32_t c) {
    return writeColumn(
        *base->type()->childAt(c),
        {nested.columns[c], offset, n},
        nested.children[c],
        heap);
  };
  if (base->type()->isArray()) {
    const auto start = heap.reserve(kArrayHeaderSize);
    const auto hasNulls = writeChild(0);
    heap.put(start, uint32_t(n) | (hasNulls ? kArrayHasNulls : 0));
    return;
  }
  BOLT_USER_CHECK_LE(
      uint32_t(n), kMapCountMask, "Tuple map exceeds the 30-bit entry count");
  const auto start = heap.reserve(kMapHeaderSize);
  const auto keyFlags = writeChild(0);
  heap.put(start + 4, heap.position - start);
  const auto valueFlags = writeChild(1);
  const auto flags = keyFlags | (valueFlags << 1);
  heap.put(start, uint32_t(n) | (flags << kMapCountBits));
}

template <TypeKind Kind>
void writeScalar(
    const DecodedVector& input,
    vector_size_t index,
    char* slot,
    HeapWriter& heap) {
  using T = typename TypeTraits<Kind>::NativeType;
  auto value = input.valueAt<T>(index);
  if (slot) {
    memcpy(slot, &value, sizeof(T));
  }
  if constexpr (std::is_same_v<T, StringView>) {
    if (!value.isInline()) {
      const auto offset = heap.reserve(value.size());
      if (slot) {
        memcpy(heap.base + offset, value.data(), value.size());
        uintptr_t address = heap.grow
            ? offset
            : reinterpret_cast<uintptr_t>(heap.base + offset);
        folly::storeUnaligned(slot + kPointerOffset, address);
      }
    }
  }
}
} // namespace

void encodeNested(
    const DecodedVector& input,
    const NestedInput& nested,
    vector_size_t index,
    const TupleField& field,
    const TupleLayout* child,
    char* row,
    HeapWriter& heap) {
  if (input.isNullAt(index)) {
    BOLT_USER_CHECK(field.null.mask, "Null in non-nullable tuple field");
    if (row) {
      field.null.set(row);
    }
    return;
  }
  auto* slot = row ? row + field.offset : nullptr;
  if (child) {
    const auto n = slot ? child->columns.size() : child->variableColumns.size();
    for (uint32_t i = 0; i < n; ++i) {
      const auto c = slot ? i : child->variableColumns[i];
      encodeNested(
          nested.columns.at(c),
          nested.children.at(c),
          input.index(index),
          child->columns[c],
          child->childLayouts[c].get(),
          slot,
          heap);
    }
  } else if (input.base()->type()->isPrimitiveType()) {
    BOLT_DYNAMIC_SCALAR_TYPE_DISPATCH(
        writeScalar, input.base()->typeKind(), input, index, slot, heap);
  } else {
    const auto start = heap.position;
    writeCollection(input, nested, index, heap);
    if (slot) {
      folly::storeUnaligned(slot, HeapRef{start, heap.position - start});
    }
  }
}

} // namespace bytedance::bolt::tuple::detail

namespace bytedance::bolt::tuple {
namespace {
using Bytes = std::string_view;

Bytes take(Bytes& bytes, uint64_t size) {
  BOLT_USER_CHECK_LE(size, bytes.size(), "Truncated tuple collection");
  const auto result = bytes.substr(0, size);
  bytes.remove_prefix(size);
  return result;
}

uint32_t readWord(Bytes& bytes) {
  return folly::loadUnaligned<uint32_t>(take(bytes, 4).data());
}
} // namespace

TupleColumnView TupleColumnView::fromCollection(
    const Type& type,
    Bytes bytes,
    uint32_t column) {
  BOLT_USER_CHECK(type.isArray() || type.isMap());
  BOLT_USER_CHECK_LT(column, type.size());
  const auto header = readWord(bytes);
  if (type.isArray()) {
    return TupleColumnView(
        type.childAt(0),
        bytes,
        header & ~detail::kArrayHasNulls,
        (header & detail::kArrayHasNulls) != 0);
  }
  const auto count = header & detail::kMapCountMask;
  const auto flags = header >> detail::kMapCountBits;
  const auto split = readWord(bytes);
  BOLT_USER_CHECK_GE(split, detail::kMapHeaderSize);
  auto keys = take(bytes, split - detail::kMapHeaderSize);
  if (!column) {
    bytes = keys;
  }
  return TupleColumnView(
      type.childAt(column), bytes, count, (flags >> column) & 1);
}

TupleColumnView::TupleColumnView(
    const TypePtr& columnType,
    Bytes bytes,
    uint32_t size,
    uint32_t flags)
    : type_(columnType), size_(size) {
  const auto& type = *type_;
  BOLT_USER_CHECK_LE(flags, 1);
  const auto node = bytes;
  if (type.isPrimitiveType() && !type.isVarchar() && !type.isVarbinary()) {
    width_ = detail::widthOf(type);
  }
  if (flags) {
    bitmap_ = take(bytes, detail::bitmapSize(size, width_ ? width_ : 1));
  }
  if (width_) {
    BOLT_USER_CHECK_EQ(bytes.size(), uint64_t(size) * width_);
    data_ = bytes;
    return;
  }
  // ROW section offsets are relative to the whole node. Variable element
  // offsets are relative to the byte area following their table.
  const auto count = type.isRow() ? type.size() : size;
  table_ = take(bytes, (uint64_t(count) + 1) * sizeof(uint32_t));
  data_ = type.isRow() ? node : bytes;
  BOLT_USER_CHECK_EQ(
      folly::loadUnaligned<uint32_t>(table_.data()),
      data_.size() - bytes.size());
  BOLT_USER_CHECK_EQ(
      folly::loadUnaligned<uint32_t>(table_.data() + count * 4), data_.size());
}

bool TupleColumnView::isNullAt(uint32_t index) const {
  BOLT_USER_CHECK_LT(index, size_);
  return !bitmap_.empty() && (bitmap_[index / 8] & (1u << (index % 8)));
}

Bytes TupleColumnView::slice(uint32_t index) const {
  auto* entry = table_.data() + index * sizeof(uint32_t);
  auto start = folly::loadUnaligned<uint32_t>(entry);
  auto end = folly::loadUnaligned<uint32_t>(entry + 4);
  BOLT_USER_CHECK_LE(start, end, "Invalid tuple element offset");
  BOLT_USER_CHECK_LE(end, data_.size());
  return data_.substr(start, end - start);
}

TupleColumnView TupleColumnView::childAt(uint32_t column) const {
  BOLT_USER_CHECK(type_->isRow());
  BOLT_USER_CHECK_LT(column, type_->size());
  auto bytes = slice(column);
  auto flags = readWord(bytes);
  return TupleColumnView(type_->childAt(column), bytes, size_, flags);
}

TupleColumnView TupleColumnView::collectionAt(uint32_t index, uint32_t column)
    const {
  BOLT_USER_CHECK(type_->isArray() || type_->isMap());
  BOLT_USER_CHECK(!isNullAt(index));
  return fromCollection(*type_, slice(index), column);
}

Bytes TupleColumnView::bytesAt(uint32_t index) const {
  BOLT_USER_CHECK(!type_->isRow());
  BOLT_USER_CHECK_LT(index, size_);
  return width_ ? data_.substr(uint64_t(index) * width_, width_) : slice(index);
}

TupleColumnView PinnedTuplePart::collectionColumn(
    const Type& type,
    HeapRef ref,
    uint32_t column) const {
  BOLT_USER_CHECK_GE(ref.offset, part_.heapBlockOffset);
  BOLT_USER_CHECK_LE(
      uint64_t(ref.offset) + ref.size, part_.heapBlockOffset + part_.heapSize);
  BOLT_USER_CHECK(heap_.valid());
  return TupleColumnView::fromCollection(
      type, {heapBase() + ref.offset, ref.size}, column);
}
} // namespace bytedance::bolt::tuple

namespace bytedance::bolt::tuple::detail {
namespace {
template <TypeKind Kind>
void readScalar(BaseVector& output, vector_size_t index, const char* data) {
  using T = typename TypeTraits<Kind>::NativeType;
  auto* flat = output.asFlatVector<T>();
  if constexpr (Kind == TypeKind::BOOLEAN) {
    flat->set(index, *data != 0);
  } else {
    T value;
    memcpy(&value, data, sizeof(T));
    flat->set(index, value);
  }
}

template <TypeKind Kind>
void readFixed(
    BaseVector& output,
    vector_size_t first,
    const TupleColumnView& column) {
  for (uint32_t i = 0; i < column.size(); ++i) {
    if (column.isNullAt(i)) {
      output.setNull(first + i, true);
    } else {
      readScalar<Kind>(output, first + i, column.bytesAt(i).data());
    }
  }
}

void readCollection(const Type&, Bytes, BaseVector*, vector_size_t);

// A null output walks and validates every section of a file without
// allocating vectors. A pinned consumer can also project individual fields.
void readColumn(
    const TupleColumnView& column,
    BaseVector* output,
    vector_size_t first) {
  const auto& type = column.type();
  if (type.isPrimitiveType() && !type.isVarchar() && !type.isVarbinary()) {
    if (output) {
      BOLT_DYNAMIC_SCALAR_TYPE_DISPATCH(
          readFixed, type.kind(), *output, first, column);
    }
    return;
  }
  if (type.isRow()) {
    for (uint32_t c = 0; c < type.size(); ++c) {
      auto* child =
          output ? output->as<RowVector>()->childAt(c).get() : nullptr;
      readColumn(column.childAt(c), child, first);
    }
    if (output) {
      for (uint32_t i = 0; i < column.size(); ++i) {
        if (column.isNullAt(i)) {
          output->setNull(first + i, true);
        }
      }
    }
    return;
  }
  for (uint32_t i = 0; i < column.size(); ++i) {
    auto element = column.bytesAt(i);
    if (column.isNullAt(i)) {
      BOLT_USER_CHECK(element.empty());
      if (output) {
        output->setNull(first + i, true);
      }
    } else if (type.isPrimitiveType()) {
      BOLT_USER_CHECK_LE(element.size(), INT32_MAX);
      if (output) {
        output->asFlatVector<StringView>()->set(
            first + i, StringView(element.data(), element.size()));
      }
    } else {
      readCollection(type, element, output, first + i);
    }
  }
}

void readCollection(
    const Type& type,
    Bytes bytes,
    BaseVector* output,
    vector_size_t index) {
  for (uint32_t c = 0; c < type.size(); ++c) {
    auto column = TupleColumnView::fromCollection(type, bytes, c);
    BaseVector* child = nullptr;
    vector_size_t first = 0;
    if (output) {
      if (type.isArray()) {
        child = output->as<ArrayVector>()->elements().get();
      } else {
        auto* map = output->as<MapVector>();
        child = c ? map->mapValues().get() : map->mapKeys().get();
      }
      first = child->size();
      BOLT_USER_CHECK_LE(column.size(), INT32_MAX - first);
      child->resize(first + column.size());
      if (!c) {
        output->as<ArrayVectorBase>()->setOffsetAndSize(
            index, first, column.size());
      }
    }
    readColumn(column, child, first);
  }
}
} // namespace

void validateCollection(const Type& type, std::string_view bytes) {
  readCollection(type, bytes, nullptr, 0);
}

void gatherNested(
    BaseVector& output,
    vector_size_t index,
    const TupleField& field,
    const TupleLayout* child,
    const char* row,
    const char* heapBase) {
  if (field.null.test(row)) {
    output.setNull(index, true);
    return;
  }
  const auto* slot = row + field.offset;
  if (child) {
    auto* result = output.as<RowVector>();
    for (uint32_t c = 0; c < child->columns.size(); ++c) {
      gatherNested(
          *result->childAt(c),
          index,
          child->columns[c],
          child->childLayouts[c].get(),
          slot,
          heapBase);
    }
  } else if (output.type()->isPrimitiveType()) {
    BOLT_DYNAMIC_SCALAR_TYPE_DISPATCH(
        readScalar, output.typeKind(), output, index, slot);
  } else {
    const auto ref = folly::loadUnaligned<HeapRef>(slot);
    readCollection(
        *output.type(), {heapBase + ref.offset, ref.size}, &output, index);
  }
}

} // namespace bytedance::bolt::tuple::detail

namespace bytedance::bolt::tuple {

VectorPtr TupleColumnView::toVector(memory::MemoryPool* pool) const {
  auto result = BaseVector::create(type_, size_, pool);
  detail::readColumn(*this, result.get(), 0);
  return result;
}

} // namespace bytedance::bolt::tuple
