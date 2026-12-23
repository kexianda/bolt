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

#include "bolt/common/memory/Memory.h"
#include "bolt/common/memory/bm/file/tests/FileSegmentAllocatorTestUtil.h"
#include "bolt/common/memory/bm/io/DiskIoScheduler.h"
#include "bolt/exec/tests/utils/TempDirectoryPath.h"
#include "bolt/vector/tests/utils/VectorTestBase.h"

#include <folly/lang/Bits.h>
#include <gtest/gtest.h>

#include <fstream>

namespace bytedance::bolt::tuple {

class TupleTest : public testing::TestWithParam<TupleWriteMode>,
                  public test::VectorTestBase {
 protected:
  static void SetUpTestSuite() {
    memory::MemoryManager::testingSetInstance({});
  }

  void SetUp() override {
    root_ = memory::memoryManager()->addRootPool(
        testing::UnitTest::GetInstance()->current_test_info()->name(),
        64 << 20,
        memory::MemoryReclaimer::create());
    memory::bm::BufferManagerConfig config;
    config.poolName = root_->name();
    config.spillStoreConfig.fileAllocatorConfig =
        memory::bm::test::ValidConfigWithDirectory(dir_.path);
    manager_ = memory::bm::BufferManager::Create(*root_, std::move(config));
  }

  std::shared_ptr<const TupleMetadata> metadata(
      const RowVectorPtr& input,
      TupleOptions options = {}) {
    return std::make_shared<TupleMetadata>(
        asRowType(input->type()), std::move(options));
  }

  // Allocate while the previous buffer is pinned to force a different base
  // regardless of address reuse by the allocator.
  void moveHeap(TupleSegment& segment, uint32_t index) {
    auto& block = segment.heapBlocks_.at(index);
    auto old = manager_->Pin(block.handle);
    auto replacement = manager_->Allocate(
        block.handle->size(), memory::bm::MemoryTag::kTesting);
    memcpy(replacement.Ptr(), old.Ptr(), block.used);
    block.handle = replacement.block();
  }

  static const char* externalDataAt(const char* row, const TupleField& field) {
    StringView value;
    memcpy(&value, row + field.offset, sizeof(value));
    BOLT_CHECK(!value.isInline());
    return value.data();
  }

  std::string path() const {
    return dir_.path + "/rows.tuples";
  }

  RowVectorPtr batch(int seed) {
    std::vector<VectorPtr> children;
    constexpr vector_size_t kRows = 21;
    for (int c = 0; c < 4; ++c) {
      children.push_back(makeFlatVector<int64_t>(
          kRows, [=](auto i) { return seed * 1000 + c * 100 + i; }));
    }
    for (int c = 0; c < 4; ++c) {
      children.push_back(makeFlatVector<std::string>(
          kRows,
          [=](auto i) { return std::string((seed + i + c) % 27, 'a' + c); },
          [=](auto i) { return (seed + i + c) % 7 == 0; }));
    }
    for (int c = 0; c < 4; ++c) {
      children.push_back(makeFlatVector<double>(
          kRows, [=](auto i) { return seed + c + i * 0.25; }));
    }
    return makeRowVector(children);
  }

  exec::test::TempDirectoryPath dir_;
  std::shared_ptr<memory::MemoryPool> root_;
  std::shared_ptr<memory::bm::BufferManager> manager_;
};

TEST_P(TupleTest, layoutAndFlags) {
  auto schema = ROW(std::vector<TypePtr>(9, BIGINT()));
  TupleOptions options;
  options.numKeys = 8;
  TupleLayout layout(*schema, options);
  for (int i = 0; i < 8; ++i) {
    EXPECT_EQ(layout.columns[i].offset, i * 8 + (i >= 4));
    EXPECT_EQ(layout.columns[i].null.offset, 32);
    EXPECT_EQ(layout.columns[i].null.mask, 1 << i);
  }
  EXPECT_EQ(layout.freeFlag.offset, 65);
  EXPECT_EQ(layout.columns[8].null.mask, 1);
  EXPECT_FALSE(layout.rowHeapSizeOffset);

  options.numKeys = 2;
  options.hasProbedFlag = true;
  options.hasNext = true;
  options.nullable = {false, true};
  options.accumulators = {{16, 16}, {8, 8}};
  auto input = makeRowVector(
      {makeFlatVector<int64_t>({1}), makeFlatVector<int64_t>({2})});
  TupleSegment segment(manager_, metadata(input, options), {}, GetParam());
  const auto& aligned = segment.metadata().layout;
  EXPECT_EQ(aligned.columns[0].null.mask, 0);
  EXPECT_EQ(aligned.columns[1].null.mask, 2);
  EXPECT_EQ(aligned.freeFlag.offset, aligned.columns[1].null.offset);
  EXPECT_EQ(aligned.freeFlag.mask, 4);
  EXPECT_EQ(aligned.probedFlag.mask, 8);
  EXPECT_EQ(aligned.nextOffset, 17);
  EXPECT_EQ(aligned.accumulators[0].offset, 32);
  EXPECT_EQ(aligned.accumulators[0].null.offset, 31);
  EXPECT_EQ(aligned.accumulators[1].offset, 48);
  EXPECT_EQ(aligned.rowStride, 64);
  segment.append(*input);
  auto pin = segment.pinPart(0);
  EXPECT_TRUE(aligned.accumulators[0].null.test(pin.rows()));
  EXPECT_TRUE(aligned.accumulators[1].null.test(pin.rows()));
  EXPECT_FALSE(aligned.freeFlag.test(pin.rows()));
  EXPECT_FALSE(aligned.probedFlag.test(pin.rows()));
  EXPECT_EQ(segment.numHeapBlocks(), 0);
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
  TuplesFile::write(path(), segment);
  auto restored = TuplesFile::read(path(), manager_);
  EXPECT_EQ(restored->metadata().layout.rowStride, aligned.rowStride);
  EXPECT_EQ(restored->metadata().layout.accumulators[0].offset, 32);
  test::assertEqualVectors(input, restored->readChunk(0, pool()));
}

TEST_P(TupleTest, emptySegmentAndPinLifetime) {
  auto input =
      makeRowVector({makeFlatVector<std::string>({"a long test string"})});
  auto segment = std::make_unique<TupleSegment>(
      manager_, metadata(input), TupleBlockSizes{}, GetParam());
  TuplesFile::write(path(), *segment);
  auto restored = TuplesFile::read(path(), manager_);
  EXPECT_TRUE(restored->chunks().empty());
  EXPECT_TRUE(restored->parts().empty());
  restored->append(*input);
  auto pin = restored->pinPart(0);
  const auto field = restored->metadata().layout.columns[0];
  restored.reset();
  segment.reset();
  manager_.reset();
  EXPECT_EQ(externalDataAt(pin.rows(), field), pin.heap());
  EXPECT_EQ(std::string_view(pin.heap(), 18), "a long test string");
}

TEST_P(TupleTest, nullInlineAndExternal) {
  auto input = makeRowVector(
      {makeNullableFlatVector<std::string>(
           {std::nullopt,
            "",
            std::string(12, 'a'),
            std::string(13, 'b'),
            std::string(17, 'c')}),
       makeNullableFlatVector<std::string>(
           {"x", std::nullopt, "y", std::string(19, 'd'), std::nullopt})});
  TupleSegment segment(manager_, metadata(input), {}, GetParam());
  SelectivityVector subset(5, false);
  subset.setValidRange(0, 3, true);
  subset.updateBounds();
  segment.append(*input, subset);
  ASSERT_EQ(segment.parts().size(), 1);
  EXPECT_EQ(segment.numHeapBlocks(), 0);
  EXPECT_EQ(segment.parts()[0].heapBlockIdx, kNoBlock);
  EXPECT_EQ(segment.pinPart(0).heap(), nullptr);

  segment.append(*input);
  ASSERT_EQ(segment.parts().size(), 2);
  EXPECT_EQ(segment.parts()[1].heapSize, 49);
  auto pin = segment.pinPart(1);
  const auto& layout = segment.metadata().layout;
  const std::array<uint32_t, 5> sizes{0, 0, 0, 32, 17};
  for (uint32_t i = 0; i < sizes.size(); ++i) {
    const auto* row = pin.rows() + i * layout.rowStride;
    EXPECT_EQ(
        folly::loadUnaligned<uint32_t>(row + *layout.rowHeapSizeOffset),
        sizes[i]);
  }
  test::assertEqualVectors(input, segment.readChunk(1, pool()));
}

TEST_P(TupleTest, noSplitWhenOnlyFirstStringFits) {
  auto input = makeRowVector(
      {makeFlatVector<std::string>(
           {std::string(60, 'a'), std::string(30, 'b')}),
       makeFlatVector<std::string>({"", std::string(50, 'c')})});
  TupleSegment segment(manager_, metadata(input), {1024, 100}, GetParam());
  segment.append(*input);
  ASSERT_EQ(segment.parts().size(), 2);
  EXPECT_EQ(segment.parts()[0].heapSize, 60);
  const auto& part = segment.parts()[1];
  EXPECT_EQ(part.count, 1);
  EXPECT_EQ(part.heapBlockIdx, 1);
  EXPECT_EQ(part.heapSize, 80);
  EXPECT_EQ(part.rowBlockIdx, 0);
  EXPECT_GT(part.rowBlockOffset, 0);
  auto pin = segment.pinPart(1);
  const auto& fields = segment.metadata().layout.columns;
  EXPECT_EQ(externalDataAt(pin.rows(), fields[0]), pin.heap());
  EXPECT_EQ(externalDataAt(pin.rows(), fields[1]), pin.heap() + 30);
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
}

TEST_P(TupleTest, oversizedRow) {
  constexpr uint32_t kSize = 256 << 10;
  auto input = makeRowVector(
      {makeFlatVector<std::string>({std::string(kSize, 'a')}),
       makeFlatVector<std::string>({std::string(kSize, 'b')}),
       makeFlatVector<std::string>({std::string(kSize * 4, 'c')})});
  TupleSegment segment(manager_, metadata(input), {}, GetParam());
  segment.append(*input);
  ASSERT_EQ(segment.numHeapBlocks(), 1);
  ASSERT_EQ(segment.parts().size(), 1);
  EXPECT_EQ(segment.parts()[0].heapSize, 6 * kSize);
  EXPECT_EQ(segment.heapBlock(0)->size(), 6 * kSize);
  auto pin = segment.pinPart(0);
  for (int c = 0; c < 3; ++c) {
    EXPECT_EQ(
        externalDataAt(pin.rows(), segment.metadata().layout.columns[c]),
        pin.heap() + c * kSize);
  }
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
}

TEST_P(TupleTest, relocateOnlyMovedHeap) {
  auto input = makeRowVector({makeFlatVector<std::string>(
      6, [](auto i) { return std::string(20, 'a' + i); })});
  auto meta = metadata(input);
  TupleSegment segment(
      manager_, meta, {2 * meta->layout.rowStride, 60}, GetParam());
  segment.append(*input);
  const auto& parts = segment.parts();
  ASSERT_EQ(parts.size(), 4);
  ASSERT_EQ(parts[1].rowBlockIdx, 1);
  ASSERT_EQ(parts[1].heapBlockOffset, 40);
  ASSERT_EQ(parts[2].rowBlockIdx, 1);
  ASSERT_GT(parts[2].rowBlockOffset, 0);
  ASSERT_EQ(parts[2].heapBlockIdx, 1);
  const auto old = parts[0].baseHeapPtr;
  const auto unchanged = parts[2].baseHeapPtr;
  moveHeap(segment, 0);
  auto pin = segment.pinPart(1);
  EXPECT_EQ(parts[0].baseHeapPtr, old);
  EXPECT_NE(parts[1].baseHeapPtr, old);
  EXPECT_EQ(parts[1].baseHeapPtr + 40, reinterpret_cast<uintptr_t>(pin.heap()));
  EXPECT_EQ(externalDataAt(pin.rows(), meta->layout.columns[0]), pin.heap());
  EXPECT_EQ(parts[2].baseHeapPtr, unchanged);
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
  EXPECT_EQ(parts[0].baseHeapPtr, parts[1].baseHeapPtr);
  EXPECT_EQ(parts[3].baseHeapPtr, unchanged);
}

TEST_P(TupleTest, spillAndRepinTwice) {
  try {
    memory::bm::diskIoScheduler().ensureReady();
  } catch (const std::exception& e) {
    if (std::string(e.what()).find("io_uring_queue_init failed") !=
        std::string::npos) {
      GTEST_SKIP() << e.what();
    }
    throw;
  }
  auto input = batch(3);
  TupleSegment segment(manager_, metadata(input), {4096, 4096}, GetParam());
  segment.append(*input);
  const std::array blocks{segment.rowBlock(0), segment.heapBlock(0)};
  manager_->SpillBlocks(blocks);
  ASSERT_TRUE(manager_->IsSpilled(blocks[0]));
  ASSERT_TRUE(manager_->IsSpilled(blocks[1]));
  // Force relocation if the physical reload reused the original address.
  if (reinterpret_cast<uintptr_t>(manager_->Pin(blocks[1]).Ptr()) ==
      segment.parts()[0].baseHeapPtr) {
    moveHeap(segment, 0);
  }
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
  ASSERT_TRUE(manager_->IsDirty(blocks[0]));
  const auto writes = manager_->stats().spillWriteCount;
  manager_->SpillBlocks(std::array{blocks[0]});
  ASSERT_GT(manager_->stats().spillWriteCount, writes);
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
  EXPECT_FALSE(manager_->IsDirty(blocks[0]));
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
  EXPECT_FALSE(manager_->IsDirty(blocks[0]));
}

TEST_P(TupleTest, fileRoundTrip) {
  {
    auto input = batch(0);
    TupleOptions options;
    options.numKeys = 4;
    TupleSegment segment(
        manager_, metadata(input, options), {512, 146}, GetParam());
    for (int i = 0; i < 4; ++i) {
      segment.append(*batch(i));
    }
    TuplesFile::write(path(), segment);
    test::assertEqualVectors(input, segment.readChunk(0, pool()));
  }
  auto restored = TuplesFile::read(path(), manager_);
  ASSERT_EQ(restored->chunks().size(), 4);
  ASSERT_EQ(restored->metadata().options.numKeys, 4);
  for (int i = 0; i < 4; ++i) {
    test::assertEqualVectors(batch(i), restored->readChunk(i, pool()));
  }
  restored->append(*batch(4));
  test::assertEqualVectors(batch(4), restored->readChunk(4, pool()));
}

TEST_P(TupleTest, invalidFile) {
  auto input =
      makeRowVector({makeFlatVector<std::string>({std::string(20, 'x')})});
  TupleSegment segment(manager_, metadata(input), {}, GetParam());
  segment.append(*input);
  TuplesFile::write(path(), segment);
  {
    std::fstream file(path(), std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(
        segment.metadata().layout.columns[0].offset + sizeof(uint32_t) +
        StringView::kPrefixSize);
    const uint64_t badOffset = 19;
    file.write(reinterpret_cast<const char*>(&badOffset), sizeof(badOffset));
  }
  EXPECT_ANY_THROW(TuplesFile::read(path(), manager_));
  std::filesystem::resize_file(path(), 7);
  EXPECT_ANY_THROW(TuplesFile::read(path(), manager_));
}

TEST_P(TupleTest, dictionarySelectionAndRollback) {
  auto input = makeRowVector(
      {wrapInDictionary(
           makeIndices({2, 0, 1}),
           makeFlatVector<std::string>({"zero", "one", "two"})),
       makeNullableFlatVector<int32_t>({10, std::nullopt, 12}),
       makeFlatVector<bool>({true, false, true})});
  TupleOptions options;
  options.nullable = {true, false, true};
  TupleSegment segment(manager_, metadata(input, options), {1, 64}, GetParam());
  SelectivityVector rows(3);
  rows.setValid(1, false);
  rows.updateBounds();
  segment.append(*input, rows);
  EXPECT_ANY_THROW(segment.append(*input));
  ASSERT_EQ(segment.chunks().size(), 1);
  ASSERT_EQ(segment.parts().size(), 2);
  segment.append(*input, SelectivityVector(3, false));
  TuplesFile::write(path(), segment);
  auto restored = TuplesFile::read(path(), manager_);
  EXPECT_EQ(restored->readChunk(1, pool())->size(), 0);
  auto expected = makeRowVector(
      {makeFlatVector<std::string>({"two", "one"}),
       makeFlatVector<int32_t>({10, 12}),
       makeFlatVector<bool>({true, true})});
  test::assertEqualVectors(expected, restored->readChunk(0, pool()));
}

TEST_P(TupleTest, rebindColumnsAndRecoverAfterStagingFailure) {
  auto first = makeRowVector(
      {makeFlatVector<std::string>({std::string(40, 'x'), "inline"}),
       makeFlatVector<int64_t>({1, 2})});
  TupleOptions options;
  options.nullable = {true, false};
  TupleSegment segment(manager_, metadata(first, options), {}, GetParam());
  segment.append(*first);
  auto invalid = makeRowVector(
      {makeFlatVector<std::string>(
           {std::string(32, 'y'), std::string(300 << 10, 'z')}),
       makeNullableFlatVector<int64_t>({3, std::nullopt})});
  EXPECT_ANY_THROW(segment.append(*invalid));
  ASSERT_EQ(segment.chunks().size(), 1);
  ASSERT_EQ(segment.parts().size(), 1);
  auto next = makeRowVector(
      {makeNullableFlatVector<std::string>(
           {std::nullopt, std::string(24, 'a')}),
       wrapInDictionary(makeIndices({1, 0}), makeFlatVector<int64_t>({4, 5}))});
  segment.append(*next);
  ASSERT_EQ(segment.parts().size(), 2);
  EXPECT_EQ(segment.parts()[1].heapBlockOffset, 40);
  EXPECT_EQ(segment.parts()[1].heapSize, 24);
  test::assertEqualVectors(first, segment.readChunk(0, pool()));
  test::assertEqualVectors(next, segment.readChunk(1, pool()));
}

INSTANTIATE_TEST_SUITE_P(
    WriteMode,
    TupleTest,
    testing::Values(TupleWriteMode::kRow, TupleWriteMode::kColumn),
    [](const testing::TestParamInfo<TupleWriteMode>& info) {
      return info.param == TupleWriteMode::kRow ? "Row" : "Column";
    });

} // namespace bytedance::bolt::tuple
