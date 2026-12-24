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
#include "bolt/tuple/TupleSegment.h"

#ifdef ENABLE_BOLT_JIT
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Verifier.h>
#include "bolt/jit/ThrustJITv2.h"
#endif

namespace bytedance::bolt::tuple {

// One writer per segment. The scratch allocation survives append boundaries.
class TupleRowWriter {
 public:
  TupleRowWriter(const TupleMetadata& metadata, memory::MemoryPool* pool)
      : layout_(metadata.layout), type_(*metadata.type), pool_(pool) {
#ifdef ENABLE_BOLT_JIT
    flat_.resize(layout_.columns.size());
    compile(metadata);
#else
    for (const auto& type : metadata.type->children()) {
      encoders_.push_back(
          type->isPrimitiveType()
              ? BOLT_DYNAMIC_SCALAR_TYPE_DISPATCH(encoder, type->kind())
              : encodeComplex);
    }
#endif
  }

  TupleRowWriter(const TupleRowWriter&) = delete;
  TupleRowWriter& operator=(const TupleRowWriter&) = delete;

  ~TupleRowWriter() {
    if (buffer_) {
      pool_->free(buffer_, capacity_);
    }
  }

  void bind(const std::vector<DecodedVector>& columns) {
    if (layout_.hasComplex) {
      nested_.clear();
      nested_.reserve(columns.size());
      for (const auto& column : columns) {
        nested_.emplace_back(column);
      }
    }
#ifdef ENABLE_BOLT_JIT
    for (size_t i = 0; i < columns.size(); ++i) {
      const auto& column = columns[i];
      flat_[i] = type_.childAt(i)->isPrimitiveType() &&
              column.isIdentityMapping() && !column.mayHaveNulls()
          ? column.data<char>()
          : nullptr;
    }
#endif
  }

  uint32_t
  encode(const DecodedVector* columns, vector_size_t index, char* row) {
    used_ = 0;
    memset(row, 0, layout_.rowStride);
    for (const auto& state : layout_.accumulators) {
      state.null.set(row);
    }
#ifdef ENABLE_BOLT_JIT
    function_(this, columns, index, row, flat_.data());
#else
    for (uint32_t c = 0; c < encoders_.size(); ++c) {
      encoders_[c](this, columns, index, row, c);
    }
#endif
    if (layout_.rowHeapSizeOffset) {
      folly::storeUnaligned(row + *layout_.rowHeapSizeOffset, used_);
    }
    return used_;
  }

  void copyHeap(char* row, char* destination, uint32_t blockOffset) const {
    memcpy(destination, buffer_, used_);
    detail::visitReferences(
        layout_, type_, row, [&](const Type& type, char* slot) {
          if (!type.isPrimitiveType()) {
            folly::storeUnaligned(
                slot, folly::loadUnaligned<uint32_t>(slot) + blockOffset);
          } else if (!StringView::isInline(
                         folly::loadUnaligned<uint32_t>(slot))) {
            detail::relocateString(
                slot, 0, reinterpret_cast<uintptr_t>(destination));
          }
        });
  }

 private:
  static void encodeComplex(
      TupleRowWriter* writer,
      const DecodedVector* columns,
      vector_size_t index,
      char* row,
      uint32_t c) {
    detail::HeapWriter heap{
        writer->buffer_,
        writer->used_,
        uint32_t(writer->capacity_),
        [writer](detail::HeapWriter& heap) {
          writer->ensureCapacity(heap.position);
          heap.base = writer->buffer_;
          heap.limit = writer->capacity_;
        }};
    detail::encodeNested(
        columns[c],
        writer->nested_[c],
        index,
        writer->layout_.columns[c],
        writer->layout_.childLayouts[c].get(),
        row,
        heap);
    writer->used_ = heap.position;
  }

  void ensureCapacity(uint64_t required) {
    if (required > capacity_) {
      BOLT_USER_CHECK_LE(required, UINT32_MAX, "Tuple heap overflow");
      uint64_t next = capacity_ ? capacity_ : 256 << 10;
      while (next < required) {
        next = std::min<uint64_t>(next * 2, UINT32_MAX);
      }
      buffer_ = static_cast<char*>(
          buffer_ ? pool_->reallocate(buffer_, capacity_, next)
                  : pool_->allocate(next));
      capacity_ = next;
    }
  }

