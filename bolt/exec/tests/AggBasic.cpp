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

#include "bolt/common/file/FileSystems.h"
#include "bolt/exec/PlanNodeStats.h"
#include "bolt/exec/tests/utils/AssertQueryBuilder.h"
#include "bolt/exec/tests/utils/OperatorTestBase.h"
#include "bolt/exec/tests/utils/PlanBuilder.h"
#include "bolt/exec/tests/utils/TempDirectoryPath.h"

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

} // namespace
} // namespace bytedance::bolt::exec::test
