/* SPDX-License-Identifier: MIT
 * Exercise the actual legacy render-state and draw callbacks and the common
 * blend binding. Shader/resource creation and drawing are CPU substitutes.
 */
#include "tgd3d_legacy9.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>

namespace {
using namespace tgd3d;
using namespace tgd3d::legacy9;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)
template<typename T> struct Noop;
template<typename R, typename... A> struct Noop<R(APIENTRY *)(A...)> {
   static R APIENTRY call(A...) { if constexpr (!std::is_void_v<R>) return R{}; }
};
alignas(16) BYTE mappedVertices[2 * 1024 * 1024];
UINT drawCalls;
}

void legacy9_blend_ddi_contracts()
{
   Adapter adapter;
   Device device;
   device.adapter = &adapter;
   device.caps = &adapter.vk.caps;
   adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
   adapter.vk.caps.scalarBlockLayout = true;
   adapter.vk.shaderProgramInterning = true;
   adapter.vk.graphicsShaderShortcut = true;
   device.vkdev = (VkDevice)(uintptr_t)1;
   device.fence = (VkSemaphore)(uintptr_t)1;
   device.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info,
                                  const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && info->codeSize > 20);
      *out = (VkShaderEXT)(uintptr_t)1; return VK_SUCCESS;
   };
   device.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT, const VkAllocationCallbacks *) VKAPI_CALL {};
   device.vk.GetShaderBinaryDataEXT = [](VkDevice, VkShaderEXT, size_t *, void *) VKAPI_CALL { return VK_ERROR_FEATURE_NOT_PRESENT; };
   device.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *value) VKAPI_CALL { *value = 0; return VK_SUCCESS; };
   LegacyDevice legacy;
   legacy.slot.state = &device;
   state_fill_table(&legacy.graphics);
   shader_fill_table(&legacy.graphics);
   D3DDDI_DEVICEFUNCS table{};
   install_draw_functions(&table);
   auto &graphics = legacy.graphics;
#define NOOP(n) graphics.n = Noop<decltype(graphics.n)>::call
   NOOP(pfnVsSetShader);
   NOOP(pfnPsSetShader);
   NOOP(pfnIaSetVertexBuffers);
   NOOP(pfnDynamicIABufferUnmap);
   NOOP(pfnDynamicConstantBufferUnmap);
