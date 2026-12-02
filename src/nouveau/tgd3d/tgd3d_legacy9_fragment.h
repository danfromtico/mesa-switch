/* SPDX-License-Identifier: MIT */
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace tgd3d::legacy9 {

enum class FragmentUpdate { Unhandled, Invalid, Unchanged, Changed };

// D3D9 render-state numbers and the pinned compiler's existing private CBV ABI.
// Stored values survive disable/enable; only effective GPU state is uploaded.
struct FragmentParameters {
   bool alphaEnabled = false, fogEnabled = false;
   uint32_t alphaFunction = 8, alphaReference = 0, fogMode = 0, fogColor = 0;
   float fogStart = 0, fogEnd = 1, fogDensity = 1;
   uint64_t alphaVersion = 1, fogVersion = 1;

   static uint32_t bits(float value) {
      uint32_t result; std::memcpy(&result, &value, sizeof(result)); return result;
   }

   FragmentUpdate update(uint32_t state, uint32_t value) {
      bool *boolean = nullptr;
      uint32_t *integer = nullptr;
      float *number = nullptr;
      bool alpha = false;
      switch (state) {
      case 15: boolean = &alphaEnabled; alpha = true; break;
      case 24: integer = &alphaReference; value &= 255; alpha = true; break;
      case 25:
         if (value < 1 || value > 8) return FragmentUpdate::Invalid;
         integer = &alphaFunction; alpha = true; break;
      case 28: boolean = &fogEnabled; break;
      case 34: integer = &fogColor; value &= 0xffffff; break; // Fog never changes alpha.
      case 35:
         if (value > 3) return FragmentUpdate::Invalid;
         integer = &fogMode; break;
      case 36: number = &fogStart; break;
      case 37: number = &fogEnd; break;
      case 38: number = &fogDensity; break;
      default: return FragmentUpdate::Unhandled;
      }
      if (number) {
         float f; std::memcpy(&f, &value, sizeof(f));
         if (!std::isfinite(f)) return FragmentUpdate::Invalid;
         if (*number == f) return FragmentUpdate::Unchanged;
         *number = f;
      } else if (integer) {
         if (*integer == value) return FragmentUpdate::Unchanged;
         *integer = value;
      } else {
         if (*boolean == bool(value)) return FragmentUpdate::Unchanged;
         *boolean = value != 0;
      }
      ++(alpha ? alphaVersion : fogVersion);
      return FragmentUpdate::Changed;
   }

   std::array<uint32_t, 3> alpha_words() const {
      // Precision is extra bits beyond eight: 0 selects an 8-bit UNORM compare.
      return {alphaEnabled ? alphaFunction - 1 : 7u, 0u, alphaEnabled ? alphaReference : 0u};
   }

   std::array<uint32_t, 9> fog_words() const {
      if (!fogEnabled) return {};
      return {1u, 1u, fogMode, // Enable, use-Z, NONE/EXP/EXP2/LINEAR.
         bits(float((fogColor >> 16) & 255) / 255.f),
         bits(float((fogColor >> 8) & 255) / 255.f), bits(float(fogColor & 255) / 255.f),
         bits(1.f / (fogEnd - fogStart)), bits(fogEnd), bits(fogDensity)};
   }
};
} // namespace tgd3d::legacy9
