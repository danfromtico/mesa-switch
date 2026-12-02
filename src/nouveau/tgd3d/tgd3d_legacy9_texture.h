/* SPDX-License-Identifier: MIT */
#pragma once
#include <cstdint>

namespace tgd3d::legacy9 {

constexpr uint32_t texture_max_levels = 32;
constexpr uint32_t texture_cube_faces = 6;

constexpr uint32_t texture_blocks(uint32_t texels, uint32_t block) {
   return texels / block + (texels % block != 0);
}

// Sub-block mip tails still occupy a whole encoded block. Individual updates
// may end at that logical edge, but their origin must remain block aligned.
constexpr bool texture_region_valid(uint32_t left, uint32_t top, uint32_t right, uint32_t bottom,
                                    uint32_t width, uint32_t height, uint32_t block) {
   return left < right && top < bottom && right <= width && bottom <= height &&
      !(left % block) && !(top % block) &&
      (!(right % block) || right == width) && (!(bottom % block) || bottom == height);
}

// Dirty mip regions can expand to encoded-block boundaries. Keep source and
// destination texel correspondence; an unrepresentable translated sub-block
// copy must not silently copy differently positioned compressed texels.
constexpr bool texture_align_copy(uint32_t sourceWidth, uint32_t sourceHeight,
                                  uint32_t destWidth, uint32_t destHeight, uint32_t block,
                                  uint32_t &sx, uint32_t &sy, uint32_t &dx, uint32_t &dy,
                                  uint32_t &width, uint32_t &height) {
   if (!width || !height || sx >= sourceWidth || sy >= sourceHeight || dx >= destWidth || dy >= destHeight ||
       width > sourceWidth - sx || width > destWidth - dx || height > sourceHeight - sy || height > destHeight - dy)
      return false;
   if (block == 1) return true;
   const uint32_t left = sx % block, top = sy % block;
   if (dx % block != left || dy % block != top) return false;
   sx -= left; dx -= left; sy -= top; dy -= top;
   const uint64_t wide = uint64_t(texture_blocks(width + left, block)) * block;
   const uint64_t high = uint64_t(texture_blocks(height + top, block)) * block;
   const uint32_t roomX = sourceWidth - sx < destWidth - dx ? sourceWidth - sx : destWidth - dx;
   const uint32_t roomY = sourceHeight - sy < destHeight - dy ? sourceHeight - sy : destHeight - dy;
   width = wide < roomX ? uint32_t(wide) : roomX;
   height = high < roomY ? uint32_t(high) : roomY;
   return texture_region_valid(sx, sy, sx + width, sy + height, sourceWidth, sourceHeight, block) &&
      texture_region_valid(dx, dy, dx + width, dy + height, destWidth, destHeight, block);
}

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
