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
#include "bolt/type/HugeInt.h"
#include "bolt/vector/tests/utils/VectorTestBase.h"

#ifdef BOLT_TUPLE_TEST_PRESTO_TYPES
#include "bolt/functions/prestosql/types/TimestampWithTimeZoneType.h"
#endif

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

  RowVectorPtr order() {
    auto tags = makeArrayVector(
        {0},
        makeNullableFlatVector<std::string>({"CN", std::nullopt, "", "VIP"}));
    auto shipping = makeRowVector(
        {"city", "address", "tags"},
        {makeFlatVector<std::string>({"Shanghai"}),
         makeFlatVector<std::string>({"Caobao Road, Caohejing"}),
         tags});
    auto items = makeArrayVector(
        {0},
        makeRowVector(
            {"sku", "qty"},
            {makeFlatVector<std::string>({"A12", "B7"}),
             makeFlatVector<int32_t>({2, 1})}));
    auto fees = makeMapVector(
        {0},
        makeFlatVector<std::string>({"tax", "ship"}),
        makeFlatVector<int32_t>({125, 500}));
    auto payments =
        makeArrayVector({0}, makeFlatVector<int32_t>({100, 200, 325}));
    return makeRowVector(
        {"order_id", "shipping", "items", "fees", "payments"},
        {makeFlatVector<int64_t>({1001}), shipping, items, fees, payments});
  }

  ArrayVectorPtr shipments() {
    auto attributes = makeMapVector(
        {0, 3, 5, 5},
        makeFlatVector<std::string>(
            {"color", "size", "description", "color", "size"}),
        makeArrayVectorFromJson<std::string>({
            R"(["red","blue",null])",
            R"(["XL","XXL"])",
            R"(["This is a very long product description","",null])",
            "[]",
            "null",
        }),
        {2});
    auto items = makeRowVector(
        {"sku", "qty", "price", "attributes"},
        {makeNullableFlatVector<std::string>(
             {"A12", "B7", std::nullopt, std::nullopt}),
         makeNullableFlatVector<int32_t>({2, 1, std::nullopt, std::nullopt}),
         makeNullableFlatVector<int64_t>(
             {1999, 9950, std::nullopt, std::nullopt}, DECIMAL(18, 2)),
         attributes},
        [](auto i) { return i == 2; });
    // The first three packages contain three items, an empty list and a
    // null list. The fourth contains a non-null item with an empty map.
    auto packages = makeMapVector(
        {0, 3, 4, 4, 4},
        makeFlatVector<std::string>(
            {"package_001", "package_002", "package_003", "package_004"}),
        makeArrayVector({0, 3, 3, 3}, items, {2}),
        {2, 4});
    auto warehouses = makeRowVector(
        {"warehouse", "packages"},
        {makeNullableFlatVector<std::string>(
             {"Shanghai Warehouse No.1",
              "Beijing",
              std::nullopt,
              "Guangzhou",
              std::nullopt}),
         packages},
        [](auto i) { return i == 2; });
    return makeArrayVector({0, 3, 5, 5}, warehouses, {3});
  }

  MapVectorPtr priceHistory() {
    // Unscaled DECIMAL(38, 6) values, including both signs beyond int64_t.
    auto prices = makeNullableFlatVector<int128_t>(
        {19990000,
         18880000,
         17770000,
         std::nullopt,
         15550000,
         HugeInt::parse("12345678901234567890123456"),
         -HugeInt::parse("98765432109876543210654321"),
         1,
         std::nullopt,
         std::nullopt,
         std::nullopt},
        DECIMAL(38, 6));
    auto byDate = makeMapVector(
        {0, 4, 5, 5, 5},
        makeFlatVector<int64_t>(
            {20250101,
             20250102,
             20250103,
             20250104,
             20250201,
             20250101,
             20250102}),
        makeArrayVector({0, 3, 5, 5, 5, 9, 11}, prices, {3}),
        {3});
    return makeMapVector(
        {0, 4, 5, 5},
        makeFlatVector<std::string>({"A12", "B7", "C8", "D9", "A12"}),
        byDate,
        {3});
  }

  RowVectorPtr deepOrders() {
    auto customer = makeRowVector(
        {"name", "address", "tags"},
        {makeNullableFlatVector<std::string>(
             {"Alice", std::nullopt, std::nullopt, std::nullopt}),
         makeFlatVector<std::string>(
             {"Caobao Road, Caohejing, Shanghai", "", "", ""}),
         makeArrayVectorFromJson<std::string>(
             {R"(["VIP",null,"","New Customer"])", "[]", "null", "null"})},
        [](auto i) { return i >= 2; });
    auto categories = makeNestedArrayVectorFromJson<std::string>({
        R"([["Electronics","Mobile Phone","Android"],["Clothing",null,"","Winter"],
            [],null,["This is a very long category description"]])",
        R"([[null,null],[""],[]])",
        "[]",
        "null",
    });
    auto tracking = makeNestedArrayVectorFromJson<int64_t>({
        R"([[10001,10002,10003],[20001,null,20003],[],null,
            [9223372036854775807,-9223372036854775808]])",
        "[[null,null,null],[],null]",
        "[]",
        "null",
    });
    auto measurements = makeRowVector(
        {"temperatures", "weights"},
        {makeArrayVectorFromJson<double>(
             {"[36.5,37.2,null,-12.75,0.0]", "[]", "null", "null"}),
         makeArrayVectorFromJson<double>(
             {"[1.25,2.50,3.75]", "null", "null", "null"})},
        [](auto i) { return i == 3; });
    return makeRowVector(
        {"order_id",
         "customer",
         "shipments",
         "categories",
         "tracking_ids",
         "price_history",
         "measurements"},
        {makeFlatVector<int64_t>({1001, 1002, 1003, 1004}),
         customer,
         shipments(),
         categories,
         tracking,
         priceHistory(),
         measurements});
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

