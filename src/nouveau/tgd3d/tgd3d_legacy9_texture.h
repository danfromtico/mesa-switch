/* SPDX-License-Identifier: MIT */
#pragma once
#include <cstdint>

namespace tgd3d::legacy9 {

constexpr uint32_t texture_max_levels = 32;
constexpr uint32_t texture_cube_faces = 6;

constexpr uint32_t texture_subresource_count(uint32_t levels, bool cube) {
   return levels && levels <= texture_max_levels ? levels * (cube ? texture_cube_faces : 1) : 0;
}

// DDI subresources are face-major: face * MipLevels + mip, matching the common
// image array. Validate before allocation, multiplication or mip shifts.
constexpr bool texture_shape_valid(uint32_t width, uint32_t height, uint32_t levels,
                                  uint32_t count, bool cube, uint32_t limit, uint32_t depth = 1) {
   if (!width || !height || !depth || width > limit || height > limit || depth > limit || width > UINT32_MAX / 4 ||
       height > INT32_MAX || depth > INT32_MAX || (cube && (width != height || depth != 1)) || !levels)
      return false;
   uint32_t maximum = 1, size = width > height ? width : height;
   if (depth > size) size = depth;
   for (; size > 1; size >>= 1)
      ++maximum;
   return levels <= maximum && count == texture_subresource_count(levels, cube);
}

// Last addressed texel, not optional row/slice tail padding. Division avoids
// overflow even for malformed huge extents; addressMax also models x86 on host.
constexpr bool texture_memory_valid(uint32_t rowBytes, uint32_t rows, uint32_t slices,
                                    uint32_t rowPitch, uint32_t slicePitch,
                                    uint64_t address, uint64_t addressMax) {
   if (!rowBytes || !rows || !slices || rowPitch < rowBytes || !address || address > addressMax)
      return false;
   const uint64_t rowSpan = uint64_t(rows - 1) * rowPitch + rowBytes;
   if (slices > 1 && slicePitch < rowSpan) return false;
   const uint64_t lastRow = rowSpan - 1, remaining = addressMax - address;
   return lastRow <= remaining && (slices == 1 || slicePitch <= (remaining - lastRow) / (slices - 1));
}

} // namespace tgd3d::legacy9