  void stage(char* slot, StringView value) {
    const auto required = uint64_t(used_) + value.size();
    ensureCapacity(required);
    // Offsets remain valid if a later column moves the scratch buffer.
    folly::storeUnaligned(slot + detail::kPointerOffset, uintptr_t(used_));
    memcpy(buffer_ + used_, value.data(), value.size());
    used_ = required;
  }

  using Encoder = void (*)(
      TupleRowWriter*,
      const DecodedVector*,
      vector_size_t,
      char*,
      uint32_t);

  template <TypeKind Kind>
  static Encoder encoder() {
    return [](TupleRowWriter* writer,
              const DecodedVector* columns,
              vector_size_t index,
              char* row,
              uint32_t c) {
      using T = typename TypeTraits<Kind>::NativeType;
      const auto& field = writer->layout_.columns[c];
      const auto& column = columns[c];
      if (column.isNullAt(index)) {
        BOLT_USER_CHECK(field.null.mask, "Null in non-nullable tuple field");
        field.null.set(row);
        return;
      }
      auto value = column.valueAt<T>(index);
      auto* slot = row + field.offset;
      memcpy(slot, &value, sizeof(T));
      if constexpr (std::is_same_v<T, StringView>) {
        if (!value.isInline()) {
          writer->stage(slot, value);
        }
      }
    };
  }

#ifdef ENABLE_BOLT_JIT
  template <TypeKind Kind>
  static uintptr_t helperAddress() {
    return reinterpret_cast<uintptr_t>(encoder<Kind>());
  }

  void compile(const TupleMetadata& metadata) {
    auto* jit = jit::ThrustJITv2::getInstance();
    BOLT_CHECK_NOT_NULL(jit);
    std::string name = "bolt_tuple_write";
    for (uint32_t c = 0; c < layout_.columns.size(); ++c) {
      name += fmt::format(
          "_{}_{}",
          int(metadata.type->childAt(c)->kind()),
          layout_.columns[c].offset);
    }
    module_ = jit->CompileModule(
        [&](llvm::Module& module) {
          auto& context = module.getContext();
          llvm::IRBuilder<> b(context);
          auto* ptr = b.getPtrTy();
          auto* i32 = b.getInt32Ty();
          auto* type = llvm::FunctionType::get(
              b.getVoidTy(), {ptr, ptr, i32, ptr, ptr}, false);
          auto* fn = llvm::Function::Create(
              type, llvm::Function::ExternalLinkage, name, module);
          // Let encoder exceptions unwind to the append rollback guard.
          fn->setUWTableKind(llvm::UWTableKind::Sync);
          auto* helper = llvm::FunctionType::get(
              b.getVoidTy(), {ptr, ptr, i32, ptr, i32}, false);
          auto block = [&]() {
            return llvm::BasicBlock::Create(context, "", fn);
          };
          b.SetInsertPoint(block());
          // Unroll the schema. Flat fixed-width fields use direct unaligned
          // loads/stores. Other encodings call a statically selected helper.
          for (uint32_t c = 0; c < layout_.columns.size(); ++c) {
            const auto kind = metadata.type->childAt(c)->kind();
            llvm::BasicBlock* next = nullptr;
            const bool scalar = metadata.type->childAt(c)->isPrimitiveType();
            if (scalar && kind != TypeKind::VARCHAR &&
                kind != TypeKind::VARBINARY && kind != TypeKind::BOOLEAN) {
              auto* raw = b.CreateLoad(
                  ptr, b.CreateConstGEP1_64(ptr, fn->getArg(4), c));
              next = block();
              auto* fast = block();
              auto* slow = block();
              b.CreateCondBr(b.CreateIsNotNull(raw), fast, slow);
              b.SetInsertPoint(fast);
              auto* valueType = b.getIntNTy(sizeOfTypeKind(kind) * 8);
              auto* address = b.CreateGEP(valueType, raw, fn->getArg(2));
              auto* target = b.CreateConstGEP1_64(
                  b.getInt8Ty(), fn->getArg(3), layout_.columns[c].offset);
              b.CreateAlignedStore(
                  b.CreateAlignedLoad(valueType, address, llvm::Align(1)),
                  target,
                  llvm::Align(1));
              b.CreateBr(next);
              b.SetInsertPoint(slow);
            }
            auto address = scalar
                ? BOLT_DYNAMIC_SCALAR_TYPE_DISPATCH(helperAddress, kind)
                : reinterpret_cast<uintptr_t>(&encodeComplex);
            auto* callee = b.CreateIntToPtr(b.getInt64(address), ptr);
            b.CreateCall(
                helper,
                callee,
                {fn->getArg(0),
                 fn->getArg(1),
                 fn->getArg(2),
                 fn->getArg(3),
                 b.getInt32(c)});
            if (next) {
              b.CreateBr(next);
              b.SetInsertPoint(next);
            }
          }
          b.CreateRetVoid();
          return llvm::verifyFunction(*fn, &llvm::errs());
        },
        name);
    BOLT_CHECK_NOT_NULL(module_, "Failed to compile Tuple row writer");
    function_ = reinterpret_cast<Function>(module_->getFuncPtr(name));
  }