TEST_P(TupleTest, complexFormat) {
  auto type = ROW({ROW({INTEGER()}), ARRAY(BIGINT())});
  TupleOptions options;
  TupleLayout normal(*type, options);
  EXPECT_EQ(normal.complexFormat, TupleComplexFormat::kNormal);
  ASSERT_NE(normal.childLayouts[0], nullptr);
  EXPECT_EQ(normal.childLayouts[0]->complexFormat, normal.complexFormat);
  options.complexFormat = TupleComplexFormat::kDenseRow;
  auto dense = std::make_shared<TupleMetadata>(type, options);
  EXPECT_EQ(dense->layout.complexFormat, TupleComplexFormat::kDenseRow);
  EXPECT_EQ(dense->layout.childLayouts[0], nullptr);
  EXPECT_EQ(dense->layout.variableColumns.size(), 2);
  EXPECT_ANY_THROW(TupleSegment(manager_, dense, {}, GetParam()));

  // Scalar-only files also carry the complex format in the footer.
  auto input = makeRowVector({makeFlatVector<int32_t>({42})});
  TupleSegment segment(manager_, metadata(input, options), {}, GetParam());
  segment.append(*input);
  TuplesFile::write(path(), segment);
  auto restored = TuplesFile::read(path(), manager_);
  EXPECT_EQ(restored->metadata().layout.complexFormat, options.complexFormat);
  test::assertEqualVectors(input, restored->toVector(0, pool()));
}

TEST_P(TupleTest, toVectorSelectionAndProjection) {
  auto id = makeNullableFlatVector<int64_t>({1, std::nullopt, 3, 4, 5, 6, 7});
  auto names = makeFlatVector<std::string>(
      7, [](auto i) { return std::string(19 + i, 'a' + i); });
  auto labels = makeArrayVectorFromJson<int32_t>(
      {"[1,2]", "[null,3]", "[]", "[4]", "null", "[]", "[5,6]"});
  auto nested = makeRowVector({names, labels}, [](auto i) { return i == 5; });
  auto input = makeRowVector({"id", "labels", "nested"}, {id, labels, nested});
  auto meta = metadata(input);
  RowVectorPtr selected;
  {
    TupleSegment segment(
        manager_, meta, {2 * meta->layout.rowStride, 1024}, GetParam());
    segment.append(*input);
    ASSERT_EQ(segment.parts().size(), 4);
    test::assertEqualVectors(input, segment.toVector(0, pool()));
    const uint32_t onlyLabels[] = {1};
    test::assertEqualVectors(
        makeRowVector({"labels"}, {labels}),
        segment.toVector(0, pool(), nullptr, onlyLabels));
    TuplesFile::write(path(), segment);
    auto copy = TuplesFile::read(path(), manager_);
    moveHeap(*copy, 0);
    auto oldBase = copy->parts()[1].baseHeapPtr;
    SelectivityVector rows(7, false);
    for (auto i : {1, 4, 5, 6}) {
      rows.setValid(i, true);
    }
    rows.updateBounds();
    const uint32_t projection[] = {2, 0, 1};
    selected = copy->toVector(0, pool(), &rows, projection);
    // The skipped part should not have been pinned or relocated.
    EXPECT_EQ(copy->parts()[1].baseHeapPtr, oldBase);
    EXPECT_NE(copy->parts()[0].baseHeapPtr, oldBase);
    SelectivityVector empty(7, false);
    EXPECT_EQ(copy->toVector(0, pool(), &empty, projection)->size(), 0);
    SelectivityVector tooShort(6);
    EXPECT_ANY_THROW(copy->toVector(0, pool(), &tooShort));
    const uint32_t invalid[] = {3};
    EXPECT_ANY_THROW(copy->toVector(0, pool(), nullptr, invalid));
  }
  auto projected =
      makeRowVector({"nested", "id", "labels"}, {nested, id, labels});
  auto expected = wrapInDictionary(makeIndices({1, 4, 5, 6}), projected);
  EXPECT_EQ(*selected->type(), *projected->type());
  test::assertEqualVectors(expected, selected);
}

