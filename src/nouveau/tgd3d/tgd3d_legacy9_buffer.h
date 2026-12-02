/* SPDX-License-Identifier: MIT */
#pragma once
#include <cstdint>

namespace tgd3d::legacy9 {

// Callers validate writes against the CPU store before accumulating this range.
// Clear only after successful creation/upload; a failed GPU operation must retry.
struct BufferUploadState {
   uint32_t first = UINT32_MAX, end = 0;
   bool ready = false;
   bool dirty() const { return first < end; }
   void written(uint32_t offset, uint32_t bytes) {
      if (!bytes) return;
      if (offset < first) first = offset;
      if (offset + bytes > end) end = offset + bytes;
   }
   void clean() { first = UINT32_MAX; end = 0; }
};

// Preserve the existing prefix-copy path for large strides, byte-unaligned
// bindings or buffer sizes outside the signed DDI update-box domain.
constexpr bool resident_vertex_range(uint32_t bytes, uint32_t stride, uint64_t offset) {
   return bytes && bytes <= INT32_MAX && offset < bytes && !(offset & 3) &&
          stride <= 2048 && !(stride & 3);
}

} // namespace tgd3d::legacy9
