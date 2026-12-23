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

#include "bolt/tuple/TupleSegment.h"

namespace bytedance::bolt::tuple {

struct TuplesFileFooter {
  std::shared_ptr<const TupleMetadata> metadata;
  std::vector<uint64_t> rowBlockOffsets;
  std::vector<uint64_t> heapBlockOffsets;
  std::vector<TupleChunk> chunks;
  // The on-disk encoding omits baseHeapPtr. It is zero until relocation.
  std::vector<TupleChunkPart> parts;
};

// Seekable, versioned format for processes using the same Bolt scalar ABI.
class TuplesFile {
 public:
  static void write(const std::string& path, const TupleSegment& segment);

  static std::unique_ptr<TupleSegment> read(
      const std::string& path,
      std::shared_ptr<memory::bm::BufferManager> manager,
      TupleBlockSizes sizes = {});
};

} // namespace bytedance::bolt::tuple