TEST_P(TupleTest, collectionToVectorOwnsData) {
  auto strings = makeNullableFlatVector<std::string>(
      {std::string(128, 'z'), std::nullopt, "", "abc"});
  auto lists = makeArrayVector({0, 2, 2, 3}, strings, {1});
  auto records = makeRowVector({"label", "values"}, {strings, lists});
  auto keys = makeFlatVector<int32_t>({10, 20, 30, 40});
  auto map = makeMapVector({0}, keys, records);
  VectorPtr actualKeys;
  VectorPtr actualValues;
  VectorPtr actualLists;
  VectorPtr actualFirst;
  {
    auto input = makeRowVector({map});
    TupleSegment segment(manager_, metadata(input), {}, GetParam());
    segment.append(*input);
    auto pin = segment.pinPart(0);
    auto ref = folly::loadUnaligned<HeapRef>(
        pin.rows() + segment.metadata().layout.columns[0].offset);
    actualKeys = pin.collectionColumn(*map->type(), ref, 0).toVector(pool());
    auto values = pin.collectionColumn(*map->type(), ref, 1);
    actualValues = values.toVector(pool());
    auto arrays = values.childAt(1);
    actualLists = arrays.toVector(pool());
    auto first = arrays.collectionAt(0);
    actualFirst = first.toVector(pool());
    EXPECT_NE(
        actualFirst->asFlatVector<StringView>()->valueAt(0).data(),
        first.bytesAt(0).data());
  }
  test::assertEqualVectors(keys, actualKeys);
  test::assertEqualVectors(records, actualValues);
  test::assertEqualVectors(lists, actualLists);
  test::assertEqualVectors(
      wrapInDictionary(makeIndices({0, 1}), strings), actualFirst);
}

TEST_P(TupleTest, logicalScalarsFileRoundTrip) {
  auto input = makeRowVector(
      {"day", "price"},
      {makeFlatVector<int32_t>({-1}, DATE()),
       makeFlatVector<int64_t>({12345}, DECIMAL(10, 3))});
  TupleSegment segment(manager_, metadata(input), {}, GetParam());
  segment.append(*input);
  TuplesFile::write(path(), segment);
  auto restored = TuplesFile::read(path(), manager_);
  ASSERT_EQ(*restored->metadata().type, *input->type());
  test::assertEqualVectors(input, restored->toVector(0, pool()));
}

