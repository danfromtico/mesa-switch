/* SPDX-License-Identifier: MIT */
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace tgd3d::legacy9 {
enum class ClipUpdate { Invalid, Unchanged, Changed };
struct ClipParameters {
   static constexpr uint32_t count=6;
   std::array<std::array<float,4>,count> planes{};
   uint32_t mask=0;
   uint64_t version=1;

   ClipUpdate set(uint32_t index,const float *value) {
      if(index>=count || !value)return ClipUpdate::Invalid;
      for(uint32_t i=0;i<4;++i)if(!std::isfinite(value[i]))return ClipUpdate::Invalid;
      if(!std::memcmp(planes[index].data(),value,16))return ClipUpdate::Unchanged;
      std::memcpy(planes[index].data(),value,16);++version;return ClipUpdate::Changed;
   }
   ClipUpdate enable(uint32_t value) {
      if(value & ~((1u<<count)-1))return ClipUpdate::Invalid;
      if(mask==value)return ClipUpdate::Unchanged;
      mask=value;++version;return ClipUpdate::Changed;
   }
   std::array<uint32_t,1+4*count> words() const {
      // The existing compiler consumes a dense plane count followed by
      // float4 equations. Pack the enabled API indices in ascending order.
      std::array<uint32_t,1+4*count> result{};
      for(uint32_t i=0;i<count;++i)if(mask & (1u<<i)) {
         std::memcpy(result.data()+1+4*result[0],planes[i].data(),16);++result[0];
      }
      return result;
   }
};
} // namespace tgd3d::legacy9
