/* SPDX-License-Identifier: MIT
 * D3D9 framebuffer blend state. This translation owns no device or resources.
 * Keep the D3D9 values (including inactive separate-alpha state) until emission.
 */
#pragma once

#include <cstdint>
#include <d3d9types.h>
#include <vulkan/vulkan_core.h>

namespace tgd3d::legacy9 {

enum class BlendUpdate { Unhandled, Invalid, Unsupported, Unchanged, Changed };

struct BlendParameters {
   uint32_t enabled = 0, separateAlpha = 0;
   uint32_t source = D3DBLEND_ONE, destination = D3DBLEND_ZERO;
   uint32_t sourceAlpha = D3DBLEND_ONE, destinationAlpha = D3DBLEND_ZERO;
   uint32_t operation = D3DBLENDOP_ADD, operationAlpha = D3DBLENDOP_ADD;
   uint32_t writeMask[4]{0xf, 0xf, 0xf, 0xf}, constant = 0xffffffff;

   BlendUpdate update(uint32_t state, uint32_t value)
   {
      uint32_t *field;
      switch (state) {
      case D3DRS_ALPHABLENDENABLE: field = &enabled; value = value != 0; break;
      case D3DRS_SEPARATEALPHABLENDENABLE: field = &separateAlpha; value = value != 0; break;
      case D3DRS_COLORWRITEENABLE: case D3DRS_COLORWRITEENABLE1:
      case D3DRS_COLORWRITEENABLE2: case D3DRS_COLORWRITEENABLE3:
         if (value & ~0xfu) return BlendUpdate::Invalid;
         field = &writeMask[state == D3DRS_COLORWRITEENABLE ? 0 : 1 + state - D3DRS_COLORWRITEENABLE1];
         break;
      case D3DRS_BLENDFACTOR: field = &constant; break;
      case D3DRS_SRCBLEND: case D3DRS_DESTBLEND:
      case D3DRS_SRCBLENDALPHA: case D3DRS_DESTBLENDALPHA:
         // Dual-source D3D9Ex factors require a programmable PS with oC1.
         // They are deliberately not advertised by this fixed-function path.
         if (value == D3DBLEND_SRCCOLOR2 || value == D3DBLEND_INVSRCCOLOR2)
            return BlendUpdate::Unsupported;
         if (value < D3DBLEND_ZERO || value > D3DBLEND_INVBLENDFACTOR ||
             ((value == D3DBLEND_BOTHSRCALPHA || value == D3DBLEND_BOTHINVSRCALPHA) &&
              state != D3DRS_SRCBLEND))
            return BlendUpdate::Invalid;
         field = state == D3DRS_SRCBLEND ? &source : state == D3DRS_DESTBLEND ? &destination :
                 state == D3DRS_SRCBLENDALPHA ? &sourceAlpha : &destinationAlpha;
         break;
      case D3DRS_BLENDOP: case D3DRS_BLENDOPALPHA:
         if (value < D3DBLENDOP_ADD || value > D3DBLENDOP_MAX) return BlendUpdate::Invalid;
         field = state == D3DRS_BLENDOP ? &operation : &operationAlpha;
         break;
      default: return BlendUpdate::Unhandled;
      }
      if (*field == value) return BlendUpdate::Unchanged;
      *field = value;
      return BlendUpdate::Changed;
   }

   VkColorBlendEquationEXT equation(bool opaqueDestination = false) const
   {
      uint32_t src = source, dst = destination;
      // These legacy source modes override the destination equation without
      // overwriting the stored DESTBLEND (which is needed on the next change).
      if (src == D3DBLEND_BOTHSRCALPHA) {
         src = D3DBLEND_SRCALPHA;
         dst = D3DBLEND_INVSRCALPHA;
      } else if (src == D3DBLEND_BOTHINVSRCALPHA) {
         src = D3DBLEND_INVSRCALPHA;
         dst = D3DBLEND_SRCALPHA;
      }
      VkColorBlendEquationEXT eq = {factor(src, false), factor(dst, false), op(operation),
         factor(separateAlpha ? sourceAlpha : src, true),
         factor(separateAlpha ? destinationAlpha : dst, true),
         op(separateAlpha ? operationAlpha : operation)};
      if (opaqueDestination) {
         // X8 is backed by a Vulkan A8 image. Its unused storage byte can be
         // arbitrary after Lock/Copy/shared imports; masking alpha writes is
         // not enough to make destination-alpha factors observe one.
         eq.srcColorBlendFactor = opaque_factor(eq.srcColorBlendFactor);
         eq.dstColorBlendFactor = opaque_factor(eq.dstColorBlendFactor);
         eq.srcAlphaBlendFactor = opaque_factor(eq.srcAlphaBlendFactor);
         eq.dstAlphaBlendFactor = opaque_factor(eq.dstAlphaBlendFactor);
      }
      return eq;
   }

   bool uses_constant() const
   {
      if (!enabled) return false;
      const auto eq = equation();
      return is_constant(eq.srcColorBlendFactor) || is_constant(eq.dstColorBlendFactor) ||
             is_constant(eq.srcAlphaBlendFactor) || is_constant(eq.dstAlphaBlendFactor);
   }

   void constants(float out[4]) const
   {
      // D3DCOLOR is packed ARGB, whereas vkCmdSetBlendConstants takes RGBA.
      out[0] = float((constant >> 16) & 0xff) / 255.0f;
      out[1] = float((constant >> 8) & 0xff) / 255.0f;
      out[2] = float(constant & 0xff) / 255.0f;
      out[3] = float(constant >> 24) / 255.0f;
   }

private:
   static VkBlendFactor opaque_factor(VkBlendFactor f)
   {
      switch (f) {
      case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_ONE;
      case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
      case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_ZERO;
      default: return f;
      }
   }

   static bool is_constant(VkBlendFactor f)
   {
      return f == VK_BLEND_FACTOR_CONSTANT_COLOR || f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR ||
             f == VK_BLEND_FACTOR_CONSTANT_ALPHA || f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
   }

   static VkBlendFactor factor(uint32_t value, bool alpha)
   {
      switch (value) {
      case D3DBLEND_ZERO: return VK_BLEND_FACTOR_ZERO;
      case D3DBLEND_ONE: return VK_BLEND_FACTOR_ONE;
      case D3DBLEND_SRCCOLOR: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
      case D3DBLEND_INVSRCCOLOR: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
      case D3DBLEND_SRCALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
      case D3DBLEND_INVSRCALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      case D3DBLEND_DESTALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
      case D3DBLEND_INVDESTALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
      case D3DBLEND_DESTCOLOR: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
      case D3DBLEND_INVDESTCOLOR: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
      case D3DBLEND_SRCALPHASAT: return alpha ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
      case D3DBLEND_BLENDFACTOR: return alpha ? VK_BLEND_FACTOR_CONSTANT_ALPHA : VK_BLEND_FACTOR_CONSTANT_COLOR;
      case D3DBLEND_INVBLENDFACTOR: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
      default: return VK_BLEND_FACTOR_ONE; // Unreachable for state accepted by update().
      }
   }

   static VkBlendOp op(uint32_t value)
   {
      switch (value) {
      case D3DBLENDOP_SUBTRACT: return VK_BLEND_OP_SUBTRACT;
      case D3DBLENDOP_REVSUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
      case D3DBLENDOP_MIN: return VK_BLEND_OP_MIN;
      case D3DBLENDOP_MAX: return VK_BLEND_OP_MAX;
      default: return VK_BLEND_OP_ADD;
      }
   }
};

} // namespace tgd3d::legacy9
