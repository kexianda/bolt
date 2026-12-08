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

#include <algorithm>
#include <chrono>
#include <numeric>
#include <random>

#include <folly/init/Init.h>

#include "bolt/core/QueryConfig.h"
#include "bolt/exec/tests/utils/Cursor.h"
#include "bolt/exec/tests/utils/PlanBuilder.h"
#include "bolt/functions/prestosql/aggregates/RegisterAggregateFunctions.h"
#include "bolt/parse/TypeResolver.h"
#include "bolt/vector/tests/utils/VectorTestBase.h"

using namespace bytedance::bolt;
using namespace bytedance::bolt::exec;
using namespace bytedance::bolt::exec::test;
using namespace bytedance::bolt::test;

DEFINE_int32(
    bolt_benchmark_wide_agg_groups,
    33'500,
    "Groups, each with ten input rows");
DEFINE_int32(
    bolt_benchmark_wide_agg_rounds,
    4,
    "Measured runs per layout, after warmup");

namespace {
constexpr int32_t kKeys = 4;
constexpr int32_t kSums = 1'000;
constexpr int32_t kAvgs = 1'000;
constexpr int32_t kColumns = kKeys + kSums + kAvgs;
constexpr int32_t kRepeats = 10;
constexpr int32_t kBatchSize = 4'096;

class WideAggregation : public VectorTestBase {
 public:
  explicit WideAggregation(int32_t groups) : groups_(groups) {
    const int32_t rows = groups * kRepeats;
    std::vector<std::string> names;
    for (int i = 0; i < kKeys; ++i) {
      names.push_back(fmt::format("k{}", i + 1));
    }
    const auto keys = names;
    std::vector<std::string> aggregates;
    for (int i = 0; i < kSums + kAvgs; ++i) {
      names.push_back(fmt::format("f{}", i + 1));
      aggregates.push_back(
          fmt::format("{}({})", i < kSums ? "sum" : "avg", names.back()));
    }

    // Shuffle unique input IDs once. Consecutive IDs before the shuffle
    // describe ten observations of the same four-part group key.
    std::vector<int32_t> ids(rows);
    std::iota(ids.begin(), ids.end(), 0);
    std::mt19937 rng(42);
    std::shuffle(ids.begin(), ids.end(), rng);
    std::vector<RowVectorPtr> batches;
    for (int64_t start = 0; start < rows; start += kBatchSize) {
      const auto size = std::min<int64_t>(kBatchSize, rows - start);
      std::vector<VectorPtr> columns;
      columns.reserve(kColumns);
      for (int key = 0; key < kKeys; ++key) {
        columns.push_back(makeFlatVector<int64_t>(size, [&](auto row) {
          const auto shifted = (ids[start + row] / kRepeats) >> (4 * key);
          return key == kKeys - 1 ? shifted : shifted & 15;
        }));
      }
      for (int field = 0; field < kSums + kAvgs; ++field) {
        columns.push_back(makeFlatVector<int64_t>(size, [&](auto row) {
          const auto id = ids[start + row];
          return int64_t(id / kRepeats) + field + id % kRepeats;
        }));
      }
      batches.push_back(makeRowVector(names, columns));
    }
    plan_ = PlanBuilder()
                .values(batches)
                .singleAggregation(keys, aggregates)
                .planNode();
  }

  double run(bool grouped) const {
    CursorParameters params;
    params.planNode = plan_;
    params.serialExecution = true;
    params.queryCtx = core::QueryCtx::create(
        nullptr,
        core::QueryConfig(
            {{core::QueryConfig::kUseNewRowContainerLayout,
              grouped ? "true" : "false"}}));
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto cursor = TaskCursor::create(params);
    // Output vectors borrow their memory pool from the cursor.
    std::vector<RowVectorPtr> output;
    while (cursor->moveNext()) {
      output.push_back(cursor->current());
    }
    const auto seconds =
        std::chrono::duration<double>(Clock::now() - start).count();
    verify(output);
    return seconds;
  }

 private:
  void verify(const std::vector<RowVectorPtr>& output) const {
    std::vector<bool> seen(groups_);
    int32_t count = 0;
    for (const auto& batch : output) {
      BOLT_CHECK_EQ(batch->childrenSize(), kColumns);
      std::vector<int64_t> groups(batch->size(), 0);
      for (int key = 0; key < kKeys; ++key) {
        DecodedVector values(*batch->childAt(key));
        for (int row = 0; row < batch->size(); ++row) {
          BOLT_CHECK(!values.isNullAt(row));
          groups[row] += values.valueAt<int64_t>(row) << (4 * key);
        }
      }
      for (auto group : groups) {
        BOLT_CHECK_GE(group, 0);
        BOLT_CHECK_LT(group, groups_);
        BOLT_CHECK(!seen[group]);
        seen[group] = true;
      }
      for (int field = 0; field < kSums + kAvgs; ++field) {
        DecodedVector values(*batch->childAt(kKeys + field));
        for (int row = 0; row < batch->size(); ++row) {
          BOLT_CHECK(!values.isNullAt(row));
          const auto sum =
              (groups[row] + field) * kRepeats + kRepeats * (kRepeats - 1) / 2;
          if (field < kSums) {
            BOLT_CHECK_EQ(values.valueAt<int64_t>(row), sum);
          } else {
            BOLT_CHECK_EQ(values.valueAt<double>(row), double(sum) / kRepeats);
          }
        }
      }
      count += batch->size();
    }
    BOLT_CHECK_EQ(count, groups_);
  }

  const int32_t groups_;
  core::PlanNodePtr plan_;
};

double median(std::vector<double> times) {
  std::sort(times.begin(), times.end());
  return (times[(times.size() - 1) / 2] + times[times.size() / 2]) / 2;
}
} // namespace

int main(int argc, char** argv) {
  folly::init(&argc, &argv);
  const auto groups = FLAGS_bolt_benchmark_wide_agg_groups;
  const auto rounds = FLAGS_bolt_benchmark_wide_agg_rounds;
  BOLT_CHECK_GT(groups, 0);
  BOLT_CHECK_LE(groups, std::numeric_limits<int32_t>::max() / kRepeats);
  BOLT_CHECK_GT(rounds, 0);
  memory::MemoryManager::initialize({});
  aggregate::prestosql::registerAllAggregateFunctions();
  parse::registerTypeResolver();

  const auto rows = groups * kRepeats;
  fmt::print(
      "rows={} groups={} columns={} input_bytes={} drivers=1\n",
      rows,
      groups,
      kColumns,
      int64_t(rows) * kColumns * sizeof(int64_t));
  WideAggregation benchmark(groups);
  benchmark.run(false);
  benchmark.run(true);

  std::vector<double> legacy;
  std::vector<double> grouped;
  for (int round = 0; round < rounds; ++round) {
    for (bool useGrouped : {bool(round % 2), !bool(round % 2)}) {
      const auto seconds = benchmark.run(useGrouped);
      (useGrouped ? grouped : legacy).push_back(seconds);
      fmt::print(
          "round={} layout={} seconds={:.6f}\n",
          round + 1,
          useGrouped ? "grouped" : "legacy",
          seconds);
    }
  }
  const auto oldTime = median(legacy);
  const auto newTime = median(grouped);
  fmt::print(
      "median_legacy_s={:.6f} median_grouped_s={:.6f} grouped_time_change={:+.2f}%\n",
      oldTime,
      newTime,
      100 * (newTime / oldTime - 1));
}
