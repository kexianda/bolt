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

#include "bolt/type/StringView.h"

#include <folly/lang/Bits.h>

namespace bytedance::bolt::tuple::detail {

// Packed StringView stores length, prefix, then the pointer (or inline
// suffix). Never load a stale pointer as a live C++ pointer.
constexpr size_t kPointerOffset = sizeof(uint32_t) + StringView::kPrefixSize;
static_assert(kPointerOffset + sizeof(uintptr_t) == sizeof(StringView));

inline void relocateString(char* value, uintptr_t oldBase, uintptr_t newBase) {
  auto* slot = value + kPointerOffset;
  const auto address = folly::loadUnaligned<uintptr_t>(slot);
  folly::storeUnaligned(slot, newBase + (address - oldBase));
}

} // namespace bytedance::bolt::tuple::detail
