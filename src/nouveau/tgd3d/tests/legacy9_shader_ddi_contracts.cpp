/* SPDX-License-Identifier: MIT
 * Real D3D9 DDI -> SM1/2/3 -> shared compiler/cache/retirement, counting backend.
 * A CPU contract: no actual Vulkan/WDDM device, pixels, or runtime acceptance.
 */
#include "tgd3d_legacy9.h"
#include "tgd3d_shader_shortcut.h"
#include <cstdio>
#include <cstdlib>

namespace {
using namespace tgd3d;
using namespace tgd3d::legacy9;
unsigned checks, creates, destroys, attempts;
uint64_t completed;
VkResult backendResult;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

struct Fixture {
   Adapter adapter;
   Device device;
   LegacyDevice legacy;
   D3DDDI_DEVICEFUNCS table{};
   Fixture() {
      device.adapter = &adapter;
      device.caps = &adapter.vk.caps;
      device.vkdev = (VkDevice)(uintptr_t)1;
      device.fence = (VkSemaphore)(uintptr_t)1;
      adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
      adapter.vk.caps.scalarBlockLayout = true;
      adapter.vk.shaderProgramInterning = true;
      adapter.vk.graphicsShaderShortcut = true;
      legacy.slot.state = &device;
      shader_fill_table(&legacy.graphics);
      install_draw_functions(&table);
      device.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info,
                                     const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
         ++attempts; *out = VK_NULL_HANDLE;
         CHECK(count == 1 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && info->codeSize > 20);
         CHECK(*static_cast<const uint32_t *>(info->pCode) == 0x07230203);
         if (backendResult != VK_SUCCESS) return backendResult;
         *out = (VkShaderEXT)(uintptr_t)(++creates);
         return VK_SUCCESS;
      };
      device.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT handle, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(handle); ++destroys;
      };
      device.vk.GetShaderBinaryDataEXT = [](VkDevice, VkShaderEXT, size_t *, void *) VKAPI_CALL {
         return VK_ERROR_FEATURE_NOT_PRESENT; // No disk binary in this fixture.
      };
      device.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *value) VKAPI_CALL {
         *value = completed; return VK_SUCCESS;
      };
      device.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY { CHECK(false); };
   }
   ~Fixture() {
      destroy_shader_state(&legacy);
      retire(&device, true);
      CHECK(device.shaderPrograms.empty() && !device.retiredShaderPrograms);
      adapter.vk.close();
   }
};
}

void legacy9_shader_ddi_contracts()
{
   creates = destroys = attempts = 0;
   completed = 0;
   backendResult = VK_SUCCESS;
   {
      Fixture f;
      auto &t = f.table;
      HANDLE device = &f.legacy;
      UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
                0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
      const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC a{sizeof(vs), (HANDLE)(uintptr_t)0x111};
      D3DDDIARG_CREATEVERTEXSHADERFUNC b{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
      CHECK(t.pfnCreateVertexShaderFunc && t.pfnCreatePixelShader && t.pfnDeleteVertexShaderFunc && t.pfnDeletePixelShader);
      CHECK(t.pfnSetVertexShaderFunc(device, nullptr) == S_OK && !has_programmable_shaders(&f.legacy));
      CHECK(t.pfnCreateVertexShaderFunc(device, &a, vs) == S_OK && a.ShaderHandle != (HANDLE)(uintptr_t)0x111);
      CHECK(t.pfnCreateVertexShaderFunc(device, &b, vs) == S_OK && b.ShaderHandle != a.ShaderHandle);
      CHECK(creates == 1 && attempts == 1); // Common program reuse; no duplicate Vk shader (disk cache is disabled).
      vs[0] = 0; // Existing objects cannot observe later runtime-buffer mutation.
      D3DDDIARG_CREATEVERTEXSHADERFUNC invalid{sizeof(vs), (HANDLE)(uintptr_t)0x222};
      CHECK(t.pfnCreateVertexShaderFunc(device, &invalid, vs) == E_INVALIDARG && invalid.ShaderHandle == (HANDLE)(uintptr_t)0x222);
      CHECK(creates == 1 && attempts == 1);
      CHECK(t.pfnCreatePixelShader(device, &p, ps) == S_OK && creates == 2);
      CHECK(t.pfnSetVertexShaderFunc(device, a.ShaderHandle) == S_OK);
      CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK && has_programmable_shaders(&f.legacy));
      f.device.dirty = DIRTY_VERTEX_BUFFERS;
      CHECK(t.pfnSetVertexShaderFunc(device, a.ShaderHandle) == S_OK && f.device.dirty == DIRTY_VERTEX_BUFFERS);
      CHECK(t.pfnSetPixelShader(device, a.ShaderHandle) == E_INVALIDARG);
      CHECK(t.pfnSetVertexShaderFunc(device, (HANDLE)(uintptr_t)0xdead) == E_INVALIDARG);
      CHECK(t.pfnDeletePixelShader(device, a.ShaderHandle) == E_INVALIDARG);
      LegacyDevice other;
      other.slot.state = &f.device;
      CHECK(t.pfnSetVertexShaderFunc(&other, a.ShaderHandle) == E_INVALIDARG);
      D3DDDIARG_DRAWPRIMITIVE draw{};
      draw.PrimitiveType = D3DPT_TRIANGLELIST;
      draw.PrimitiveCount = 1;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_NOTAVAILABLE);
      // Current candidate must not render fixed function in place of a bound PS/VS.
      const UINT different[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40001, 0xffff};
      D3DDDIARG_CREATEPIXELSHADER retry{sizeof(different), (HANDLE)(uintptr_t)0x333};
      backendResult = VK_ERROR_OUT_OF_HOST_MEMORY;
      CHECK(t.pfnCreatePixelShader(device, &retry, different) == E_OUTOFMEMORY && retry.ShaderHandle == (HANDLE)(uintptr_t)0x333);
      CHECK(creates == 2 && has_programmable_shaders(&f.legacy));
      backendResult = VK_SUCCESS;
      CHECK(t.pfnCreatePixelShader(device, &retry, different) == S_OK && creates == 3);
      f.device.submitted = 7;
      CHECK(t.pfnDeleteVertexShaderFunc(device, a.ShaderHandle) == S_OK && destroys == 0);
      CHECK(t.pfnDeleteVertexShaderFunc(device, a.ShaderHandle) == E_INVALIDARG);
      CHECK(t.pfnSetVertexShaderFunc(device, b.ShaderHandle) == S_OK);
      CHECK(t.pfnDeletePixelShader(device, retry.ShaderHandle) == S_OK);
      CHECK(t.pfnDeletePixelShader(device, p.ShaderHandle) == S_OK);
      f.device.lost = D3DDDIERR_DEVICEREMOVED;
      CHECK(t.pfnSetVertexShaderFunc(device, nullptr) == D3DDDIERR_DEVICEREMOVED);
      CHECK(t.pfnDeleteVertexShaderFunc(device, b.ShaderHandle) == S_OK); // cleanup remains legal after loss
      CHECK(!has_programmable_shaders(&f.legacy));
      f.device.lost = S_OK; // CPU fixture only; not device recovery.
      completed = 6;
      retire(&f.device);
      CHECK(destroys == 0);
      completed = 7;
      retire(&f.device);
      CHECK(destroys == creates);
   }
   CHECK(destroys == creates);
   std::printf("legacy9 shader DDI: %u CPU checks passed (counting backend, no pixels)\n", checks);
}
