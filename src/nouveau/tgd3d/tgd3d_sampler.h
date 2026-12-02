/* SPDX-License-Identifier: MIT */
#pragma once
#include <cstdint>

namespace tgd3d {

// Private legacy9 -> common sampler callback flag, not a public D3D10/11 Filter
// enumerant. D3D9 has independent min/mag/mip filters even with anisotropy; the
// public D3D10/11 anisotropic enum instead implies all three linear filters.
constexpr uint32_t sampler_independent_filter_bit = 0x40000000u;
// D3D9 filters within a cube face. Keep the public D3D10/11 seamless default.
constexpr uint32_t sampler_non_seamless_cube_bit = 0x20000000u;

struct SamplerFilter {
   bool minLinear, magLinear, mipLinear, anisotropic, comparison;
};

constexpr SamplerFilter sampler_filter(uint32_t filter) {
   const bool anisotropic = (filter & 0x40) != 0;
   const bool forceLinear = anisotropic && !(filter & sampler_independent_filter_bit);
   return {forceLinear || (filter & 0x10), forceLinear || (filter & 4), forceLinear || (filter & 1),
           anisotropic, (filter & 0x80) != 0};
}

} // namespace tgd3d