TEST_P(TupleTest, allTypesRoundTrip) {
  // The example order already contains BIGINT, ROW, ARRAY and MAP.
  auto example = order();
  auto names = asRowType(example->type())->names();
  auto columns = example->children();
  auto add = [&](std::string name, VectorPtr column) {
    names.push_back(std::move(name));
    columns.push_back(std::move(column));
  };
  const int128_t wide = (int128_t{1} << 100) + 123;
  add("paid", makeFlatVector<bool>({true}));
  add("priority", makeFlatVector<int8_t>({-7}));
  add("warehouse", makeFlatVector<int16_t>({1024}));
  add("customer", makeFlatVector<int32_t>({100000}));
  add("tracking", makeFlatVector<int128_t>({wide}, HUGEINT()));
  add("weight", makeFlatVector<float>({1.25f}));
  add("discount", makeFlatVector<double>({0.125}));
  add("note", makeFlatVector<std::string>({"deliver before noon"}));
  add("payload",
      makeFlatVector<std::string>(
          {std::string(20, '\0') + "bytes"}, VARBINARY()));
  add("created", makeFlatVector<Timestamp>({Timestamp(1700000000, 123456789)}));
  add("delivery", makeFlatVector<int32_t>({19700}, DATE()));
  add("warranty", makeFlatVector<int32_t>({24}, INTERVAL_YEAR_MONTH()));
  add("delay", makeFlatVector<int64_t>({-123456789}, INTERVAL_DAY_TIME()));
  add("price", makeFlatVector<int64_t>({12345}, DECIMAL(18, 2)));
  add("balance", makeFlatVector<int128_t>({-wide}, DECIMAL(38, 9)));
#ifdef BOLT_TUPLE_TEST_PRESTO_TYPES
  registerTimestampWithTimeZoneType();
  auto zoned =
      BaseVector::create<RowVector>(TIMESTAMP_WITH_TIME_ZONE(), 1, pool());
  zoned->childAt(0)->asFlatVector<int64_t>()->set(0, 1700000000123LL);
  zoned->childAt(1)->asFlatVector<int16_t>()->set(0, 480);
  add("local_time", zoned);
#endif
  auto input = makeRowVector(names, columns);
  {
    TupleSegment segment(manager_, metadata(input), {}, GetParam());
    segment.append(*input);
    ASSERT_EQ(segment.parts().size(), 1);
    const auto oldBase = segment.parts()[0].baseHeapPtr;
    ASSERT_EQ(manager_->stats().pinnedResidentBytes, 0);
    moveHeap(segment, 0);
    {
      auto pin = segment.pinPart(0);
      EXPECT_NE(segment.parts()[0].baseHeapPtr, oldBase);
      const auto& layout = segment.metadata().layout;
      const auto* shipping = pin.rows() + layout.columns[1].offset;
      EXPECT_EQ(
          externalDataAt(shipping, layout.childLayouts[1]->columns[1]),
          pin.heap());
    }
    TuplesFile::write(path(), segment);
  }

  RowVectorPtr result;
  {
    auto restored = TuplesFile::read(path(), manager_);
    ASSERT_EQ(*restored->metadata().type, *input->type());
    result = restored->toVector(0, pool());
  }
  EXPECT_EQ(result->type()->toString(), input->type()->toString());
  test::assertEqualVectors(input, result);
}

TEST_P(TupleTest, packedArrayHeader) {
  auto arrays =
      makeArrayVectorFromJson<int32_t>({"[]", "[1,2]", "[null,3]", "null"});
  auto input = makeRowVector({arrays});
  auto meta = metadata(input);
  TupleSegment segment(manager_, meta, {}, GetParam());
  segment.append(*input);
  ASSERT_EQ(segment.parts().size(), 1);
  // The null array has no header. The null element needs a padded bitmap.
  EXPECT_EQ(segment.parts()[0].heapSize, 4 + 12 + 16);
  {
    auto pin = segment.pinPart(0);
    const auto& layout = meta->layout;
    auto check = [&](int row, uint32_t offset, uint32_t size, uint32_t header) {
      auto ref = folly::loadUnaligned<HeapRef>(
          pin.rows() + row * layout.rowStride + layout.columns[0].offset);
      EXPECT_EQ(ref.offset, offset);
      EXPECT_EQ(ref.size, size);
      EXPECT_EQ(folly::loadUnaligned<uint32_t>(pin.heap() + offset), header);
    };
    check(0, 0, 4, 0);
    check(1, 4, 12, 2);
    check(2, 16, 16, 0x80000002u);
    EXPECT_EQ(pin.heap()[20], 1);
    EXPECT_TRUE(layout.columns[0].null.test(pin.rows() + 3 * layout.rowStride));
  }
  TuplesFile::write(path(), segment);
  auto copy = TuplesFile::read(path(), manager_);
  test::assertEqualVectors(input, copy->toVector(0, pool()));
}

