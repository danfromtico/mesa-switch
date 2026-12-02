/* SPDX-License-Identifier: MIT */
#pragma once
#include <cstdint>

namespace tgd3d::legacy9 {

// Vulkan sample-count bits equal their sample counts. The common image path
// supports 2/4/8 samples; D3D9 NONMASKABLE quality indices enumerate those modes.
constexpr uint32_t multisample_counts = 2u | 4u | 8u;

constexpr uint32_t multisample_quality_levels(uint32_t available, uint32_t type) {
   if (type == 0) return available & 1u;
   if (type == 1) {
      uint32_t levels = 0;
      for (uint32_t count = 2; count <= 8; count *= 2)
         if (available & count) ++levels;
      return levels;
   }
   return (type == 2 || type == 4 || type == 8) && (available & type) ? 1u : 0u;
}

constexpr uint32_t multisample_count(uint32_t available, uint32_t type, uint32_t quality) {
   if (quality >= multisample_quality_levels(available, type)) return 0;
   if (type == 0) return 1;
   if (type != 1) return type;
   for (uint32_t count = 2; count <= 8; count *= 2)
      if ((available & count) && quality-- == 0) return count;
   return 0;
}

constexpr uint32_t multisample_type_mask(uint32_t available) {
   // FORMATOP uses bit (type-1); bit zero denotes NONMASKABLE, not NONE.
   uint32_t mask = (available & multisample_counts) ? 1u : 0u;
   for (uint32_t count = 2; count <= 8; count *= 2)
      if (available & count) mask |= 1u << (count - 1);
   return mask;
}

} // namespace tgd3d::legacy9
