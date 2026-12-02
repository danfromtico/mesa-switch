/* SPDX-License-Identifier: MIT */
#pragma once
#include "tgd3d_sampler.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace tgd3d::legacy9 {

constexpr bool sampler_address_valid(uint32_t value) { return value >= 1 && value <= 5; }
constexpr bool sampler_filter_valid(uint32_t value, bool mip) {
   return mip ? value <= 2 : value >= 1 && value <= 3;
}
inline float sampler_float(uint32_t bits) {
   float value;
   static_assert(sizeof(value) == sizeof(bits));
   std::memcpy(&value, &bits, sizeof(value));
   return value;
}
inline bool sampler_bias_valid(uint32_t bits) { return std::isfinite(sampler_float(bits)); }

struct SamplerDescription {
   uint32_t filter = 0, addressU = 1, addressV = 1, addressW = 1, maxAnisotropy = 1;
   float bias = 0, minLOD = 0, maxLOD = 0;
   std::array<float, 4> border{};
   bool operator==(const SamplerDescription &other) const {
      return filter == other.filter && addressU == other.addressU && addressV == other.addressV &&
             addressW == other.addressW && maxAnisotropy == other.maxAnisotropy && bias == other.bias &&
             minLOD == other.minLOD && maxLOD == other.maxLOD && border == other.border;
   }
   bool operator!=(const SamplerDescription &other) const { return !(*this == other); }
};

struct SamplerParameters {
   uint32_t addressU = 1, addressV = 1, addressW = 1;
   uint32_t minFilter = 1, magFilter = 1, mipFilter = 0;
   uint32_t maxMip = 0, maxAnisotropy = 1, lodBias = 0, borderColor = 0;
   bool srgb = false;

   // Only effective sampler state is a cache key. Keep raw inactive values so
   // changing a later filter/address mode still materializes the stored state.
   SamplerDescription description(uint32_t anisotropyLimit, float biasLimit, bool nonSeamlessCubes = false) const {
      SamplerDescription d;
      d.addressU = addressU;
      d.addressV = addressV;
      d.addressW = addressW;
      d.filter = (minFilter >= 2 ? 0x10 : 0) | (magFilter >= 2 ? 4 : 0) | (mipFilter == 2 ? 1 : 0);
      if (nonSeamlessCubes) d.filter |= sampler_non_seamless_cube_bit;
      if (minFilter == 3 || magFilter == 3) {
         d.filter |= sampler_independent_filter_bit | 0x40;
         d.maxAnisotropy = std::max(1u, std::min(maxAnisotropy, anisotropyLimit));
      }
      d.bias = std::clamp(sampler_float(lodBias), -biasLimit, biasLimit);
      // MAXMIPLEVEL only restricts an enabled mip chain. Retain the raw value
      // for a later filter change, but NONE always samples the base view level.
      d.minLOD = mipFilter ? float(maxMip) : 0.0f;
      d.maxLOD = mipFilter ? std::numeric_limits<float>::max() : 0.0f;
      if (addressU == 4 || addressV == 4 || addressW == 4)
         d.border = {float((borderColor >> 16) & 255) / 255, float((borderColor >> 8) & 255) / 255,
                     float(borderColor & 255) / 255, float(borderColor >> 24) / 255};
      return d;
   }
};

} // namespace tgd3d::legacy9
