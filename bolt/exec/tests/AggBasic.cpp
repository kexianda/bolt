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

#include <fmt/format.h>

#include "bolt/common/base/SparkCompatibility.h"
#include "bolt/common/file/FileSystems.h"
#include "bolt/common/memory/sparksql/tests/MemoryTestUtils.h"
#include "bolt/exec/PlanNodeStats.h"
#include "bolt/exec/tests/utils/AssertQueryBuilder.h"
#include "bolt/exec/tests/utils/OperatorTestBase.h"
#include "bolt/exec/tests/utils/PlanBuilder.h"
#include "bolt/exec/tests/utils/TempDirectoryPath.h"
#include "bolt/functions/sparksql/aggregates/Register.h"
#include "bolt/functions/sparksql/registration/Register.h"
#include "bolt/shuffle/sparksql/ShuffleReaderNode.h"
#include "bolt/shuffle/sparksql/ShuffleWriterNode.h"
#include "bolt/shuffle/sparksql/tests/LocalFileReaderStreamIterator.h"

namespace bytedance::bolt::exec::test {
namespace {

class AggBasic : public OperatorTestBase {
 protected:
  void SetUp() override {
    OperatorTestBase::SetUp();
    filesystems::registerLocalFileSystem();
  }

  void testAvg(bool hashAdaptivityEnabled, bool useNewLayout = true);
};

void AggBasic::testAvg(bool hashAdaptivityEnabled, bool useNewLayout) {
  const auto decimalType = DECIMAL(25, 2);
  const auto input = makeRowVector(
      {"k1", "k2", "int_value", "decimal_val"},
      {makeNullableFlatVector<int64_t>({1, 2, std::nullopt, 2}),
       makeNullableFlatVector<std::string>(
           {"aaaaaaaaaaaaaa",
            "bbbbbbbbbbbbbb",
            std::nullopt,
            "bbbbbbbbbbbbbb"}),
       makeNullableFlatVector<int64_t>({100, 200, std::nullopt, 210}),
       makeNullableFlatVector<int128_t>(
           {10000, 20000, std::nullopt, 21000}, decimalType)});
  const auto secondInput = makeRowVector(
      {"k1", "k2", "int_value", "decimal_val"},
      {makeFlatVector<int64_t>({1, 2, 9, 2}),
       makeFlatVector<std::string>(
           {"aaaaaaaaaaaaaa", "bbbbbbbbbbbbbb", "dddd", "bbbbbbbbbbbbbb"}),
       makeFlatVector<int64_t>({100, 200, 900, 220}),
       makeFlatVector<int128_t>({10000, 20000, 90000, 22000}, decimalType)});
  const auto expected = makeRowVector({
      makeNullableFlatVector<int64_t>({1, 2, std::nullopt, 9}),
      makeNullableFlatVector<std::string>(
          {"aaaaaaaaaaaaaa", "bbbbbbbbbbbbbb", std::nullopt, "dddd"}),
      makeNullableFlatVector<double>({100.0, 207.5, std::nullopt, 900.0}),
      makeNullableFlatVector<int128_t>(
          {10000, 20750, std::nullopt, 90000}, decimalType),
  });
  const std::vector<std::string> aggregates = {
      "avg(int_value)", "avg(decimal_val)"};

  const auto partialToFinal = PlanBuilder()
                                  .values({input, secondInput})
                                  .partialAggregation({"k1", "k2"}, aggregates)
                                  .finalAggregation()
                                  .planNode();
  const auto task =
      AssertQueryBuilder(partialToFinal)
          .maxDrivers(1)
          .config(core::QueryConfig::kUseNewRowContainerLayout, useNewLayout)
          .config(
              core::QueryConfig::kHashAdaptivityEnabled, hashAdaptivityEnabled)
          .assertResults(expected);
  const auto expectedHashMode = hashAdaptivityEnabled
      ? "hashtable.hashModeArray"
      : "hashtable.hashModeHash";
  int32_t numAggregations = 0;
  for (const auto& pipeline : task->taskStats().pipelineStats) {
    for (const auto& operatorStats : pipeline.operatorStats) {
      if (operatorStats.operatorType != "Aggregation" &&
          operatorStats.operatorType != "PartialAggregation") {
        continue;
      }
      ASSERT_EQ(operatorStats.runtimeStats.count(expectedHashMode), 1);
      EXPECT_EQ(operatorStats.runtimeStats.at(expectedHashMode).sum, 1);
      ++numAggregations;
    }
  }
  EXPECT_EQ(numAggregations, 2);
}

TEST_F(AggBasic, avgHash) {
  testAvg(/*hashAdaptivityEnabled=*/false);
}

TEST_F(AggBasic, avgLegacyLayout) {
  testAvg(/*hashAdaptivityEnabled=*/false, /*useNewLayout=*/false);
}

TEST_F(AggBasic, avgArray) {
  testAvg(/*hashAdaptivityEnabled=*/true);
}

TEST_F(AggBasic, avgNormalizedKey) {
  constexpr vector_size_t kNumGroups = 2048;
  // The combined key ranges exceed the array hash capacity but fit in 64 bits.
  const auto makeInput = [&](int64_t value) {
    return makeRowVector(
        {"k1", "k2", "value"},
        {makeFlatVector<int64_t>(
             kNumGroups, [](auto row) { return row % 1024; }),
         makeFlatVector<int64_t>(kNumGroups, [](auto row) { return row; }),
         makeFlatVector<int64_t>(
             kNumGroups, [value](auto row) { return value; })});
  };
  const auto expected = makeRowVector({
      makeFlatVector<int64_t>(kNumGroups, [](auto row) { return row % 1024; }),
      makeFlatVector<int64_t>(kNumGroups, [](auto row) { return row; }),
      makeFlatVector<double>(kNumGroups, [](auto row) { return 20.0; }),
  });
  const auto partialToFinal =
      PlanBuilder()
          .values({makeInput(10), makeInput(30)})
          .partialAggregation({"k1", "k2"}, {"avg(value)"})
          .finalAggregation()
          .planNode();
  const auto task = AssertQueryBuilder(partialToFinal)
                        .maxDrivers(1)
                        .config(core::QueryConfig::kHashAdaptivityEnabled, true)
                        .assertResults(expected);

  const std::string expectedHashMode = "hashtable.hashModeNormalizedKey";
  int32_t numAggregations = 0;
  for (const auto& pipeline : task->taskStats().pipelineStats) {
    for (const auto& operatorStats : pipeline.operatorStats) {
      if (operatorStats.operatorType != "Aggregation" &&
          operatorStats.operatorType != "PartialAggregation") {
        continue;
      }
      ASSERT_EQ(operatorStats.runtimeStats.count(expectedHashMode), 1);
      EXPECT_EQ(operatorStats.runtimeStats.at(expectedHashMode).sum, 1);
      ++numAggregations;
    }
  }
  EXPECT_EQ(numAggregations, 2);
}

TEST_F(AggBasic, partialToFinalWithCompositeRowShuffle) {
  if constexpr (!kSparkCompatible) {
    GTEST_SKIP() << "Shuffle is available only in Spark builds";
  } else {
    namespace spark = shuffle::sparksql;
    functions::aggregate::sparksql::registerAggregateFunctions("spark_");
    functions::sparksql::registerFunctions("spark_");
    Operator::registerOperator(
        std::make_unique<spark::SparkShuffleWriterTranslator>());
    Operator::registerOperator(
        std::make_unique<spark::SparkShuffleReaderTranslator>());

    const auto avgState = ROW({DOUBLE(), BIGINT()});
    const auto mapType = MAP(VARCHAR(), BIGINT());
    const std::vector<std::string> names = {"avg_age", "map_count", "max_str"};
    const std::vector<std::string> functions = {"spark_avg", "count", "max"};
    const std::vector<std::string> inputNames = {
        "age", "map_value", "str_value"};
    const std::vector<TypePtr> rawTypes = {BIGINT(), mapType, VARCHAR()};
    const std::vector<TypePtr> stateTypes = {avgState, BIGINT(), VARCHAR()};
    const std::vector<TypePtr> resultTypes = {DOUBLE(), BIGINT(), VARCHAR()};
    const auto makeAggregates = [&](bool partial) {
      std::vector<core::AggregationNode::Aggregate> aggregates;
      for (auto i = 0; i < names.size(); ++i) {
        aggregates.push_back(
            {std::make_shared<core::CallTypedExpr>(
                 partial ? stateTypes[i] : resultTypes[i],
                 std::vector<core::TypedExprPtr>{
                     std::make_shared<core::FieldAccessTypedExpr>(
                         partial ? rawTypes[i] : stateTypes[i],
                         partial ? inputNames[i] : names[i])},
                 functions[i]),
             {rawTypes[i]},
             nullptr,
             {},
             {}});
      }
      return aggregates;
    };
    const std::unordered_map<std::string, std::string> configs = {
        {core::QueryConfig::kHashAggregationCompositeOutputEnabled, "true"},
        // Enable Composite output for three accumulators and one grouping key.
        {core::QueryConfig::kHashAggregationCompositeOutputAccumulatorRatio,
         "3"}};
    const auto tempDirectory = TempDirectoryPath::create();
    spark::ShuffleWriterOptions options;
    options.partitioning = spark::Partitioning::kHash;
    options.forceShuffleWriterType =
        static_cast<int32_t>(spark::ShuffleWriterType::RowBased);
    constexpr int32_t kNumPartitions = 2;
    options.partitionWriterOptions.numPartitions = kNumPartitions;
    options.partitionWriterOptions.configuredDirs = {tempDirectory->path};
    options.partitionWriterOptions.numSubDirs = 1;
    const auto memoryManager =
        memory::sparksql::test::TestMemoryManagerHolder::create(64LL << 20);
    options.taskAttemptId = memoryManager->taskAttemptId();
    std::vector<std::vector<spark::test::SegmentInfo>> partitions(
        kNumPartitions);

    constexpr int32_t kNumBatches = 2;
    constexpr vector_size_t kRowsPerBatch = 32;
    // Two independent partials must merge the same groups in the final stage.
    for (int batch = 0; batch < kNumBatches; ++batch) {
      const auto mapValues = makeMapVector<std::string, int64_t>(
          kRowsPerBatch,
          [](auto) { return 1; },
          [](auto) { return "key"; },
          [batch](auto row) { return batch * kRowsPerBatch + row + 1; });
      // One null map per group, in different partials.
      mapValues->setNull(batch == 0 ? 1 : 2, true);
      const auto input = makeRowVector(
          {"id", "age", "map_value", "str_value"},
          {makeFlatVector<int64_t>(
               kRowsPerBatch, [](auto row) { return row % 2 + 1; }),
           makeFlatVector<int64_t>(
               kRowsPerBatch,
               [batch](auto row) {
                 return 10 * (batch * kRowsPerBatch + row + 1);
               }),
           mapValues,
           makeFlatVector<std::string>(kRowsPerBatch, [batch](auto row) {
             return fmt::format(
                 "loooooooooog_string_value_{:02}",
                 batch * kRowsPerBatch + row + 1);
           })});
      const auto values = std::make_shared<core::ValuesNode>(
          "values", std::vector<RowVectorPtr>{input}, false);
      const auto partial = std::make_shared<core::AggregationNode>(
          "partial",
          core::AggregationNode::Step::kPartial,
          std::vector<core::FieldAccessTypedExprPtr>{
              std::make_shared<core::FieldAccessTypedExpr>(BIGINT(), "id")},
          std::vector<core::FieldAccessTypedExprPtr>{},
          names,
          makeAggregates(true),
          false,
          values);
      // Spark computes a hash routing column before the shuffle writer.
      const auto project =
          PlanBuilder(partial, std::make_shared<core::PlanNodeIdGenerator>())
              .project(
                  {"spark_hash(id) AS pid",
                   "id",
                   "avg_age",
                   "map_count",
                   "max_str"})
              .planNode();
      options.partitionWriterOptions.dataFile =
          fmt::format("{}/shuffle_{}.bin", tempDirectory->path, batch);
      spark::ShuffleWriterMetrics metrics;
      int32_t reports = 0;
      const auto writer = std::make_shared<spark::SparkShuffleWriterNode>(
          "writer",
          options,
          [&](const spark::ShuffleWriterMetrics& result) {
            metrics = result;
            ++reports;
          },
          project);
      CursorParameters params;
      params.planNode = writer;
      params.serialExecution = true;
      params.queryCtx = core::QueryCtx::create(
          nullptr,
          core::QueryConfig(configs),
          {},
          nullptr,
          memoryManager->rootPool());
      auto cursor = TaskCursor::create(params);
      // The writer is a sink; completing the task flushes the shuffle files.
      EXPECT_FALSE(cursor->moveNext());
      ASSERT_EQ(reports, 1);
      const auto stats = toPlanStats(cursor->task()->taskStats());
      EXPECT_EQ(stats.at(values->id()).outputRows, kRowsPerBatch);
      EXPECT_EQ(stats.at(partial->id()).inputRows, kRowsPerBatch);
      EXPECT_EQ(stats.at(partial->id()).outputRows, 2);
      EXPECT_EQ(
          stats.at(partial->id())
              .customStats.at("aggregationOutputCompositeVector")
              .sum,
          1);
      EXPECT_EQ(stats.at(project->id()).outputRows, 2);
      EXPECT_EQ(stats.at(writer->id()).inputRows, 2);
      ASSERT_EQ(metrics.partitionLengths.size(), kNumPartitions);
      int64_t offset = 0;
      for (int partition = 0; partition < kNumPartitions; ++partition) {
        ASSERT_GT(metrics.partitionLengths[partition], 0);
        partitions[partition].push_back(
            {options.partitionWriterOptions.dataFile,
             offset,
             metrics.partitionLengths[partition]});
        offset += metrics.partitionLengths[partition];
      }
    }

    spark::ShuffleReaderOptions readerOptions;
    readerOptions.numPartitions = kNumPartitions;
    readerOptions.partitionShortName = "hash";
    readerOptions.forceShuffleWriterType = options.forceShuffleWriterType;
    const auto intermediateType =
        ROW({"id", "avg_age", "map_count", "max_str"},
            {BIGINT(), avgState, BIGINT(), VARCHAR()});
    // Each reducer merges its partition from both independent map tasks.
    for (int partition = 0; partition < kNumPartitions; ++partition) {
      SCOPED_TRACE(partition);
      auto streams =
          std::make_shared<spark::test::LocalFileReaderStreamIterator>(
              partitions[partition]);
      const auto reader = std::make_shared<spark::SparkShuffleReaderNode>(
          "reader", intermediateType, readerOptions, streams);
      const auto final = std::make_shared<core::AggregationNode>(
          "final",
          core::AggregationNode::Step::kFinal,
          std::vector<core::FieldAccessTypedExprPtr>{
              std::make_shared<core::FieldAccessTypedExpr>(BIGINT(), "id")},
          std::vector<core::FieldAccessTypedExprPtr>{},
          names,
          makeAggregates(false),
          false,
          reader);
      // Spark hash(bigint(1)) is odd and hash(bigint(2)) is even.
      const int64_t id = partition == 0 ? 2 : 1;
      const auto expected = makeRowVector({
          makeFlatVector<int64_t>({id}),
          makeFlatVector<double>({id == 1 ? 320.0 : 330.0}),
          makeFlatVector<int64_t>({31}),
          makeFlatVector<std::string>({fmt::format(
              "loooooooooog_string_value_{:02}", id == 1 ? 63 : 64)}),
      });
      const auto task = AssertQueryBuilder(final)
                            .maxDrivers(1)
                            .configs(configs)
                            .assertResults(expected);
      EXPECT_EQ(toPlanStats(task->taskStats()).at(reader->id()).outputRows, 2);
    }
  }
}

TEST_F(AggBasic, sum) {
  const auto input = makeRowVector(
      {"id", "double_value", "decimal_value"},
      {makeFlatVector<int64_t>({0, 0, 1, 1, 1}),
       makeNullableFlatVector<double>({1.0, 2.0, -1.5, 5.0, std::nullopt}),
       makeNullableFlatVector<int128_t>(
           {100, 200, -150, 500, std::nullopt}, DECIMAL(25, 2))});
  const auto secondInput = makeRowVector(
      {"id", "double_value", "decimal_value"},
      {makeFlatVector<int64_t>({0, 1, 1}),
       makeNullableFlatVector<double>({6.0, 2.5, std::nullopt}),
       makeNullableFlatVector<int128_t>(
           {600, 250, std::nullopt}, DECIMAL(25, 2))});
  const auto expected = makeRowVector({
      makeFlatVector<int64_t>({0, 1}),
      makeFlatVector<double>({9.0, 6.0}),
      makeFlatVector<int128_t>({900, 600}, DECIMAL(38, 2)),
  });
  const std::vector<std::string> aggregates = {
      "sum(double_value)", "sum(decimal_value)"};

  const auto partialToFinal = PlanBuilder()
                                  .values({input, secondInput})
                                  .partialAggregation({"id"}, aggregates)
                                  .finalAggregation()
                                  .planNode();
  AssertQueryBuilder(partialToFinal).assertResults(expected);
}

TEST_F(AggBasic, simpleAggregates) {
  const auto decimalType = DECIMAL(25, 2);
  // Exercise values that cannot fit in a short decimal's int64_t storage.
  const int128_t base = static_cast<int128_t>(10000000000LL) * 10000000000LL;
  const auto input = makeRowVector({
      makeNullableFlatVector<double>({2.5, std::nullopt, -1.5, 5.0}),
      makeNullableFlatVector<int128_t>(
          {base + 250, std::nullopt, base - 150, base + 500}, decimalType),
      makeFlatVector<int64_t>({0, 0, 1, 1}),
  });
  const std::vector<std::string> aggregates = {
      "first(c0)",
      "sum(c0)",
      "avg(c0)",
      "count(c0)",
      "min(c0)",
      "first(c1)",
      "sum(c1)",
      "avg(c1)",
      "count(c1)",
      "min(c1)"};
  const auto expected = makeRowVector({
      makeFlatVector<int64_t>({0, 1}),
      makeFlatVector<double>({2.5, -1.5}),
      makeFlatVector<double>({2.5, 3.5}),
      makeFlatVector<double>({2.5, 1.75}),
      makeFlatVector<int64_t>({1, 2}),
      makeFlatVector<double>({2.5, -1.5}),
      makeFlatVector<int128_t>({base + 250, base - 150}, decimalType),
      makeFlatVector<int128_t>({base + 250, 2 * base + 350}, DECIMAL(38, 2)),
      makeFlatVector<int128_t>({base + 250, base + 175}, decimalType),
      makeFlatVector<int64_t>({1, 2}),
      makeFlatVector<int128_t>({base + 250, base - 150}, decimalType),
  });

  const auto single = PlanBuilder()
                          .values({input})
                          .singleAggregation({"c2"}, aggregates)
                          .planNode();
  AssertQueryBuilder(single).maxDrivers(1).assertResults(expected);

  const auto partialToFinal = PlanBuilder()
                                  .values({input})
                                  .partialAggregation({"c2"}, aggregates)
                                  .finalAggregation()
                                  .planNode();
  AssertQueryBuilder(partialToFinal).maxDrivers(1).assertResults(expected);
}

TEST_F(AggBasic, partialToFinalWithSpill) {
  constexpr vector_size_t kRowsPerBatch = 8;
  constexpr int32_t kNumBatches = 4;

  const auto inputType =
      ROW({"id", "name", "info", "age", "score"},
          {BIGINT(), VARCHAR(), VARCHAR(), BIGINT(), DOUBLE()});
  std::vector<RowVectorPtr> batches;
  batches.reserve(kNumBatches);
  for (int32_t batch = 0; batch < kNumBatches; ++batch) {
    batches.push_back(makeRowVector(
        inputType->names(),
        {makeFlatVector<int64_t>(
             kRowsPerBatch, [](auto row) { return row % 4; }),
         makeFlatVector<std::string>(
             kRowsPerBatch,
             [](auto row) { return row < 4 ? "primary" : "secondary"; }),
         makeFlatVector<std::string>(
             kRowsPerBatch,
             [batch](auto row) {
               return fmt::format("info_{:02}", batch * kRowsPerBatch + row);
             }),
         makeFlatVector<int64_t>(
             kRowsPerBatch,
             [batch](auto row) { return 10 + batch * kRowsPerBatch + row; }),
         makeFlatVector<double>(kRowsPerBatch, [batch](auto row) {
           return 0.5 + batch * kRowsPerBatch + row;
         })}));
  }
  createDuckDbTable(batches);

  const auto values =
      std::make_shared<core::ValuesNode>("values", batches, false);
  const std::vector<core::FieldAccessTypedExprPtr> groupingKeys = {
      std::make_shared<core::FieldAccessTypedExpr>(BIGINT(), "id"),
      std::make_shared<core::FieldAccessTypedExpr>(VARCHAR(), "name")};

  const std::vector<core::AggregationNode::Aggregate> partialAggregates = {
      {std::make_shared<core::CallTypedExpr>(
           VARCHAR(),
           std::vector<core::TypedExprPtr>{
               std::make_shared<core::FieldAccessTypedExpr>(VARCHAR(), "info")},
           "max"),
       {VARCHAR()},
       nullptr,
       {},
       {}},
      {std::make_shared<core::CallTypedExpr>(
           ROW({DOUBLE(), BIGINT()}),
           std::vector<core::TypedExprPtr>{
               std::make_shared<core::FieldAccessTypedExpr>(BIGINT(), "age")},
           "avg"),
       {BIGINT()},
       nullptr,
       {},
       {}},
      {std::make_shared<core::CallTypedExpr>(
           DOUBLE(),
           std::vector<core::TypedExprPtr>{
               std::make_shared<core::FieldAccessTypedExpr>(DOUBLE(), "score")},
           "sum"),
       {DOUBLE()},
       nullptr,
       {},
       {}}};
  const auto partial = std::make_shared<core::AggregationNode>(
      "partial",
      core::AggregationNode::Step::kPartial,
      groupingKeys,
      std::vector<core::FieldAccessTypedExprPtr>{},
      std::vector<std::string>{"max_info", "avg_age", "sum_score"},
      partialAggregates,
      false,
      values);

  const std::vector<core::AggregationNode::Aggregate> finalAggregates = {
      {std::make_shared<core::CallTypedExpr>(
           VARCHAR(),
           std::vector<core::TypedExprPtr>{
               std::make_shared<core::FieldAccessTypedExpr>(
                   VARCHAR(), "max_info")},
           "max"),
       {VARCHAR()},
       nullptr,
       {},
       {}},
      {std::make_shared<core::CallTypedExpr>(
           DOUBLE(),
           std::vector<core::TypedExprPtr>{
               std::make_shared<core::FieldAccessTypedExpr>(
                   ROW({DOUBLE(), BIGINT()}), "avg_age")},
           "avg"),
       {BIGINT()},
       nullptr,
       {},
       {}},
      {std::make_shared<core::CallTypedExpr>(
           DOUBLE(),
           std::vector<core::TypedExprPtr>{
               std::make_shared<core::FieldAccessTypedExpr>(
                   DOUBLE(), "sum_score")},
           "sum"),
       {DOUBLE()},
       nullptr,
       {},
       {}}};
  const auto plan = std::make_shared<core::AggregationNode>(
      "final",
      core::AggregationNode::Step::kFinal,
      groupingKeys,
      std::vector<core::FieldAccessTypedExprPtr>{},
      std::vector<std::string>{"max_info", "avg_age", "sum_score"},
      finalAggregates,
      false,
      partial);

  const auto spillDirectory = TempDirectoryPath::create();
  auto task =
      AssertQueryBuilder(plan, duckDbQueryRunner_)
          .spillDirectory(spillDirectory->path)
          .config(core::QueryConfig::kSpillEnabled, true)
          .config(core::QueryConfig::kAggregationSpillEnabled, true)
          .config(core::QueryConfig::kTestingSpillPct, "100")
          .config(core::QueryConfig::kPartialAggregationSpillMaxPct, "100")
          .config(
              core::QueryConfig::kAbandonPartialAggregationMinFinalPct, "100")
          .config(core::QueryConfig::kAbandonPartialAggregationMinPct, "100")
          .config(core::QueryConfig::kAbandonPartialAggregationMinRows, "1")
          .assertResults(
              "SELECT id, name, max(info), avg(age), sum(score) "
              "FROM tmp GROUP BY id, name");

  const auto planStats = exec::toPlanStats(task->taskStats());
  const auto& partialStats = planStats.at(partial->id());
  EXPECT_GT(partialStats.spilledRows, 0);
  EXPECT_GT(partialStats.spilledBytes, 0);
  OperatorTestBase::deleteTaskAndCheckSpillDirectory(task);
}

TEST_F(AggBasic, partialToFinalWithSpill2) {
  constexpr int32_t kNumBatches = 8;
  constexpr vector_size_t kRowsPerBatch = 16;
  constexpr vector_size_t kNumGroups = 8;
  constexpr vector_size_t kOutputBatchRows = 2;

  std::vector<RowVectorPtr> batches;
  batches.reserve(kNumBatches);
  for (int32_t batch = 0; batch < kNumBatches; ++batch) {
    auto input = makeRowVector(
        {"id", "name", "age"},
        {makeFlatVector<int64_t>(
             kRowsPerBatch, [](auto row) { return row % 4; }),
         makeFlatVector<std::string>(
             kRowsPerBatch,
             [](auto row) {
               return row % 8 < 4 ? "primary_group_name"
                                  : "secondary_group_name";
             }),
         makeFlatVector<int64_t>(kRowsPerBatch, [batch](auto row) {
           return 10 + batch * kRowsPerBatch + row;
         })});
    // Vary non-null counts across spill runs to exercise avg state merging.
    input->childAt(2)->setNull(batch % kRowsPerBatch, true);
    batches.push_back(std::move(input));
  }
  createDuckDbTable(batches);

  const auto values =
      std::make_shared<core::ValuesNode>("values", batches, false);
  const std::vector<core::FieldAccessTypedExprPtr> groupingKeys = {
      std::make_shared<core::FieldAccessTypedExpr>(BIGINT(), "id"),
      std::make_shared<core::FieldAccessTypedExpr>(VARCHAR(), "name")};
  const TypePtr avgStateType = ROW({DOUBLE(), BIGINT()});
  const auto makeAggregates = [&](bool partial) {
    return std::vector<core::AggregationNode::Aggregate>{
        {std::make_shared<core::CallTypedExpr>(
             BIGINT(),
             std::vector<core::TypedExprPtr>{
                 std::make_shared<core::FieldAccessTypedExpr>(
                     BIGINT(), partial ? "age" : "sum_age")},
             "sum"),
         {BIGINT()},
         nullptr,
         {},
         {}},
        {std::make_shared<core::CallTypedExpr>(
             partial ? avgStateType : DOUBLE(),
             std::vector<core::TypedExprPtr>{
                 std::make_shared<core::FieldAccessTypedExpr>(
                     partial ? BIGINT() : avgStateType,
                     partial ? "age" : "avg_age")},
             "avg"),
         {BIGINT()},
         nullptr,
         {},
         {}}};
  };
  const auto partial = std::make_shared<core::AggregationNode>(
      "partial",
      core::AggregationNode::Step::kPartial,
      groupingKeys,
      std::vector<core::FieldAccessTypedExprPtr>{},
      std::vector<std::string>{"sum_age", "avg_age"},
      makeAggregates(true),
      false,
      values);
  const auto final = std::make_shared<core::AggregationNode>(
      "final",
      core::AggregationNode::Step::kFinal,
      groupingKeys,
      std::vector<core::FieldAccessTypedExprPtr>{},
      std::vector<std::string>{"sum_age", "avg_age"},
      makeAggregates(false),
      false,
      partial);

  const auto spillDirectory = TempDirectoryPath::create();
  auto task =
      AssertQueryBuilder(final, duckDbQueryRunner_)
          .maxDrivers(1)
          .spillDirectory(spillDirectory->path)
          .config(core::QueryConfig::kSpillEnabled, true)
          .config(core::QueryConfig::kAggregationSpillEnabled, true)
          .config(core::QueryConfig::kTestingSpillPct, "100")
          .config(core::QueryConfig::kPreferPartialAggregationSpill, true)
          // Produce multiple partial output batches so final spills during
          // input processing and continues accepting input after spilling.
          .config(core::QueryConfig::kPreferredOutputBatchRows, "2")
          .config(core::QueryConfig::kMaxOutputBatchRows, "2")
          .assertResults(
              "SELECT id, name, sum(age), avg(age) "
              "FROM tmp GROUP BY id, name");

  const auto planStats = toPlanStats(task->taskStats());
  const auto& partialStats = planStats.at(partial->id());
  const auto& finalStats = planStats.at(final->id());
  EXPECT_EQ(partialStats.inputVectors, kNumBatches);
  EXPECT_EQ(partialStats.inputRows, kNumBatches * kRowsPerBatch);
  EXPECT_EQ(partialStats.outputRows, kNumGroups);
  EXPECT_EQ(finalStats.inputRows, kNumGroups);
  EXPECT_EQ(finalStats.inputVectors, kNumGroups / kOutputBatchRows);
  EXPECT_EQ(finalStats.outputRows, kNumGroups);
  for (const auto& id : {partial->id(), final->id()}) {
    SCOPED_TRACE(id);
    const auto& stats = planStats.at(id);
    EXPECT_GT(stats.spilledRows, 0);
    EXPECT_GT(stats.spilledBytes, 0);
    EXPECT_GT(stats.customStats.at("spillRuns").sum, 1);
  }
  OperatorTestBase::deleteTaskAndCheckSpillDirectory(task);
}

} // namespace
} // namespace bytedance::bolt::exec::test