#undef NOOP
   graphics.pfnCreateResource = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERESOURCE *desc,
                                   D3D10DDI_HRESOURCE out, D3D10DDI_HRTRESOURCE) APIENTRY {
      CHECK(desc->ResourceDimension == D3D10DDIRESOURCE_BUFFER && desc->pMipInfoList[0].TexelWidth <= sizeof(mappedVertices));
      auto *res = new (out.pDrvPrivate) Resource{};
      res->dev = D(h); res->kind = ResKind::Buffer; res->dim = D3D10DDIRESOURCE_BUFFER;
      res->size = desc->pMipInfoList[0].TexelWidth; res->bind = desc->BindFlags;
   };
   graphics.pfnDestroyResource = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE handle) APIENTRY {
      auto *res = static_cast<Resource *>(handle.pDrvPrivate);
      for (auto &stage : D(h)->stage)
         for (auto &cb : stage.cb) if (cb == res) cb = nullptr;
      res->~Resource();
   };
   graphics.pfnDynamicIABufferMapDiscard = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, UINT,
      D3D10_DDI_MAP, UINT, D3D10DDI_MAPPED_SUBRESOURCE *mapped) APIENTRY { mapped->pData = mappedVertices; };
   graphics.pfnDynamicIABufferMapNoOverwrite = graphics.pfnDynamicIABufferMapDiscard;
   graphics.pfnDynamicConstantBufferMapDiscard = graphics.pfnDynamicIABufferMapDiscard;
   graphics.pfnDraw = [](D3D10DDI_HDEVICE handle, UINT count, UINT first) APIENTRY {
      CHECK(D(handle)->blend && count == 3 && first == 0);
      ++drawCalls;
   };
   Surface target{};
   target.owner = &legacy;
   target.width = target.height = 32;
   target.format = DXGI_FORMAT_B8G8R8A8_UNORM;
   target.target = true;
   legacy.targets[0] = &target;

   D3DDDIVERTEXELEMENT elements[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITIONT, 0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(table.pfnCreateVertexShaderDecl(&legacy, &decl, elements) == S_OK);
   CHECK(table.pfnSetVertexShaderDecl(&legacy, decl.ShaderHandle) == S_OK);
   const float vertices[3][4]{{0, 0, 0, 1}, {32, 0, 0, 1}, {0, 32, 0, 1}};
   D3DDDIARG_SETSTREAMSOURCEUM stream{};
   stream.Stride = sizeof(vertices[0]);
   CHECK(table.pfnSetStreamSourceUm(&legacy, &stream, vertices) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   drawCalls = 0;
   const auto emit = [&] { CHECK(table.pfnDrawPrimitive(&legacy, &draw, nullptr) == S_OK); };
   const auto set = [&](D3DRENDERSTATETYPE state, UINT value) {
      const D3DDDIARG_RENDERSTATE arg{static_cast<D3DDDIRENDERSTATETYPE>(state), value};
      return table.pfnSetRenderState(&legacy, &arg);
   };
   const auto changed = [&](D3DRENDERSTATETYPE state, UINT value) {
      device.dirty = DIRTY_TEXTURES;
      CHECK(set(state, value) == S_OK && device.dirty == (DIRTY_TEXTURES | DIRTY_BLEND));
      device.dirty = DIRTY_TEXTURES;
      CHECK(set(state, value) == S_OK && device.dirty == DIRTY_TEXTURES);
   };
   emit();
   BlendState *bound = device.blend;
   CHECK(bound && !bound->desc.BlendEnable[0] && bound->desc.RenderTargetWriteMask[0] == 15);
   CHECK(bound->equations[0].srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE && !bound->usesBlendFactor);
   changed(D3DRS_ALPHABLENDENABLE, 1);
   changed(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
   changed(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
   changed(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_ALPHA);
   emit();
   CHECK(device.blend == bound && bound->desc.BlendEnable[0]);
   CHECK(bound->equations[0].srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA);
   CHECK(bound->equations[0].dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
   CHECK(bound->equations[0].srcAlphaBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA);
   CHECK(bound->desc.RenderTargetWriteMask[0] == (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_A_BIT));
   changed(D3DRS_SRCBLENDALPHA, D3DBLEND_BLENDFACTOR);
   changed(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
   changed(D3DRS_BLENDOPALPHA, D3DBLENDOP_SUBTRACT);
   changed(D3DRS_SEPARATEALPHABLENDENABLE, 1);
   changed(D3DRS_BLENDFACTOR, 0x80402010);
   emit();
   CHECK(device.blend == bound && bound->usesBlendFactor && !blend_uses_dual_source(bound));
   CHECK(bound->equations[0].srcAlphaBlendFactor == VK_BLEND_FACTOR_CONSTANT_ALPHA);
   CHECK(bound->equations[0].dstAlphaBlendFactor == VK_BLEND_FACTOR_ONE);
   CHECK(bound->equations[0].alphaBlendOp == VK_BLEND_OP_SUBTRACT);
   CHECK(device.blendFactor[0] == 64 / 255.0f && device.blendFactor[1] == 32 / 255.0f &&
         device.blendFactor[2] == 16 / 255.0f && device.blendFactor[3] == 128 / 255.0f);
   CHECK(device.sampleMask == UINT_MAX);

   const auto equation = bound->equations[0];
   device.dirty = DIRTY_SHADERS;
   CHECK(set(D3DRS_SRCBLEND, 0) == E_INVALIDARG);
   CHECK(set(D3DRS_DESTBLEND, D3DBLEND_BOTHSRCALPHA) == E_INVALIDARG);
   CHECK(set(D3DRS_BLENDOP, 6) == E_INVALIDARG);
   CHECK(set(D3DRS_COLORWRITEENABLE, 16) == E_INVALIDARG);
   CHECK(set(D3DRS_SRCBLEND, D3DBLEND_SRCCOLOR2) == D3DERR_NOTAVAILABLE);
   CHECK(device.dirty == DIRTY_SHADERS && !std::memcmp(&equation, &bound->equations[0], sizeof(equation)));
   changed(D3DRS_SEPARATEALPHABLENDENABLE, 0);
   CHECK(bound->equations[0].srcAlphaBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA && !bound->usesBlendFactor);
   changed(D3DRS_SEPARATEALPHABLENDENABLE, 1);
   CHECK(bound->equations[0].srcAlphaBlendFactor == VK_BLEND_FACTOR_CONSTANT_ALPHA && bound->usesBlendFactor);
   changed(D3DRS_ALPHABLENDENABLE, 0);
   CHECK(!bound->usesBlendFactor);
   changed(D3DRS_ALPHABLENDENABLE, 1);
   CHECK(bound->usesBlendFactor);
   changed(D3DRS_COLORWRITEENABLE, 0);
   emit();
   CHECK(device.blend == bound && bound->desc.RenderTargetWriteMask[0] == 0);
   CHECK(drawCalls == 4);
   changed(D3DRS_SRCBLEND, D3DBLEND_DESTALPHA);
   changed(D3DRS_DESTBLEND, D3DBLEND_INVDESTALPHA);
   CHECK(bound->equations[0].srcColorBlendFactor == VK_BLEND_FACTOR_DST_ALPHA &&
         bound->equations[0].dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA);
   Surface opaque{};
   opaque.owner = &legacy;
   opaque.width = opaque.height = 32;
   opaque.format = DXGI_FORMAT_B8G8R8X8_UNORM;
   opaque.target = true;
   legacy.targets[0] = &opaque;
   device.dirty = 0;
   draw_target_changed(&legacy);
   CHECK(device.dirty == DIRTY_BLEND);
   emit();
   CHECK(device.blend == bound && bound->equations[0].srcColorBlendFactor == VK_BLEND_FACTOR_ONE &&
         bound->equations[0].dstColorBlendFactor == VK_BLEND_FACTOR_ZERO);
   changed(D3DRS_SRCBLEND, D3DBLEND_SRCALPHASAT);
   CHECK(bound->equations[0].srcColorBlendFactor == VK_BLEND_FACTOR_ZERO);
   legacy.targets[0] = &target;
   draw_target_changed(&legacy);
   emit();
   CHECK(bound->equations[0].srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE &&
         bound->equations[0].dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA);
   CHECK(drawCalls == 6);
   legacy.targets[1] = &opaque;
   draw_target_changed(&legacy, 1);
   changed(D3DRS_COLORWRITEENABLE1, 1);
   changed(D3DRS_COLORWRITEENABLE2, 6);
   changed(D3DRS_COLORWRITEENABLE3, 8);
   emit();
   CHECK(bound->desc.RenderTargetWriteMask[0] == 0 && bound->desc.RenderTargetWriteMask[1] == 1 &&
         bound->desc.RenderTargetWriteMask[2] == 6 && bound->desc.RenderTargetWriteMask[3] == 8);
   CHECK(bound->desc.BlendEnable[0] && bound->desc.BlendEnable[1] && bound->desc.BlendEnable[2] && bound->desc.BlendEnable[3]);
   CHECK(bound->equations[0].srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE &&
         bound->equations[1].srcColorBlendFactor == VK_BLEND_FACTOR_ZERO);
   for (auto state : {D3DRS_COLORWRITEENABLE1,D3DRS_COLORWRITEENABLE2,D3DRS_COLORWRITEENABLE3}) {
      device.dirty = DIRTY_TEXTURES;
      CHECK(set(state, 16) == E_INVALIDARG && device.dirty == DIRTY_TEXTURES);
   }
   legacy.targets[1] = nullptr;
   draw_target_changed(&legacy, 1);
   CHECK(bound->desc.RenderTargetWriteMask[1] == 1); // Inactive target state survives unbinding.
   destroy_shader_state(&legacy);
   destroy_draw_state(&legacy);
   retire(&device, true);
   CHECK(device.shaderPrograms.empty() && !device.retiredShaderPrograms);
   CHECK(!legacy.draw && !device.blend && !device.rasterizer && !device.depthStencil && !device.inputLayout);
   std::puts("PASS: D3D9 blend DDI mutation, draw binding, dedup, rejection and teardown (CPU substitutes)");
}
