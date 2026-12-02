/* SPDX-License-Identifier: MIT
 * Execute the production D3D9 blend translator, not a second implementation.
 * The native build uses the installed MinGW d3d9types.h with scalar Windows
 * type substitutes only; the Windows suite uses its normal SDK headers.
 */
#include <cstdint>
#ifdef _WIN32
#include <windows.h>
#else
using BYTE = uint8_t;
using WORD = uint16_t;
using DWORD = uint32_t;
using UINT = uint32_t;
using UINT64 = uint64_t;
using LONG = int32_t;
using INT = int32_t;
using WINBOOL = int32_t;
using HWND = void *;
struct LARGE_INTEGER { int64_t QuadPart; };
struct GUID { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; };
#define __MSABI_LONG(x) x
#define DUMMYSTRUCTNAME
#define DUMMYUNIONNAME
#endif
#include "tgd3d_legacy9_blend.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
using namespace tgd3d::legacy9;
uint32_t checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)
using Color = std::array<float, 4>;

float d3d_factor(uint32_t f, unsigned c, const Color &s, const Color &d, const Color &k)
{
   switch (f) {
   case D3DBLEND_ZERO: return 0;
   case D3DBLEND_ONE: return 1;
   case D3DBLEND_SRCCOLOR: return s[c];
   case D3DBLEND_INVSRCCOLOR: return 1 - s[c];
   case D3DBLEND_SRCALPHA: return s[3];
   case D3DBLEND_INVSRCALPHA: return 1 - s[3];
   case D3DBLEND_DESTALPHA: return d[3];
   case D3DBLEND_INVDESTALPHA: return 1 - d[3];
   case D3DBLEND_DESTCOLOR: return d[c];
   case D3DBLEND_INVDESTCOLOR: return 1 - d[c];
   case D3DBLEND_SRCALPHASAT: return c == 3 ? 1 : std::min(s[3], 1 - d[3]);
   case D3DBLEND_BLENDFACTOR: return k[c];
   case D3DBLEND_INVBLENDFACTOR: return 1 - k[c];
   default: std::abort();
   }
}

float vk_factor(VkBlendFactor f, unsigned c, const Color &s, const Color &d, const Color &k)
{
   switch (f) {
   case VK_BLEND_FACTOR_ZERO: return 0;
   case VK_BLEND_FACTOR_ONE: return 1;
   case VK_BLEND_FACTOR_SRC_COLOR: return s[c];
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return 1 - s[c];
   case VK_BLEND_FACTOR_SRC_ALPHA: return s[3];
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return 1 - s[3];
   case VK_BLEND_FACTOR_DST_ALPHA: return d[3];
   case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return 1 - d[3];
   case VK_BLEND_FACTOR_DST_COLOR: return d[c];
   case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return 1 - d[c];
   case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return c == 3 ? 1 : std::min(s[3], 1 - d[3]);
   case VK_BLEND_FACTOR_CONSTANT_COLOR: return k[c];
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return 1 - k[c];
   case VK_BLEND_FACTOR_CONSTANT_ALPHA: return k[3];
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return 1 - k[3];
   default: std::abort();
   }
}

float reference(const BlendParameters &p, unsigned c, const Color &s, const Color &d, const Color &k)
{
   if (!(p.writeMask[0] & (1u << c))) return d[c];
   if (!p.enabled) return s[c];
   const bool alpha = p.separateAlpha && c == 3;
   const auto op = alpha ? p.operationAlpha : p.operation;
   if (op == D3DBLENDOP_MIN) return std::min(s[c], d[c]);
   if (op == D3DBLENDOP_MAX) return std::max(s[c], d[c]);
   auto src = alpha ? p.sourceAlpha : p.source;
   auto dst = alpha ? p.destinationAlpha : p.destination;
   if (src == D3DBLEND_BOTHSRCALPHA) {
      src = D3DBLEND_SRCALPHA;
      dst = D3DBLEND_INVSRCALPHA;
   } else if (src == D3DBLEND_BOTHINVSRCALPHA) {
      src = D3DBLEND_INVSRCALPHA;
      dst = D3DBLEND_SRCALPHA;
   }
   const auto a = s[c] * d3d_factor(src, c, s, d, k);
   const auto b = d[c] * d3d_factor(dst, c, s, d, k);
   return std::clamp(op == D3DBLENDOP_SUBTRACT ? a - b : op == D3DBLENDOP_REVSUBTRACT ? b - a : a + b, 0.0f, 1.0f);
}

