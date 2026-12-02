/* SPDX-License-Identifier: MIT */
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace tgd3d::legacy9 {
enum class PointUpdate { Unhandled, Invalid, Unchanged, Changed };
struct PointParameters {
   float size = 1, minimum = 1, maximum = 64;
   bool sprite = false, pointList = false;
   uint64_t version = 1;

   PointUpdate update(uint32_t state, uint32_t value) {
      if (state == 156) { // POINTSPRITEENABLE
         if (sprite == bool(value)) return PointUpdate::Unchanged;
         sprite = value != 0;
      } else {
         float *field = state == 154 ? &size : state == 155 ? &minimum : state == 166 ? &maximum : nullptr;
         if (!field) return PointUpdate::Unhandled;
         float f; std::memcpy(&f, &value, sizeof(f));
         if (!std::isfinite(f) || f < 0 || (state == 155 && f > maximum) || (state == 166 && f < minimum))
            return PointUpdate::Invalid;
         if (*field == f) return PointUpdate::Unchanged;
         *field = f;
      }
      ++version;
      return PointUpdate::Changed;
   }
   void topology(bool points) {
      if (pointList != points) { pointList = points; ++version; }
   }
   std::array<uint32_t,4> words(bool pixel, float deviceMaximum) const {
      if (pixel) return {sprite && pointList ? 1u : 0u, 0x3f800000, 0x3f800000, 0x3f800000};
      const float limit = std::max(1.f, deviceMaximum);
      const float upper = std::min(maximum, limit), lower = std::min(minimum, upper);
      std::array<uint32_t,4> result{};
      result[0] = pointList ? 1u : 0u; // ABI 3 VS flag enables zero-size point clipping.
      const float values[]{size,lower,upper};
      std::memcpy(result.data()+1, values, sizeof(values));
      return result;
   }
};
} // namespace tgd3d::legacy9
