/* SPDX-License-Identifier: MIT */
#pragma once
#include "tgd3d_legacy9_fragment.h"
#include "tgd3d_legacy9_point.h"
#include "tgd3d_legacy9_clip.h"
#include "tgd3d.h"
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_buffer.h"
#include "tgd3d_legacy9_texture.h"
#include "tgd3d_legacy9_formats.h"
#include "tgd3d_legacy9_multisample.h"
#include "tgd3d_legacy9_registry.h"
#include <d3d9.h>
#include <memory>
#include <unordered_set>
namespace tgd3d::legacy9 {

HRESULT APIENTRY get_caps(HANDLE adapter, const D3DDDIARG_GETCAPS *query);

constexpr UINT max_vertex_index = 0xfffff;
constexpr UINT max_primitives = 0xfffff;
constexpr UINT max_stream_stride = 0xffff;
constexpr UINT max_vertex_streams = 16;
constexpr UINT max_render_targets = 4;
// SDK d3dnthal.h: _NT_D3DPMISCCAPS_FOGINFVF. This driver/runtime-only
// capability is omitted from the public d3d9caps.h and required for SM2/3.
constexpr UINT caps_fog_in_fvf = 0x00002000u;

struct DrawState;
struct ShaderState;
struct Surface;
struct LegacyQuery;
struct LegacyDevice;
void draw_texture_changed(LegacyDevice *dev, UINT index);

inline constexpr D3DDDIQUERYTYPE query_types[] = {
   D3DDDIQUERYTYPE_EVENT, D3DDDIQUERYTYPE_OCCLUSION,
   D3DDDIQUERYTYPE_TIMESTAMP, D3DDDIQUERYTYPE_TIMESTAMPDISJOINT, D3DDDIQUERYTYPE_TIMESTAMPFREQ,
};
inline UINT query_count(const VulkanCaps &caps) { return caps.timestampValidBits ? UINT(std::size(query_types)) : 2u; }

struct LegacyDevice {
   DeviceSlot slot{};
   D3D10DDI_DEVICEFUNCS graphics{};
   HRESULT error = S_OK;
   PFND3DDDI_PRESENTCB present = nullptr;
   Surface *surfaces = nullptr;
   HandleIndex<Surface> surfaceIndex; // Addresses of `surfaces`, for handle lookup.
   std::unordered_set<LegacyQuery *> queries;
   std::array<Surface *, max_render_targets> targets{};
   std::array<UINT, max_render_targets> targetSubresources{};
   Surface *depthTarget = nullptr;
   std::array<Surface *, max_vertex_streams> vertexStreams{};
   Surface *indexStream = nullptr;
   std::array<Surface *, legacy_sampler_count> sampled{}; // PS 0..15, VS 16..19.
   uint32_t samplerBindingDirty[2]{};
   uint32_t projectedSamplers = 0; // D3DTTFF_PROJECTED; consumed by PS 1.1..1.3.
   FragmentParameters fragment;
   PointParameters points;
   ClipParameters clip;
   // Projection-derived runtime state, updated even when W buffering is off.
   // Our advertised Z-buffer path does not consume this as a ZRange or fog input.
   D3DDDIARG_WINFO wInfo{1.f, 1.f};
   void bind_texture(UINT index, Surface *texture);
   DrawState *draw = nullptr;
   ShaderState *shaderState = nullptr;
   D3D10DDI_HDEVICE handle() { return {&slot}; }
   void begin() { error = slot.state->lost; }
};

inline Device *legacy_scope_device(HANDLE h)
{
   return h ? static_cast<LegacyDevice *>(h)->slot.state : nullptr;
}

#define TGD3D_LEGACY9_ENTRY(table, member, function) \
   (table)->member = TGD3D_WRAPPED_FN(table, member, function, ::tgd3d::legacy9::legacy_scope_device)

struct LegacyQuery {
   D3DDDIQUERYTYPE type;
   alignas(Query) BYTE storage[sizeof(Query)];
   D3D10DDI_HQUERY handle() { return {storage}; }
   Query *common() { return reinterpret_cast<Query *>(storage); }
};

struct LegacyColorView { alignas(View) BYTE bytes[sizeof(View)]; };

struct TextureLevel {
   UINT width, height, pitch, depth = 1, slicePitch = 0;
   std::unique_ptr<BYTE[]> owned;
   std::unique_ptr<LegacyColorView> colorView;
   BYTE *bytes = nullptr;
   RECT area{}, pendingUpload{};
   D3D10_DDI_BOX volumeArea{}, pendingVolumeUpload{};
   bool locked = false, write = false, cpuCurrent = true;
};

struct Surface {
   LegacyDevice *owner;
   Surface *next = nullptr;
   UINT width, height;
   UINT samples = 1;
   DXGI_FORMAT format;
   const ColorFormat *colorFormat = nullptr;
   std::unique_ptr<BYTE[]> ownedBytes;
   std::unique_ptr<TextureLevel[]> texture;
   UINT levels = 0, lockedLevels = 0;
   bool needsTextureUpload = false, cube = false, volume = false, srgbReady = false;
   UINT textureDimension() const { return volume ? 2 : cube ? 1 : 0; }
   UINT subresources() const { return texture ? texture_subresource_count(levels, cube) : 1; }
   UINT indexSize = 0; // Zero for vertex buffers, two or four bytes for index buffers.
   BufferUploadState bufferUpload;
   IndexValidation indexValidation;
   UINT lockedOffset = 0, lockedBytes = 0;
   bool mightDrawLocked = false, allowLockedDraw = false;
   bool isBuffer() const { return format == DXGI_FORMAT_UNKNOWN; }
   BYTE *bufferData() const { return external ? external : ownedBytes.get(); }
   bool system, target, lockable, locked = false, write = false, hasShadow = false, shadowCurrent = false;
   bool externallyWritable = false;
   bool depthTarget = false, stencil = false;
   BYTE *external = nullptr;
   UINT externalPitch = 0;
   RECT lockedArea{};
   alignas(Resource) BYTE image[sizeof(Resource)];
   alignas(Resource) BYTE shadow[sizeof(Resource)];
   alignas(View) BYTE view[sizeof(View)], srgbView[sizeof(View)];
   D3D10DDI_HRESOURCE resource() { return {image}; }
   D3D10DDI_HRESOURCE staging() { return system ? resource() : D3D10DDI_HRESOURCE{shadow}; }
   D3D10DDI_HRENDERTARGETVIEW rtv(UINT sub = 0) { return {texture ? texture[sub].colorView->bytes : view}; }
   D3D10DDI_HDEPTHSTENCILVIEW dsv() { return {view}; }
   UINT pixelBytes() const { return format_info(format)->bytes; }
   UINT blockSize() const { return (format_info(format)->flags & FMT_BC) ? 4 : 1; }
   UINT rowBytes(UINT width) const { return texture_blocks(width, blockSize()) * pixelBytes(); }
   UINT rowCount(UINT height) const { return texture_blocks(height, blockSize()); }
   size_t byteColumn(UINT x) const { return size_t(x / blockSize()) * pixelBytes(); }
   bool alphaOne() const { return (colorFormat && colorFormat->opaque) || (format_info(format)->flags & FMT_ALPHA_ONE); }
   bool sameFormat(const Surface &other) const {
      return format == other.format && (!colorFormat || !other.colorFormat || colorFormat == other.colorFormat);
   }
   UINT subWidth(UINT sub = 0) const { return texture ? texture[sub].width : width; }
   UINT subHeight(UINT sub = 0) const { return texture ? texture[sub].height : height; }
   bool subLocked(UINT sub = 0) const { return texture ? texture[sub].locked : locked; }
   RECT bounds(UINT sub = 0) const { return {0, 0, LONG(subWidth(sub)), LONG(subHeight(sub))}; }
};

// Runtime handles are compared with registered surfaces before any dereference.
inline Surface *find_surface(LegacyDevice *dev, HANDLE handle)
{
   return find_linked(dev->surfaceIndex, dev->surfaces, handle);
}

inline void register_surface(LegacyDevice *dev, Surface *surface)
{
   surface->next = dev->surfaces;
   dev->surfaces = surface;
   dev->surfaceIndex.insert(surface);
}

inline void LegacyDevice::bind_texture(UINT index, Surface *texture) {
   const auto *previous = sampled[index];
   if (bool(previous) != bool(texture) ||
       (previous && texture && previous->textureDimension() != texture->textureDimension())) {
      const auto stage = index < pixel_sampler_count ? ShaderStage::Pixel : ShaderStage::Vertex;
      samplerBindingDirty[uint32_t(stage)] |= 1u << (index - shader_sampler_base(stage));
      draw_texture_changed(this, index);
   }
   sampled[index] = texture;
}

HRESULT create_texture(LegacyDevice *dev, D3DDDIARG_CREATERESOURCE *args, bool displayable);
HRESULT open_texture_view(Surface *surface);
HRESULT APIENTRY destroy_resource(HANDLE handle, HANDLE resource);
HRESULT APIENTRY texture_blt(HANDLE handle, const D3DDDIARG_TEXBLT1 *args);
HRESULT APIENTRY volume_blt(HANDLE handle, const D3DDDIARG_VOLUMEBLT1 *args);
HRESULT APIENTRY update_subresource(HANDLE handle, const D3DDDIARG_UPDATESUBRESOURCEUP *args);
HRESULT update_subresource_locked(LegacyDevice *dev, const D3DDDIARG_UPDATESUBRESOURCEUP *args);
HRESULT prepare_texture(Surface *surface);
HRESULT prepare_texture_subresource(Surface *surface, UINT subresource);
HRESULT texture_view(Surface *surface, bool srgb, D3D10DDI_HSHADERRESOURCEVIEW *view);
HRESULT texture_target_view(Surface *surface, UINT subresource);
HRESULT sync_texture_level(Surface *surface, UINT subresource, UINT mapFlags = 0);
HRESULT copy_color(Surface *dst, UINT dstSub, const RECT &dstRect, Surface *src, UINT srcSub, const RECT &srcRect);
VkSampleCountFlags target_sample_counts(Adapter *adapter, DXGI_FORMAT format, UINT bind);
HRESULT prepare_buffer(Surface *buffer);
void install_resource_functions(D3DDDI_DEVICEFUNCS *table);
void install_query_functions(D3DDDI_DEVICEFUNCS *table);
HRESULT lock_texture(Surface *texture, D3DDDIARG_LOCK *args);
HRESULT unlock_texture(Surface *texture, const D3DDDIARG_UNLOCK *args);
void install_draw_functions(D3DDDI_DEVICEFUNCS *table);
void install_shader_functions(D3DDDI_DEVICEFUNCS *table);
bool has_programmable_shaders(const LegacyDevice *dev);
UINT programmable_shader_mask(const LegacyDevice *dev);
bool legacy_pixel_projection(const LegacyDevice *dev);
struct FixedShader {
   std::shared_ptr<const ShaderSource> source;
   const float *constants = nullptr;
   UINT constantBytes = 0;
   uint64_t constantVersion = 0;
};
HRESULT prepare_programmable_shaders(LegacyDevice *dev, Shader **vertex, Shader **pixel,
                                    const FixedShader *fixed = nullptr, bool linePerspective = false);
HRESULT prepare_line_shader(LegacyDevice *dev, Shader *vertex, const D3DDDIARG_VIEWPORTINFO &viewport,
                            uint64_t version, bool inclusive, uint32_t lastPrimitive);
void destroy_shader_state(LegacyDevice *dev);
RECT clear_bounds(const LegacyDevice *dev);
void draw_target_changed(LegacyDevice *dev, UINT index = 0);
void draw_depth_changed(LegacyDevice *dev);
UINT white_diffuse_capacity(const LegacyDevice *dev);
void destroy_draw_state(LegacyDevice *dev);
}