float translated(const BlendParameters &p, unsigned c, const Color &s, const Color &d, const Color &k,
                 bool opaque = false)
{
   if (!(p.writeMask[0] & (1u << c))) return d[c];
   if (!p.enabled) return s[c];
   const auto eq = p.equation(opaque);
   const auto op = c == 3 ? eq.alphaBlendOp : eq.colorBlendOp;
   if (op == VK_BLEND_OP_MIN) return std::min(s[c], d[c]);
   if (op == VK_BLEND_OP_MAX) return std::max(s[c], d[c]);
   const auto a = s[c] * vk_factor(c == 3 ? eq.srcAlphaBlendFactor : eq.srcColorBlendFactor, c, s, d, k);
   const auto b = d[c] * vk_factor(c == 3 ? eq.dstAlphaBlendFactor : eq.dstColorBlendFactor, c, s, d, k);
   return std::clamp(op == VK_BLEND_OP_SUBTRACT ? a - b : op == VK_BLEND_OP_REVERSE_SUBTRACT ? b - a : a + b, 0.0f, 1.0f);
}

void accepted(BlendParameters &p, uint32_t state, uint32_t value)
{
   const auto result = p.update(state, value);
   CHECK(result == BlendUpdate::Changed || result == BlendUpdate::Unchanged);
}

void state_contracts()
{
   BlendParameters p;
   auto eq = p.equation();
   CHECK(!p.enabled && !p.separateAlpha && p.writeMask[0] == 15 && p.constant == UINT32_MAX);
   for (uint32_t i = 1; i < 4; ++i) {
      const auto state = D3DRS_COLORWRITEENABLE1 + i - 1;
      CHECK(p.writeMask[i] == 15);
      for (uint32_t mask = 0; mask < 16; ++mask) {
         accepted(p, state, mask);
         CHECK(p.writeMask[i] == mask && p.writeMask[0] == 15);
         CHECK(p.update(state, mask) == BlendUpdate::Unchanged);
      }
      CHECK(p.update(state, 16) == BlendUpdate::Invalid && p.writeMask[i] == 15);
   }
   CHECK(eq.srcColorBlendFactor == VK_BLEND_FACTOR_ONE && eq.dstColorBlendFactor == VK_BLEND_FACTOR_ZERO);
   CHECK(eq.srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE && eq.dstAlphaBlendFactor == VK_BLEND_FACTOR_ZERO);
   CHECK(!p.uses_constant());
   CHECK(p.update(D3DRS_ALPHABLENDENABLE, 2) == BlendUpdate::Changed && p.enabled == 1);
   CHECK(p.update(D3DRS_ALPHABLENDENABLE, UINT32_MAX) == BlendUpdate::Unchanged);
   accepted(p, D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR);
   CHECK(p.uses_constant());
   accepted(p, D3DRS_BLENDFACTOR, 0x80402010);
   float k[4]; p.constants(k);
   CHECK(k[0] == 64 / 255.0f && k[1] == 32 / 255.0f && k[2] == 16 / 255.0f && k[3] == 128 / 255.0f);
   accepted(p, D3DRS_SRCBLEND, D3DBLEND_ONE);
   accepted(p, D3DRS_SRCBLENDALPHA, D3DBLEND_INVBLENDFACTOR);
   CHECK(!p.uses_constant());
   accepted(p, D3DRS_SEPARATEALPHABLENDENABLE, 1);
   CHECK(p.uses_constant() && p.equation().srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA);
   accepted(p, D3DRS_SEPARATEALPHABLENDENABLE, 0);
   CHECK(!p.uses_constant() && p.sourceAlpha == D3DBLEND_INVBLENDFACTOR);
   accepted(p, D3DRS_SEPARATEALPHABLENDENABLE, 1);
   CHECK(p.uses_constant());
   accepted(p, D3DRS_ALPHABLENDENABLE, 0);
   CHECK(!p.uses_constant());
   accepted(p, D3DRS_ALPHABLENDENABLE, 1);
   CHECK(p.uses_constant());

   accepted(p, D3DRS_DESTBLEND, D3DBLEND_DESTCOLOR);
   accepted(p, D3DRS_SRCBLEND, D3DBLEND_BOTHINVSRCALPHA);
   CHECK(p.equation().dstColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA && p.destination == D3DBLEND_DESTCOLOR);
   accepted(p, D3DRS_SRCBLEND, D3DBLEND_ONE);
   CHECK(p.equation().dstColorBlendFactor == VK_BLEND_FACTOR_DST_COLOR);

   static_assert(sizeof(BlendParameters) == 13 * sizeof(uint32_t));
   const auto before = p;
   for (uint32_t state : {D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_SRCBLENDALPHA, D3DRS_DESTBLENDALPHA}) {
      for (uint32_t value : {0u, 18u, 0x7fffffffu, UINT32_MAX}) {
         CHECK(p.update(state, value) == BlendUpdate::Invalid);
         CHECK(!std::memcmp(&before, &p, sizeof(p)));
      }
      for (uint32_t value : {D3DBLEND_SRCCOLOR2, D3DBLEND_INVSRCCOLOR2}) {
         CHECK(p.update(state, value) == BlendUpdate::Unsupported);
         CHECK(!std::memcmp(&before, &p, sizeof(p)));
      }
      if (state == D3DRS_SRCBLEND) continue;
      for (uint32_t value : {D3DBLEND_BOTHSRCALPHA, D3DBLEND_BOTHINVSRCALPHA}) {
         CHECK(p.update(state, value) == BlendUpdate::Invalid);
         CHECK(!std::memcmp(&before, &p, sizeof(p)));
      }
   }
   for (uint32_t state : {D3DRS_BLENDOP, D3DRS_BLENDOPALPHA})
      for (uint32_t value : {0u, 6u, UINT32_MAX}) {
         CHECK(p.update(state, value) == BlendUpdate::Invalid);
         CHECK(!std::memcmp(&before, &p, sizeof(p)));
      }
   CHECK(p.update(D3DRS_COLORWRITEENABLE, 16) == BlendUpdate::Invalid);
   CHECK(p.update(D3DRS_COLORWRITEENABLE, UINT32_MAX) == BlendUpdate::Invalid);
   CHECK(p.update(D3DRS_ZFUNC, D3DCMP_ALWAYS) == BlendUpdate::Unhandled);
   CHECK(!std::memcmp(&before, &p, sizeof(p)));
}

