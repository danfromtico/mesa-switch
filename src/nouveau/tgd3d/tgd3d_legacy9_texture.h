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
                                  uint32_t count, bool cube, uint32_t limit) {
   if (!width || !height || width > limit || height > limit || width > UINT32_MAX / 4 ||
       height > INT32_MAX || (cube && width != height) || !levels)
      return false;
   uint32_t maximum = 1;
   for (uint32_t size = width > height ? width : height; size > 1; size >>= 1)
      ++maximum;
   return levels <= maximum && count == texture_subresource_count(levels, cube);
}

} // namespace tgd3d::legacy9