TEST_P(TupleTest, packedMapHeader) {
  // Exercise all bitmap combinations at the storage layer.
  auto maps = makeMapVector(
      {0, 0, 1, 2, 3, 4},
      makeNullableFlatVector<int32_t>({10, std::nullopt, 30, std::nullopt}),
      makeNullableFlatVector<int32_t>({11, 21, std::nullopt, std::nullopt}),
      {5});
  auto input = makeRowVector({maps});
  auto meta = metadata(input);
  TupleSegment segment(manager_, meta, {}, GetParam());
  segment.append(*input);
  ASSERT_EQ(segment.parts().size(), 1);
  EXPECT_EQ(segment.parts()[0].heapSize, 8 + 16 + 20 + 20 + 24);
  {
    auto pin = segment.pinPart(0);
    const auto& layout = meta->layout;
    auto check = [&](int row, uint32_t size, uint32_t header, uint32_t split) {
      auto ref = folly::loadUnaligned<HeapRef>(
          pin.rows() + row * layout.rowStride + layout.columns[0].offset);
      EXPECT_EQ(ref.size, size);
      const auto* data = pin.heapBase() + ref.offset;
      EXPECT_EQ(folly::loadUnaligned<uint32_t>(data), header);
      EXPECT_EQ(folly::loadUnaligned<uint32_t>(data + 4), split);
    };
    check(0, 8, 0, 8);
    check(1, 16, 1, 12);
    check(2, 20, 0x40000001u, 16);
    check(3, 20, 0x80000001u, 12);
    check(4, 24, 0xc0000001u, 16);
    EXPECT_TRUE(layout.columns[0].null.test(pin.rows() + 5 * layout.rowStride));
  }
  TuplesFile::write(path(), segment);
  auto copy = TuplesFile::read(path(), manager_);
  test::assertEqualVectors(input, copy->toVector(0, pool()));

  // A count overlapping the first flag must fail before accessing children.
  maps->setOffsetAndSize(0, 0, 1 << 30);
  EXPECT_ANY_THROW(segment.append(*input));
  EXPECT_EQ(segment.chunks().size(), 1);
}