void equation_contracts()
{
   const Color sources[] = {{0.2f, 0.7f, 0.9f, 0.35f}, {1, 0, 0.25f, 1}, {0.1f, 0.8f, 0.4f, 0}};
   const Color destinations[] = {{0.8f, 0.3f, 0.1f, 0.6f}, {0, 1, 0.75f, 0}, {0.6f, 0.2f, 1, 1}};
   BlendParameters p;
   accepted(p, D3DRS_ALPHABLENDENABLE, 1);
   accepted(p, D3DRS_BLENDFACTOR, 0x80402010);
   Color k; p.constants(k.data());
   for (uint32_t src = D3DBLEND_ZERO; src <= D3DBLEND_INVBLENDFACTOR; ++src)
      for (uint32_t dst = D3DBLEND_ZERO; dst <= D3DBLEND_INVBLENDFACTOR; ++dst) {
         if (dst == D3DBLEND_BOTHSRCALPHA || dst == D3DBLEND_BOTHINVSRCALPHA) continue;
         accepted(p, D3DRS_SRCBLEND, src);
         accepted(p, D3DRS_DESTBLEND, dst);
         // Separate-alpha covers all legal factor pairs too, using a different
         // equation from RGB. BOTH* source modes are not legal alpha factors.
         accepted(p, D3DRS_SRCBLENDALPHA, dst);
         accepted(p, D3DRS_DESTBLENDALPHA, src == D3DBLEND_BOTHSRCALPHA || src == D3DBLEND_BOTHINVSRCALPHA ? D3DBLEND_ONE : src);
         for (uint32_t op = D3DBLENDOP_ADD; op <= D3DBLENDOP_MAX; ++op) {
            accepted(p, D3DRS_BLENDOP, op);
            accepted(p, D3DRS_BLENDOPALPHA, op == D3DBLENDOP_MAX ? D3DBLENDOP_ADD : op + 1);
            for (uint32_t separate : {0u, 1u}) {
               accepted(p, D3DRS_SEPARATEALPHABLENDENABLE, separate);
               for (uint32_t mask = 0; mask < 16; ++mask) {
                  accepted(p, D3DRS_COLORWRITEENABLE, mask);
                  for (unsigned i = 0; i < 3; ++i) {
                     for (unsigned c = 0; c < 4; ++c)
                        CHECK(std::fabs(reference(p, c, sources[i], destinations[i], k) -
                                        translated(p, c, sources[i], destinations[i], k)) < 1e-6f);
                     auto opaque = destinations[i];
                     opaque[3] = 1;
                     // X8's stored alpha is deliberately not fixed up. Only
                     // RGB is observable, and its factors must ignore that byte.
                     for (unsigned c = 0; c < 3; ++c)
                        CHECK(std::fabs(reference(p, c, sources[i], opaque, k) -
                                        translated(p, c, sources[i], destinations[i], k, true)) < 1e-6f);
                  }
               }
            }
         }
      }
   accepted(p, D3DRS_ALPHABLENDENABLE, 0);
   for (uint32_t mask = 0; mask < 16; ++mask) {
      accepted(p, D3DRS_COLORWRITEENABLE, mask);
      for (unsigned c = 0; c < 4; ++c)
         CHECK(translated(p, c, sources[0], destinations[0], k) ==
               ((mask & (1u << c)) ? sources[0][c] : destinations[0][c]));
   }
}
} // namespace

void legacy9_blend_contracts()
{
   state_contracts();
   equation_contracts();
   std::printf("PASS: D3D9 blend translation, independent alpha, ARGB constants, X8 targets, masks and rejection (%u CPU assertions; no GPU)\n", checks);
}

#ifdef TGD3D_LEGACY9_BLEND_STANDALONE
int main() { legacy9_blend_contracts(); }
#endif