  using Function = void (*)(
      TupleRowWriter*,
      const DecodedVector*,
      vector_size_t,
      char*,
      const char* const*);
  jit::CompiledModuleSP module_;
  Function function_;
  std::vector<const char*> flat_;
#else
  std::vector<Encoder> encoders_;
#endif

  const TupleLayout& layout_;
  const RowType& type_;
  std::vector<detail::NestedInput> nested_;
  memory::MemoryPool* pool_;
  char* buffer_{nullptr};
  uint64_t capacity_{0};
  uint32_t used_{0};
};

void TupleSegment::appendRows(
    const std::vector<DecodedVector>& decoded,
    std::span<const vector_size_t> indices) {
  if (!rowWriter_) {
    rowWriter_ = std::make_shared<TupleRowWriter>(
        *metadata_, manager_->defaultAllocationPool().get());
  }
  rowWriter_->bind(decoded);
  const auto stride = metadata_->layout.rowStride;
  memory::bm::BufferHandle rows;
  memory::bm::BufferHandle heap;
  uint32_t rowsRemaining = 0;
  uint32_t heapRemaining = 0;
  char* row = nullptr;
  char* heapBase = nullptr;
  TupleChunkPart* part = nullptr;
  for (auto index : indices) {
    if (!rowsRemaining) {
      rows = {};
      rows = writableBlock(rowBlocks_, stride, sizes_.row);
      rowsRemaining = rowBlocks_.back().available() / stride;
      row = rows.Ptr() + rowBlocks_.back().used;
      part = nullptr;
    }
    auto& block = rowBlocks_.back();
    const auto size = rowWriter_->encode(decoded.data(), index, row);
    if (size > heapRemaining) {
      heap = {};
      heap = writableBlock(heapBlocks_, size, sizes_.heap);
      heapRemaining = heapBlocks_.back().available();
      heapBase = heap.Ptr();
      if (part && part->heapSize) {
        part = nullptr;
      }
    }
    if (!part) {
      BOLT_CHECK_LT(parts_.size(), UINT32_MAX);
      part = &parts_.emplace_back(
          TupleChunkPart{uint32_t(rowBlocks_.size() - 1), block.used, 0});
    }
    if (size) {
      auto& tail = heapBlocks_.back();
      if (!part->heapSize) {
        part->heapBlockIdx = heapBlocks_.size() - 1;
        part->heapBlockOffset = tail.used;
        part->baseHeapPtr = reinterpret_cast<uintptr_t>(heapBase);
      }
      rowWriter_->copyHeap(row, heapBase + tail.used, tail.used);
      heapRemaining -= size;
      tail.used += size;
      part->heapSize += size;
    }
    row += stride;
    --rowsRemaining;
    block.used += stride;
    ++part->count;
  }
}

} // namespace bytedance::bolt::tuple
