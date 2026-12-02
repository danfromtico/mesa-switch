/* SPDX-License-Identifier: MIT
 * Native legacy shader objects use the common compiler/program/retirement path.
 */
#include "tgd3d_legacy9.h"
#include "tgd3d_legacy9_shader.h"

namespace tgd3d::legacy9 {
namespace {
struct ShaderObject {
   LegacyDevice *owner;
   ShaderStage stage;
   bool ready = false;
   alignas(Shader) BYTE storage[sizeof(Shader)];
   ~ShaderObject() {
      if (ready) owner->graphics.pfnDestroyShader(owner->handle(), {storage});
   }
};
}

struct ShaderState {
   std::unordered_map<HANDLE, std::unique_ptr<ShaderObject>> objects;
   ShaderObject *bound[2]{};
};

namespace {
HRESULT create(LegacyDevice *dev, const UINT *code, UINT bytes, ShaderStage stage, HANDLE *out)
{
   if (!dev || !out) return E_INVALIDARG;
   DeviceDdiScope scope(dev->slot.state);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   try {
      ShaderError error;
      const auto source = ShaderSource::snapshot(code, bytes, stage, error);
      if (!source) return error == ShaderError::Unsupported ? D3DERR_NOTAVAILABLE : E_INVALIDARG;
      if (!dev->shaderState) dev->shaderState = new ShaderState();
      auto object = std::unique_ptr<ShaderObject>(new ShaderObject{dev, stage});
      const HRESULT hr = create_legacy9_shader(dev->slot.state, source, reinterpret_cast<Shader *>(object->storage));
      if (FAILED(hr)) return hr;
      object->ready = true;
      HANDLE handle = object.get();
      dev->shaderState->objects.emplace(handle, std::move(object));
      *out = handle; // Publish only after compilation and ownership registration.
      return S_OK;
   } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
   }
}

ShaderObject *lookup(LegacyDevice *dev, HANDLE handle, ShaderStage stage)
{
   if (!dev->shaderState || !handle) return nullptr;
   const auto it = dev->shaderState->objects.find(handle);
   return it == dev->shaderState->objects.end() || it->second->stage != stage ? nullptr : it->second.get();
}

HRESULT bind(LegacyDevice *dev, HANDLE handle, ShaderStage stage)
{
   if (!dev) return E_INVALIDARG;
   DeviceDdiScope scope(dev->slot.state);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   ShaderObject *object = lookup(dev, handle, stage);
   if (handle && !object) return E_INVALIDARG;
   if (dev->shaderState) dev->shaderState->bound[uint32_t(stage)] = object;
   return S_OK;
}

HRESULT destroy(LegacyDevice *dev, HANDLE handle, ShaderStage stage)
{
   if (!dev) return E_INVALIDARG;
   DeviceDdiScope scope(dev->slot.state);
   ShaderObject *object = lookup(dev, handle, stage);
   if (!object) return E_INVALIDARG;
   auto &s = *dev->shaderState;
   if (s.bound[uint32_t(stage)] == object) s.bound[uint32_t(stage)] = nullptr;
   // Common DestroyShader unbinds any graphics reference and retires the
   // shared program after its last WDDM sequence, including device-loss cleanup.
   s.objects.erase(handle);
   return S_OK;
}

HRESULT APIENTRY create_vs(HANDLE handle, D3DDDIARG_CREATEVERTEXSHADERFUNC *args, const UINT *code)
{
   return args ? create(static_cast<LegacyDevice *>(handle), code, args->Size, ShaderStage::Vertex, &args->ShaderHandle) : E_INVALIDARG;
}
HRESULT APIENTRY create_ps(HANDLE handle, D3DDDIARG_CREATEPIXELSHADER *args, const UINT *code)
{
   return args ? create(static_cast<LegacyDevice *>(handle), code, args->CodeSize, ShaderStage::Pixel, &args->ShaderHandle) : E_INVALIDARG;
}
HRESULT APIENTRY bind_vs(HANDLE dev, HANDLE shader) { return bind(static_cast<LegacyDevice *>(dev), shader, ShaderStage::Vertex); }
HRESULT APIENTRY bind_ps(HANDLE dev, HANDLE shader) { return bind(static_cast<LegacyDevice *>(dev), shader, ShaderStage::Pixel); }
HRESULT APIENTRY destroy_vs(HANDLE dev, HANDLE shader) { return destroy(static_cast<LegacyDevice *>(dev), shader, ShaderStage::Vertex); }
HRESULT APIENTRY destroy_ps(HANDLE dev, HANDLE shader) { return destroy(static_cast<LegacyDevice *>(dev), shader, ShaderStage::Pixel); }
}

bool has_programmable_shaders(const LegacyDevice *dev)
{
   DeviceDdiScope scope(dev->slot.state);
   return dev->shaderState && (dev->shaderState->bound[0] || dev->shaderState->bound[1]);
}

void destroy_shader_state(LegacyDevice *dev)
{
   DeviceDdiScope scope(dev->slot.state);
   delete dev->shaderState;
   dev->shaderState = nullptr;
}

void install_shader_functions(D3DDDI_DEVICEFUNCS *table)
{
   table->pfnCreateVertexShaderFunc = create_vs;
   table->pfnCreatePixelShader = create_ps;
   table->pfnSetVertexShaderFunc = bind_vs;
   table->pfnSetPixelShader = bind_ps;
   table->pfnDeleteVertexShaderFunc = destroy_vs;
   table->pfnDeletePixelShader = destroy_ps;
}
} // namespace tgd3d::legacy9
