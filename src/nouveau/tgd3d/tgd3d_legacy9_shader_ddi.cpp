/* SPDX-License-Identifier: MIT
 * Native legacy shader objects use the common compiler/program/retirement path.
 */
#include "tgd3d_legacy9.h"
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_constants.h"
#include <cstring>

namespace tgd3d::legacy9 {
namespace {
struct ShaderObject {
   LegacyDevice *owner;
   ShaderStage stage;
   bool ready = false, samplersNative = false;
   bool linePerspective = false;
   alignas(Shader) BYTE storage[sizeof(Shader)];
   std::vector<std::unique_ptr<ShaderObject>> links;
   std::vector<uint8_t> linkIdentity;
   std::shared_ptr<const dxbc_spv::ir::IoMap> activeOutputs;
   ShaderObject *activeLink = nullptr;
   Shader *shader() { return reinterpret_cast<Shader *>(storage); }
   void compiled() {
      ready = true;
      samplersNative = shader_native_bindings(stage, shader()->samplerMask, shader()->srvMask, shader()->legacy->major() == 1);
   }
   ~ShaderObject() {
      if (ready) owner->graphics.pfnDestroyShader(owner->handle(), {storage});
   }
};
}

namespace {
struct UniformBuffer {
   LegacyDevice *owner;
   bool ready = false;
   UINT capacity = 0;
   alignas(Resource) BYTE storage[sizeof(Resource)];
   ~UniformBuffer() { if (ready) owner->graphics.pfnDestroyResource(owner->handle(), {storage}); }
};
struct Parameters {
   std::unique_ptr<UniformBuffer> gpu;
   std::vector<uint32_t> values;
   bool dirty = true;
   uint64_t stateVersion = 0;
};
}

struct ShaderState {
   std::unordered_map<HANDLE, std::unique_ptr<ShaderObject>> objects;
   ShaderObject *bound[2]{};
   ShaderConstants constants;
   std::array<std::array<Parameters, shader_buffer_count>, 2> parameters;
   std::vector<std::unique_ptr<ShaderObject>> generated;
   ShaderObject *activeFixed[2]{};
   std::shared_ptr<const ShaderSource> activeFixedSource[2];
   std::array<Parameters, 2> fixedFloats;
   std::vector<std::unique_ptr<ShaderObject>> lineGeometries;
   ShaderObject *activeLine = nullptr;
   std::shared_ptr<const dxbc_spv::ir::IoMap> activeLineOutputs;
   Parameters lineViewport;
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
      object->compiled();
      HANDLE handle = object.get();
      dev->shaderState->objects.emplace(handle, std::move(object));
      *out = handle; // Publish only after compilation and ownership registration.
      return S_OK;
   } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
   }
}

HRESULT compile_object(LegacyDevice *dev, const std::shared_ptr<const ShaderSource> &source,
                       std::unique_ptr<ShaderObject> &result)
{
   if (!source) return D3DERR_NOTAVAILABLE;
   auto object = std::unique_ptr<ShaderObject>(new ShaderObject{dev, source->stage()});
   const HRESULT hr = create_legacy9_shader(dev->slot.state, source, object->shader());
   if (FAILED(hr)) return hr;
   object->compiled();
   result = std::move(object);
   return S_OK;
}

uint32_t float_bits(float value)
{
   uint32_t result;
   std::memcpy(&result, &value, sizeof(result));
   return result;
}