TEST_P(TupleTest, orderLayout) {
  auto input = order();
  const auto& tags = input->childAt(1)->as<RowVector>()->childAt(2);
  const auto& items = input->childAt(2);
  const auto& fees = input->childAt(3);
  auto meta = metadata(input);
  const auto& layout = meta->layout;
  TupleSegment segment(manager_, meta, {layout.rowStride, 304}, GetParam());
  for (int i = 0; i < 3; ++i) {
    segment.append(*input);
    auto pin = segment.pinPart(i);
    const auto& part = segment.parts()[i];
    ASSERT_EQ(part.heapSize, 152);
    const auto start = part.heapBlockOffset;
    ASSERT_EQ(start, i % 2 * 152);
    const auto* row = pin.rows();
    const auto* ship = row + layout.columns[1].offset;
    const auto& fields = layout.childLayouts[1]->columns;
    EXPECT_EQ(externalDataAt(ship, fields[1]), pin.heap());
    auto check = [&](const char* slot, uint32_t offset, uint32_t size) {
      auto ref = folly::loadUnaligned<HeapRef>(slot);
      EXPECT_EQ(ref.offset, start + offset);
      EXPECT_EQ(ref.size, size);
      EXPECT_EQ(pin.heapBase() + ref.offset, pin.heap() + offset);
      return ref;
    };
    auto tagRef = check(ship + fields[2].offset, 22, 30);
    auto itemRef = check(row + layout.columns[2].offset, 52, 49);
    auto feesRef = check(row + layout.columns[3].offset, 101, 35);
    check(row + layout.columns[4].offset, 136, 16);
    auto labels = pin.collectionColumn(*tags->type(), tagRef);
    ASSERT_EQ(labels.size(), 4);
    EXPECT_EQ(labels.bytesAt(0), "CN");
    EXPECT_TRUE(labels.isNullAt(1));
    EXPECT_FALSE(labels.isNullAt(2));
    EXPECT_TRUE(labels.bytesAt(2).empty());
    EXPECT_EQ(labels.bytesAt(3), "VIP");
    auto quantity = pin.collectionColumn(*items->type(), itemRef).childAt(1);
    EXPECT_EQ(folly::loadUnaligned<int32_t>(quantity.bytesAt(1).data()), 1);
    EXPECT_EQ(
        pin.collectionColumn(*fees->type(), feesRef, 0).bytesAt(1), "ship");
    auto amounts = pin.collectionColumn(*fees->type(), feesRef, 1);
    EXPECT_EQ(folly::loadUnaligned<int32_t>(amounts.bytesAt(1).data()), 500);
    EXPECT_ANY_THROW(labels.bytesAt(4));
    auto word = [&](int offset) {
      return folly::loadUnaligned<uint32_t>(pin.heap() + offset);
    };
    EXPECT_EQ(word(22), 0x80000004u);
    EXPECT_EQ(pin.heap()[26], 2);
    const uint32_t expected[] = {0, 2, 2, 2, 5};
    EXPECT_EQ(memcmp(pin.heap() + 27, expected, sizeof(expected)), 0);
    EXPECT_EQ(std::string_view(pin.heap() + 47, 5), "CNVIP");
    EXPECT_EQ(word(52), 2);
    EXPECT_EQ(word(97), 1);
    EXPECT_EQ(word(101), 2);
    EXPECT_EQ(word(105), 27);
    EXPECT_EQ(word(132), 500);
    EXPECT_EQ(word(136), 3);
    EXPECT_EQ(word(148), 325);
  }
  moveHeap(segment, 0);
  test::assertEqualVectors(input, segment.readChunk(1, pool()));
  TuplesFile::write(path(), segment);
  auto copy = TuplesFile::read(path(), manager_);
  EXPECT_EQ(*copy->metadata().type, *meta->type);
  moveHeap(*copy, 0);
  for (int i = 0; i < 3; ++i) {
    test::assertEqualVectors(input, copy->readChunk(i, pool()));
  }
  // A decreasing offset inside the second part must fail on file load.
  {
    std::fstream file(path(), std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(3 * layout.rowStride + 152 + 35);
    const uint32_t bad = 1;
    file.write(reinterpret_cast<const char*>(&bad), sizeof(bad));
  }
  EXPECT_ANY_THROW(TuplesFile::read(path(), manager_));
}

TEST_P(TupleTest, fixedRowWithoutHeap) {
  auto input = makeRowVector({makeRowVector(
      {makeNullableFlatVector<bool>({true, std::nullopt, false}),
       makeNullableFlatVector<int64_t>({123, std::nullopt, 456})},
      [](auto i) { return i == 2; })});
  TupleSegment segment(manager_, metadata(input), {}, GetParam());
  EXPECT_FALSE(segment.metadata().layout.rowHeapSizeOffset);
  segment.append(*input);
  EXPECT_EQ(segment.numHeapBlocks(), 0);
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
  TuplesFile::write(path(), segment);
  auto copy = TuplesFile::read(path(), manager_);
  test::assertEqualVectors(input, copy->readChunk(0, pool()));
}

TEST_P(TupleTest, nestedDictionariesAndNulls) {
  auto strings = makeNullableFlatVector<std::string>(
      {"", std::nullopt, std::string(300000, 'x'), "abc"});
  auto values = makeArrayVector(
      {0, 2, 2, 2}, wrapInDictionary(makeIndices({3, 1, 2, 0}), strings), {1});
  auto map = makeMapVector(
      {0, 2, 2}, makeFlatVector<int64_t>({10, 20, 30, 40}), values);
  auto rows = makeRowVector(
      {makeFlatVector<bool>({true, false, true}), map},
      [](auto i) { return i == 1; });
  auto array = makeArrayVector(
      {0, 2, 2}, wrapInDictionary(makeIndices({2, 1, 0}), rows));
  auto input = makeRowVector(
      {wrapInDictionary(makeIndices({2, 0, 1, 0}), array),
       BaseVector::wrapInConstant(4, 0, values),
       makeArrayVectorFromJson<int32_t>({"[1,null,3]", "[]", "null", "[4]"})});
  TupleSegment segment(manager_, metadata(input), {128, 64}, GetParam());
  segment.append(*input);
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
  SelectivityVector selected(4, true);
  selected.setValid(1, false);
  selected.updateBounds();
  segment.append(*input, selected);
  auto expected = wrapInDictionary(makeIndices({0, 2, 3}), input);
  TuplesFile::write(path(), segment);
  auto copy = TuplesFile::read(path(), manager_);
  test::assertEqualVectors(input, copy->readChunk(0, pool()));
  test::assertEqualVectors(expected, copy->readChunk(1, pool()));
}

TEST_P(TupleTest, nestedFileValidation) {
  auto ids = makeArrayVectorFromJson<int32_t>({"[1,2]", "[]", "[3]"});
  auto arrays = makeArrayVector({0, 2}, ids);
  auto input = makeRowVector({arrays});
  auto meta = metadata(input);
  TupleSegment segment(manager_, meta, {}, GetParam());
  segment.append(*input);
  {
    auto pin = segment.pinPart(0);
    auto ref = folly::loadUnaligned<HeapRef>(
        pin.rows() + meta->layout.columns[0].offset);
    // Outer count + three offsets + two inner arrays ([1,2] and []).
    EXPECT_EQ(ref.size, 4 + 12 + 12 + 4);
    auto column = pin.collectionColumn(*arrays->type(), ref);
    EXPECT_EQ(column.size(), 2);
    EXPECT_EQ(column.collectionAt(1).size(), 0);
    EXPECT_EQ(
        folly::loadUnaligned<int32_t>(column.collectionAt(0).bytesAt(1).data()),
        2);
    EXPECT_ANY_THROW(column.collectionAt(2));
    // The next row's data must not be reachable through this array.
    EXPECT_ANY_THROW(column.collectionAt(0).bytesAt(2));
  }
  TuplesFile::write(path(), segment);
  auto copy = TuplesFile::read(path(), manager_);
  EXPECT_EQ(copy->metadata().layout.complexFormat, TupleComplexFormat::kNormal);
  test::assertEqualVectors(input, copy->readChunk(0, pool()));

  uint64_t footer;
  {
    std::ifstream file(path(), std::ios::binary);
    file.seekg(-std::streamoff(sizeof(footer)), std::ios::end);
    file.read(reinterpret_cast<char*>(&footer), sizeof(footer));
  }
  auto corrupt = [&](uint64_t offset, auto value) {
    TuplesFile::write(path(), segment);
    std::fstream file(path(), std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(offset);
    file.write(reinterpret_cast<const char*>(&value), sizeof(value));
    file.close();
    EXPECT_ANY_THROW(TuplesFile::read(path(), manager_));
  };
  corrupt(footer, uint64_t{0});
  corrupt(2 * meta->layout.rowStride, uint32_t{0xffffffff});
  corrupt(footer + 8, uint8_t{255});
  corrupt(footer + 8, uint8_t{1});
  corrupt(meta->layout.columns[0].offset, uint32_t{1});
  // Array's final offset is relative to its data, not the whole part.
  corrupt(2 * meta->layout.rowStride + 12, uint32_t{17});
}

TEST_P(TupleTest, allNullRowElements) {
  auto elementType = ROW({INTEGER(), ROW({VARCHAR()}), ARRAY(BIGINT())});
  auto rows = BaseVector::createNullConstant(elementType, 3, pool());
  auto input = makeRowVector({makeArrayVector({0, 2, 2}, rows)});
  TupleSegment segment(manager_, metadata(input), {}, GetParam());
  segment.append(*input);
  test::assertEqualVectors(input, segment.readChunk(0, pool()));
}

TEST_P(TupleTest, deepNestedRoundTrip) {
  auto input = deepOrders();
  auto checkPinned = [](TupleSegment& segment) {
    ASSERT_EQ(segment.parts().size(), 1);
    ASSERT_EQ(segment.parts()[0].count, 4);
    auto pin = segment.pinPart(0);
    const auto& layout = segment.metadata().layout;
    const auto& type = *segment.metadata().type;
    const auto* row = pin.rows();
    // Full order, sparse order, empty collections, all complex fields null.
    constexpr uint32_t kHeapSizes[] = {1484, 324, 64, 0};
    ASSERT_TRUE(layout.rowHeapSizeOffset.has_value());
    for (uint32_t i = 0; i < 4; ++i) {
      EXPECT_EQ(
          folly::loadUnaligned<uint32_t>(
              row + i * layout.rowStride + *layout.rowHeapSizeOffset),
          kHeapSizes[i])
          << "order " << 1001 + i;
    }
    const auto* customer = row + layout.columns[1].offset;
    EXPECT_EQ(
        externalDataAt(customer, layout.childLayouts[1]->columns[1]),
        pin.heap());
    auto collection = [&](uint32_t field, uint32_t column = 0) {
      const auto ref =
          folly::loadUnaligned<HeapRef>(row + layout.columns[field].offset);
      EXPECT_LE(uint64_t(ref.offset) + ref.size, kHeapSizes[0]);
      return pin.collectionColumn(*type.childAt(field), ref, column);
    };

    // shipments[0].packages["package_001"][0].attributes["color"][1].
    auto shipments = collection(2);
    EXPECT_TRUE(shipments.isNullAt(2));
    auto packages = shipments.childAt(1);
    ASSERT_EQ(packages.collectionAt(0, 0).bytesAt(0), "package_001");
    auto lists = packages.collectionAt(0, 1);
    EXPECT_EQ(lists.collectionAt(1).size(), 0);
    EXPECT_TRUE(lists.isNullAt(2));
    auto items = lists.collectionAt(0);
    EXPECT_TRUE(items.isNullAt(2));
    auto attributes = items.childAt(3);
    ASSERT_EQ(attributes.collectionAt(0, 0).bytesAt(0), "color");
    auto colors = attributes.collectionAt(0, 1).collectionAt(0);
    EXPECT_EQ(colors.bytesAt(1), "blue");
    EXPECT_TRUE(colors.isNullAt(2));
    ASSERT_EQ(attributes.collectionAt(1, 0).bytesAt(1), "size");
    EXPECT_TRUE(attributes.collectionAt(1, 1).isNullAt(1));

    auto categories = collection(3);
    auto clothing = categories.collectionAt(1);
    EXPECT_TRUE(clothing.isNullAt(1));
    EXPECT_FALSE(clothing.isNullAt(2));
    EXPECT_TRUE(clothing.bytesAt(2).empty());
    EXPECT_EQ(categories.collectionAt(2).size(), 0);
    EXPECT_TRUE(categories.isNullAt(3));
    auto tracking = collection(4);
    EXPECT_EQ(
        folly::loadUnaligned<int64_t>(
            tracking.collectionAt(0).bytesAt(2).data()),
        10003);
    EXPECT_TRUE(tracking.collectionAt(1).isNullAt(1));

    auto skus = collection(5, 0);
    auto history = collection(5, 1);
    ASSERT_EQ(skus.bytesAt(0), "A12");
    ASSERT_EQ(
        folly::loadUnaligned<int64_t>(
            history.collectionAt(0, 0).bytesAt(1).data()),
        20250102);
    auto prices = history.collectionAt(0, 1);
    EXPECT_EQ(
        folly::loadUnaligned<int128_t>(
            prices.collectionAt(1).bytesAt(1).data()),
        15550000);
    EXPECT_EQ(prices.collectionAt(2).size(), 0);
    EXPECT_TRUE(prices.isNullAt(3));
    EXPECT_EQ(history.collectionAt(2).size(), 0);
    EXPECT_TRUE(history.isNullAt(3));

    const auto* measurements = row + layout.columns[6].offset;
    const auto ref = folly::loadUnaligned<HeapRef>(
        measurements + layout.childLayouts[6]->columns[0].offset);
    auto temperatures = pin.collectionColumn(*type.childAt(6)->childAt(0), ref);
    EXPECT_EQ(
        folly::loadUnaligned<double>(temperatures.bytesAt(3).data()), -12.75);
  };

  {
    TupleSegment segment(manager_, metadata(input), {}, GetParam());
    segment.append(*input);
    ASSERT_NO_FATAL_FAILURE(checkPinned(segment));
    ASSERT_EQ(manager_->stats().pinnedResidentBytes, 0);
    const auto oldBase = segment.parts()[0].baseHeapPtr;
    moveHeap(segment, 0);
    ASSERT_NO_FATAL_FAILURE(checkPinned(segment));
    EXPECT_NE(segment.parts()[0].baseHeapPtr, oldBase);
    TuplesFile::write(path(), segment);
  }
  RowVectorPtr result;
  {
    auto restored = TuplesFile::read(path(), manager_);
    ASSERT_EQ(*restored->metadata().type, *input->type());
    ASSERT_NO_FATAL_FAILURE(checkPinned(*restored));
    result = restored->toVector(0, pool());
  }
  test::assertEqualVectors(input, result);
}

TEST_P(TupleTest, nestedRoundTrip) {
  auto type = ROW(
      {ROW({BOOLEAN(), VARCHAR(), ARRAY(INTEGER())}),
       ARRAY(ROW({BIGINT(), ARRAY(VARCHAR())})),
       MAP(INTEGER(), ARRAY(ROW({DOUBLE(), BOOLEAN()}))),
       ARRAY(ARRAY(SMALLINT()))});
  VectorFuzzer::Options options;
  options.vectorSize = 24;
  options.containerLength = 4;
  options.nullRatio = 0.2;
  VectorFuzzer fuzzer(options, pool(), 12345);
  TupleOptions opts;
  opts.numKeys = 1;
  auto meta = std::make_shared<TupleMetadata>(type, opts);
  TupleSegment segment(manager_, meta, {512, 1024}, GetParam());
  std::vector<RowVectorPtr> batches;
  for (int i = 0; i < 6; ++i) {
    batches.push_back(fuzzer.fuzzInputRow(type));
    segment.append(*batches.back());
    test::assertEqualVectors(batches.back(), segment.readChunk(i, pool()));
  }
  TuplesFile::write(path(), segment);
  auto copy = TuplesFile::read(path(), manager_);
  for (int i = 0; i < batches.size(); ++i) {
    test::assertEqualVectors(batches[i], copy->readChunk(i, pool()));
  }
}

INSTANTIATE_TEST_SUITE_P(
    WriteMode,
    TupleTest,
    testing::Values(TupleWriteMode::kRow, TupleWriteMode::kColumn),
    [](const testing::TestParamInfo<TupleWriteMode>& info) {
      return info.param == TupleWriteMode::kRow ? "Row" : "Column";
    });

} // namespace bytedance::bolt::tuple
