/* SPDX-License-Identifier: MIT
 * Legacy depth/stencil state, including inactive counter-clockwise settings.
 * DDI definitions are supplied by tgd3d_legacy9.h before this header.
 */
#pragma once

namespace tgd3d::legacy9 {

enum class DepthUpdate { Unhandled, Invalid, Unsupported, Unchanged, Changed };

struct DepthParameters {
   UINT enabled = D3DZB_FALSE, write = TRUE, function = D3DCMP_LESSEQUAL;
   UINT stencil = FALSE, twoSided = FALSE, reference = 0;
   UINT readMask = 0xff, writeMask = 0xff;
   struct Face { UINT fail = D3DSTENCILOP_KEEP, depthFail = D3DSTENCILOP_KEEP,
                      pass = D3DSTENCILOP_KEEP, function = D3DCMP_ALWAYS; } clockwise, counterClockwise;

   DepthUpdate update(UINT state, UINT value)
   {
      UINT *field;
      switch (state) {
      case D3DRS_ZENABLE:
         if (value == D3DZB_USEW) return DepthUpdate::Unsupported;
         if (value > D3DZB_TRUE) return DepthUpdate::Invalid;
         field = &enabled; break;
      case D3DRS_ZWRITEENABLE: field = &write; value = value != 0; break;
      case D3DRS_STENCILENABLE: field = &stencil; value = value != 0; break;
      case D3DRS_TWOSIDEDSTENCILMODE: field = &twoSided; value = value != 0; break;
      case D3DRS_STENCILREF: field = &reference; value &= 0xff; break;
      case D3DRS_STENCILMASK: field = &readMask; value &= 0xff; break;
      case D3DRS_STENCILWRITEMASK: field = &writeMask; value &= 0xff; break;
      case D3DRS_ZFUNC: case D3DRS_STENCILFUNC: case D3DRS_CCW_STENCILFUNC:
         if (value < D3DCMP_NEVER || value > D3DCMP_ALWAYS) return DepthUpdate::Invalid;
         field = state == D3DRS_ZFUNC ? &function : state == D3DRS_STENCILFUNC ? &clockwise.function : &counterClockwise.function;
         break;
      case D3DRS_STENCILFAIL: case D3DRS_STENCILZFAIL: case D3DRS_STENCILPASS:
      case D3DRS_CCW_STENCILFAIL: case D3DRS_CCW_STENCILZFAIL: case D3DRS_CCW_STENCILPASS: {
         if (value < D3DSTENCILOP_KEEP || value > D3DSTENCILOP_DECR) return DepthUpdate::Invalid;
         Face &face = state >= D3DRS_CCW_STENCILFAIL ? counterClockwise : clockwise;
         const UINT relative = state >= D3DRS_CCW_STENCILFAIL ? state - D3DRS_CCW_STENCILFAIL : state - D3DRS_STENCILFAIL;
         field = relative == 0 ? &face.fail : relative == 1 ? &face.depthFail : &face.pass;
         break;
      }
      default: return DepthUpdate::Unhandled;
      }
      if (*field == value) return DepthUpdate::Unchanged;
      *field = value;
      return DepthUpdate::Changed;
   }

   D3D10_DDI_DEPTH_STENCIL_DESC description(bool attached, bool hasStencil) const
   {
      D3D10_DDI_DEPTH_STENCIL_DESC out{};
      out.DepthEnable = attached && enabled;
      out.DepthWriteMask = write ? D3D10_DDI_DEPTH_WRITE_MASK_ALL : D3D10_DDI_DEPTH_WRITE_MASK_ZERO;
      out.DepthFunc = D3D10_DDI_COMPARISON_FUNC(function);
      out.StencilEnable = attached && hasStencil && stencil;
      out.StencilReadMask = UINT8(readMask); out.StencilWriteMask = UINT8(writeMask);
      out.FrontEnable = out.BackEnable = TRUE;
      const auto convert = [](const Face &f) {
         return D3D10_DDI_DEPTH_STENCILOP_DESC{D3D10_DDI_STENCIL_OP(f.fail), D3D10_DDI_STENCIL_OP(f.depthFail),
            D3D10_DDI_STENCIL_OP(f.pass), D3D10_DDI_COMPARISON_FUNC(f.function)};
      };
      out.FrontFace = convert(clockwise);
      out.BackFace = convert(twoSided ? counterClockwise : clockwise);
      return out;
   }
};

} // namespace tgd3d::legacy9