HRESULT upload_stage(LegacyDevice *dev, ShaderState &state, ShaderStage stage, Shader *shader,
                     const FixedShader *fixed)
{
   const auto reflection = shader->legacy->reflection();
   if (!reflection) return D3DERR_NOTAVAILABLE;
   if (shader->cbMask & ~((1u << shader_buffer_count) - 1)) return E_INVALIDARG;
   std::array<D3D10DDI_HRESOURCE, shader_buffer_count> buffers{};
   for (uint32_t slot = 0; slot < shader_buffer_count; ++slot) {
      if (!(shader->cbMask & (1u << slot))) continue;
      const bool fixedFloat = fixed && slot == uint32_t(ShaderBuffer::Float);
      auto &p = fixedFloat ? state.fixedFloats[uint32_t(stage)] : state.parameters[uint32_t(stage)][slot];
      const auto bank = ShaderBuffer(slot);
      const UINT bytes = reflection->bufferBytes[slot];
      if (!bytes || bytes > 65536) return E_INVALIDARG;
      const void *data;
      if (fixedFloat) {
         if (!fixed->constants || bytes > fixed->constantBytes) return E_INVALIDARG;
         data = fixed->constants;
         p.dirty |= p.stateVersion != fixed->constantVersion;
      } else if (slot < 3) {
         if (bytes > state.constants.bytes(stage, bank)) return E_INVALIDARG;
         data = state.constants.data(stage, bank);
      } else if (bank == ShaderBuffer::AlphaTest || bank == ShaderBuffer::Fog || bank == ShaderBuffer::Point || bank == ShaderBuffer::ClipPlanes) {
         const bool alpha = bank == ShaderBuffer::AlphaTest;
         const bool point = bank == ShaderBuffer::Point;
         const bool clip = bank == ShaderBuffer::ClipPlanes;
         const uint64_t version = clip ? dev->clip.version : point ? dev->points.version : alpha ? dev->fragment.alphaVersion : dev->fragment.fogVersion;
         if (p.stateVersion != version) {
            const auto update = [&](const auto &words) {
               if (bytes != words.size() * sizeof(uint32_t)) return false;
               if (p.values.size() != words.size() || std::memcmp(p.values.data(), words.data(), bytes)) {
                  p.values.assign(words.begin(), words.end());
                  p.dirty = true;
               }
               return true;
            };
            const bool valid = clip ? update(dev->clip.words()) : point ? update(dev->points.words(stage == ShaderStage::Pixel, dev->slot.state->caps->maxPointSize)) :
               alpha ? update(dev->fragment.alpha_words()) : update(dev->fragment.fog_words());
            if (!valid) return E_INVALIDARG;
            p.stateVersion = version; // CPU snapshot; p.dirty retains any failed GPU upload.
         }
         data = p.values.data();
      } else {
         if (p.values.empty()) {
            p.values.resize((bytes + 3) / 4);
            if (bank == ShaderBuffer::Sampler) {
               if (p.values.size() != 7 * shader_sampler_count(stage)) return E_INVALIDARG;
               dev->samplerBindingDirty[uint32_t(stage)] |= shader_sampler_mask(stage);
               for (size_t i = 0; i < p.values.size(); i += 7) {
                  p.values[i] = shader_sampler_type(0);
                  p.values[i + 3] = 1; // Null texture until the sampler path is bound.
                  p.values[i + 5] = 1; // Scalar U32 bool: depth reference clamp.
                  p.values[i + 6] = float_bits(1.0f);
               }
            }
         }
         if (p.values.size() * 4 < bytes) return E_INVALIDARG;
         if (bank == ShaderBuffer::Sampler) {
            if (p.values.size() != 7 * shader_sampler_count(stage)) return E_INVALIDARG;
            auto &dirty = dev->samplerBindingDirty[uint32_t(stage)];
            if (dirty & ~shader_sampler_mask(stage)) return E_INVALIDARG;
            // O(changed bindings), not a full per-draw scan. Once values are
            // captured here, GPU upload failure is retained by p.dirty below.
            for (uint32_t mask = dirty; mask; mask &= mask - 1) {
               const uint32_t index = __builtin_ctz(mask);
               const auto *texture = dev->sampled[shader_sampler_base(stage) + index];
               const uint32_t type = shader_sampler_type(texture ? texture->textureDimension() : 0);
               const uint32_t nullTexture = texture ? 0u : 1u;
               const uint32_t projected = stage == ShaderStage::Pixel ? (dev->projectedSamplers >> index) & 1u : 0u;
               auto &typeValue = p.values[index * 7];
               auto &projectionValue = p.values[index * 7 + 2];
               auto &nullValue = p.values[index * 7 + 3];
               if (typeValue != type || projectionValue != projected || nullValue != nullTexture) {
                  typeValue = type;
                  projectionValue = projected;
                  nullValue = nullTexture;
                  p.dirty = true;
               }
            }
            dirty = 0;
         }
         data = p.values.data();
      }
      if (!p.gpu || p.gpu->capacity < bytes) {
         auto next = std::unique_ptr<UniformBuffer>(new UniformBuffer{dev});
         next->capacity = (bytes + 15) & ~15u;
         D3D10DDI_MIPINFO mip{next->capacity, 1, 1, next->capacity, 1, 1};
         D3D10DDIARG_CREATERESOURCE desc{};
         desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
         desc.Usage = D3D10_DDI_USAGE_DYNAMIC;
         desc.BindFlags = D3D10_DDI_BIND_CONSTANT_BUFFER;
         desc.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE;
         desc.pMipInfoList = &mip;
         desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
         dev->graphics.pfnCreateResource(dev->handle(), &desc, {next->storage}, {});
         if (FAILED(dev->error)) return dev->error;
         next->ready = true;
         p.gpu.swap(next); // Failure before this point preserves the old allocation.
         p.dirty = true;
      }
      if (p.dirty || (!fixedFloat && state.constants.dirty(stage, bank))) {
         D3D10DDI_MAPPED_SUBRESOURCE mapped{};
         dev->graphics.pfnDynamicConstantBufferMapDiscard(dev->handle(), {p.gpu->storage}, 0,
            D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
         if (FAILED(dev->error)) return dev->error;
         if (!mapped.pData) {
            dev->graphics.pfnDynamicConstantBufferUnmap(dev->handle(), {p.gpu->storage}, 0);
            return E_OUTOFMEMORY;
         }
         std::memcpy(mapped.pData, data, bytes);
         if (p.gpu->capacity > bytes) std::memset(static_cast<BYTE *>(mapped.pData) + bytes, 0, p.gpu->capacity - bytes);
         dev->graphics.pfnDynamicConstantBufferUnmap(dev->handle(), {p.gpu->storage}, 0);
         if (FAILED(dev->error)) return dev->error;
         p.dirty = false;
         if (fixedFloat) p.stateVersion = fixed->constantVersion;
         else state.constants.uploaded(stage, bank); // Never clear a failed upload or the application's fixed-stage bank.
      }
      buffers[slot] = {p.gpu->storage};
   }
   const auto bind = stage == ShaderStage::Vertex ? dev->graphics.pfnVsSetConstantBuffers : dev->graphics.pfnPsSetConstantBuffers;
   bind(dev->handle(), 0, shader_buffer_count, buffers.data());
   return dev->error;
}

template<typename Args>
HRESULT set_constants(HANDLE handle, const Args *args, const void *data, ShaderStage stage, ShaderBuffer bank)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev || !args) return E_INVALIDARG;
   DeviceDdiScope scope(dev->slot.state);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   const uint32_t limit = ShaderConstants::register_limit(stage, bank);
   if (args->Register > limit || args->Count > limit - args->Register || (args->Count && !data)) return E_INVALIDARG;
   if (!args->Count) return S_OK;
   try {
      if (!dev->shaderState) dev->shaderState = new ShaderState();
      const auto update = dev->shaderState->constants.update(stage, bank, args->Register, args->Count, data);
      return update == ConstantUpdate::Invalid ? E_INVALIDARG : S_OK;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

HRESULT APIENTRY set_vsf(HANDLE d, const D3DDDIARG_SETVERTEXSHADERCONST *a, const void *v) {
   return set_constants(d, a, v, ShaderStage::Vertex, ShaderBuffer::Float);
}
HRESULT APIENTRY set_vsi(HANDLE d, const D3DDDIARG_SETVERTEXSHADERCONSTI *a, const INT *v) {
   return set_constants(d, a, v, ShaderStage::Vertex, ShaderBuffer::Int);
}
HRESULT APIENTRY set_vsb(HANDLE d, const D3DDDIARG_SETVERTEXSHADERCONSTB *a, const BOOL *v) {
   return set_constants(d, a, v, ShaderStage::Vertex, ShaderBuffer::Bool);
}
HRESULT APIENTRY set_psf(HANDLE d, const D3DDDIARG_SETPIXELSHADERCONST *a, const FLOAT *v) {
   return set_constants(d, a, v, ShaderStage::Pixel, ShaderBuffer::Float);
}
HRESULT APIENTRY set_psi(HANDLE d, const D3DDDIARG_SETPIXELSHADERCONSTI *a, const INT *v) {
   return set_constants(d, a, v, ShaderStage::Pixel, ShaderBuffer::Int);
}
HRESULT APIENTRY set_psb(HANDLE d, const D3DDDIARG_SETPIXELSHADERCONSTB *a, const BOOL *v) {
   return set_constants(d, a, v, ShaderStage::Pixel, ShaderBuffer::Bool);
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

UINT programmable_shader_mask(const LegacyDevice *dev)
{
   DeviceDdiScope scope(dev->slot.state);
   return dev->shaderState ? (dev->shaderState->bound[0] ? 1u : 0u) | (dev->shaderState->bound[1] ? 2u : 0u) : 0;
}

bool has_programmable_shaders(const LegacyDevice *dev) { return programmable_shader_mask(dev) != 0; }

bool legacy_pixel_projection(const LegacyDevice *dev)
{
   const auto *state = dev ? dev->shaderState : nullptr;
   if (!state || !state->bound[1]) return false;
   const auto &source = state->bound[1]->shader()->legacy;
   return source->major() == 1 && source->minor() <= 3;
}

HRESULT prepare_programmable_shaders(LegacyDevice *dev, Shader **vertex, Shader **pixel, const FixedShader *fixed, bool linePerspective)
{
   if (!dev || !vertex || !pixel) return E_INVALIDARG;
   DeviceDdiScope scope(dev->slot.state);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   try {
      if (!dev->shaderState) {
         if (!fixed) return D3DERR_NOTAVAILABLE;
         dev->shaderState = new ShaderState();
      }
      auto *state = dev->shaderState;
      ShaderObject *objects[2]{state->bound[0], state->bound[1]};
      const FixedShader *fixedStages[2]{};
      HRESULT hr;
      for (uint32_t stage = 0; stage < 2; ++stage) {
         if (objects[stage]) continue;
         if (!fixed || !fixed[stage].source || uint32_t(fixed[stage].source->stage()) != stage)
            return D3DERR_NOTAVAILABLE;
         fixedStages[stage] = &fixed[stage];
         auto *object = state->activeFixed[stage];
         if (!object || state->activeFixedSource[stage] != fixed[stage].source) {
            object = nullptr;
            for (const auto &cached : state->generated)
               if (uint32_t(cached->stage) == stage && cached->shader()->legacy->code() == fixed[stage].source->code()) {
                  object = cached.get(); break;
               }
            if (!object) {
               std::unique_ptr<ShaderObject> next;
               if (FAILED(hr = compile_object(dev, fixed[stage].source, next))) return hr;
               object = next.get();
               state->generated.push_back(std::move(next));
            }
            state->activeFixed[stage] = object;
            state->activeFixedSource[stage] = fixed[stage].source;
         }
         objects[stage] = object;
      }
      auto &vs = *objects[0];
      auto &ps = *objects[1];
      // Generated fixed stages use the same immutable qualification, semantic
      // links, program interning and retirement as application shaders.
      if (!vs.shader()->legacy->explicit_vertex_inputs() || !vs.samplersNative || !ps.samplersNative ||
          (ps.shader()->outputRegisters & ~((1u << max_render_targets) - 1u)))
         return D3DERR_NOTAVAILABLE;
      auto *v = vs.shader();
      const auto signature = v->legacy->reflection();
      if (!signature) return D3DERR_NOTAVAILABLE;
      ShaderObject *linked = ps.activeLink;
      if (!linked || ps.activeOutputs != signature->outputs || linked->linePerspective != linePerspective) {
         const auto &identity = signature->outputIdentity;
         linked = nullptr;
         for (const auto &candidate : ps.links)
            if (candidate->linkIdentity == identity && candidate->linePerspective == linePerspective) { linked = candidate.get(); break; }
         if (!linked) {
            std::unique_ptr<ShaderObject> next;
            if (FAILED(hr = compile_object(dev, ShaderSource::link_pixel(ps.shader()->legacy, signature->outputs, linePerspective), next))) return hr;
            next->linkIdentity = identity;
            next->linePerspective = linePerspective;
            linked = next.get();
            ps.links.push_back(std::move(next));
         }
         ps.activeLink = linked;
         ps.activeOutputs = signature->outputs;
      }
      auto *p = linked->shader();
      if (FAILED(hr = upload_stage(dev, *state, ShaderStage::Vertex, v, fixedStages[0]))) return hr;
      if (FAILED(hr = upload_stage(dev, *state, ShaderStage::Pixel, p, fixedStages[1]))) return hr;
      dev->graphics.pfnVsSetShader(dev->handle(), {v});
      dev->graphics.pfnPsSetShader(dev->handle(), {p});
      if (FAILED(dev->error)) return dev->error;
      *vertex = v;
      *pixel = p;
      return S_OK;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

HRESULT prepare_line_shader(LegacyDevice *dev, Shader *vertex, const D3DDDIARG_VIEWPORTINFO &viewport,
                            uint64_t version, bool inclusive, uint32_t lastPrimitive)
{
   const auto h = dev->handle();
   if (!inclusive) {
      if (dev->slot.state->stage[STAGE_GS].shader) dev->graphics.pfnGsSetShader(h, {});
      return dev->error;
   }
   if (!dev->shaderState || !vertex || !vertex->legacy || !dev->slot.state->caps->geometryShader)
      return D3DERR_NOTAVAILABLE;
   try {
      auto &state = *dev->shaderState;
      const auto signature = vertex->legacy->reflection();
      if (!signature) return D3DERR_NOTAVAILABLE;
      if (!state.activeLine || state.activeLineOutputs != signature->outputs) {
         ShaderObject *object = nullptr;
         for (const auto &cached : state.lineGeometries)
            if (cached->linkIdentity == signature->outputIdentity) { object = cached.get(); break; }
         if (!object) {
            std::unique_ptr<ShaderObject> next;
            const HRESULT hr = compile_object(dev, ShaderSource::line_geometry(vertex->legacy), next);
            if (FAILED(hr)) return hr;
            next->linkIdentity = signature->outputIdentity;
            object = next.get();
            state.lineGeometries.push_back(std::move(next));
         }
         state.activeLine = object;
         state.activeLineOutputs = signature->outputs;
      }
      auto &p = state.lineViewport;
      if (p.stateVersion != version || p.values.empty() || p.values[4] != lastPrimitive) {
         const float x = float(viewport.Width) * .5f, y = float(viewport.Height) * .5f;
         const std::array<uint32_t,8> words{float_bits(x), float_bits(-y),
            float_bits(float(viewport.X) + x + .5f), float_bits(float(viewport.Y) + y + .5f), lastPrimitive, 0, 0, 0};
         if (p.values.size() != words.size() || std::memcmp(p.values.data(), words.data(), sizeof(words))) {
            p.values.assign(words.begin(), words.end());
            p.dirty = true;
         }
         p.stateVersion = version;
      }
      if (!p.gpu) {
         auto next = std::unique_ptr<UniformBuffer>(new UniformBuffer{dev});next->capacity = 32;
         D3D10DDI_MIPINFO mip{32,1,1,32,1,1};D3D10DDIARG_CREATERESOURCE desc{};
         desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;desc.Usage = D3D10_DDI_USAGE_DYNAMIC;
         desc.BindFlags = D3D10_DDI_BIND_CONSTANT_BUFFER;desc.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE;
         desc.pMipInfoList = &mip;desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
         dev->graphics.pfnCreateResource(h, &desc, {next->storage}, {});
         if (FAILED(dev->error)) return dev->error;
         next->ready = true;p.gpu.swap(next);p.dirty = true;
      }
      if (p.dirty) {
         D3D10DDI_MAPPED_SUBRESOURCE mapped{};
         dev->graphics.pfnDynamicConstantBufferMapDiscard(h, {p.gpu->storage}, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
         if (FAILED(dev->error)) return dev->error;
         if (!mapped.pData) {
            dev->graphics.pfnDynamicConstantBufferUnmap(h, {p.gpu->storage}, 0);return E_OUTOFMEMORY;
         }
         std::memcpy(mapped.pData, p.values.data(), 32);
         dev->graphics.pfnDynamicConstantBufferUnmap(h, {p.gpu->storage}, 0);
         if (FAILED(dev->error)) return dev->error;
         p.dirty = false;
      }
      const D3D10DDI_HRESOURCE buffer{p.gpu->storage};dev->graphics.pfnGsSetConstantBuffers(h, 0, 1, &buffer);
      dev->graphics.pfnGsSetShader(h, {state.activeLine->shader()});
      return dev->error;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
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
   table->pfnSetVertexShaderConst = set_vsf;
   table->pfnSetVertexShaderConstI = set_vsi;
   table->pfnSetVertexShaderConstB = set_vsb;
   table->pfnSetPixelShaderConst = set_psf;
   table->pfnSetPixelShaderConstI = set_psi;
   table->pfnSetPixelShaderConstB = set_psb;
}
} // namespace tgd3d::legacy9
