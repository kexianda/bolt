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

#include "bolt/tuple/TupleSegment.h"

#include "bolt/common/memory/Memory.h"
#include "bolt/common/memory/bm/file/tests/FileSegmentAllocatorTestUtil.h"
#include "bolt/exec/tests/utils/TempDirectoryPath.h"
#include "bolt/vector/tests/utils/VectorTestBase.h"

#include <folly/init/Init.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace bytedance::bolt::tuple {
namespace {
using Clock = std::chrono::steady_clock;

struct Workload {
  const char* name;
  int fixed;
  int strings;
  int length;
  int rows;
  int batches;
  bool nullable{false};
  int lastStringLength{0};
};

class AppendBenchmark : public test::VectorTestBase {
 public:
  void run() {
    exec::test::TempDirectoryPath dir;
    auto root = memory::memoryManager()->addRootPool(
        "tuple-benchmark", 256 << 20, memory::MemoryReclaimer::create());
    memory::bm::BufferManagerConfig config;
    config.poolName = root->name();
    config.spillStoreConfig.fileAllocatorConfig =
        memory::bm::test::ValidConfigWithDirectory(dir.path);
    auto manager = memory::bm::BufferManager::Create(*root, std::move(config));
    constexpr Workload cases[] = {
        {"fixed8", 8, 0, 0, 2048, 128},
        {"fixed64", 64, 0, 0, 2048, 24},
        {"inline8B", 8, 4, 8, 2048, 64},
        {"string32B", 8, 4, 32, 2048, 48},
        {"nullable32B", 8, 4, 32, 2048, 48, true},
        {"string256B", 8, 4, 256, 2048, 12},
        {"wide32B", 48, 16, 32, 2048, 12},
        {"varchar256x32B", 0, 256, 32, 2048, 4},
        {"oversized", 0, 3, 256 << 10, 4, 4, false, 1 << 20}};
    printf(
        "case,input,firstA_us,firstB_us,A_ns_per_row,B_ns_per_row,A_over_B\n");
    for (const auto& w : cases) {
      std::vector<RowVectorPtr> inputs;
      for (int i = 0; i < w.batches; ++i) {
        inputs.push_back(makeInput(w, i));
      }
      const auto& input = inputs.front();
      auto meta = std::make_shared<TupleMetadata>(asRowType(input->type()));
      auto measure = [&](TupleWriteMode mode, bool first, bool rotate = false) {
        TupleSegment segment(manager, meta, {}, mode);
        if (!first) {
          segment.append(*input);
        }
        const auto batches = first ? 1 : w.batches;
        const auto start = Clock::now();
        for (int i = 0; i < batches; ++i) {
          segment.append(*inputs[rotate ? i : 0]);
        }
        const auto elapsed =
            std::chrono::duration<double, std::nano>(Clock::now() - start)
                .count();
        if (first) {
          test::assertEqualVectors(input, segment.readChunk(0, pool()));
          return elapsed / 1000;
        }
        BOLT_CHECK_EQ(segment.chunks().size(), batches + 1);
        return elapsed / (batches * w.rows);
      };
      const auto firstA = measure(TupleWriteMode::kRow, true);
      const auto firstB = measure(TupleWriteMode::kColumn, true);
      for (bool rotate : {false, true}) {
        std::array<double, 11> a, b;
        for (size_t i = 0; i < a.size(); ++i) {
          for (bool row : {bool(i % 2), !bool(i % 2)}) {
            (row ? a : b)[i] = measure(
                row ? TupleWriteMode::kRow : TupleWriteMode::kColumn,
                false,
                rotate);
          }
        }
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        const auto mid = a.size() / 2;
        printf(
            "%s,%s,%.1f,%.1f,%.2f,%.2f,%.3f\n",
            w.name,
            rotate ? "rotate" : "repeat",
            firstA,
            firstB,
            a[mid],
            b[mid],
            a[mid] / b[mid]);
      }
    }
  }

 private:
  RowVectorPtr makeInput(const Workload& w, int seed) {
    std::vector<VectorPtr> columns;
    for (int c = 0; c < w.fixed; ++c) {
      if (c % 2) {
        columns.push_back(makeFlatVector<double>(
            w.rows, [=](auto i) { return i * 0.25 + c + seed; }));
      } else {
        columns.push_back(makeFlatVector<int64_t>(
            w.rows, [=](auto i) { return i + c + seed; }));
      }
    }
    for (int c = 0; c < w.strings; ++c) {
      const auto size = w.lastStringLength && c == w.strings - 1
          ? w.lastStringLength
          : w.length;
      auto value = [=](auto i) {
        return std::string(size, 'a' + (i + c + seed) % 26);
      };
      if (w.nullable) {
        columns.push_back(makeFlatVector<std::string>(
            w.rows, value, [=](auto i) { return (i + c) % 4 == 0; }));
      } else {
        columns.push_back(makeFlatVector<std::string>(w.rows, value));
      }
    }
    return makeRowVector(columns);
  }
};
} // namespace
} // namespace bytedance::bolt::tuple

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  bytedance::bolt::memory::MemoryManager::initialize({});
  bytedance::bolt::tuple::AppendBenchmark().run();
}
