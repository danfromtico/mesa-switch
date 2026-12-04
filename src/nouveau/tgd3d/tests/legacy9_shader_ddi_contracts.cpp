/* SPDX-License-Identifier: MIT
 * Real D3D9 DDI -> SM1/2/3 -> shared compiler/cache/retirement, counting backend.
 * A CPU contract: no actual Vulkan/WDDM device, pixels, or runtime acceptance.
 */
#include "tgd3d_legacy9.h"
#include "tgd3d_shader_shortcut.h"
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_sampler.h"
#include "tgd3d_legacy9_depth.h"
#include <cstring>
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
      shader_fill_table(&legacy.graphics, CommonDdi::InsideLegacy9);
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

// CPU transport substitutes only allocation/map and the final GPU dispatch.
// Keep the production legacy DDI, shader compiler, and common state setters.
struct NativeIo {
   LegacyDevice *owner = nullptr;
   std::unordered_map<Resource *, std::vector<BYTE>> memory;
   std::unordered_map<Resource *, std::vector<std::vector<BYTE>>> images;
   std::unordered_map<View *, UINT> imageViews;
   std::vector<UINT> imageUpdateSubresources, imageUpdateDepthPitches;
   std::vector<D3D10_DDI_BOX> imageUpdateBoxes;
   UINT imageCreateAttempts = 0, imageCreates = 0, imageDestroys = 0, viewCreates = 0, viewDestroys = 0;
   bool failImageCreate = false, failViewCreate = false, failCopy = false, failReadMap = false;
   UINT imageCopies = 0, readMaps = 0, writeMaps = 0, targetViews = 0;
   HANDLE lastRuntimeResource = nullptr;
   UINT lastMisc = 0;
   Resource *openedSource = nullptr;
   std::array<float, 9> expected{};
   UINT cbMapAttempts = 0, vertexMaps = 0, draws = 0;
   UINT noOverwrites = 0, vertexDiscards = 0;
   UINT indexDiscards = 0, indexAppends = 0;
   bool failIndexMap = false, tearingDownDraw = false;
   UINT16 *changeIndexOnMap = nullptr;
   UINT samplerCreates = 0, samplerDestroys = 0, textureUploads = 0;
   UINT residentCreateAttempts = 0, residentCreates = 0, residentDestroys = 0;
   UINT immutableVertexCreateAttempts = 0;
   UINT bufferUpdateAttempts = 0, bufferUpdates = 0, expectedStride = 12, expectedOffset = 0;
   uint64_t bufferUploadBytes = 0;
   std::vector<std::pair<UINT, UINT>> bufferBoxes;
   bool failBufferCreate = false, failBufferUpload = false;
   UINT indexedDraws = 0, indexCreates = 0, indexDestroys = 0, indexUpdates = 0;
   UINT expectedIndexSize = 2, expectedIndexOffset = 0;
   INT expectedIndexBase = 0;
   bool failIndexCreate = false, failIndexUpload = false;
   D3D10_DDI_SAMPLER_DESC lastSampler{};
   std::unordered_map<Sampler *, D3D10_DDI_SAMPLER_DESC> samplerDescriptions;
   bool failConstantMap = false, failSamplerCreate = false, failTextureUpload = false;
   bool failVertexMap = false;
};
NativeIo *nativeIo;

void APIENTRY cpu_map(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE handle, UINT subresource,
                     D3D10_DDI_MAP mode, UINT, D3D10DDI_MAPPED_SUBRESOURCE *out)
{
   auto *r = static_cast<Resource *>(handle.pDrvPrivate);
   CHECK(subresource == 0 && nativeIo->memory.count(r));
   CHECK(mode == D3D10_DDI_MAP_WRITE_DISCARD ||
         ((r->bind == D3D10_DDI_BIND_VERTEX_BUFFER || r->bind == D3D10_DDI_BIND_INDEX_BUFFER) && mode == D3D10_DDI_MAP_WRITE_NOOVERWRITE));
   if (r->bind == D3D10_DDI_BIND_CONSTANT_BUFFER) {
      ++nativeIo->cbMapAttempts;
      if (nativeIo->failConstantMap) {
         nativeIo->failConstantMap = false;
         nativeIo->owner->error = E_OUTOFMEMORY;
         return;
      }
   } else if (r->bind == D3D10_DDI_BIND_INDEX_BUFFER) {
      if (nativeIo->changeIndexOnMap) {
         *nativeIo->changeIndexOnMap = UINT16_MAX;
         nativeIo->changeIndexOnMap = nullptr;
      }
      if (mode == D3D10_DDI_MAP_WRITE_NOOVERWRITE) ++nativeIo->indexAppends;
      else {
         ++nativeIo->indexDiscards;
         auto &bytes = nativeIo->memory.at(r);
         std::fill(bytes.begin(), bytes.end(), 0xcd);
      }
      if (nativeIo->failIndexMap) {
         nativeIo->failIndexMap = false;
         nativeIo->owner->error = E_OUTOFMEMORY;
         return;
      }
   } else {
      ++nativeIo->vertexMaps;
      if (mode == D3D10_DDI_MAP_WRITE_NOOVERWRITE) ++nativeIo->noOverwrites;
      else {
         ++nativeIo->vertexDiscards;
         auto &bytes = nativeIo->memory.at(r);
         std::fill(bytes.begin(), bytes.end(), 0xcd);
      }
      if (nativeIo->failVertexMap) {
         nativeIo->failVertexMap = false;
         nativeIo->owner->error = E_OUTOFMEMORY;
         return;
      }
   }
   out->pData = nativeIo->memory.at(r).data();
}

bool stream_offset(const VertexBinding &vb, UINT expected)
{
   // Snapshot streams carry the already rebased data at a ring-relative offset.
   return vb.buffer && (vb.buffer->usage == D3D10_DDI_USAGE_DYNAMIC ?
      !expected && !(vb.offset & 15) : vb.offset == expected);
}

void cpu_draw(D3D10DDI_HDEVICE h, UINT count, UINT start, INT base, bool indexed)
{
   auto *d = D(h);
   CHECK(count == 3 && !start && d->inputLayout && d->inputLayout->count == 1);
   CHECK(d->inputLayout->elements[0].Format == DXGI_FORMAT_R32G32B32_FLOAT && d->inputLayout->registerMask == 1);
   CHECK(d->stage[STAGE_VS].shader && d->stage[STAGE_PS].shader && d->stage[STAGE_VS].shader->legacy);
   const auto &source = d->stage[STAGE_VS].shader->legacy;
   CHECK(source->identity().size() == 20 + source->code().size() * 4);
   CHECK(d->viewports[0].TopLeftX == 0.5f && d->viewports[0].TopLeftY == 0.5f);
   CHECK(d->rasterizer && d->rasterizer->desc.ScissorEnable);
   const auto &vb = d->vb[0];
   CHECK(vb.stride == nativeIo->expectedStride && stream_offset(vb, nativeIo->expectedOffset) && nativeIo->memory.count(vb.buffer));
   const auto &bytes = nativeIo->memory.at(vb.buffer);
   if (indexed) {
      CHECK(d->indexBuffer && nativeIo->memory.count(d->indexBuffer));
      CHECK(d->indexOffset == nativeIo->expectedIndexOffset && base == nativeIo->expectedIndexBase);
      CHECK(d->indexFormat == (nativeIo->expectedIndexSize == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT));
   } else CHECK(!d->indexBuffer);
   for (UINT i = 0; i < 3; ++i) {
      int64_t vertex = i;
      if (indexed) {
         const auto &indices = nativeIo->memory.at(d->indexBuffer);
         const size_t at = d->indexOffset + size_t(start + i) * nativeIo->expectedIndexSize;
         CHECK(at + nativeIo->expectedIndexSize <= indices.size());
         UINT value = 0;
         std::memcpy(&value, indices.data() + at, nativeIo->expectedIndexSize);
         vertex = int64_t(value) + base;
         CHECK(vertex >= 0);
      }
      const uint64_t offset = vb.offset + uint64_t(vertex) * vb.stride + d->inputLayout->elements[0].AlignedByteOffset;
      CHECK(offset + 12 <= bytes.size());
      CHECK(!std::memcmp(bytes.data() + size_t(offset), nativeIo->expected.data() + 3 * i, 12));
   }
   ++nativeIo->draws;
   if (indexed) ++nativeIo->indexedDraws;
}

struct NativeFixture : Fixture {
   NativeIo io;
   Surface target{};
   NativeFixture() {
      nativeIo = &io;
      io.owner = &legacy;
      target.owner = &legacy;
      target.width = 96;
      target.height = 64;
      target.format = DXGI_FORMAT_R8G8B8A8_UNORM;
      adapter.vk.caps.maxImageDimension2D = 16384;
      adapter.vk.caps.maxImageDimension3D = 2048;
      adapter.vk.caps.maxSamplerAnisotropy = 16;
      adapter.vk.caps.maxSamplerLodBias = 16;
      adapter.vk.caps.nonSeamlessCubeMap = true;
      adapter.vk.caps.formatA4R4G4B4 = true;
      adapter.vk.caps.textureCompressionBC = true;
      legacy.targets[0] = &target;
      state_fill_table(&legacy.graphics, CommonDdi::InsideLegacy9);
      legacy.graphics.pfnCreateResource = [](D3D10DDI_HDEVICE d, const D3D10DDIARG_CREATERESOURCE *desc,
                                             D3D10DDI_HRESOURCE h, D3D10DDI_HRTRESOURCE rt) APIENTRY {
         if (desc->ResourceDimension != D3D10DDIRESOURCE_BUFFER) {
            CHECK(desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D || desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE ||
                  desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D);
            CHECK(desc->Usage == D3D10_DDI_USAGE_STAGING ? !desc->BindFlags :
               desc->Usage == D3D10_DDI_USAGE_DEFAULT && (desc->BindFlags & D3D10_DDI_BIND_SHADER_RESOURCE));
            CHECK(desc->ArraySize == (desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE ? 6u : 1u));
            CHECK(desc->MipLevels && desc->SampleDesc.Count == 1 &&
               (desc->Usage == D3D10_DDI_USAGE_STAGING ? desc->MapFlags != 0 : !desc->MapFlags));
            ++nativeIo->imageCreateAttempts;
            nativeIo->lastRuntimeResource = rt.handle;
            nativeIo->lastMisc = desc->MiscFlags;
            if (nativeIo->failImageCreate) {
               nativeIo->failImageCreate = false;
               nativeIo->owner->error = E_OUTOFMEMORY;
               return;
            }
            auto *r = new (h.pDrvPrivate) Resource();
            r->dev = D(d);
            r->bind = desc->BindFlags;
            r->usage = desc->Usage;
            r->dim = desc->ResourceDimension;
            r->cube = r->dim == D3D10DDIRESOURCE_TEXTURECUBE;
            r->kind = ResKind::Image;
            r->width = desc->pMipInfoList[0].TexelWidth;
            r->height = desc->pMipInfoList[0].TexelHeight;
            r->depth = desc->pMipInfoList[0].TexelDepth;
            r->mips = desc->MipLevels;
            r->arraySize = desc->ArraySize;
            r->format = desc->Format;
            const auto *format = format_info(r->format);
            const UINT texelBytes = format->bytes, block = (format->flags & FMT_BC) ? 4 : 1;
            std::vector<std::vector<BYTE>> contents(r->subresources());
            for (UINT sub = 0; sub < r->subresources(); ++sub) {
               const UINT mip = sub % r->mips, width = std::max(1u, r->width >> mip), height = std::max(1u, r->height >> mip);
               CHECK(desc->pMipInfoList[mip].TexelWidth == width && desc->pMipInfoList[mip].TexelHeight == height);
               const UINT columns = texture_blocks(width, block), rows = texture_blocks(height, block);
               const D3D10_DDIARG_SUBRESOURCE_UP up = desc->pInitialDataUP ? desc->pInitialDataUP[sub] : D3D10_DDIARG_SUBRESOURCE_UP{};
               CHECK(!up.pSysMem || up.SysMemPitch >= columns * texelBytes);
               const UINT depth = r->dim == D3D10DDIRESOURCE_TEXTURE3D ? std::max(1u, r->depth >> mip) : 1;
               CHECK(desc->pMipInfoList[mip].TexelDepth == depth && (!up.pSysMem || depth == 1 || up.SysMemSlicePitch >= columns * rows * texelBytes));
               contents[sub].resize(columns * rows * depth * texelBytes);
               for (UINT z = 0; up.pSysMem && z < depth; ++z)
                  for (UINT y = 0; y < rows; ++y)
                     std::memcpy(contents[sub].data() + (z * rows + y) * columns * texelBytes,
                        static_cast<const BYTE *>(up.pSysMem) + z * up.SysMemSlicePitch + y * up.SysMemPitch, columns * texelBytes);
            }
            CHECK(nativeIo->images.emplace(r, std::move(contents)).second);
            ++nativeIo->imageCreates;
            return;
         }
         CHECK(desc->Usage == D3D10_DDI_USAGE_DYNAMIC || desc->Usage == D3D10_DDI_USAGE_DEFAULT ||
            desc->Usage == D3D10_DDI_USAGE_IMMUTABLE);
         if (desc->Usage != D3D10_DDI_USAGE_DYNAMIC) {
            ++nativeIo->residentCreateAttempts;
            if (desc->Usage == D3D10_DDI_USAGE_IMMUTABLE) {
               ++nativeIo->immutableVertexCreateAttempts;
               CHECK(desc->BindFlags == D3D10_DDI_BIND_VERTEX_BUFFER &&
                  desc->pMipInfoList[0].TexelWidth == sizeof(uint32_t));
            }
            CHECK((desc->BindFlags == D3D10_DDI_BIND_VERTEX_BUFFER || desc->BindFlags == D3D10_DDI_BIND_INDEX_BUFFER) &&
               !desc->MapFlags && desc->pInitialDataUP);
            if (nativeIo->failBufferCreate || (desc->BindFlags == D3D10_DDI_BIND_INDEX_BUFFER && nativeIo->failIndexCreate)) {
               nativeIo->failBufferCreate = nativeIo->failIndexCreate = false;
               nativeIo->owner->error = E_OUTOFMEMORY;
               return;
            }
         }
         auto *r = new (h.pDrvPrivate) Resource();
         r->dev = D(d);
         r->bind = desc->BindFlags;
         r->usage = desc->Usage;
         r->dim = desc->ResourceDimension;
         r->kind = ResKind::Buffer;
         r->size = r->width = desc->pMipInfoList[0].TexelWidth;
         CHECK(r->bind == D3D10_DDI_BIND_CONSTANT_BUFFER || r->bind == D3D10_DDI_BIND_VERTEX_BUFFER || r->bind == D3D10_DDI_BIND_INDEX_BUFFER);
         CHECK(nativeIo->memory.emplace(r, std::vector<BYTE>(r->width)).second);
         if (desc->pInitialDataUP) {
            std::memcpy(nativeIo->memory.at(r).data(), desc->pInitialDataUP->pSysMem, r->width);
            nativeIo->bufferUploadBytes += r->width;
            ++nativeIo->residentCreates;
            if (r->bind == D3D10_DDI_BIND_INDEX_BUFFER) ++nativeIo->indexCreates;
         }
      };
      legacy.graphics.pfnDestroyResource = [](D3D10DDI_HDEVICE d, D3D10DDI_HRESOURCE h) APIENTRY {
         auto *dev = D(d);
         auto *r = static_cast<Resource *>(h.pDrvPrivate);
         if (nativeIo->images.erase(r)) ++nativeIo->imageDestroys;
         else CHECK(nativeIo->memory.erase(r) == 1);
         if ((r->usage == D3D10_DDI_USAGE_DEFAULT || r->usage == D3D10_DDI_USAGE_IMMUTABLE) &&
             r->dim == D3D10DDIRESOURCE_BUFFER) ++nativeIo->residentDestroys;
         for (auto &stage : dev->stage)
            for (UINT i = 0; i < D3D_CB_SLOTS; ++i)
               if (stage.cb[i] == r) { stage.cb[i] = nullptr; stage.cbDirty |= 1u << i; }
         for (auto &vb : dev->vb) if (vb.buffer == r) vb.buffer = nullptr;
         if (nativeIo->tearingDownDraw && r->bind == D3D10_DDI_BIND_INDEX_BUFFER && r->usage == D3D10_DDI_USAGE_DYNAMIC)
            CHECK(!dev->indexBuffer && !dev->indexOffset && dev->indexFormat == DXGI_FORMAT_R16_UINT);
         if (dev->indexBuffer == r) dev->indexBuffer = nullptr;
         if (r->bind == D3D10_DDI_BIND_INDEX_BUFFER && r->usage == D3D10_DDI_USAGE_DEFAULT) ++nativeIo->indexDestroys;
         r->~Resource();
      };
      install_resource_functions(&table);
      legacy.graphics.pfnCreateShaderResourceView = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATESHADERRESOURCEVIEW *desc,
            D3D10DDI_HSHADERRESOURCEVIEW object, D3D10DDI_HRTSHADERRESOURCEVIEW) APIENTRY {
         auto *r = static_cast<Resource *>(desc->hDrvResource.pDrvPrivate);
         CHECK(nativeIo->images.count(r) && desc->ResourceDimension == r->dim);
         const auto *resourceFormat = format_info(r->format), *viewFormat = format_info(desc->Format);
         CHECK(resourceFormat && viewFormat && !(viewFormat->flags & FMT_TYPELESS) &&
               (r->format == desc->Format || ((resourceFormat->flags & FMT_TYPELESS ||
                  r->bind & D3D10_DDI_BIND_RENDER_TARGET) && resourceFormat->family == viewFormat->family)));
         CHECK(desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE ?
            desc->TexCube.MipLevels == r->mips && !desc->TexCube.MostDetailedMip :
            desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D ?
               desc->Tex3D.MipLevels == r->mips && !desc->Tex3D.MostDetailedMip :
               desc->Tex2D.MipLevels == r->mips && desc->Tex2D.ArraySize == 1);
         if (nativeIo->failViewCreate) {
            nativeIo->failViewCreate = false;
            nativeIo->owner->error = E_OUTOFMEMORY;
            return;
         }
         auto *v = new (object.pDrvPrivate) View();
         v->dev = D(h);
         v->res = r;
         v->format = desc->Format;
         CHECK(nativeIo->imageViews.emplace(v, UINT(desc->ResourceDimension)).second);
         ++nativeIo->viewCreates;
      };
      legacy.graphics.pfnDestroyShaderResourceView = [](D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW object) APIENTRY {
         auto *d = D(h);
         auto *v = static_cast<View *>(object.pDrvPrivate);
         CHECK(v->dev == d && v->type == ViewType::SRV);
         for (auto &stage : d->stage)
            for (auto &bound : stage.srv)
               if (bound == v) { bound = nullptr; d->dirty |= DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS; }
         if (nativeIo->imageViews.erase(v)) ++nativeIo->viewDestroys;
         v->~View();
      };
      legacy.graphics.pfnCreateRenderTargetView = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERENDERTARGETVIEW *desc,
            D3D10DDI_HRENDERTARGETVIEW object, D3D10DDI_HRTRENDERTARGETVIEW) APIENTRY {
         auto *r = R(desc->hDrvResource);
         CHECK(nativeIo->images.count(r) && (r->bind & D3D10_DDI_BIND_RENDER_TARGET));
         CHECK(desc->ResourceDimension == r->dim);
         const UINT mip = r->cube ? desc->TexCube.MipSlice : desc->Tex2D.MipSlice;
         const UINT layer = r->cube ? desc->TexCube.FirstArraySlice : desc->Tex2D.FirstArraySlice;
         CHECK(mip < r->mips && layer < r->arraySize && (r->cube ? desc->TexCube.ArraySize : desc->Tex2D.ArraySize) == 1);
         if (nativeIo->failViewCreate) {
            nativeIo->failViewCreate = false; nativeIo->owner->error = E_OUTOFMEMORY; return;
         }
         auto *v = new (object.pDrvPrivate) View{};
         v->dev = D(h); v->res = r; v->type = ViewType::RTV; v->format = desc->Format;
         v->formatFlags = format_info(desc->Format)->flags;
         v->info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, layer, 1};
         CHECK(nativeIo->imageViews.emplace(v, UINT(desc->ResourceDimension)).second);
         ++nativeIo->viewCreates; ++nativeIo->targetViews;
      };
      legacy.graphics.pfnDestroyRenderTargetView = [](D3D10DDI_HDEVICE h, D3D10DDI_HRENDERTARGETVIEW object) APIENTRY {
         auto *v = static_cast<View *>(object.pDrvPrivate);
         CHECK(v->dev == D(h) && v->type == ViewType::RTV && nativeIo->imageViews.erase(v) == 1);
         v->~View(); ++nativeIo->viewDestroys;
      };
      legacy.graphics.pfnClearRenderTargetView = [](D3D10DDI_HDEVICE, D3D10DDI_HRENDERTARGETVIEW object, FLOAT color[4]) APIENTRY {
         auto *v = static_cast<View *>(object.pDrvPrivate);
         const UINT sub = v->info.subresourceRange.baseArrayLayer * v->res->mips + v->info.subresourceRange.baseMipLevel;
         auto &bytes = nativeIo->images.at(v->res).at(sub);
         const BYTE bgra[]{BYTE(color[2] * 255 + .5f), BYTE(color[1] * 255 + .5f), BYTE(color[0] * 255 + .5f), BYTE(color[3] * 255 + .5f)};
         for (size_t i = 0; i < bytes.size(); i += 4) std::memcpy(bytes.data() + i, bgra, 4);
      };
      legacy.graphics.pfnResourceCopyRegion = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE dst, UINT ds, UINT x, UINT y, UINT z,
            D3D10DDI_HRESOURCE src, UINT ss, const D3D10_DDI_BOX *box) APIENTRY {
         if (nativeIo->failCopy) { nativeIo->failCopy = false; nativeIo->owner->error = E_OUTOFMEMORY; return; }
         auto *s = R(src), *d = R(dst);
         CHECK(!z && nativeIo->images.count(s) && nativeIo->images.count(d));
         const UINT sw = s->mipWidth(ss % s->mips), sh = s->mipHeight(ss % s->mips), dw = d->mipWidth(ds % d->mips);
         const auto *format = format_info(s->format);
         const UINT bytes = format->bytes, block = (format->flags & FMT_BC) ? 4 : 1;
         CHECK(bytes == format_info(d->format)->bytes);
         const D3D10_DDI_BOX full{0, 0, 0, LONG(sw), LONG(sh), 1}; const auto &b = box ? *box : full;
         CHECK(b.left >= 0 && b.top >= 0 && b.right <= LONG(sw) && b.bottom <= LONG(sh) && !b.front && b.back == 1);
         CHECK(x + b.right - b.left <= dw && y + b.bottom - b.top <= d->mipHeight(ds % d->mips));
         // The real common copier snapshots overlapping image regions.
         const auto from = nativeIo->images.at(s).at(ss); auto &to = nativeIo->images.at(d).at(ds);
         for (UINT row = 0; row < texture_blocks(b.bottom - b.top, block); ++row)
            std::memcpy(to.data() + ((y / block + row) * texture_blocks(dw, block) + x / block) * bytes,
               from.data() + ((b.top / block + row) * texture_blocks(sw, block) + b.left / block) * bytes,
               texture_blocks(b.right - b.left, block) * bytes);
         ++nativeIo->imageCopies;
      };
      legacy.graphics.pfnResourceMap = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE res, UINT sub,
            D3D10_DDI_MAP mode, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out) APIENTRY {
         auto *r = R(res); CHECK(r->usage == D3D10_DDI_USAGE_STAGING &&
            (mode == D3D10_DDI_MAP_READ || mode == D3D10_DDI_MAP_WRITE));
         if (nativeIo->failReadMap) {
            CHECK(flags == D3D10_DDI_MAP_FLAG_DONOTWAIT);
            nativeIo->failReadMap = false; nativeIo->owner->error = DXGI_ERROR_WAS_STILL_DRAWING; return;
         }
         const auto *format = format_info(r->format); const UINT block = (format->flags & FMT_BC) ? 4 : 1;
         out->pData = nativeIo->images.at(r).at(sub).data(); out->RowPitch = texture_blocks(r->mipWidth(sub % r->mips), block) * format->bytes;
         out->DepthPitch = out->RowPitch * texture_blocks(r->mipHeight(sub % r->mips), block);
         if (mode == D3D10_DDI_MAP_READ) ++nativeIo->readMaps; else ++nativeIo->writeMaps;
      };
      legacy.graphics.pfnResourceUnmap = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE res, UINT sub) APIENTRY {
         CHECK(nativeIo->images.count(R(res)) && sub < R(res)->subresources());
      };
      legacy.graphics.pfnDynamicConstantBufferMapDiscard = cpu_map;
      legacy.graphics.pfnDynamicIABufferMapDiscard = cpu_map;
      legacy.graphics.pfnDynamicIABufferMapNoOverwrite = cpu_map;
      legacy.graphics.pfnDynamicConstantBufferUnmap = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE h, UINT) APIENTRY {
         CHECK(nativeIo->memory.count(static_cast<Resource *>(h.pDrvPrivate)));
      };
      legacy.graphics.pfnDynamicIABufferUnmap = legacy.graphics.pfnDynamicConstantBufferUnmap;
      legacy.graphics.pfnCreateSampler = [](D3D10DDI_HDEVICE d, const D3D10_DDI_SAMPLER_DESC *desc,
                                            D3D10DDI_HSAMPLER h, D3D10DDI_HRTSAMPLER) APIENTRY {
         if (nativeIo->failSamplerCreate) {
            nativeIo->failSamplerCreate = false;
            nativeIo->owner->error = E_OUTOFMEMORY;
            return;
         }
         nativeIo->lastSampler = *desc;
         auto *s = new (h.pDrvPrivate) Sampler{D(d), (VkSampler)(uintptr_t)(++nativeIo->samplerCreates)};
         CHECK(nativeIo->samplerDescriptions.emplace(s, *desc).second);
      };
      legacy.graphics.pfnDestroySampler = [](D3D10DDI_HDEVICE h, D3D10DDI_HSAMPLER object) APIENTRY {
         auto *d = D(h);
         auto *s = static_cast<Sampler *>(object.pDrvPrivate);
         CHECK(s->dev == d && s->sampler && nativeIo->samplerDescriptions.erase(s) == 1);
         for (auto &stage : d->stage)
            for (auto &bound : stage.sampler)
               if (bound == s) { bound = nullptr; d->dirty |= DIRTY_TEXTURES; }
         s->~Sampler();
         ++nativeIo->samplerDestroys;
      };
      legacy.graphics.pfnResourceUpdateSubresourceUP = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE h, UINT subresource,
            const D3D10_DDI_BOX *box, const void *data, UINT pitch, UINT depthPitch) APIENTRY {
         const auto *r = static_cast<Resource *>(h.pDrvPrivate);
         if (r->dim == D3D10DDIRESOURCE_BUFFER) {
            CHECK(r->usage == D3D10_DDI_USAGE_DEFAULT && (r->bind == D3D10_DDI_BIND_VERTEX_BUFFER || r->bind == D3D10_DDI_BIND_INDEX_BUFFER));
            CHECK(!subresource && box && data && box->left >= 0 && box->right <= LONG(r->width));
            CHECK(!box->top && !box->front && box->bottom == 1 && box->back == 1 && pitch == UINT(box->right - box->left));
            ++nativeIo->bufferUpdateAttempts;
            if (nativeIo->failBufferUpload || (r->bind == D3D10_DDI_BIND_INDEX_BUFFER && nativeIo->failIndexUpload)) {
               nativeIo->failBufferUpload = nativeIo->failIndexUpload = false;
               nativeIo->owner->error = E_OUTOFMEMORY;
               return;
            }
            std::memcpy(nativeIo->memory.at(const_cast<Resource *>(r)).data() + box->left, data, pitch);
            nativeIo->bufferBoxes.emplace_back(box->left, box->right);
            ++nativeIo->bufferUpdates;
            if (r->bind == D3D10_DDI_BIND_INDEX_BUFFER) ++nativeIo->indexUpdates;
            nativeIo->bufferUploadBytes += pitch;
            return;
         }
         ++nativeIo->textureUploads;
         if (nativeIo->failTextureUpload) {
            nativeIo->failTextureUpload = false;
            nativeIo->owner->error = E_OUTOFMEMORY;
            return;
         }
         if (auto image = nativeIo->images.find(const_cast<Resource *>(r)); image != nativeIo->images.end()) {
            const auto *format = format_info(r->format);
            const UINT bytes = format->bytes, block = (format->flags & FMT_BC) ? 4 : 1;
            CHECK(subresource < r->subresources() && box && data);
            const UINT mip = subresource % r->mips, width = std::max(1u, r->width >> mip), height = std::max(1u, r->height >> mip);
            const UINT depth = r->dim == D3D10DDIRESOURCE_TEXTURE3D ? std::max(1u, r->depth >> mip) : 1;
            CHECK(box->left >= 0 && box->top >= 0 && box->front >= 0 && box->right <= LONG(width) && box->bottom <= LONG(height) && box->back <= LONG(depth));
            CHECK(box->right > box->left && box->bottom > box->top && box->back > box->front && pitch >= texture_blocks(box->right - box->left, block) * bytes);
            CHECK(box->back - box->front == 1 || depthPitch >= (texture_blocks(box->bottom - box->top, block) - 1) * pitch + texture_blocks(box->right - box->left, block) * bytes);
            for (LONG z = 0; z < box->back - box->front; ++z)
               for (UINT y = 0; y < texture_blocks(box->bottom - box->top, block); ++y)
                  std::memcpy(image->second[subresource].data() +
                     (((box->front + z) * texture_blocks(height, block) + box->top / block + y) * texture_blocks(width, block) + box->left / block) * bytes,
                     static_cast<const BYTE *>(data) + z * depthPitch + y * pitch, texture_blocks(box->right - box->left, block) * bytes);
            nativeIo->imageUpdateSubresources.push_back(subresource);
            nativeIo->imageUpdateBoxes.push_back(*box);
            nativeIo->imageUpdateDepthPitches.push_back(depthPitch);
            return;
         }
         CHECK(r->dim == D3D10DDIRESOURCE_TEXTURE2D && !subresource && box && data);
         CHECK(box->left == 0 && box->top == 0 && box->right == 2 && box->bottom == 2 && pitch == 8);
         CHECK(*static_cast<const BYTE *>(data) == 0x5a);
      };
      legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT start) APIENTRY {
         cpu_draw(h, count, start, 0, false);
      };
      legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
         cpu_draw(h, count, start, base, true);
      };
   }
   ~NativeFixture() {
      io.tearingDownDraw = true;
      destroy_shader_state(&legacy);
      destroy_draw_state(&legacy);
      while (legacy.surfaces) CHECK(table.pfnDestroyResource(&legacy, legacy.surfaces) == S_OK);
      CHECK(io.images.empty() && io.imageViews.empty() && io.imageCreates == io.imageDestroys && io.viewCreates == io.viewDestroys);
      CHECK(io.memory.empty() && io.samplerDescriptions.empty() && io.samplerCreates == io.samplerDestroys && io.residentCreates == io.residentDestroys && io.indexCreates == io.indexDestroys);
      nativeIo = nullptr;
   }
};

Surface *native_buffer(NativeFixture &f, const void *bytes, UINT size, bool external = false, UINT indexSize = 0)
{
   D3DDDI_SURFACEINFO info{};
   info.Width = size;
   info.Height = info.Depth = 1;
   info.pSysMem = bytes;
   D3DDDIARG_CREATERESOURCE2 desc{};
   desc.Format = indexSize == 2 ? D3DDDIFMT_INDEX16 : indexSize == 4 ? D3DDDIFMT_INDEX32 : D3DDDIFMT_VERTEXDATA;
   desc.Pool = external ? D3DDDIPOOL_SYSTEMMEM : D3DDDIPOOL_VIDEOMEMORY;
   desc.pSurfList = &info;
   desc.SurfCount = desc.MipLevels = 1;
   desc.Flags.VertexBuffer = !indexSize;
   desc.Flags.IndexBuffer = indexSize != 0;
   desc.Flags.MightDrawFromLocked = 1;
   CHECK(!f.table.pfnCreateResource && f.table.pfnCreateResource2(&f.legacy, &desc) == S_OK);
   return static_cast<Surface *>(desc.hResource);
}

void shader_storage_rebind()
{
   Fixture f;
   const UINT code[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   ShaderError error;
   auto source = ShaderSource::snapshot(code, sizeof(code), ShaderStage::Pixel, error);
   CHECK(source);
   alignas(Shader) BYTE bytes[sizeof(Shader)];
   auto *storage = reinterpret_cast<Shader *>(bytes);
   auto &stage = f.device.stage[STAGE_PS];
   for (auto result : {VK_SUCCESS, VK_ERROR_OUT_OF_HOST_MEMORY}) {
      backendResult = result;
      stage.shader = storage; stage.bound = (VkShaderEXT)(uintptr_t)55;
      stage.cbDirty = 0; f.device.dirty = 0;
      HRESULT hr = create_legacy9_shader(&f.device, source, storage);
      CHECK((f.device.dirty & DIRTY_SHADERS) && !stage.bound && stage.cbDirty == ~0u);
      if (result == VK_SUCCESS) {
         CHECK(hr == S_OK && stage.shader == storage);
         f.legacy.graphics.pfnDestroyShader(f.legacy.handle(), {storage});
         retire(&f.device, true);
      } else {
         CHECK(hr == E_OUTOFMEMORY && !stage.shader);
      }
   }
   backendResult = VK_SUCCESS;
}

void native_index_residency()
{
   NativeFixture f;
   auto &t = f.table;
   auto &io = f.io;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   const std::array<FLOAT, 9> ordered{-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const std::array<FLOAT, 9> thirdFirstSecond{ordered[6], ordered[7], ordered[8], ordered[0], ordered[1], ordered[2], ordered[3], ordered[4], ordered[5]};
   const std::array<FLOAT, 9> secondThirdFirst{ordered[3], ordered[4], ordered[5], ordered[6], ordered[7], ordered[8], ordered[0], ordered[1], ordered[2]};
   std::array<BYTE, 128> vertices{};
   for (UINT i = 0; i < 3; ++i) std::memcpy(vertices.data() + 16 + i * 16, ordered.data() + 3 * i, 12);
   auto *vb = native_buffer(f, vertices.data(), UINT(vertices.size()));
   const uint16_t initial[]{0xeeee, 0xeeee, 7, 5, 6}; // Unused prefix is outside the declared draw range.
   auto *ib = native_buffer(f, initial, sizeof(initial), false, 2);
   D3DDDIARG_SETSTREAMSOURCE stream{};
   stream.hVertexBuffer = vb;
   stream.Stride = 16;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   D3DDDIARG_SETINDICES bind{};
   bind.hIndexBuffer = ib;
   bind.Stride = 2;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   auto invalidStream = stream;
   invalidStream.hVertexBuffer = reinterpret_cast<HANDLE>(uintptr_t(1));
   CHECK(t.pfnSetStreamSource(device, &invalidStream) == E_INVALIDARG && f.legacy.vertexStreams[0] == vb);
   auto invalidIndex = bind;
   invalidIndex.hIndexBuffer = reinterpret_cast<HANDLE>(uintptr_t(1));
   CHECK(t.pfnSetIndices(device, &invalidIndex) == E_INVALIDARG && f.legacy.indexStream == ib);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   draw.BaseVertexIndex = -4;
   draw.MinIndex = 5;
   draw.NumVertices = 3;
   draw.StartIndex = 2;
   io.expected = thirdFirstSecond;
   io.expectedStride = io.expectedOffset = 16;
   io.expectedIndexSize = 2;
   io.expectedIndexOffset = 4;
   io.expectedIndexBase = -5;
   draw.StartIndex = 3;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_INVALIDARG && !io.residentCreates && !io.draws);
   draw.StartIndex = 2;
   io.failIndexCreate = true;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_OUTOFMEMORY && vb->bufferUpload.ready && !ib->bufferUpload.ready && !io.draws);
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexedDraws == 1 && !io.vertexMaps);
   CHECK(io.residentCreateAttempts == 3 && io.residentCreates == 2 && io.indexCreates == 1);
   auto *gpuVB = f.device.vb[0].buffer;
   auto *gpuIB = f.device.indexBuffer;
   const UINT compiled = creates, constants = io.cbMapAttempts;
   for (UINT i = 0; i < 3; ++i) CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK);
   CHECK(!io.vertexMaps && !io.bufferUpdates && io.residentCreates == 2 && creates == compiled && io.cbMapAttempts == constants);
   CHECK(f.device.indexBuffer == gpuIB && f.device.vb[0].buffer == gpuVB);

   D3DDDIARG_LOCK lock{};
   lock.hResource = ib;
   lock.Flags.RangeValid = lock.Flags.ReadOnly = 1;
   lock.Range.Offset = 4;
   lock.Range.Size = 6;
   D3DDDIARG_UNLOCK unlock{};
   unlock.hResource = ib;
   CHECK(t.pfnLock(device, &lock) == S_OK && t.pfnUnlock(device, &unlock) == S_OK && !ib->bufferUpload.dirty());
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && !io.indexUpdates);
   lock.Flags.ReadOnly = 0;
   lock.Flags.WriteOnly = 1;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   const auto oldVersion = ib->bufferUpload.contentVersion;
   CHECK(ib->indexValidation.key.version == oldVersion && ib->indexValidation.valid);
   const uint16_t changed[]{6, 7, 5};
   std::memcpy(lock.pSurfData, changed, sizeof(changed));
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && ib->bufferUpload.first == 4 && ib->bufferUpload.end == 10);
   CHECK(ib->bufferUpload.contentVersion == oldVersion + 1 && ib->indexValidation.key.version == oldVersion);
   io.expected = secondThirdFirst;
   io.failIndexUpload = true;
   const UINT beforeFailure = io.draws;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_OUTOFMEMORY && io.draws == beforeFailure && ib->bufferUpload.dirty());
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexUpdates == 1 && !ib->bufferUpload.dirty());
   CHECK(io.bufferBoxes.back().first == 4 && io.bufferBoxes.back().second == 10 && !io.vertexMaps);
   const uint32_t index32[]{0xeeee, 0xeeee, 7, 5, 6};
   auto *ib32 = native_buffer(f, index32, sizeof(index32), false, 4);
   bind.hIndexBuffer = ib32;
   bind.Stride = 4;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   io.expected = thirdFirstSecond;
   io.expectedIndexSize = 4;
   io.expectedIndexOffset = 8;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexCreates == 2 && !io.vertexMaps);
   CHECK(creates == compiled && f.device.vb[0].buffer == gpuVB && io.residentCreates == 3);

   bind.hIndexBuffer = ib;
   bind.Stride = 2;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   D3DDDIARG_UPDATESUBRESOURCEUP update{};
   update.hResource = ib;
   update.Flags.BoxValid = 1;
   update.DstBox.Left = 4;
   update.DstBox.Right = 10;
   update.DstBox.Bottom = update.DstBox.Back = 1;
   const uint16_t high[]{65535, 65533, 65534};
   update.pSysMemUP = high;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   draw.BaseVertexIndex = -65532;
   draw.MinIndex = 65533;
   io.expectedIndexSize = 2;
   io.expectedIndexOffset = 4;
   io.expectedIndexBase = -65533;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexUpdates == 2 && !io.vertexMaps); // List: 0xffff is ordinary.
   CHECK(!ib->indexValidation.stripCut);
   const UINT beforeCut = io.indexedDraws;
   draw.PrimitiveType = D3DPT_TRIANGLESTRIP;
   io.expectedStride = 12;
   io.expectedOffset = 0;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexedDraws == beforeCut && io.vertexMaps == 1 && !f.device.indexBuffer);
   CHECK(ib->indexValidation.valid && ib->indexValidation.stripCut);
   const uint16_t low[]{7, 5, 6};
   update.pSysMemUP = low;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.BaseVertexIndex = -4;
   draw.MinIndex = 5;
   io.expectedStride = io.expectedOffset = 16;
   io.expectedIndexBase = -5;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexUpdates == 3);
   const uint16_t bad[]{8, 5, 6};
   update.pSysMemUP = bad;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   const UINT beforeBad = io.draws;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_INVALIDARG && io.draws == beforeBad && io.indexUpdates == 3 && ib->bufferUpload.dirty());
   CHECK(!ib->indexValidation.valid && ib->indexValidation.key.version == ib->bufferUpload.contentVersion);
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_INVALIDARG && io.draws == beforeBad);
   update.pSysMemUP = low;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexUpdates == 4);

   lock.Flags.WriteOnly = 0;
   lock.Flags.ReadOnly = lock.Flags.MightDrawFromLocked = 1;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   io.expectedStride = io.expectedOffset = 16;
   io.expectedIndexOffset = 0;
   const UINT beforeLocked = io.indexedDraws;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexedDraws == beforeLocked + 1 && io.indexDiscards == 1 && f.device.indexBuffer != gpuIB);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && !ib->bufferUpload.dirty());
   uint16_t borrowed[]{7, 5, 6};
   auto *external = native_buffer(f, borrowed, sizeof(borrowed), true, 2);
   bind.hIndexBuffer = external;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   draw.StartIndex = 0;
   io.expectedIndexOffset = 16;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexAppends == 1 && !external->bufferUpload.ready);
   borrowed[0] = 6; borrowed[1] = 7; borrowed[2] = 5;
   io.expected = secondThirdFirst;
   io.expectedIndexOffset = 32;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexAppends == 2 && !external->bufferUpload.ready);
   CHECK(t.pfnDestroyResource(device, external) == S_OK);
   uint16_t user[]{7, 5, 6};
   CHECK(t.pfnSetIndicesUm(device, 2, user) == S_OK);
   io.expected = thirdFirstSecond;
   io.expectedIndexOffset = 48;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexAppends == 3);
   user[0] = 6; user[1] = 7; user[2] = 5;
   io.expected = secondThirdFirst;
   io.expectedIndexOffset = 64;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexAppends == 4 && io.indexCreates == 2);

   bind.hIndexBuffer = ib;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   draw.StartIndex = 2;
   io.expected = thirdFirstSecond;
   io.expectedStride = io.expectedOffset = 16; io.expectedIndexOffset = 4;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && f.device.indexBuffer == gpuIB && io.indexUpdates == 4);
   D3DDDIARG_DRAWPRIMITIVE plain{};
   plain.PrimitiveType = D3DPT_TRIANGLELIST;
   plain.PrimitiveCount = plain.VStart = 1;
   io.expected = ordered;
   CHECK(t.pfnDrawPrimitive(device, &plain, nullptr) == S_OK && !f.device.indexBuffer);
   io.expected = thirdFirstSecond;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && f.device.indexBuffer == gpuIB && !vb->bufferUpload.dirty());
   CHECK(t.pfnDestroyResource(device, ib) == S_OK && !f.legacy.indexStream && !f.device.indexBuffer);
   CHECK(io.indexDestroys == 1 && !io.memory.count(gpuIB));
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == D3DERR_INVALIDCALL);
   CHECK(t.pfnSetIndices(device, &bind) == E_INVALIDARG && !f.legacy.indexStream);
   CHECK(t.pfnDestroyResource(device, vb) == S_OK && !f.legacy.vertexStreams[0] && !f.device.vb[0].buffer);
   CHECK(t.pfnSetStreamSource(device, &stream) == E_INVALIDARG && !f.legacy.vertexStreams[0]);
}

void native_resident_buffers()
{
   NativeFixture f;
   auto &t = f.table;
   auto &io = f.io;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   const FLOAT one[]{1, 1, 1, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, one) == S_OK && t.pfnSetPixelShaderConst(device, &pc, one) == S_OK);
   io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   std::array<BYTE, 128> initial{};
   for (UINT i = 0; i < 3; ++i) std::memcpy(initial.data() + 32 + 16 * i, io.expected.data() + 3 * i, 12);
   auto *buffer = native_buffer(f, initial.data(), UINT(initial.size()));
   initial.fill(0xcd); // CreateResource2 consumes initial bytes, not a borrowed pointer.
   CHECK(!buffer->external && !std::memcmp(buffer->bufferData() + 32, io.expected.data(), 12));
   D3DDDIARG_SETSTREAMSOURCE stream{};
   stream.hVertexBuffer = buffer;
   stream.Offset = 16;
   stream.Stride = 16;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = draw.VStart = 1;
   io.expectedStride = 16;
   io.expectedOffset = 32;
   draw.VStart = 7;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_INVALIDARG && !io.residentCreateAttempts && !io.draws);
   draw.VStart = 1;
   io.failBufferCreate = true;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && !io.draws && !buffer->bufferUpload.ready);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && buffer->bufferUpload.ready && !buffer->bufferUpload.dirty());
   CHECK(io.residentCreateAttempts == 2 && io.residentCreates == 1 && !io.vertexMaps && io.bufferUploadBytes == 128);
   auto *backing = f.device.vb[0].buffer;
   const UINT compiled = creates, cbMaps = io.cbMapAttempts;
   for (UINT i = 0; i < 3; ++i) CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.vb[0].buffer == backing && !io.vertexMaps && !io.bufferUpdates && io.bufferUploadBytes == 128);
   CHECK(creates == compiled && io.cbMapAttempts == cbMaps);

   D3DDDIARG_LOCK lock{};
   lock.hResource = buffer;
   lock.Flags.RangeValid = lock.Flags.ReadOnly = 1;
   lock.Range.Offset = 32;
   lock.Range.Size = 12;
   D3DDDIARG_UNLOCK unlock{};
   unlock.hResource = buffer;
   CHECK(t.pfnLock(device, &lock) == S_OK && lock.pSurfData == buffer->bufferData() + 32);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && !buffer->bufferUpload.dirty());
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && !io.bufferUpdates);
   lock.Range.Offset = 124;
   lock.Range.Size = 0;
   CHECK(t.pfnLock(device, &lock) == S_OK && buffer->lockedOffset == 124 && buffer->lockedBytes == 4);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && !buffer->bufferUpload.dirty());
   lock.Range.Size = 12;
   lock.Flags.ReadOnly = 0;
   lock.Flags.WriteOnly = 1;
   lock.Range.Offset = 48;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   io.expected[3] = 0.75f;
   std::memcpy(lock.pSurfData, io.expected.data() + 3, 12);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && buffer->bufferUpload.first == 48 && buffer->bufferUpload.end == 60);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 1 && io.bufferUploadBytes == 140);
   CHECK(io.bufferBoxes.back().first == 48 && io.bufferBoxes.back().second == 60 && !io.vertexMaps);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 1);

   FLOAT patch = -0.75f;
   io.expected[0] = patch;
   D3DDDIARG_UPDATESUBRESOURCEUP update{};
   update.hResource = buffer;
   update.Flags.BoxValid = 1;
   update.DstBox.Left = 32;
   update.DstBox.Right = 36;
   update.DstBox.Bottom = update.DstBox.Back = 1;
   update.pSysMemUP = &patch;
   update.RowPitch = 4;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   patch = 99; // Deferred GPU upload reads the owned CPU snapshot, not this input.
   const FLOAT copied = 0.125f;
   io.expected[6] = copied;
   auto *copySource = native_buffer(f, &copied, sizeof(copied));
   D3DDDIARG_BUFFERBLT1 blt{};
   blt.hSrcResource = copySource;
   blt.hDstResource = buffer;
   blt.SrcRange.Size = sizeof(copied);
   blt.Offset = 64;
   CHECK(t.pfnBufBlt1(device, &blt) == S_OK && !copySource->bufferUpload.ready);
   CHECK(buffer->bufferUpload.first == 32 && buffer->bufferUpload.end == 68);
   const UINT beforeFailure = io.draws;
   io.failBufferUpload = true;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && io.draws == beforeFailure && buffer->bufferUpload.dirty());
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 2 && io.bufferUpdateAttempts == 3);
   CHECK(io.bufferBoxes.back().first == 32 && io.bufferBoxes.back().second == 68 && io.bufferUploadBytes == 176);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 2 && !io.vertexMaps);

   lock.Flags.MightDrawFromLocked = 1;
   lock.Range.Offset = 64;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   io.expected[6] = 0.5f;
   std::memcpy(lock.pSurfData, io.expected.data() + 6, 12);
   io.expectedStride = 12;
   io.expectedOffset = 0;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 1 && io.bufferUpdates == 2);
   io.expected[7] = -0.25f;
   std::memcpy(lock.pSurfData, io.expected.data() + 6, 12);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 2 && io.bufferUpdates == 2);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   io.expectedStride = 16;
   io.expectedOffset = 32;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 3 && io.vertexMaps == 2);
   CHECK(io.bufferBoxes.back().first == 64 && io.bufferBoxes.back().second == 76 && io.bufferUploadBytes == 188);

   const auto ordered = io.expected;
   io.expected = {ordered[6], ordered[7], ordered[8], ordered[0], ordered[1], ordered[2], ordered[3], ordered[4], ordered[5]};
   io.expectedStride = 16;
   io.expectedOffset = 32;
   const uint16_t indices[]{2, 0, 1};
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed{};
   indexed.PrimitiveType = D3DPT_TRIANGLELIST;
   indexed.PrimitiveCount = 1;
   indexed.NumVertices = 3;
   indexed.BaseVertexOffset = 16;
   CHECK(t.pfnDrawIndexedPrimitive2(device, &indexed, 2, indices, nullptr) == S_OK && io.vertexMaps == 2 && io.bufferUpdates == 3);

   io.expected = ordered; io.expectedStride = 12; io.expectedOffset = 0;
   std::vector<BYTE> wide(3 * 2052);
   for (UINT i = 0; i < 3; ++i) std::memcpy(wide.data() + 2052 * i, ordered.data() + 3 * i, 12);
   auto *wideBuffer = native_buffer(f, wide.data(), UINT(wide.size()));
   stream.hVertexBuffer = wideBuffer;
   stream.Offset = draw.VStart = 0;
   stream.Stride = 2052;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 3 && !wideBuffer->bufferUpload.ready);
   auto external = ordered;
   auto *borrowed = native_buffer(f, external.data(), sizeof(external), true);
   stream.hVertexBuffer = borrowed;
   stream.Stride = 12;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 4 && !borrowed->bufferUpload.ready);
   external[0] = io.expected[0] = -0.25f;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 5 && !borrowed->bufferUpload.ready);
   CHECK(io.residentCreates == 1);
   CHECK(t.pfnDestroyResource(device, borrowed) == S_OK);
   io.expected = ordered;
   io.expectedStride = stream.Stride = 16;
   io.expectedOffset = 32;
   stream.Offset = 16;
   stream.hVertexBuffer = buffer;
   draw.VStart = 1;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(io.bufferUpdates == 3 && io.vertexMaps == 5 && io.bufferUploadBytes == 188);
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK && !f.legacy.vertexStreams[0] && !f.device.vb[0].buffer);
   CHECK(io.residentDestroys == 1 && !io.memory.count(backing));
   CHECK(t.pfnDestroyResource(device, buffer) == E_INVALIDARG);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL);
}

void native_draw_controls()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK);
   CHECK(t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto source = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, source.data()) == S_OK);
   FLOAT scale[]{1, 1, 1, 1}, color[]{0.25f, 0.5f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK && t.pfnSetPixelShaderConst(device, &pc, color) == S_OK);
   const INT integers[]{-1, 2, -3, 4};
   const BOOL booleans[]{2, -1};
   D3DDDIARG_SETVERTEXSHADERCONSTI vi{15, 1};
   D3DDDIARG_SETVERTEXSHADERCONSTB vb{14, 2};
   D3DDDIARG_SETPIXELSHADERCONSTI pi{15, 1};
   D3DDDIARG_SETPIXELSHADERCONSTB pb{14, 2};
   CHECK(t.pfnSetVertexShaderConstI(device, &vi, integers) == S_OK && t.pfnSetPixelShaderConstI(device, &pi, integers) == S_OK);
   CHECK(t.pfnSetVertexShaderConstB(device, &vb, booleans) == S_OK && t.pfnSetPixelShaderConstB(device, &pb, booleans) == S_OK);
   CHECK(t.pfnSetVertexShaderConst(device, &vc, nullptr) == E_INVALIDARG);
   D3DDDIARG_SETPIXELSHADERCONST invalid{224, 1};
   CHECK(t.pfnSetPixelShaderConst(device, &invalid, color) == E_INVALIDARG);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.draws == 1);
   auto *vsFloat = f.device.stage[STAGE_VS].cb[UINT(ShaderBuffer::Float)];
   auto *psFloat = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(vsFloat && psFloat && !std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale)));
   CHECK(!std::memcmp(f.io.memory.at(psFloat).data(), color, sizeof(color)));
   const UINT compiled = creates, maps = f.io.cbMapAttempts;
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK && t.pfnSetPixelShaderConst(device, &pc, color) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && creates == compiled && f.io.cbMapAttempts == maps);
   scale[0] = 0.5f;
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == maps + 1 && creates == compiled);
   scale[1] = 0.5f;
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK);
   f.io.failConstantMap = true;
   const UINT beforeFailure = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == beforeFailure);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == maps + 3);
   CHECK(!std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale))); // Failed upload stayed dirty.
   D3DDDIARG_VIEWPORTINFO viewport{0, 0, 48, 32};
   CHECK(t.pfnSetViewport(device, &viewport) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == maps + 3);
   CHECK(f.device.viewports[0].Width == 48 && f.device.viewports[0].Height == 32 && creates == compiled);
   CHECK(f.device.scissors[0].left == 0 && f.device.scissors[0].top == 0 &&
      f.device.scissors[0].right == 48 && f.device.scissors[0].bottom == 32);
   const uint16_t indices[]{2, 0, 1};
   f.io.expected = {0, 1, 0.5f, -1, -1, 0.5f, 1, -1, 0.5f};
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed{};
   indexed.PrimitiveType = D3DPT_TRIANGLELIST;
   indexed.PrimitiveCount = 1;
   indexed.NumVertices = 3;
   CHECK(t.pfnDrawIndexedPrimitive2(device, &indexed, 2, indices, nullptr) == S_OK && creates == compiled);
   CHECK(t.pfnSetVertexShaderDecl(device, (HANDLE)(uintptr_t)0xdead) == E_INVALIDARG);
   CHECK(t.pfnDeleteVertexShaderDecl(device, (HANDLE)(uintptr_t)0xdead) == E_INVALIDARG);
   CHECK(t.pfnSetPixelShader(device, nullptr) == S_OK);
   f.io.expected = source;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK); // Native VS + generated fixed PS.
   CHECK(f.device.stage[STAGE_VS].cb[UINT(ShaderBuffer::Float)] == vsFloat &&
      !std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale)));
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK && !f.device.inputLayout);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL);
   auto wide = element;
   wide.Offset = 4096;
   D3DDDIARG_CREATEVERTEXSHADERDECL wideDecl{};
   wideDecl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &wideDecl, &wide) == S_OK);
   CHECK(t.pfnSetVertexShaderDecl(device, wideDecl.ShaderHandle) == S_OK);
   std::vector<BYTE> wideSource(3 * 8192);
   for (UINT i = 0; i < 3; ++i) std::memcpy(wideSource.data() + 8192 * i + 4096, source.data() + 3 * i, 12);
   D3DDDIARG_SETSTREAMSOURCEUM wideStream{0, 8192};
   CHECK(t.pfnSetStreamSourceUm(device, &wideStream, wideSource.data()) == S_OK);
   const UINT beforeWide = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.draws == beforeWide + 1);
   CHECK(f.device.inputLayout->elements[0].AlignedByteOffset == 0 && f.device.vb[0].stride == 12);
   CHECK(t.pfnDeleteVertexShaderDecl(device, wideDecl.ShaderHandle) == S_OK);
}

Surface &native_texture(NativeFixture &f)
{
   auto *texture = new Surface{};
   texture->owner = &f.legacy;
   texture->width = texture->height = 2;
   texture->format = DXGI_FORMAT_B8G8R8A8_UNORM;
   texture->levels = 1;
   texture->texture = std::make_unique<TextureLevel[]>(1);
   auto &level = texture->texture[0];
   level.width = level.height = 2;
   level.pitch = 8;
   level.owned = std::make_unique<BYTE[]>(16);
   level.bytes = level.owned.get();
   std::memset(level.bytes, 0x5a, 16);
   auto *image = new (texture->image) Resource();
   image->dev = &f.device;
   image->dim = D3D10DDIRESOURCE_TEXTURE2D;
   image->kind = ResKind::Image;
   image->width = image->height = 2;
   image->format = texture->format;
   CHECK(f.io.memory.emplace(image, std::vector<BYTE>(16, 0x5a)).second);
   auto *view = new (texture->view) View();
   view->dev = &f.device;
   view->res = image;
   view->format = texture->format;
   texture->next = f.legacy.surfaces;
   f.legacy.surfaces = texture;
   return *texture;
}

void native_texture_controls()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xe00f0000, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0x90000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK);
   CHECK(t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto source = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, source.data()) == S_OK);
   const FLOAT uv[]{0.25f, 0.75f, 0, 1}, tint[]{0.5f, 0.25f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, uv) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.samplerCreates == 1 && !f.device.stage[STAGE_PS].srv[0] && f.device.stage[STAGE_PS].sampler[0]);
   auto *parameters = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Sampler)];
   auto *color = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(parameters && color);
   const auto samplerWord = [&](UINT i) {
      const auto &bytes = f.io.memory.at(parameters);
      CHECK(size_t(i + 1) * 4 <= bytes.size());
      UINT value;
      std::memcpy(&value, bytes.data() + i * 4, 4);
      return value;
   };
   CHECK(samplerWord(0) == 0 && samplerWord(1) == 0 && samplerWord(2) == 0 && samplerWord(3) == 1);
   CHECK(samplerWord(4) == 0 && samplerWord(5) == 1 && samplerWord(6) == 0x3f800000);
   CHECK(!std::memcmp(f.io.memory.at(color).data(), tint, sizeof(tint)));
   const UINT compiled = creates;

   // Registered CPU transport; creation is fake, destruction is the real DDI.
   auto &texture = native_texture(f);
   auto &level = texture.texture[0];
   auto *view = reinterpret_cast<View *>(texture.view);
   CHECK(t.pfnSetTexture(device, 0, (HANDLE)(uintptr_t)0xdead) == D3DERR_INVALIDCALL);
   texture.system = true;
   CHECK(t.pfnSetTexture(device, 0, &texture) == D3DERR_INVALIDCALL);
   texture.system = false;
   CHECK(t.pfnSetTexture(device, 1, &texture) == S_OK && t.pfnSetTexture(device, 1, nullptr) == S_OK);
   CHECK(t.pfnSetTexture(device, 0, &texture) == S_OK);
   texture.needsTextureUpload = true;
   level.pendingUpload = {0, 0, 2, 2};
   f.io.failTextureUpload = true;
   const UINT beforeUploadFailure = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == beforeUploadFailure);
   CHECK(texture.needsTextureUpload && !IsRectEmpty(&level.pendingUpload));
   const UINT maps = f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.textureUploads == 2);
   CHECK(!texture.needsTextureUpload && IsRectEmpty(&level.pendingUpload) && samplerWord(3) == 0);
   CHECK(f.device.stage[STAGE_PS].srv[0] == view && f.io.samplerCreates == 1 && creates == compiled);
   CHECK(!std::memcmp(f.io.memory.at(color).data(), tint, sizeof(tint))); // Not the fixed-function combiner CB0.
   CHECK(t.pfnSetTexture(device, 0, &texture) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.cbMapAttempts == maps && f.io.textureUploads == 2 && f.io.samplerCreates == 1 && creates == compiled);

   D3DDDIARG_TEXTURESTAGESTATE filter{0, D3DDDITSS_MINFILTER, D3DTEXF_LINEAR};
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK);
   f.io.failSamplerCreate = true;
   const UINT beforeSamplerFailure = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == beforeSamplerFailure);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.samplerCreates == 2 && !f.io.samplerDestroys);
   CHECK(UINT(f.io.lastSampler.Filter) == (sampler_non_seamless_cube_bit | 0x10) && f.io.cbMapAttempts == maps && creates == compiled);
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.samplerCreates == 2 && f.io.cbMapAttempts == maps && creates == compiled);
   Sampler *linear = f.device.stage[STAGE_PS].sampler[0];
   filter.Value = D3DTEXF_POINT;
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].sampler[0] != linear);
   filter.Value = D3DTEXF_LINEAR;
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].sampler[0] == linear && f.io.samplerCreates == 2);
   texture.lockedLevels = 1;
   const UINT beforeLocked = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeLocked);
   texture.lockedLevels = 0;
   CHECK(t.pfnSetTexture(device, 0, nullptr) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(samplerWord(3) == 1 && !f.device.stage[STAGE_PS].srv[0] && f.io.cbMapAttempts == maps + 1);
   CHECK(creates == compiled && !std::memcmp(f.io.memory.at(color).data(), tint, sizeof(tint)));

   CHECK(t.pfnSetTexture(device, 0, &texture) == S_OK);
   for (UINT dimension : {3u, 4u}) { // Do not bind the 2D view as cube/volume.
      std::vector<UINT> other(std::begin(ps), std::end(ps));
      other[5] = 0x80000000 | (dimension << 27);
      D3DDDIARG_CREATEPIXELSHADER unsupported{UINT(other.size() * 4)};
      CHECK(t.pfnCreatePixelShader(device, &unsupported, other.data()) == S_OK);
      CHECK(t.pfnSetPixelShader(device, unsupported.ShaderHandle) == S_OK);
      const UINT before = f.io.draws;
      const HRESULT expected = D3DERR_INVALIDCALL;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == expected && f.io.draws == before);
      CHECK(t.pfnDeletePixelShader(device, unsupported.ShaderHandle) == S_OK);
   }
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   CHECK(t.pfnDestroyResource(device, &texture) == S_OK && !f.legacy.surfaces);
}

void native_cube_controls()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   std::array<D3DDDI_SURFACEINFO, 18> info{};
   std::array<std::vector<BYTE>, 18> initial;
   for (UINT sub = 0; sub < info.size(); ++sub) {
      const UINT width = 4 >> (sub % 3);
      initial[sub].assign(width * width * 4, BYTE(0x10 + sub));
      info[sub] = {width, width, 1, initial[sub].data(), width * 4, 0};
   }
   D3DDDIARG_CREATERESOURCE2 desc{};
   desc.Format = D3DDDIFMT_A8R8G8B8;
   desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
   desc.Flags.CubeMap = 1; // CubeMap alone must route to the texture creator.
   desc.MipLevels = 3;
   desc.SurfCount = UINT(info.size());
   desc.pSurfList = info.data();
   --desc.SurfCount;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   ++desc.SurfCount;
   info[0].Height = 2;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   info[0].Height = 4;
   info[17].Width = 2;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts && !f.legacy.surfaces);
   info[17].Width = 1;
   f.io.failImageCreate = true;
   CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && f.io.images.empty() && !f.legacy.surfaces);
   f.io.failViewCreate = true;
   CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && f.io.images.empty() && f.io.imageCreates == f.io.imageDestroys);
   CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
   auto *cube = static_cast<Surface *>(desc.hResource);
   auto *image = static_cast<Resource *>(cube->resource().pDrvPrivate);
   auto *view = reinterpret_cast<View *>(cube->view);
   CHECK(cube->cube && cube->levels == 3 && cube->subresources() == 18 && image->arraySize == 6);
   CHECK(f.io.imageViews.at(view) == D3D10DDIRESOURCE_TEXTURECUBE);
   auto &pixels = f.io.images.at(image);
   for (UINT sub = 0; sub < 18; ++sub) {
      const auto &level = cube->texture[sub];
      CHECK(level.width == (4u >> (sub % 3)) && level.pitch == level.width * 4 && level.owned);
      CHECK(pixels[sub] == initial[sub] && !std::memcmp(level.bytes, initial[sub].data(), pixels[sub].size()));
   }
   initial[17][0] ^= 0xff;
   CHECK(cube->texture[17].bytes[0] == 0x21 && pixels[17][0] == 0x21); // Owned, not borrowed VIDEO data.

   const UINT vs[]{0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0x98000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff};
   const UINT ps[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x98000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto vertices = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, vertices.data()) == S_OK);
   const FLOAT direction[]{1, 0, 0, 0}, tint[]{0.5f, 0.25f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, direction) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK); // Null cube is still a qualified static cube shader.
   CHECK(!f.device.stage[STAGE_PS].srv[46] && !f.device.stage[STAGE_VS].srv[10]);
   CHECK(t.pfnSetTexture(device, 15, cube) == S_OK && t.pfnSetTexture(device, 20, cube) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].srv[46] == view && f.device.stage[STAGE_VS].srv[10] == view);
   CHECK(!f.device.stage[STAGE_PS].srv[45] && !f.device.stage[STAGE_VS].srv[9]);
   auto *floatBank = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(floatBank && !std::memcmp(f.io.memory.at(floatBank).data(), tint, sizeof(tint)));
   const UINT compiled = creates, maps = f.io.cbMapAttempts, uploads = f.io.textureUploads, samplers = f.io.samplerCreates;
   CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER3, cube) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(creates == compiled && f.io.cbMapAttempts == maps && f.io.textureUploads == uploads && f.io.samplerCreates == samplers);
   std::vector<UINT> wrong(std::begin(ps), std::end(ps));
   wrong[5] = 0x90000000; // A 2D shader must not read a cube view through the 2D slot.
   D3DDDIARG_CREATEPIXELSHADER twoD{UINT(wrong.size() * 4)};
   CHECK(t.pfnCreatePixelShader(device, &twoD, wrong.data()) == S_OK && t.pfnSetPixelShader(device, twoD.ShaderHandle) == S_OK);
   const UINT beforeMismatch = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeMismatch);
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK && t.pfnDeletePixelShader(device, twoD.ShaderHandle) == S_OK);

   D3DDDIARG_LOCK lock{};
   lock.hResource = cube;
   lock.SubResourceIndex = 2;
   lock.Flags.ReadOnly = 1;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   auto write = lock;
   write.SubResourceIndex = 17;
   write.Flags.ReadOnly = 0;
   CHECK(t.pfnLock(device, &write) == S_OK && cube->lockedLevels == 2 && write.Pitch == 4);
   std::memset(write.pSurfData, 0xfe, 4);
   const UINT beforeLocked = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeLocked);
   D3DDDIARG_UNLOCK unlock{};
   unlock.hResource = cube;
   unlock.SubResourceIndex = 17;
   f.io.failTextureUpload = true;
   CHECK(t.pfnUnlock(device, &unlock) == E_OUTOFMEMORY && cube->needsTextureUpload && cube->lockedLevels == 1);
   CHECK(pixels[17][0] == 0x21 && !IsRectEmpty(&cube->texture[17].pendingUpload));
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeLocked);
   unlock.SubResourceIndex = 2;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && !cube->needsTextureUpload);
   CHECK(pixels[17][0] == 0xfe && IsRectEmpty(&cube->texture[17].pendingUpload) && f.io.imageUpdateSubresources.back() == 17);
   const UINT beforeReadonly = f.io.textureUploads;
   lock.SubResourceIndex = 8;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   unlock.SubResourceIndex = 8;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && f.io.textureUploads == beforeReadonly);
   lock.SubResourceIndex = 18;
   CHECK(t.pfnLock(device, &lock) == D3DERR_INVALIDCALL);
   unlock.SubResourceIndex = 18;
   CHECK(t.pfnUnlock(device, &unlock) == E_INVALIDARG);
   const BYTE replacement[]{0xc8, 0xc8, 0xc8, 0xc8};
   D3DDDIARG_UPDATESUBRESOURCEUP up{};
   up.hResource = cube;
   up.SubResourceIndex = 16;
   up.pSysMemUP = replacement;
   up.RowPitch = 4;
   up.Flags.BoxValid = 1;
   up.DstBox = {1, 0, 2, 1, 0, 1};
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK && pixels[16][4] == 0xc8 && pixels[16][0] == 0x20);
   CHECK(cube->texture[16].bytes[4] == 0xc8 && f.io.imageUpdateSubresources.back() == 16);
   up.SubResourceIndex = 18;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_INVALIDARG);

   // Borrowed SYSTEMMEM cube: padded rows, four mips. Copy face 5 into a
   // three-mip VIDEO cube, starting at source mip 1, not either face's base 0.
   std::array<D3DDDI_SURFACEINFO, 24> sourceInfo{};
   std::array<std::vector<BYTE>, 24> sourceData;
   for (UINT sub = 0; sub < 24; ++sub) {
      const UINT width = 8 >> (sub % 4), pitch = width * 4 + 4;
      sourceData[sub].assign(pitch * width, BYTE(0x40 + sub));
      sourceInfo[sub] = {width, width, 1, sourceData[sub].data(), pitch, 0};
   }
   D3DDDIARG_CREATERESOURCE2 system = desc;
   system.hResource = nullptr;
   system.Pool = D3DDDIPOOL_SYSTEMMEM;
   system.MipLevels = 4;
   system.SurfCount = 24;
   system.pSurfList = sourceInfo.data();
   CHECK(t.pfnCreateResource2(device, &system) == S_OK);
   auto *source = static_cast<Surface *>(system.hResource);
   CHECK(source->cube && source->system && source->subresources() == 24 && !source->texture[23].owned);
   CHECK(source->texture[23].pitch == 8 && t.pfnSetTexture(device, 0, source) == D3DERR_INVALIDCALL);
   D3DDDIARG_TEXBLT1 blt{};
   blt.hSrcResource = source;
   blt.hDstResource = cube;
   blt.CubeMapFace = 5;
   blt.SrcRect = {0, 0, 8, 8};
   lock.SubResourceIndex = 15;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   const UINT beforeBltLocked = f.io.textureUploads;
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL && f.io.textureUploads == beforeBltLocked);
   unlock.SubResourceIndex = 15;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   const auto previous = pixels;
   CHECK(t.pfnTexBlt1(device, &blt) == S_OK);
   for (UINT sub = 0; sub < 18; ++sub) {
      if (sub < 15) CHECK(pixels[sub] == previous[sub]);
      else {
         const UINT from = sub - 15 + 21;
         const auto &level = cube->texture[sub];
         for (UINT y = 0; y < level.height; ++y)
            CHECK(!std::memcmp(pixels[sub].data() + y * level.width * 4,
               sourceData[from].data() + y * sourceInfo[from].SysMemPitch, level.width * 4));
      }
   }
   CHECK(f.io.imageUpdateSubresources[f.io.imageUpdateSubresources.size() - 3] == 15 && f.io.imageUpdateSubresources.back() == 17);
   blt.CubeMapFace = 6;
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL);
   blt.CubeMapFace = 0;
   blt.hSrcResource = &native_texture(f);
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL); // 2D/cube type mismatch.
   blt.hSrcResource = reinterpret_cast<HANDLE>(uintptr_t(1));
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL);
   CHECK(t.pfnDestroyResource(device, source) == S_OK);
   blt.hSrcResource = source;
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL); // Stale source, compare before dereference.
   CHECK(t.pfnDestroyResource(device, cube) == S_OK && !f.legacy.sampled[15] && !f.legacy.sampled[19]);
   CHECK(!f.device.stage[STAGE_PS].srv[46] && !f.device.stage[STAGE_VS].srv[10]);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK); // Null after destruction, not a stale cube view.
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
}

void native_volume_controls()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   std::array<D3DDDI_SURFACEINFO, 3> info{};
   std::array<std::vector<BYTE>, 3> initial;
   for (UINT mip = 0; mip < 3; ++mip) {
      const UINT w = std::max(1u, 4u >> mip), h = std::max(1u, 3u >> mip), d = std::max(1u, 5u >> mip);
      const UINT row = w * 4 + 4, slice = (h - 1) * row + w * 4 + 8;
      initial[mip].assign(slice * d, 0xcc);
      for (UINT z = 0; z < d; ++z)
         for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
               std::memset(initial[mip].data() + z * slice + y * row + x * 4, BYTE(0x10 + mip * 0x20 + z * 3 + y + x), 4);
      info[mip] = {w, h, d, initial[mip].data(), row, slice};
   }
   D3DDDIARG_CREATERESOURCE2 desc{};
   desc.Format = D3DDDIFMT_A8R8G8B8;
   desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
   desc.Flags.Texture = desc.Flags.Volume = 1;
   desc.MipLevels = desc.SurfCount = 3;
   desc.pSurfList = info.data();
   desc.Flags.CubeMap = 1;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   desc.Flags.CubeMap = 0;
   --desc.SurfCount;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   ++desc.SurfCount;
   info[2].Depth = 2;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   info[2].Depth = 1;
   info[0].SysMemSlicePitch = 55; // Last addressed row needs 56 bytes, excluding trailing row padding.
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   info[0].SysMemSlicePitch = 64;
   f.io.failImageCreate = true;
   CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && f.io.images.empty() && !f.legacy.surfaces);
   f.io.failViewCreate = true;
   CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && f.io.images.empty() && f.io.imageCreates == f.io.imageDestroys);
   CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
   auto *volume = static_cast<Surface *>(desc.hResource);
   auto *image = static_cast<Resource *>(volume->resource().pDrvPrivate);
   auto *view = reinterpret_cast<View *>(volume->view);
   auto &pixels = f.io.images.at(image);
   CHECK(volume->volume && !volume->cube && volume->subresources() == 3 && image->arraySize == 1 && image->depth == 5);
   CHECK(f.io.imageViews.at(view) == D3D10DDIRESOURCE_TEXTURE3D);
   for (UINT mip = 0; mip < 3; ++mip) {
      const auto &level = volume->texture[mip];
      CHECK(level.depth == std::max(1u, 5u >> mip) && level.slicePitch == level.pitch * level.height && level.owned);
      for (UINT z = 0; z < level.depth; ++z)
         for (UINT y = 0; y < level.height; ++y)
            CHECK(!std::memcmp(pixels[mip].data() + z * level.slicePitch + y * level.pitch,
               initial[mip].data() + z * info[mip].SysMemSlicePitch + y * info[mip].SysMemPitch, level.pitch));
      CHECK(!std::memcmp(level.bytes, pixels[mip].data(), pixels[mip].size()));
   }
   initial[0][0] = 0;
   CHECK(volume->texture[0].bytes[0] == 0x10 && pixels[0][0] == 0x10); // Owned VIDEO storage.

   const UINT vs[]{0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0xa0000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff};
   const UINT ps[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0xa0000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto vertices = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, vertices.data()) == S_OK);
   const FLOAT coordinates[]{0.25f, 0.5f, 0.75f, 0}, tint[]{0.5f, 0.25f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, coordinates) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && !f.device.stage[STAGE_PS].srv[47]);
   CHECK(t.pfnSetTexture(device, 15, volume) == S_OK && t.pfnSetTexture(device, 20, volume) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].srv[47] == view && f.device.stage[STAGE_VS].srv[11] == view);
   CHECK(!f.device.stage[STAGE_PS].srv[45] && !f.device.stage[STAGE_PS].srv[46] && !f.device.stage[STAGE_VS].srv[9] && !f.device.stage[STAGE_VS].srv[10]);
   auto *floatBank = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(floatBank && !std::memcmp(f.io.memory.at(floatBank).data(), tint, sizeof(tint)));
   const UINT compiled = creates, maps = f.io.cbMapAttempts, uploads = f.io.textureUploads, samplers = f.io.samplerCreates;
   CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER3, volume) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(creates == compiled && f.io.cbMapAttempts == maps && f.io.textureUploads == uploads && f.io.samplerCreates == samplers);
   for (UINT type : {0x90000000u, 0x98000000u}) {
      std::vector<UINT> wrong(std::begin(ps), std::end(ps));
      wrong[5] = type;
      D3DDDIARG_CREATEPIXELSHADER other{UINT(wrong.size() * 4)};
      CHECK(t.pfnCreatePixelShader(device, &other, wrong.data()) == S_OK && t.pfnSetPixelShader(device, other.ShaderHandle) == S_OK);
      const UINT before = f.io.draws;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == before);
      CHECK(t.pfnDeletePixelShader(device, other.ShaderHandle) == S_OK);
   }
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);

   D3DDDIARG_LOCK lock{};
   lock.hResource = volume;
   lock.SubResourceIndex = 1;
   lock.Flags.ReadOnly = 1;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   auto write = lock;
   write.SubResourceIndex = 0;
   write.Flags.ReadOnly = 0;
   write.Flags.BoxValid = 1;
   write.Box = {1, 1, 3, 3, 2, 5};
   CHECK(t.pfnLock(device, &write) == S_OK && volume->lockedLevels == 2 && write.Pitch == 16 && write.SlicePitch == 48);
   CHECK(write.pSurfData == volume->texture[0].bytes + 2 * 48 + 16 + 4);
   for (UINT z = 0; z < 3; ++z)
      for (UINT y = 0; y < 2; ++y)
         std::memset(static_cast<BYTE *>(write.pSurfData) + z * write.SlicePitch + y * write.Pitch, 0xe4, 8);
   const auto beforePending = pixels[0];
   const UINT beforeLocked = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeLocked);
   D3DDDIARG_UNLOCK unlock{};
   unlock.hResource = volume;
   f.io.failTextureUpload = true;
   CHECK(t.pfnUnlock(device, &unlock) == E_OUTOFMEMORY && volume->needsTextureUpload && pixels[0] == beforePending);
   unlock.SubResourceIndex = 1;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   write.Box = {0, 0, 1, 1, 0, 1};
   CHECK(t.pfnLock(device, &write) == S_OK);
   std::memset(write.pSurfData, 0xd1, 4);
   unlock.SubResourceIndex = 0;
   f.io.failTextureUpload = true;
   CHECK(t.pfnUnlock(device, &unlock) == E_OUTOFMEMORY && pixels[0] == beforePending);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && !volume->needsTextureUpload);
   const auto &unionBox = f.io.imageUpdateBoxes.back();
   CHECK(!unionBox.left && !unionBox.top && !unionBox.front && unionBox.right == 3 && unionBox.bottom == 3 && unionBox.back == 5);
   CHECK(f.io.imageUpdateDepthPitches.back() == 48 && !volume->texture[0].pendingVolumeUpload.back);
   CHECK(!std::memcmp(pixels[0].data(), volume->texture[0].bytes, pixels[0].size()));
   const UINT beforeReadonly = f.io.textureUploads;
   lock.SubResourceIndex = 2;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   unlock.SubResourceIndex = 2;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && f.io.textureUploads == beforeReadonly);
   lock.Flags.AreaValid = 1;
   CHECK(t.pfnLock(device, &lock) == E_INVALIDARG);
   lock.Flags.AreaValid = 0;
   write.Box = {0, 0, 1, 1, 5, 5};
   CHECK(t.pfnLock(device, &write) == E_INVALIDARG);

   std::array<BYTE, 72> replacement{};
   for (UINT z = 0; z < 3; ++z)
      for (UINT y = 0; y < 2; ++y)
         std::memset(replacement.data() + z * 24 + y * 12, BYTE(0xa0 + z * 4 + y), 8);
   D3DDDIARG_UPDATESUBRESOURCEUP up{};
   up.hResource = volume;
   up.Flags.BoxValid = 1;
   up.DstBox = {1, 0, 3, 2, 1, 4};
   up.pSysMemUP = replacement.data();
   up.RowPitch = 12;
   up.DepthPitch = 24;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK);
   for (UINT z = 0; z < 3; ++z)
      for (UINT y = 0; y < 2; ++y)
         CHECK(!std::memcmp(pixels[0].data() + (z + 1) * 48 + y * 16 + 4, replacement.data() + z * 24 + y * 12, 8));
   const auto beforeUpFailure = pixels[0];
   replacement[0] ^= 0xff;
   f.io.failTextureUpload = true;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_OUTOFMEMORY && pixels[0] == beforeUpFailure);
   CHECK(!std::memcmp(volume->texture[0].bytes, beforeUpFailure.data(), beforeUpFailure.size()));
   up.DepthPitch = 19;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_INVALIDARG);
   up.DepthPitch = 24;
   up.pSysMemUP = reinterpret_cast<const void *>(UINTPTR_MAX - 3);
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_INVALIDARG);
   // Overlapping z slabs must snapshot before either the GPU transfer or CPU
   // mirror update; forward per-row copies alone would feed back earlier z.
   const auto beforeAlias = pixels[0];
   up.DstBox = {0, 0, 4, 3, 1, 5};
   up.pSysMemUP = volume->texture[0].bytes;
   up.RowPitch = 16;
   up.DepthPitch = 48;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK);
   CHECK(!std::memcmp(pixels[0].data() + 48, beforeAlias.data(), 4 * 48));
   CHECK(!std::memcmp(pixels[0].data(), volume->texture[0].bytes, pixels[0].size()));

   std::array<D3DDDI_SURFACEINFO, 4> sourceInfo{};
   std::array<std::vector<BYTE>, 4> sourceData;
   for (UINT mip = 0; mip < 4; ++mip) {
      const UINT w = std::max(1u, 8u >> mip), h = std::max(1u, 6u >> mip), d = std::max(1u, 10u >> mip);
      const UINT row = w * 4 + 4, slice = (h - 1) * row + w * 4;
      sourceData[mip].assign(slice * d, 0xcc);
      for (UINT z = 0; z < d; ++z)
         for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
               std::memset(sourceData[mip].data() + z * slice + y * row + x * 4, BYTE(0x60 + mip * 7 + z * 3 + y + x), 4);
      sourceInfo[mip] = {w, h, d, sourceData[mip].data(), row, slice};
   }
   D3DDDIARG_CREATERESOURCE2 system = desc;
   system.hResource = nullptr;
   system.Pool = D3DDDIPOOL_SYSTEMMEM;
   system.MipLevels = system.SurfCount = 4;
   system.pSurfList = sourceInfo.data();
   CHECK(t.pfnCreateResource2(device, &system) == S_OK);
   auto *source = static_cast<Surface *>(system.hResource);
   CHECK(source->volume && source->system && !source->texture[0].owned && source->texture[0].slicePitch == 212);
   CHECK(t.pfnSetTexture(device, 0, source) == D3DERR_INVALIDCALL);
   D3DDDIARG_VOLUMEBLT1 blt{};
   blt.hSrcResource = source;
   blt.hDstResource = volume;
   blt.SrcBox = {0, 0, 8, 6, 0, 10};
   CHECK(t.pfnLock(device, &lock) == S_OK);
   const UINT beforeBltLocked = f.io.textureUploads;
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL && f.io.textureUploads == beforeBltLocked);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   CHECK(t.pfnVolBlt1(device, &blt) == S_OK);
   for (UINT mip = 0; mip < 3; ++mip) {
      const auto &level = volume->texture[mip];
      for (UINT z = 0; z < level.depth; ++z)
         for (UINT y = 0; y < level.height; ++y)
            CHECK(!std::memcmp(pixels[mip].data() + z * level.slicePitch + y * level.pitch,
               sourceData[mip + 1].data() + z * sourceInfo[mip + 1].SysMemSlicePitch + y * sourceInfo[mip + 1].SysMemPitch, level.pitch));
      CHECK(!std::memcmp(pixels[mip].data(), level.bytes, pixels[mip].size()));
   }
   const auto beforeEdge = pixels;
   blt.SrcBox = {7, 5, 8, 6, 9, 10}; // Last NPOT y/z would round outside smaller mips without clamping.
   CHECK(t.pfnVolBlt1(device, &blt) == S_OK);
   for (UINT mip = 0; mip < 3; ++mip) {
      const auto &from = sourceInfo[mip + 1];
      const BYTE expected = BYTE(0x60 + (mip + 1) * 7 + (from.Depth - 1) * 3 + from.Height - 1 + from.Width - 1);
      CHECK(pixels[mip][0] == expected);
      if (pixels[mip].size() > 4)
         CHECK(!std::memcmp(pixels[mip].data() + 4, beforeEdge[mip].data() + 4, pixels[mip].size() - 4));
   }
   blt.DstZ = UINT_MAX;
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL);
   blt.DstZ = 0;
   blt.SrcBox.Back = 11;
   CHECK(t.pfnVolBlt1(device, &blt) == E_INVALIDARG);
   blt.SrcBox.Back = 10;
   D3DDDIARG_TEXBLT1 twoDBlt{};
   twoDBlt.hSrcResource = source;
   twoDBlt.hDstResource = volume;
   twoDBlt.SrcRect = {0, 0, 8, 6};
   CHECK(t.pfnTexBlt1(device, &twoDBlt) == D3DERR_INVALIDCALL);
   blt.hSrcResource = &native_texture(f);
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL);
   blt.hSrcResource = reinterpret_cast<HANDLE>(uintptr_t(1));
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL);
   CHECK(t.pfnDestroyResource(device, source) == S_OK);
   blt.hSrcResource = source;
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL);
   CHECK(t.pfnDestroyResource(device, volume) == S_OK && !f.legacy.sampled[15] && !f.legacy.sampled[19]);
   CHECK(!f.device.stage[STAGE_PS].srv[47] && !f.device.stage[STAGE_VS].srv[11]);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
}

void native_vertex_formats()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   struct Format { VkFormat vk; UINT bytes; bool wOne; };
   const Format formats[]{
      {VK_FORMAT_R32_SFLOAT,4}, {VK_FORMAT_R32G32_SFLOAT,8},
      {VK_FORMAT_R32G32B32_SFLOAT,12}, {VK_FORMAT_R32G32B32A32_SFLOAT,16},
      {VK_FORMAT_B8G8R8A8_UNORM,4}, {VK_FORMAT_R8G8B8A8_USCALED,4},
      {VK_FORMAT_R16G16_SSCALED,4}, {VK_FORMAT_R16G16B16A16_SSCALED,8},
      {VK_FORMAT_R8G8B8A8_UNORM,4}, {VK_FORMAT_R16G16_SNORM,4},
      {VK_FORMAT_R16G16B16A16_SNORM,8}, {VK_FORMAT_R16G16_UNORM,4},
      {VK_FORMAT_R16G16B16A16_UNORM,8}, {VK_FORMAT_A2B10G10R10_USCALED_PACK32,4,true},
      {VK_FORMAT_A2B10G10R10_SNORM_PACK32,4,true}, {VK_FORMAT_R16G16_SFLOAT,4},
      {VK_FORMAT_R16G16B16A16_SFLOAT,8},
   };
   static_assert(std::size(formats) == D3DDECLTYPE_UNUSED);
   static struct { Format format; const BYTE *source; UINT stride, offset; HRESULT error; } expected;
   expected = {};
   f.device.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { expected.error = hr; };
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT first) APIENTRY {
      auto *d = D(h);
      const auto *layout = d->inputLayout;
      CHECK(count == 3 && !first && layout && layout->count == 1 && layout->registerMask == 1);
      CHECK(layout->vkFormat(0) == expected.format.vk && layout->elements[0].AlignedByteOffset == 4);
      CHECK(layout->numericClasses == (expected.format.wOne ? 3u : 0u));
      const auto &vb = d->vb[0];
      CHECK(vb.buffer && vb.stride == expected.stride && stream_offset(vb, expected.offset));
      const auto &memory = nativeIo->memory.at(vb.buffer);
      for (UINT i = 0; i < 3; ++i) {
         const UINT offset = vb.offset + i * vb.stride + 4;
         CHECK(offset + expected.format.bytes <= memory.size());
         CHECK(!std::memcmp(memory.data() + offset, expected.source + 32 + i * 24 + 4, expected.format.bytes));
      }
      ++nativeIo->draws;
   };
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   BYTE data[128];
   for (UINT i = 0; i < sizeof(data); ++i) data[i] = BYTE(17 + 37 * i);
   expected.source = data;
   auto *buffer = native_buffer(f, data, sizeof(data));
   D3DDDIARG_SETSTREAMSOURCE stream{};
   stream.hVertexBuffer = buffer; stream.Offset = 8; stream.Stride = 24;
   D3DDDIARG_SETSTREAMSOURCEUM up{0,24};
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST; draw.PrimitiveCount = 1;
   VkShaderEXT ordinary = VK_NULL_HANDLE, packed = VK_NULL_HANDLE;
   for (BYTE type = 0; type < std::size(formats); ++type) {
      expected.format = formats[type]; expected.offset = 32; expected.stride = 24;
      D3DDDIVERTEXELEMENT element{0,4,type,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK);
      CHECK(t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
      draw.VStart = 1;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
      auto *layout = f.device.inputLayout;
      auto *shader = f.device.stage[STAGE_VS].shader;
      const UINT key = layout->numericClasses;
      if (type == D3DDECLTYPE_UDEC3) {
         const size_t variants = shader->variants.size();
         backendResult = VK_ERROR_OUT_OF_HOST_MEMORY;
         CHECK(!shader_variant(shader, key) && expected.error == E_OUTOFMEMORY && shader->variants.size() == variants);
         backendResult = VK_SUCCESS; expected.error = S_OK;
         CHECK(shader_variant(shader, 0) == ordinary && shader->inputRegisters == 1);
      }
      const VkShaderEXT handle = shader_variant(shader, key);
      CHECK(handle && SUCCEEDED(expected.error));
      auto &known = key ? packed : ordinary;
      if (known) CHECK(known == handle); else known = handle;
      const UINT compiled = creates, maps = f.io.vertexMaps, updates = f.io.bufferUpdates;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && shader_variant(shader, key) == handle);
      CHECK(f.device.inputLayout == layout && creates == compiled && f.io.vertexMaps == maps && f.io.bufferUpdates == updates);
      CHECK(f.io.residentCreates == 1 && f.io.bufferUploadBytes == sizeof(data));
      CHECK(t.pfnSetStreamSourceUm(device, &up, data + 32) == S_OK);
      draw.VStart = 0; expected.offset = 0; expected.stride = 4 + formats[type].bytes;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.device.inputLayout == layout && creates == compiled);
      CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK && !f.device.inputLayout);
   }
   CHECK(ordinary && packed && ordinary != packed && !f.io.samplerCreates);
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK && f.io.residentDestroys == 1);

   // The public D3D10/11 producer retains its integer classes and DXGI mapping.
   for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R16G16_SINT}) {
      const D3D10DDIARG_INPUT_ELEMENT_DESC element{0,0,format,D3D10_DDI_INPUT_PER_VERTEX_DATA,0,0};
      const D3D10DDIARG_CREATEELEMENTLAYOUT args{&element,1};
      ElementLayout layout{};
      f.legacy.graphics.pfnCreateElementLayout(f.legacy.handle(), &args, {&layout}, {});
      CHECK(!layout.nativeFormats && layout.numericClasses == (format == DXGI_FORMAT_R8G8B8A8_UINT ? 1u : 2u));
      CHECK(layout.vkFormat(0) == (format == DXGI_FORMAT_R8G8B8A8_UINT ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R16G16_SINT));
      f.legacy.graphics.pfnDestroyElementLayout(f.legacy.handle(), {&layout});
   }
}

void native_diffuse_input()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE dev = &f.legacy;
   static bool explicitDiffuse;
   explicitDiffuse = false;
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT first) APIENTRY {
      auto *d = D(h);
      // The SM2 declarations v2/v5/v8 compile to consecutive Vulkan input locations.
      constexpr UINT position = 0, color0 = 1, color1 = 2;
      CHECK(count == 3 && !first && d->inputLayout && d->inputLayout->count == 3 &&
            d->inputLayout->registerMask == ((1u << position) | (1u << color0) | (1u << color1)));
      for (UINT i = 0; i < d->inputLayout->count; ++i) {
         const auto &e = d->inputLayout->elements[i];
         const auto &vb = d->vb[e.InputSlot];
         if (e.InputRegister == color1) { // Missing COLOR1 always uses the original null slot.
            CHECK(!vb.buffer && !vb.stride && !vb.offset && !e.AlignedByteOffset &&
               e.Format == DXGI_FORMAT_R32G32B32_FLOAT);
         } else if (e.InputRegister == color0) {
            CHECK(vb.buffer && e.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
            DWORD value;
            const auto &bytes = nativeIo->memory.at(vb.buffer);
            const uint64_t start = uint64_t(vb.offset) + e.AlignedByteOffset;
            CHECK(start + uint64_t(count - 1) * vb.stride + sizeof(value) <= bytes.size());
            if (!explicitDiffuse) CHECK(start == 0 && bytes.size() == sizeof(value));
            std::memcpy(&value, bytes.data() + size_t(start), sizeof(value));
            CHECK(value == (explicitDiffuse ? 0x80204060u : 0xffffffffu));
            CHECK(explicitDiffuse ? vb.stride == 16 : !vb.stride && vb.buffer->usage == D3D10_DDI_USAGE_IMMUTABLE);
         } else CHECK(e.InputRegister == position && vb.buffer && e.InputSlot == 0);
      }
      ++nativeIo->draws;
   };
   const UINT vs[]{0xfffe0200, 0x0200001f,0x80000000,0x900f0002, 0x0200001f,0x8000000a,0x900f0005,
      0x0200001f,0x8001000a,0x900f0008, 0x02000001,0xc00f0000,0x90e40002,
      0x03000002,0xd00f0000,0x90e40005,0x90e40008, 0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0x800f0800,0x90e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(dev,&v,vs)==S_OK && t.pfnSetVertexShaderFunc(dev,v.ShaderHandle)==S_OK);
   CHECK(t.pfnCreatePixelShader(dev,&p,ps)==S_OK && t.pfnSetPixelShader(dev,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT elements[]{{0,0,D3DDECLTYPE_FLOAT3,0,D3DDECLUSAGE_POSITION,0},
      {0,12,D3DDECLTYPE_D3DCOLOR,0,D3DDECLUSAGE_COLOR,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL missing{}, present{};
   missing.NumVertexElements = 1;
   present.NumVertexElements = 2;
   CHECK(t.pfnCreateVertexShaderDecl(dev,&missing,elements)==S_OK && t.pfnCreateVertexShaderDecl(dev,&present,elements)==S_OK);
   struct Vertex { float xyz[3]; DWORD color; };
   const Vertex data[3]{{{0,0,0},0x80204060},{{1,0,0},0x80204060},{{0,1,0},0x80204060}};
   D3DDDIARG_SETSTREAMSOURCEUM stream{0,sizeof(Vertex)};
   CHECK(t.pfnSetStreamSourceUm(dev,&stream,data)==S_OK && t.pfnSetVertexShaderDecl(dev,missing.ShaderHandle)==S_OK);
   D3DDDIARG_DRAWPRIMITIVE triangle{};
   triangle.PrimitiveType = D3DPT_TRIANGLELIST;
   triangle.PrimitiveCount = 1;
   const auto draw = [&]() { return t.pfnDrawPrimitive(dev,&triangle,nullptr); };
   // Slots 1 and 2 contain stale application streams and previous IA bindings.
   // Neither stream belongs to this declaration. COLOR0 and COLOR1 reuse them.
   Resource oldBuffer{};
   D3D10DDI_HRESOURCE oldBuffers[2]{{&oldBuffer}, {&oldBuffer}};
   const UINT oldStrides[]{32, 48}, oldOffsets[]{16, 20};
   for (UINT slot = 1; slot <= 2; ++slot) {
      D3DDDIARG_SETSTREAMSOURCEUM stale{slot, oldStrides[slot - 1]};
      CHECK(t.pfnSetStreamSourceUm(dev, &stale, data) == S_OK);
   }
   f.legacy.graphics.pfnIaSetVertexBuffers(f.legacy.handle(), 1, 2, oldBuffers, oldStrides, oldOffsets);
   for (UINT slot = 1; slot <= 2; ++slot)
      CHECK(f.device.vb[slot].buffer == &oldBuffer && f.device.vb[slot].stride == oldStrides[slot - 1] &&
         f.device.vb[slot].offset == oldOffsets[slot - 1]);
   f.io.failBufferCreate = true;
   CHECK(draw()==E_OUTOFMEMORY && !f.io.draws && !f.io.failBufferCreate);
   CHECK(white_diffuse_capacity(&f.legacy) == 0 && f.io.residentCreateAttempts == 1 &&
      f.io.immutableVertexCreateAttempts == 1 && !f.io.residentCreates);
   CHECK(draw()==S_OK && white_diffuse_capacity(&f.legacy) == sizeof(DWORD));
   CHECK(f.io.residentCreateAttempts == 2 && f.io.immutableVertexCreateAttempts == 2 && f.io.residentCreates == 1);
   CHECK(draw()==S_OK && f.io.residentCreateAttempts == 2);
   explicitDiffuse = true;
   CHECK(t.pfnSetVertexShaderDecl(dev,present.ShaderHandle)==S_OK && draw()==S_OK);
   explicitDiffuse = false;
   CHECK(t.pfnSetVertexShaderDecl(dev,missing.ShaderHandle)==S_OK && draw()==S_OK &&
      f.io.residentCreates==1 && f.io.residentCreateAttempts==2);

   D3DDDIARG_RENDERSTATE dither{D3DDDIRS_DITHERENABLE,1};
   CHECK(t.pfnSetRenderState(dev,&dither)==S_OK && draw()==S_OK);
   for (auto format : {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
                       DXGI_FORMAT_R8G8B8A8_UNORM_SRGB}) {
      f.target.format = format;
      CHECK(t.pfnSetRenderState(dev,&dither)==S_OK);
   }
   dither.Value = 2;
   CHECK(t.pfnSetRenderState(dev,&dither)==D3DERR_NOTAVAILABLE);
   f.target.format = DXGI_FORMAT_B5G6R5_UNORM;
   CHECK(draw()==S_OK); // Changing targets does not create a new draw failure.
   dither.Value = 0;
   CHECK(t.pfnSetRenderState(dev,&dither)==S_OK && draw()==S_OK);
   dither.Value = 1;
   CHECK(t.pfnSetRenderState(dev,&dither)==D3DERR_NOTAVAILABLE && draw()==S_OK);
}

void native_missing_vertex_inputs()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   static struct {
      UINT realMask, missingMask, stride;
      DXGI_FORMAT formats[16];
   } expected;
   expected = {};
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT start) APIENTRY {
      auto *d = D(h);
      CHECK(count == 3 && !start && d->inputLayout);
      CHECK(d->inputLayout->registerMask == (expected.realMask | expected.missingMask));
      UINT realSlots = 0, nullSlots = 0;
      for (UINT i = 0; i < d->inputLayout->count; ++i) {
         const auto &e = d->inputLayout->elements[i];
         const auto &vb = d->vb[e.InputSlot];
         if (expected.missingMask & (1u << e.InputRegister)) {
            CHECK(!vb.buffer && !vb.stride && !vb.offset && !e.AlignedByteOffset);
            CHECK(e.Format == DXGI_FORMAT_R32G32B32_FLOAT);
            nullSlots |= 1u << e.InputSlot;
         } else {
            CHECK(expected.realMask & (1u << e.InputRegister));
            CHECK(vb.buffer && nativeIo->memory.count(vb.buffer) && vb.stride == expected.stride);
            CHECK(e.Format == expected.formats[e.InputRegister]);
            realSlots |= 1u << e.InputSlot;
         }
      }
      CHECK(!(realSlots & nullSlots));
      CHECK(nullSlots == (expected.missingMask ? (expected.realMask ? 2u : 1u) : 0u));
      ++nativeIo->draws;
   };
   const auto makeVs = [&](UINT major, bool readNormal, bool onlyNormal = false) {
      const UINT dcl = major == 1 ? 0x1f : 0x0200001f;
      const UINT mov = major == 1 ? 1 : 0x02000001;
      std::vector<UINT> code{0xfffe0000 | (major << 8) | (major == 1 ? 1u : 0u)};
      if (!onlyNormal) code.insert(code.end(), {dcl, 0x80000000, 0x900f0000});
      code.insert(code.end(), {dcl, 0x80000003, onlyNormal ? 0x900f0000u : 0x900f0001u});
      if (major == 3) code.insert(code.end(), {dcl, 0x80000000, 0xe00f0000, dcl, 0x80000005, 0xe00f0001});
      code.insert(code.end(), {mov, major == 3 ? 0xe00f0000u : 0xc00f0000u,
         onlyNormal ? 0xa0e40000u : 0x90e40000u, mov, major == 3 ? 0xe00f0001u : 0xe00f0000u,
         readNormal ? (onlyNormal ? 0x90e40000u : 0x90e40001u) : 0xa0e40000u, 0xffff});
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{UINT(code.size() * 4)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &v, code.data()) == S_OK);
      return v.ShaderHandle;
   };
   const HANDLE vs1 = makeVs(1, true), vs2 = makeVs(2, true), vs3 = makeVs(3, true);
   const HANDLE unused1 = makeVs(1, false), unused2 = makeVs(2, false), allMissing = makeVs(3, true, true);
   const UINT ps[]{0xffff0200, 0x0200001f, 0x80000000, 0xb00f0000,
      0x02000001, 0x800f0800, 0xb0e40000, 0xffff};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreatePixelShader(device, &p, ps) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const float data[3][8]{{-1,-1,0.5f,1, 0,0,1,0}, {1,-1,0.5f,1, 0,1,0,0}, {0,1,0.5f,1, 1,0,0,0}};
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, sizeof(data[0])};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, data) == S_OK);
   const FLOAT constant[]{0, 0, 0.5f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST c{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &c, constant) == S_OK);
   std::vector<HANDLE> declarations;
   const auto makeDecl = [&](BYTE type, bool normal) {
      const D3DDDIVERTEXELEMENT elems[]{{0,0,type,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
         {0,16,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_NORMAL,0}};
      D3DDDIARG_CREATEVERTEXSHADERDECL d{};
      d.NumVertexElements = normal ? 2 : 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &d, elems) == S_OK);
      declarations.push_back(d.ShaderHandle);
      return d.ShaderHandle;
   };
   const HANDLE position = makeDecl(D3DDECLTYPE_FLOAT3, false), complete = makeDecl(D3DDECLTYPE_FLOAT3, true);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   const auto render = [&]() { return t.pfnDrawPrimitive(device, &draw, nullptr); };
   CHECK(t.pfnSetVertexShaderDecl(device, position) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, vs1) == S_OK && render() == D3DERR_INVALIDCALL && !f.io.draws);
   expected.realMask = 1; expected.missingMask = 2; expected.stride = 12;
   expected.formats[0] = expected.formats[1] = DXGI_FORMAT_R32G32B32_FLOAT;
   CHECK(t.pfnSetVertexShaderFunc(device, vs2) == S_OK && render() == S_OK);
   auto *missingLayout = f.device.inputLayout;
   CHECK(t.pfnSetVertexShaderFunc(device, vs3) == S_OK && render() == S_OK && f.device.inputLayout == missingLayout);
   UINT compiled = creates;
   CHECK(render() == S_OK && creates == compiled && f.device.inputLayout == missingLayout);
   const UINT beforeInvalid = f.io.draws;
   CHECK(t.pfnSetVertexShaderFunc(device, vs1) == S_OK && render() == D3DERR_INVALIDCALL && f.io.draws == beforeInvalid);
   expected.realMask = 3; expected.missingMask = 0; expected.stride = 28;
   CHECK(t.pfnSetVertexShaderDecl(device, complete) == S_OK && render() == S_OK); // Valid VS1.1 + external declaration.
   auto *completeLayout = f.device.inputLayout;
   CHECK(t.pfnSetVertexShaderFunc(device, vs3) == S_OK && render() == S_OK && f.device.inputLayout == completeLayout);
   expected.realMask = 1; expected.stride = 12;
   CHECK(t.pfnSetVertexShaderDecl(device, position) == S_OK && t.pfnSetVertexShaderFunc(device, unused2) == S_OK && render() == S_OK);
   const UINT beforeUnused = f.io.draws;
   CHECK(t.pfnSetVertexShaderFunc(device, unused1) == S_OK && render() == D3DERR_INVALIDCALL && f.io.draws == beforeUnused);
   expected.realMask = 0; expected.missingMask = 1;
   CHECK(t.pfnSetVertexShaderFunc(device, allMissing) == S_OK && render() == S_OK && !f.device.vb[0].buffer);
   expected.realMask = 1; expected.missingMask = 2;
   CHECK(t.pfnSetVertexShaderFunc(device, vs3) == S_OK && render() == S_OK && f.device.vb[0].buffer);
   CHECK(f.device.inputLayout == missingLayout); // Real stream restored after using null slot zero.
   const DXGI_FORMAT formats[]{DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
      DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
   compiled = creates;
   for (BYTE components = 1; components <= 4; ++components) {
      const HANDLE d = makeDecl(D3DDECLTYPE_FLOAT1 + components - 1, false);
      expected.formats[0] = formats[components - 1]; expected.stride = components * 4;
      CHECK(t.pfnSetVertexShaderDecl(device, d) == S_OK && render() == S_OK && creates == compiled);
   }
   for (HANDLE d : declarations) CHECK(t.pfnDeleteVertexShaderDecl(device, d) == S_OK);
   CHECK(!f.device.inputLayout && !f.io.samplerCreates); // No default-input GPU allocation or sampler.
}

void native_multiple_streams()
{
   NativeFixture f;
   auto &t = f.table;
   const HANDLE device = &f.legacy;
   static struct {
      std::array<std::array<BYTE,12>,3> position;
      std::array<UINT,3> color;
      UINT stride[2], offset[2];
      UINT layoutCount = 2, inputMask = 3;
      bool indexed = false;
      INT base = 0;
   } expected;
   expected = {};
   static auto verify = +[](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base, bool indexed) {
      auto *d = D(h);
      CHECK(count == 3 && !start && indexed == expected.indexed && base == expected.base);
      CHECK(d->inputLayout && d->inputLayout->count == expected.layoutCount && d->inputLayout->registerMask == expected.inputMask);
      CHECK(d->inputLayout->elements[0].InputSlot == 0 && d->inputLayout->elements[1].InputSlot == 15);
      CHECK(d->inputLayout->elements[0].AlignedByteOffset == 0 && d->inputLayout->elements[1].AlignedByteOffset == 4);
      if (expected.layoutCount == 3) {
         CHECK(d->inputLayout->elements[2].InputSlot == 1 && !d->vb[1].buffer);
         CHECK(d->inputLayout->elements[2].InputRegister == 2);
      }
      CHECK(bool(d->indexBuffer) == indexed);
      for (UINT j = 0; j < 2; ++j) {
         const auto &vb = d->vb[j ? 15 : 0];
         CHECK(vb.buffer && nativeIo->memory.count(vb.buffer));
         CHECK(vb.stride == expected.stride[j] && stream_offset(vb, expected.offset[j]));
         const auto &bytes = nativeIo->memory.at(vb.buffer);
         for (UINT i = 0; i < 3; ++i) {
            INT vertex = i;
            if (indexed) {
               UINT16 index;
               std::memcpy(&index,nativeIo->memory.at(d->indexBuffer).data()+d->indexOffset+2*i,2);
               vertex = INT(index) + base;
            }
            CHECK(vertex >= 0);
            const UINT at = vb.offset + UINT(vertex)*vb.stride + (j ? 4 : 0), size = j ? 4 : 12;
            CHECK(at + size <= bytes.size());
            const void *value = j ? static_cast<const void *>(&expected.color[i]) : expected.position[i].data();
            CHECK(!std::memcmp(bytes.data()+at,value,size));
         }
      }
      ++nativeIo->draws;
      if (indexed) ++nativeIo->indexedDraws;
   };
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY { verify(h,count,start,0,false); };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h,UINT count,UINT start,INT base) APIENTRY { verify(h,count,start,base,true); };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0x90e40000,0x02000001,0xe00f0000,0x90e40001,0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x02000001,0x800f0800,0xb0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT elements[]{
      {0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
      {15,4,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0},
      {7,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,1}};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements=2;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,elements)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   std::array<BYTE,128> positions{};
   std::array<BYTE,80> colors{};
   for (UINT i=0;i<6;++i) {
      const FLOAT value[]{FLOAT(i),FLOAT(i)+.25f,FLOAT(i)+.5f};
      const UINT color=0xff102030+i*0x00010101;
      std::memcpy(positions.data()+4+16*i,value,12); std::memcpy(colors.data()+12+12*i,&color,4);
   }
   const auto originalColors=colors;
   auto *position=native_buffer(f,positions.data(),positions.size());
   auto *color=native_buffer(f,colors.data(),colors.size());
   const UINT16 values[]{2,4,3}; auto *index=native_buffer(f,values,sizeof(values),false,2);
   D3DDDIARG_SETSTREAMSOURCE bindPosition{0,position,4,16}, bindColor{15,color,8,12};
   CHECK(t.pfnSetStreamSource(device,&bindPosition)==S_OK && t.pfnSetStreamSource(device,&bindColor)==S_OK);
   D3DDDIARG_SETINDICES bindIndex{}; bindIndex.hIndexBuffer=index; bindIndex.Stride=2;
   CHECK(t.pfnSetIndices(device,&bindIndex)==S_OK);
   const auto expect = [&](std::array<UINT,3> pos,std::array<UINT,3> col,const auto &source) {
      for (UINT i=0;i<3;++i) {
         std::memcpy(expected.position[i].data(),positions.data()+4+16*pos[i],12);
         std::memcpy(&expected.color[i],source.data()+12+12*col[i],4);
      }
   };
   D3DDDIARG_DRAWPRIMITIVE draw{}; draw.PrimitiveType=D3DPT_TRIANGLELIST; draw.PrimitiveCount=1; draw.VStart=1;
   expected.stride[0]=16; expected.stride[1]=12; expected.offset[0]=expected.offset[1]=20;
   expect({1,2,3},{1,2,3},colors);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.io.residentCreates==2 && !f.io.vertexMaps);
   const UINT compiled=creates, updates=f.io.bufferUpdates;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.bufferUpdates==updates && !f.io.vertexMaps);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{}; indexed.PrimitiveType=D3DPT_TRIANGLELIST; indexed.PrimitiveCount=1;
   indexed.BaseVertexIndex=-1; indexed.MinIndex=2; indexed.NumVertices=3;
   expected.indexed=true; expected.base=-2; expect({1,3,2},{1,3,2},colors);
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && f.io.indexedDraws==1 && !f.io.vertexMaps);
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && f.io.indexCreates==1 && f.io.residentCreates==3 && !f.io.vertexMaps);
   expected.indexed=false; expected.base=0;
   bindColor.Stride=0; CHECK(t.pfnSetStreamSource(device,&bindColor)==S_OK);
   expected.stride[1]=0; expected.offset[1]=8; expect({1,2,3},{0,0,0},colors);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && !f.io.vertexMaps);
   D3DDDIARG_SETSTREAMSOURCEUM up{15,12}; CHECK(t.pfnSetStreamSourceUm(device,&up,colors.data()+8)==S_OK);
   expected.stride[1]=8; expected.offset[1]=0; expect({1,2,3},{1,2,3},colors);
   const UINT beforeFailure=f.io.draws; f.io.failVertexMap=true;
   CHECK(!f.io.vertexDiscards && !f.io.noOverwrites);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==E_OUTOFMEMORY && f.io.draws==beforeFailure);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.io.vertexMaps==2);
   CHECK(f.io.vertexDiscards == 2 && !f.io.noOverwrites); // Failed first DISCARD retried.
   colors[12+12*2]^=0xff; expect({1,2,3},{1,2,3},colors);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.io.vertexMaps==3);
   expected.indexed=true; expected.base=-2; expected.stride[0]=16; expected.offset[0]=20; expect({1,3,2},{1,3,2},colors);
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && f.io.vertexMaps==4 && f.io.indexedDraws==3);
   expected.indexed=false; expected.base=0;
   bindColor.Stride=12; CHECK(t.pfnSetStreamSource(device,&bindColor)==S_OK);
   D3DDDIARG_DRAWPRIMITIVE2 draw2{D3DPT_TRIANGLELIST,16,1};
   expected.stride[0]=16; expected.stride[1]=12; expected.offset[0]=20; expected.offset[1]=8;
   expect({1,2,3},{0,1,2},originalColors);
   CHECK(t.pfnDrawPrimitive2(device,&draw2)==S_OK); // Byte offset applies only to stream zero.
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed2{D3DPT_TRIANGLELIST,-16,2,3,0,1};
   expected.indexed=true; expected.base=-2; expected.stride[0]=16; expected.stride[1]=12; expected.offset[0]=20; expected.offset[1]=32;
   expect({1,3,2},{2,4,3},originalColors);
   CHECK(t.pfnDrawIndexedPrimitive2(device,&indexed2,2,values,nullptr)==S_OK);
   expected.indexed=false; expected.base=0;
   D3DDDIARG_CREATEVERTEXSHADERDECL dead{}; dead.NumVertexElements=3;
   CHECK(t.pfnCreateVertexShaderDecl(device,&dead,elements)==S_OK && t.pfnSetVertexShaderDecl(device,dead.ShaderHandle)==S_OK);
   expected.stride[0]=16; expected.stride[1]=12; expected.offset[0]=expected.offset[1]=20;
   expect({1,2,3},{1,2,3},originalColors);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK); // Unused stream 7 needs no source.
   CHECK(t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   const UINT missingVs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,
      0x0200001f,0x80000005,0x900f0001,0x0200001f,0x80010005,0x900f0002,
      0x02000001,0xc00f0000,0x90e40000,0x03000002,0xe00f0000,0x90e40001,0x90e40002,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC missing{sizeof(missingVs)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&missing,missingVs)==S_OK && t.pfnSetVertexShaderFunc(device,missing.ShaderHandle)==S_OK);
   expected.layoutCount=3; expected.inputMask=7;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK); expected.layoutCount=2; expected.inputMask=3;
   auto bad=bindColor; bad.Stream=16;
   CHECK(t.pfnSetStreamSource(device,&bad)==E_INVALIDARG && f.legacy.vertexStreams[15]==color);
   bad=bindColor; bad.Offset=76;
   CHECK(t.pfnSetStreamSource(device,&bad)==S_OK);
   const UINT draws=f.io.draws,maps=f.io.vertexMaps;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==E_INVALIDARG && f.io.draws==draws && f.io.vertexMaps==maps);
   bad=bindColor; bad.Stride=4; CHECK(t.pfnSetStreamSource(device,&bad)==S_OK);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_INVALIDCALL && f.io.draws==draws);
   bad=bindPosition; bad.Stream=15;
   CHECK(t.pfnSetStreamSource(device,&bad)==S_OK && f.legacy.vertexStreams[0]==position && f.legacy.vertexStreams[15]==position);
   expected.stride[1]=16;
   for (UINT i=0;i<3;++i) std::memcpy(&expected.color[i],positions.data()+8+16*(i+1),4);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.device.vb[0].buffer==f.device.vb[15].buffer);
   const UINT lastDraws=f.io.draws;
   CHECK(t.pfnDestroyResource(device,position)==S_OK && !f.legacy.vertexStreams[0] && !f.legacy.vertexStreams[15] &&
      !f.device.vb[0].buffer && !f.device.vb[15].buffer);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_INVALIDCALL && f.io.draws==lastDraws);
   CHECK(t.pfnSetStreamSource(device,&bindPosition)==E_INVALIDARG && !f.legacy.vertexStreams[0]);

   // Two borrowed streams in one draw must survive a wrap together. The map
   // substitute poisons the old bytes on DISCARD so a mid-draw rename fails.
   constexpr UINT records = 65535;
   std::vector<BYTE> stream0((records + 2) * 12, 0x31);
   std::vector<BYTE> stream15((records + 2) * 8, 0x72);
   D3DDDIARG_SETSTREAMSOURCEUM um0{0,12}, um15{15,8};
   CHECK(t.pfnSetStreamSourceUm(device,&um0,stream0.data())==S_OK);
   CHECK(t.pfnSetStreamSourceUm(device,&um15,stream15.data())==S_OK);
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT first) APIENTRY {
      const auto &a=D(h)->vb[0], &b=D(h)->vb[15];
      CHECK(!first && !(a.offset & 15) && !(b.offset & 15));
      if (count == records) {
         CHECK(a.buffer == b.buffer && a.offset + count * 12 <= b.offset);
      } else {
         CHECK(count == 90000 && a.buffer != b.buffer && !a.offset);
      }
      const auto &aa=nativeIo->memory.at(a.buffer), &bb=nativeIo->memory.at(b.buffer);
      CHECK(a.offset + 12 * count <= aa.size() && b.offset + 8 * count <= bb.size());
      CHECK(aa[a.offset] == 0x31 && aa[a.offset + 12 * count - 1] == 0x31);
      CHECK(bb[b.offset + 4] == 0x72 && bb[b.offset + 8 * count - 1] == 0x72);
   };
   D3DDDIARG_DRAWPRIMITIVE wide{}; wide.PrimitiveType=D3DPT_TRIANGLELIST;
   wide.PrimitiveCount=records/3; wide.VStart=1;
   const UINT discards=f.io.vertexDiscards, noOverwrites=f.io.noOverwrites;
   CHECK(t.pfnDrawPrimitive(device,&wide,nullptr)==S_OK);
   CHECK(t.pfnDrawPrimitive(device,&wide,nullptr)==S_OK);
   CHECK(f.io.vertexDiscards==discards+1 && f.io.noOverwrites==noOverwrites+3 &&
         f.device.vb[0].offset==0);
   stream0.resize(90001 * 12,0x31); stream15.resize(90001 * 8,0x72);
   CHECK(t.pfnSetStreamSourceUm(device,&um0,stream0.data())==S_OK);
   CHECK(t.pfnSetStreamSourceUm(device,&um15,stream15.data())==S_OK);
   wide.PrimitiveCount=30000;
   CHECK(t.pfnDrawPrimitive(device,&wide,nullptr)==S_OK); // > half-ring goes to the per-stream VB.

}

void native_small_topology(D3DPRIMITIVETYPE primitive)
{
   NativeFixture f;
   auto &t = f.table; const HANDLE device = &f.legacy;
   const bool line=primitive==D3DPT_LINELIST || primitive==D3DPT_LINESTRIP;
   const UINT primitives=primitive==D3DPT_LINESTRIP?3:2;
   f.adapter.vk.caps.bresenhamLines=true;
   static struct {
      std::array<std::array<FLOAT,4>,4> vertices;
      bool indexed;
      D3D10_DDI_PRIMITIVE_TOPOLOGY topology;
      bool smooth;
   } expected;
   expected = {};
   expected.topology=primitive==D3DPT_LINELIST?legacy_line_list:primitive==D3DPT_LINESTRIP?legacy_line_strip:legacy_triangle_fan;
   static auto verify = +[](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base, bool indexed) {
      auto *d = D(h);
      CHECK(count == 4 && !start && indexed == expected.indexed && d->topology == expected.topology);
      CHECK(d->rasterizer && d->rasterizer->legacySmoothLine==expected.smooth);
      CHECK(d->inputLayout && d->inputLayout->count == 1 && bool(d->indexBuffer) == indexed);
      const auto &vb = d->vb[0]; const auto &bytes = nativeIo->memory.at(vb.buffer);
      for (UINT i = 0; i < 4; ++i) {
         INT vertex = i;
         if (indexed) {
            const UINT size = d->indexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4;
            UINT value = 0;
            std::memcpy(&value, nativeIo->memory.at(d->indexBuffer).data() + d->indexOffset + i * size, size);
            vertex = INT(value) + base;
         }
         CHECK(vertex >= 0 && vb.offset + UINT(vertex) * vb.stride + 16 <= bytes.size());
         CHECK(!std::memcmp(bytes.data() + vb.offset + UINT(vertex) * vb.stride, expected.vertices[i].data(), 16));
      }
      ++nativeIo->draws;
   };
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT n, UINT start) APIENTRY { verify(h,n,start,0,false); };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT n, UINT start, INT base) APIENTRY { verify(h,n,start,base,true); };
   f.legacy.graphics.pfnDrawIndexedInstanced = [](D3D10DDI_HDEVICE h, UINT n, UINT instances, UINT start, INT base, UINT first) APIENTRY {
      CHECK(instances == 3 && !first); verify(h,n,start,base,true);
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)}; D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,&element)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   std::array<std::array<FLOAT,4>,6> vertices{};
   for (UINT i=0;i<vertices.size();++i) vertices[i]={FLOAT(i),FLOAT(i)+.25f,.5f,1};
   auto *vb=native_buffer(f,vertices.data(),sizeof(vertices));
   D3DDDIARG_SETSTREAMSOURCE stream{0,vb,0,16}; CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   const auto order=[&](std::array<UINT,4> indices) { for (UINT i=0;i<4;++i) expected.vertices[i]=vertices[indices[i]]; };
   order({1,2,3,4});
   D3DDDIARG_DRAWPRIMITIVE draw{primitive,1,primitives};
   const auto state=[&](UINT value){const D3DDDIARG_RENDERSTATE s{D3DDDIRS_LASTPIXEL,value};return t.pfnSetRenderState(device,&s);};
   if(line) {
      const UINT before=creates;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE && !f.io.draws && creates==before);
      CHECK(state(0)==S_OK);
   }
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && !f.io.vertexMaps);
   const UINT compiled=creates, updates=f.io.bufferUpdates;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.bufferUpdates==updates && !f.io.vertexMaps);
   const auto aa=[&](UINT value){const D3DDDIARG_RENDERSTATE s{D3DDDIRS_ANTIALIASEDLINEENABLE,value};return t.pfnSetRenderState(device,&s);};
   if(line) {
      const UINT before=f.io.draws;
      CHECK(aa(9)==S_OK && t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE && f.io.draws==before);
      f.adapter.vk.caps.smoothLines=true;expected.smooth=true;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.bufferUpdates==updates);
      CHECK(aa(1)==S_OK && t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled);
      // AA is ignored for multisample targets, even without smooth-line support.
      f.target.samples=VK_SAMPLE_COUNT_4_BIT;f.adapter.vk.caps.smoothLines=false;expected.smooth=false;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled);
      f.target.samples=VK_SAMPLE_COUNT_1_BIT;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE);
      CHECK(aa(0)==S_OK && t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK);
   }
   D3DDDIARG_DRAWPRIMITIVE2 draw2{primitive,16,primitives};
   CHECK(t.pfnDrawPrimitive2(device,&draw2)==S_OK && !f.io.vertexMaps);
   UINT16 indices[]{1,4,2,3}; auto *ib=native_buffer(f,indices,sizeof(indices),false,2);
   D3DDDIARG_SETINDICES bind{ib,2}; CHECK(t.pfnSetIndices(device,&bind)==S_OK);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{}; indexed.PrimitiveType=primitive;
   indexed.PrimitiveCount=primitives; indexed.MinIndex=1; indexed.NumVertices=4;
   expected.indexed=true; order({1,4,2,3});
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && !f.io.vertexMaps);
   D3DDDIARG_SETSTREAMSOURCEFREQ frequency{0,0x40000000u|3};
   CHECK(t.pfnSetStreamSourceFreq(device,&frequency)==S_OK && t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && !f.io.vertexMaps);
   frequency.Divider=1; CHECK(t.pfnSetStreamSourceFreq(device,&frequency)==S_OK);
   // All-ones is a real legacy fan/line index. Native restart stays disabled,
   // so owned buffers can stay resident even when the index is 65535.
   const UINT16 high[]{65532,65535,65533,65534}; auto *highIb=native_buffer(f,high,sizeof(high),false,2);
   bind.hIndexBuffer=highIb; CHECK(t.pfnSetIndices(device,&bind)==S_OK);
   stream.Stride=0; CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   indexed.MinIndex=65532; indexed.NumVertices=4; indexed.BaseVertexIndex=-65532;
   order({0,0,0,0}); CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && !f.io.vertexMaps);
   // A 32-bit index at the advertised 20-bit limit stays resident. A negative
   // base selects the same real vertex without allocating a million entries.
   const UINT high32[]{max_vertex_index-3,max_vertex_index,max_vertex_index-2,max_vertex_index-1};
   auto *high32Ib=native_buffer(f,high32,sizeof(high32),false,4);
   bind.hIndexBuffer=high32Ib;bind.Stride=4;CHECK(t.pfnSetIndices(device,&bind)==S_OK);
   indexed.MinIndex=max_vertex_index-3;indexed.BaseVertexIndex=-INT(max_vertex_index-3);
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && !f.io.vertexMaps);
   // Borrowed 32-bit indices retain the existing ordered snapshot and retry.
   stream.Stride=16; CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   const UINT borrowed[]{4,1,3,2}; D3DDDIARG_DRAWINDEXEDPRIMITIVE2 up{primitive,0,1,4,0,primitives};
   expected.indexed=true; order({4,1,3,2});
   const UINT before=f.io.draws; f.io.failIndexMap=true;
   CHECK(t.pfnDrawIndexedPrimitive2(device,&up,4,borrowed,nullptr)==E_OUTOFMEMORY && f.io.draws==before);
   CHECK(t.pfnDrawIndexedPrimitive2(device,&up,4,borrowed,nullptr)==S_OK);
   indexed.BaseVertexIndex=0; indexed.MinIndex=1; indexed.NumVertices=3;
   const UINT draws=f.io.draws;
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==E_INVALIDARG && f.io.draws==draws);
   expected.indexed=false;
   draw.PrimitiveCount=max_primitives+1;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_INVALIDCALL && f.io.draws==draws);
   if(line) {
      draw.PrimitiveCount=primitives;
      f.adapter.vk.caps.bresenhamLines=false;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE && f.io.draws==draws);
      f.adapter.vk.caps.bresenhamLines=true;
      CHECK(state(9)==S_OK && t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE && f.io.draws==draws);
      // The unsupported inclusive endpoint state must not block triangles.
      CHECK(aa(1)==S_OK);
      draw.PrimitiveType=D3DPT_TRIANGLEFAN;draw.PrimitiveCount=2;expected.topology=legacy_triangle_fan;
      order({1,2,3,4});CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK);
   }
}

void native_inclusive_lines()
{
   NativeFixture f;auto &t=f.table;const HANDLE d=&f.legacy;
   f.adapter.vk.caps.geometryShader=true;f.adapter.vk.caps.bresenhamLines=true;f.adapter.vk.caps.depthClamp=true;
   static bool inclusive;static UINT count,lastPrimitive;inclusive=true;count=2;lastPrimitive=~0u;
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT n,UINT first) APIENTRY {
      auto *d=D(h);CHECK(n==count && !first && bool(d->stage[STAGE_GS].shader)==inclusive);
      CHECK(d->rasterizer && bool(d->rasterizer->desc.DepthClipEnable)!=inclusive);
      if(inclusive) {
         CHECK(d->stage[STAGE_GS].shader->legacy->stage()==ShaderStage::Geometry && d->stage[STAGE_GS].cb[0]);
         FLOAT v[4];std::memcpy(v,nativeIo->memory.at(d->stage[STAGE_GS].cb[0]).data(),sizeof(v));
         CHECK(d->viewportCount==1 && d->viewports[0].Width==v[0]*2+2 && d->viewports[0].Height==-v[1]*2+2);
         CHECK(d->viewports[0].TopLeftX==v[2]-v[0]-1 && d->viewports[0].TopLeftY==v[3]+v[1]-1);
         UINT parameters[8];std::memcpy(parameters,nativeIo->memory.at(d->stage[STAGE_GS].cb[0]).data(),sizeof(parameters));
         CHECK(parameters[4]==lastPrimitive && !parameters[5] && !parameters[6] && !parameters[7]);
      }
      ++nativeIo->draws;
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(d,&v,vs)==S_OK && t.pfnCreatePixelShader(d,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(d,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(d,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL declaration{};declaration.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(d,&declaration,&element)==S_OK && t.pfnSetVertexShaderDecl(d,declaration.ShaderHandle)==S_OK);
   const FLOAT data[][4]{{-1,0,.25f,1},{1,0,.75f,1},{0,1,.5f,1}};
   const D3DDDIARG_SETSTREAMSOURCE stream{0,native_buffer(f,data,sizeof(data)),0,16};CHECK(t.pfnSetStreamSource(d,&stream)==S_OK);
   const D3DDDIARG_DRAWPRIMITIVE line{D3DPT_LINELIST,0,1},triangle{D3DPT_TRIANGLELIST,0,1};
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK);
   auto *geometry=f.device.stage[STAGE_GS].shader,*linePixel=f.device.stage[STAGE_PS].shader;UINT compiled=creates;const UINT maps=f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==compiled && f.io.cbMapAttempts==maps && !f.io.vertexMaps);
   D3DDDIARG_RENDERSTATE last{D3DDDIRS_LASTPIXEL,FALSE};CHECK(t.pfnSetRenderState(d,&last)==S_OK);inclusive=false;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_PS].shader!=linePixel && f.io.cbMapAttempts==maps);
   compiled=creates;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==compiled && f.io.cbMapAttempts==maps);
   last.Value=TRUE;CHECK(t.pfnSetRenderState(d,&last)==S_OK);inclusive=true;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_GS].shader==geometry && f.device.stage[STAGE_PS].shader==linePixel && creates==compiled && f.io.cbMapAttempts==maps);
   inclusive=false;count=3;CHECK(t.pfnDrawPrimitive(d,&triangle,nullptr)==S_OK);
   inclusive=true;count=2;
   const D3DDDIARG_VIEWPORTINFO viewport{4,2,88,60};CHECK(t.pfnSetViewport(d,&viewport)==S_OK);
   f.io.failConstantMap=true;const UINT drawn=f.io.draws;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==E_OUTOFMEMORY && f.io.draws==drawn);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_GS].shader==geometry && creates==compiled);
   const FLOAT expected[]{44,-30,48.5f,32.5f};const auto *cb=f.device.stage[STAGE_GS].cb[0];
   CHECK(cb && !std::memcmp(f.io.memory.at(const_cast<Resource *>(cb)).data(),expected,sizeof(expected)));
   const UINT vs1[]{0xfffe0101,31,0x80000000,0x900f0000,1,0xc00f0000,0x90e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v1{sizeof(vs1)};CHECK(t.pfnCreateVertexShaderFunc(d,&v1,vs1)==S_OK);
   const UINT afterCreate=creates;CHECK(t.pfnSetVertexShaderFunc(d,v1.ShaderHandle)==S_OK);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==afterCreate && f.device.stage[STAGE_GS].shader==geometry);
   const D3DDDIARG_RENDERSTATE aa{D3DDDIRS_ANTIALIASEDLINEENABLE,TRUE};CHECK(t.pfnSetRenderState(d,&aa)==S_OK);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==D3DERR_NOTAVAILABLE);
   f.adapter.vk.caps.smoothLines=true;f.adapter.vk.caps.bresenhamLines=false;inclusive=false;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.rasterizer->legacySmoothLine);
   const auto *smoothPixel=f.device.stage[STAGE_PS].shader;const UINT smoothMaps=f.io.cbMapAttempts,smoothCompiled=creates;
   for(UINT value:{0u,9u}) {
      last.Value=value;CHECK(t.pfnSetRenderState(d,&last)==S_OK);
      CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_PS].shader==smoothPixel &&
         creates==smoothCompiled && f.io.cbMapAttempts==smoothMaps);
   }
   f.adapter.vk.caps.bresenhamLines=true;inclusive=true;
   f.target.samples=4;CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_GS].shader==geometry);
   D3DDDIARG_DRAWPRIMITIVE strip{D3DPT_LINESTRIP,0,2};count=3;lastPrimitive=1;
   CHECK(t.pfnDrawPrimitive(d,&strip,nullptr)==S_OK && f.device.stage[STAGE_GS].shader==geometry);
   const UINT stripMaps=f.io.cbMapAttempts,stripCompiled=creates;
   CHECK(t.pfnDrawPrimitive(d,&strip,nullptr)==S_OK && creates==stripCompiled && f.io.cbMapAttempts==stripMaps);
   strip.PrimitiveCount=1;count=2;lastPrimitive=0;f.io.failConstantMap=true;const UINT stripDraws=f.io.draws;
   CHECK(t.pfnDrawPrimitive(d,&strip,nullptr)==E_OUTOFMEMORY && f.io.draws==stripDraws);
   CHECK(t.pfnDrawPrimitive(d,&strip,nullptr)==S_OK && creates==stripCompiled);
   lastPrimitive=~0u;CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==stripCompiled);
   // User clip planes share the original VS constant path. Inactive edits
   // and warm draws must not upload again or rebuild either shader stage.
   D3DDDIARG_SETCLIPPLANE plane{5,{1,0,0,0}};
   CHECK(t.pfnSetClipPlane && t.pfnSetClipPlane(d,&plane)==S_OK);
   const UINT clipMaps=f.io.cbMapAttempts,clipCompiled=creates;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.io.cbMapAttempts==clipMaps);
   D3DDDIARG_RENDERSTATE clipping{D3DDDIRS_CLIPPLANEENABLE,32};CHECK(t.pfnSetRenderState(d,&clipping)==S_OK);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.io.cbMapAttempts==clipMaps+1 && creates==clipCompiled);
   const auto clipBuffer=f.device.stage[STAGE_VS].cb[uint32_t(ShaderBuffer::ClipPlanes)];
   const auto clipWords=f.legacy.clip.words();CHECK(clipBuffer && !std::memcmp(f.io.memory.at(clipBuffer).data(),clipWords.data(),100));
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.io.cbMapAttempts==clipMaps+1);
   plane.Index=0;plane.Plane[3]=.25f;CHECK(t.pfnSetClipPlane(d,&plane)==S_OK);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.io.cbMapAttempts==clipMaps+1);
   plane.Index=5;CHECK(t.pfnSetClipPlane(d,&plane)==S_OK);f.io.failConstantMap=true;const UINT clippedDraws=f.io.draws;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==E_OUTOFMEMORY && f.io.draws==clippedDraws);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==clipCompiled);
   clipping.Value=64;CHECK(t.pfnSetRenderState(d,&clipping)==E_INVALIDARG && f.legacy.clip.mask==32);
   plane.Index=6;CHECK(t.pfnSetClipPlane(d,&plane)==E_INVALIDARG);
   clipping.Value=0;CHECK(t.pfnSetRenderState(d,&clipping)==S_OK && t.pfnDrawPrimitive(d,&line,nullptr)==S_OK);
   const UINT generatedMaps=f.io.cbMapAttempts,generatedCompiled=creates;
   D3DDDIARG_TEXTURESTAGESTATE texgen{0,D3DDDITSS_TEXCOORDINDEX,0};
   for(UINT mode=0;mode<=4;++mode) {
      texgen.Value=mode<<16;CHECK(t.pfnSetTextureStageState(d,&texgen)==S_OK);
      CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==generatedCompiled && f.io.cbMapAttempts==generatedMaps);
   }
   texgen.Value=5u<<16;CHECK(t.pfnSetTextureStageState(d,&texgen)==D3DERR_NOTAVAILABLE);
   texgen.Value=0x10008;CHECK(t.pfnSetTextureStageState(d,&texgen)==D3DERR_NOTAVAILABLE);
}

void native_scene_capture()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE d=&f.legacy;
   const auto dirty=f.device.dirty;
   const UINT compiled=creates,maps=f.io.cbMapAttempts,draws=f.io.draws;
   CHECK(!f.legacy.draw);
   // The DDI uses BOOL begin/end, not the inverted old HAL START/END values.
   for(UINT value:{1u,0u,1u,0u,UINT32_MAX,0u}) {
      const D3DDDIARG_RENDERSTATE scene{D3DDDIRS_SCENECAPTURE,value};
      CHECK(t.pfnSetRenderState(d,&scene)==S_OK);
   }
   CHECK(!f.legacy.draw && f.device.dirty==dirty && creates==compiled &&
         f.io.cbMapAttempts==maps && f.io.draws==draws && !f.device.submitted);
   const D3DDDIARG_RENDERSTATE scene{D3DDDIRS_SCENECAPTURE,TRUE};
   CHECK(t.pfnSetRenderState(nullptr,&scene)==E_INVALIDARG && t.pfnSetRenderState(d,nullptr)==E_INVALIDARG);
   f.device.lost=D3DDDIERR_DEVICEREMOVED;
   CHECK(t.pfnSetRenderState(d,&scene)==D3DDDIERR_DEVICEREMOVED && !f.legacy.draw);
   f.device.lost=S_OK; // CPU fixture only.
}

void native_w_info()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE d=&f.legacy;
   CHECK(t.pfnUpdateWInfo);
   const D3DDDIARG_WINFO initial{1,1};
   CHECK(!std::memcmp(&f.legacy.wInfo,&initial,sizeof(initial)));
   CHECK(t.pfnUpdateWInfo(nullptr,&initial)==E_INVALIDARG && t.pfnUpdateWInfo(d,nullptr)==E_INVALIDARG);
   const auto dirty=f.device.dirty;
   const UINT compiled=creates,maps=f.io.cbMapAttempts,draws=f.io.draws;
   const UINT words[][2]{{0x3f800000,0x3f800000},{0x3e000000,0x44000000},
      {0x41000000,0xc0000000},{0,0x80000000},{0x7fc01234,0x7f800000}};
   for(const auto &pair:words) {
      D3DDDIARG_WINFO info;std::memcpy(&info,pair,sizeof(info));
      CHECK(t.pfnUpdateWInfo(d,&info)==S_OK && !std::memcmp(&f.legacy.wInfo,pair,sizeof(info)));
      CHECK(t.pfnUpdateWInfo(d,&info)==S_OK && f.device.dirty==dirty);
   }
   const auto before=f.legacy.wInfo;
   f.device.lost=D3DDDIERR_DEVICEREMOVED;
   CHECK(t.pfnUpdateWInfo(d,&initial)==D3DDDIERR_DEVICEREMOVED && !std::memcmp(&f.legacy.wInfo,&before,sizeof(before)));
   f.device.lost=S_OK; // CPU fixture only; not a device recovery.
   const D3DDDIARG_RENDERSTATE wBuffer{D3DDDIRS_ZENABLE,D3DZB_USEW};
   CHECK(t.pfnSetRenderState(d,&wBuffer)==D3DERR_NOTAVAILABLE);
   CHECK(creates==compiled && f.io.cbMapAttempts==maps && f.io.draws==draws && f.device.dirty==dirty);
}

void native_validate_device()
{
   NativeFixture f;
   f.legacy.targets.fill(nullptr);
   auto &t=f.table;const HANDLE d=&f.legacy;
   CHECK(t.pfnValidateDevice);
   D3DDDIARG_VALIDATETEXTURESTAGESTATE result{99};
   CHECK(t.pfnValidateDevice(nullptr,&result)==E_INVALIDARG && t.pfnValidateDevice(d,nullptr)==E_INVALIDARG && result.NumPasses==99);
   const UINT compiled=creates,maps=f.io.cbMapAttempts,draws=f.io.draws;
   CHECK(t.pfnValidateDevice(d,&result)==S_OK && result.NumPasses==1);
   // No declarations, streams or target resources are needed to validate the
   // eight-stage combiner. All supported D3DTOP variants still use one shader.
   for(UINT operation=1;operation<=26;++operation) {
      const D3DDDIARG_TEXTURESTAGESTATE arg{0,D3DDDITSS_COLORARG1,D3DTA_DIFFUSE};
      const D3DDDIARG_TEXTURESTAGESTATE op{0,D3DDDITSS_COLOROP,operation};
      CHECK(t.pfnSetTextureStageState(d,&arg)==S_OK && t.pfnSetTextureStageState(d,&op)==S_OK);
      result.NumPasses=99;CHECK(t.pfnValidateDevice(d,&result)==S_OK && result.NumPasses==1);
   }
   CHECK(creates==compiled && f.io.cbMapAttempts==maps && f.io.draws==draws);
   const UINT shader[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEPIXELSHADER pixel{sizeof(shader)};CHECK(t.pfnCreatePixelShader(d,&pixel,shader)==S_OK);
   CHECK(t.pfnSetPixelShader(d,pixel.ShaderHandle)==S_OK);const UINT ready=creates;
   result.NumPasses=99;CHECK(t.pfnValidateDevice(d,&result)==S_OK && result.NumPasses==1 && creates==ready && f.io.draws==draws);
   f.device.lost=D3DDDIERR_DEVICEREMOVED;result.NumPasses=99;
   CHECK(t.pfnValidateDevice(d,&result)==D3DDDIERR_DEVICEREMOVED && result.NumPasses==99);
   f.device.lost=S_OK; // CPU fixture only.
   CHECK(t.pfnDeletePixelShader(d,pixel.ShaderHandle)==S_OK);
}

void native_fixed_stages()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE device=&f.legacy;
   const FLOAT positions[][4]{{8,8,.5f,1},{8,48,.5f,.5f},{64,8,.5f,2}};
   auto *vb=native_buffer(f,positions,sizeof(positions));
   D3DDDIARG_SETSTREAMSOURCE stream{0,vb,0,16};CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);CHECK(count==3 && !start && d->stage[STAGE_VS].shader && d->stage[STAGE_PS].shader);
      CHECK(d->stage[STAGE_VS].shader->legacy && d->stage[STAGE_PS].shader->legacy);
      CHECK(d->inputLayout && d->inputLayout->count==1 && d->vb[0].stride==16 && !d->vb[0].offset);
      ++nativeIo->draws;
   };
   HANDLE declarations[2]{};
   for(UINT transformed=0;transformed<2;++transformed) {
      const D3DDDIVERTEXELEMENT e{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,
         BYTE(transformed?D3DDECLUSAGE_POSITIONT:D3DDECLUSAGE_POSITION),0};
      D3DDDIARG_CREATEVERTEXSHADERDECL c{};c.NumVertexElements=1;
      CHECK(t.pfnCreateVertexShaderDecl(device,&c,&e)==S_OK);declarations[transformed]=c.ShaderHandle;
   }
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x03000005,0xc00f0000,0x90e40000,0xa0e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   FLOAT vData[]{1,2,3,4},pData[]{.25f,.5f,.75f,1};
   const D3DDDIARG_SETVERTEXSHADERCONST vc{0,1};const D3DDDIARG_SETPIXELSHADERCONST pc{0,1};
   CHECK(t.pfnSetVertexShaderConst(device,&vc,vData)==S_OK && t.pfnSetPixelShaderConst(device,&pc,pData)==S_OK);
   const auto bind=[&](bool nativeVs,bool nativePs) {
      CHECK(t.pfnSetVertexShaderDecl(device,declarations[nativeVs?0:1])==S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device,nativeVs?v.ShaderHandle:nullptr)==S_OK);
      CHECK(t.pfnSetPixelShader(device,nativePs?p.ShaderHandle:nullptr)==S_OK);
   };
   const auto stage=[&](UINT index,D3DDDITEXTURESTAGESTATETYPE state,UINT value) {
      const D3DDDIARG_TEXTURESTAGESTATE s{index,state,value};return t.pfnSetTextureStageState(device,&s);
   };
   const auto factor=[&](UINT color) {const D3DDDIARG_RENDERSTATE s{D3DDDIRS_TEXTUREFACTOR,color};return t.pfnSetRenderState(device,&s);};
   const D3DDDIARG_DRAWPRIMITIVE draw{D3DPT_TRIANGLELIST,0,1};
   const auto render=[&] {return t.pfnDrawPrimitive(device,&draw,nullptr);};
   bind(true,true);CHECK(render()==S_OK);
   auto *nativeVs=f.device.stage[STAGE_VS].shader;
   auto *appV=f.device.stage[STAGE_VS].cb[0],*appP=f.device.stage[STAGE_PS].cb[0];
   CHECK(appV && appP && !std::memcmp(f.io.memory.at(appV).data(),vData,sizeof(vData)));
   CHECK(!std::memcmp(f.io.memory.at(appP).data(),pData,sizeof(pData)));
   CHECK(stage(0,D3DDDITSS_COLOROP,D3DTOP_SELECTARG1)==S_OK && stage(0,D3DDDITSS_COLORARG1,D3DTA_TFACTOR)==S_OK);
   CHECK(stage(0,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1)==S_OK && stage(0,D3DDDITSS_ALPHAARG1,D3DTA_TFACTOR)==S_OK);
   CHECK(factor(0xff804020)==S_OK);bind(true,false);CHECK(render()==S_OK);
   auto *fixedP=f.device.stage[STAGE_PS].cb[0];
   const FLOAT firstFactor[]{128.f/255,64.f/255,32.f/255,1};
   CHECK(fixedP && fixedP!=appP && !std::memcmp(f.io.memory.at(fixedP).data(),firstFactor,sizeof(firstFactor)));
   CHECK(f.device.stage[STAGE_VS].shader==nativeVs && f.device.stage[STAGE_VS].cb[0]==appV);
   bind(false,true);CHECK(render()==S_OK);
   auto *fixedV=f.device.stage[STAGE_VS].cb[0];
   CHECK(fixedV && fixedV!=appV && f.device.stage[STAGE_PS].cb[0]==appP);
   const FLOAT inverse[]{2.f/96,-2.f/64,1,0,-1,1,0,0};
   FLOAT actualInverse[8];
   std::memcpy(actualInverse,f.io.memory.at(fixedV).data(),sizeof(actualInverse));
   // -MinZ/range produces -0 for the default MinZ. Compare exact numeric
   // values here; the sign of zero is not a different viewport transform.
   for(UINT i=0;i<8;++i) CHECK(actualInverse[i]==inverse[i]);
   UINT depthOffsetBits;std::memcpy(&depthOffsetBits,&actualInverse[6],sizeof(depthOffsetBits));
   std::printf("fixed viewport exact numeric constants passed; depth-offset bits=%08x\n",depthOffsetBits);
   CHECK(!std::memcmp(f.io.memory.at(appV).data(),vData,sizeof(vData)) && !std::memcmp(f.io.memory.at(appP).data(),pData,sizeof(pData)));
   bind(false,false);CHECK(render()==S_OK && f.device.stage[STAGE_PS].cb[0]==fixedP && f.device.stage[STAGE_VS].cb[0]==fixedV);
   const D3DDDIARG_WINFO unrelatedW{.125f,512.f};
   CHECK(t.pfnUpdateWInfo(device,&unrelatedW)==S_OK && render()==S_OK);
   CHECK(!std::memcmp(f.io.memory.at(fixedV).data(),actualInverse,sizeof(actualInverse)));
   const D3DDDIARG_RENDERSTATE sceneBegin{D3DDDIRS_SCENECAPTURE,TRUE},sceneEnd{D3DDDIRS_SCENECAPTURE,FALSE};
   const UINT beforeScene=f.io.draws,sceneCompiles=creates,sceneMaps=f.io.cbMapAttempts;
   const auto sceneSubmitted=f.device.submitted;
   CHECK(t.pfnSetRenderState(device,&sceneBegin)==S_OK && render()==S_OK &&
         t.pfnSetRenderState(device,&sceneEnd)==S_OK);
   CHECK(f.io.draws==beforeScene+1 && creates==sceneCompiles && f.io.cbMapAttempts==sceneMaps &&
         f.device.submitted==sceneSubmitted && f.device.stage[STAGE_PS].cb[0]==fixedP &&
         f.device.stage[STAGE_VS].cb[0]==fixedV);
   CHECK(!f.io.vertexMaps && f.device.vb[0].buffer==static_cast<Resource *>(vb->resource().pDrvPrivate));
   CHECK(!std::memcmp(f.io.memory.at(f.device.vb[0].buffer).data(),positions,sizeof(positions))); // No CPU position/vertex expansion.
   const UINT compiled=creates,maps=f.io.cbMapAttempts;
   CHECK(render()==S_OK && creates==compiled && f.io.cbMapAttempts==maps && !f.io.vertexMaps);
   CHECK(stage(7,D3DDDITSS_COLOROP,D3DTOP_ADD)==S_OK && render()==S_OK && creates==compiled && f.io.cbMapAttempts==maps);
   // Application float registers remain stored and dirty while a fixed stage
   // binds its own CB0. Restoring the app must upload the saved new values.
   vData[0]=9;pData[0]=.875f;
   CHECK(t.pfnSetVertexShaderConst(device,&vc,vData)==S_OK && t.pfnSetPixelShaderConst(device,&pc,pData)==S_OK);
   CHECK(render()==S_OK && f.io.cbMapAttempts==maps && creates==compiled);
   CHECK(factor(0xff102030)==S_OK);f.io.failConstantMap=true;
   const UINT before=f.io.draws;
   CHECK(render()==E_OUTOFMEMORY && f.io.draws==before && f.io.cbMapAttempts==maps+1);
   CHECK(render()==S_OK && f.io.cbMapAttempts==maps+2 && creates==compiled);
   bind(true,true);CHECK(render()==S_OK && f.io.cbMapAttempts==maps+4);
   CHECK(f.device.stage[STAGE_VS].cb[0]==appV && f.device.stage[STAGE_PS].cb[0]==appP);
   CHECK(!std::memcmp(f.io.memory.at(appV).data(),vData,sizeof(vData)) && !std::memcmp(f.io.memory.at(appP).data(),pData,sizeof(pData)));
   bind(false,false);CHECK(render()==S_OK && f.io.cbMapAttempts==maps+4 && creates==compiled);
   const D3DDDIARG_VIEWPORTINFO viewport{4,3,48,32};CHECK(t.pfnSetViewport(device,&viewport)==S_OK && render()==S_OK);
   CHECK(f.io.cbMapAttempts==maps+5 && creates==compiled && !f.io.vertexMaps);
   // Eight independent combiner constants share the fixed PS bank, including
   // TEMP writes. State-only changes must not alter the application's bank.
   for(UINT i=0;i<8;++i) {
      CHECK(stage(i,D3DDDITSS_COLOROP,D3DTOP_MULTIPLYADD)==S_OK);
      CHECK(stage(i,D3DDDITSS_COLORARG0,D3DTA_CURRENT)==S_OK && stage(i,D3DDDITSS_COLORARG1,D3DTA_CONSTANT)==S_OK);
      CHECK(stage(i,D3DDDITSS_COLORARG2,D3DTA_TFACTOR)==S_OK && stage(i,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1)==S_OK);
      CHECK(stage(i,D3DDDITSS_ALPHAARG1,D3DTA_CONSTANT)==S_OK && stage(i,D3DDDITSS_CONSTANT,0xff000000u|(i+1u)*0x10203u)==S_OK);
      CHECK(stage(i,D3DDDITSS_RESULTARG,i%2?D3DTA_CURRENT:D3DTA_TEMP)==S_OK);
   }
   CHECK(render()==S_OK && !f.io.vertexMaps);
   fixedP=f.device.stage[STAGE_PS].cb[0];
   for(UINT i=0;i<8;++i) {
      const FLOAT color[]{float(i+1)/255,float(2*(i+1))/255,float(3*(i+1))/255,1};
      CHECK(!std::memcmp(f.io.memory.at(fixedP).data()+16*(i+1),color,sizeof(color)));
   }
   const UINT warmCreates=creates,warmMaps=f.io.cbMapAttempts;
   CHECK(render()==S_OK && creates==warmCreates && f.io.cbMapAttempts==warmMaps);
   CHECK(stage(7,D3DDDITSS_COLORARG0,7)==E_INVALIDARG);
   CHECK(stage(7,D3DDDITSS_ALPHAOP,D3DTOP_BUMPENVMAP)==D3DERR_NOTAVAILABLE);
   CHECK(stage(7,D3DDDITSS_RESULTARG,D3DTA_TFACTOR)==D3DERR_NOTAVAILABLE);
   CHECK(stage(7,D3DDDITSS_TEXTURETRANSFORMFLAGS,D3DTTFF_PROJECTED|D3DTTFF_COUNT1)==D3DERR_NOTAVAILABLE);
   CHECK(stage(7,D3DDDITSS_BUMPENVMAT00,0x7f800000)==E_INVALIDARG);
   CHECK(stage(8,D3DDDITSS_COLOROP,D3DTOP_DISABLE)==S_OK && stage(8,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1)==S_OK);
   CHECK(render()==S_OK && creates==warmCreates && f.io.cbMapAttempts==warmMaps);
   CHECK(!std::memcmp(f.io.memory.at(appP).data(),pData,sizeof(pData)));
   // Runtime-generated POSITIONT + FOG0 must fetch the separate float from
   // its original stream, with a distinct shader identity and reusable draws.
   const FLOAT fogData[][2]{{99,-.25f},{99,.25f},{99,1.25f}};
   auto *fogBuffer=native_buffer(f,fogData,sizeof(fogData));
   const D3DDDIARG_SETSTREAMSOURCE fogStream{1,fogBuffer,0,8};
   CHECK(t.pfnSetStreamSource(device,&fogStream)==S_OK);
   const D3DDDIVERTEXELEMENT fogElements[]{
      {0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITIONT,0},
      {1,4,D3DDECLTYPE_FLOAT1,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_FOG,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL fogDecl{};fogDecl.NumVertexElements=2;
   CHECK(t.pfnCreateVertexShaderDecl(device,&fogDecl,fogElements)==S_OK);
   auto *oldVertex=f.device.stage[STAGE_VS].shader;
   auto *positionBuffer=f.device.vb[0].buffer;
   const UINT vertexMaps=f.io.vertexMaps;
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);CHECK(count==3 && !start && d->inputLayout && d->inputLayout->count==2);
      const auto &fog=d->inputLayout->elements[1];
      // The compiler compacts v12 into the reflected location; DDI layouts
      // consume that location, not the original bytecode register number.
      const auto signature=d->stage[STAGE_VS].shader->legacy->reflection();
      UINT location=UINT_MAX;
      for(UINT i=0;i<signature->attributeCount;++i)
         if(signature->attributes[i].usage==D3DDECLUSAGE_FOG && !signature->attributes[i].index)location=signature->attributes[i].location;
      CHECK(location!=UINT_MAX && fog.InputRegister==location && fog.InputSlot==1 && fog.AlignedByteOffset==4 && fog.Format==DXGI_FORMAT_R32_FLOAT);
      std::printf("separate FOG0: bytecode v12 -> reflected input %u, stream1 offset4 stride8\n",location);
      CHECK(d->vb[1].stride==8 && !d->vb[1].offset && nativeIo->memory.count(d->vb[1].buffer));
      ++nativeIo->draws;
   };
   CHECK(t.pfnSetVertexShaderDecl(device,fogDecl.ShaderHandle)==S_OK && render()==S_OK);
   CHECK(f.device.stage[STAGE_VS].shader!=oldVertex && f.device.vb[0].buffer==positionBuffer && f.io.vertexMaps==vertexMaps);
   const UINT fogCreates=creates,fogMaps=f.io.cbMapAttempts;
   CHECK(render()==S_OK && creates==fogCreates && f.io.cbMapAttempts==fogMaps && f.io.vertexMaps==vertexMaps);
   CHECK(t.pfnDeleteVertexShaderDecl(device,fogDecl.ShaderHandle)==S_OK);
   for(HANDLE declaration:declarations) CHECK(t.pfnDeleteVertexShaderDecl(device,declaration)==S_OK);
}

void native_fragment_states()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE device=&f.legacy;
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps2[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   const UINT ps3[]{0xffff0300,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p2{sizeof(ps2)},p3{sizeof(ps3)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p2,ps2)==S_OK && t.pfnCreatePixelShader(device,&p3,ps3)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p2.ShaderHandle)==S_OK);
   const FLOAT app[]{.25f,.5f,.75f,.625f};const D3DDDIARG_SETPIXELSHADERCONST pc{0,1};
   CHECK(t.pfnSetPixelShaderConst(device,&pc,app)==S_OK);
   Shader *vertex=nullptr,*pixel=nullptr;
   const auto prepare=[&]{return prepare_programmable_shaders(&f.legacy,&vertex,&pixel);};
   const auto state=[&](D3DDDIRENDERSTATETYPE name,UINT value){const D3DDDIARG_RENDERSTATE s{name,value};return t.pfnSetRenderState(device,&s);};
   const auto bytes=[&](ShaderBuffer bank){auto *r=f.device.stage[STAGE_PS].cb[UINT(bank)];CHECK(r && f.io.memory.count(r));return f.io.memory.at(r).data();};
   const auto encoded=[&] {
      const auto alpha=f.legacy.fragment.alpha_words();
      const auto fog=f.legacy.fragment.fog_words();
      CHECK(!std::memcmp(bytes(ShaderBuffer::AlphaTest),alpha.data(),sizeof(alpha)));
      CHECK(!std::memcmp(bytes(ShaderBuffer::Fog),fog.data(),sizeof(fog)));
      CHECK(!std::memcmp(bytes(ShaderBuffer::Float),app,sizeof(app)));
   };
   CHECK(prepare()==S_OK);encoded();const UINT initialMaps=f.io.cbMapAttempts,compiled=creates;
   CHECK(state(D3DDDIRS_ALPHAFUNC,D3DCMP_GREATER)==S_OK && state(D3DDDIRS_ALPHAREF,0x180)==S_OK);
   CHECK(state(D3DDDIRS_FOGCOLOR,0xff1040c0)==S_OK && state(D3DDDIRS_FOGTABLEMODE,D3DFOG_LINEAR)==S_OK);
   CHECK(state(D3DDDIRS_FOGSTART,FragmentParameters::bits(.25f))==S_OK && state(D3DDDIRS_FOGEND,FragmentParameters::bits(1.25f))==S_OK);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==initialMaps && creates==compiled);encoded();
   CHECK(state(D3DDDIRS_ALPHATESTENABLE,1)==S_OK && prepare()==S_OK && f.io.cbMapAttempts==initialMaps+1);encoded();
   CHECK(state(D3DDDIRS_FOGENABLE,1)==S_OK && prepare()==S_OK && f.io.cbMapAttempts==initialMaps+2);encoded();
   CHECK(state(D3DDDIRS_FOGCOLOR,0x801040c0)==S_OK && state(D3DDDIRS_ALPHAREF,128)==S_OK);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==initialMaps+2 && creates==compiled);
   const auto alphaVersion=f.legacy.fragment.alphaVersion,fogVersion=f.legacy.fragment.fogVersion;
   CHECK(state(D3DDDIRS_ALPHAFUNC,9)==E_INVALIDARG && state(D3DDDIRS_FOGTABLEMODE,4)==E_INVALIDARG);
   CHECK(state(D3DDDIRS_FOGDENSITY,0x7f800000)==E_INVALIDARG);
   CHECK(f.legacy.fragment.alphaVersion==alphaVersion && f.legacy.fragment.fogVersion==fogVersion);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==initialMaps+2);
   CHECK(state(D3DDDIRS_FOGDENSITY,FragmentParameters::bits(.5f))==S_OK);f.io.failConstantMap=true;
   CHECK(prepare()==E_OUTOFMEMORY && f.io.cbMapAttempts==initialMaps+3);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==initialMaps+4 && creates==compiled);encoded();
   CHECK(t.pfnSetPixelShader(device,p3.ShaderHandle)==S_OK && prepare()==S_OK);
   CHECK(!f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Fog)]);const UINT sm3Maps=f.io.cbMapAttempts;
   CHECK(state(D3DDDIRS_FOGCOLOR,0xff203040)==S_OK && prepare()==S_OK && f.io.cbMapAttempts==sm3Maps);
   CHECK(t.pfnSetPixelShader(device,p2.ShaderHandle)==S_OK && prepare()==S_OK && f.io.cbMapAttempts==sm3Maps+1);encoded();
   CHECK(state(D3DDDIRS_FOGENABLE,0)==S_OK && state(D3DDDIRS_ALPHATESTENABLE,0)==S_OK);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==sm3Maps+3);encoded();
   CHECK(state(D3DDDIRS_FOGENABLE,1)==S_OK && state(D3DDDIRS_ALPHATESTENABLE,1)==S_OK);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==sm3Maps+5);encoded();
}

void native_points()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE device=&f.legacy;
   f.adapter.vk.caps.maxPointSize=64;f.adapter.vk.caps.pointClippingUserOnly=true;
   static UINT expectedCount,expectedStride,expectedTopology;
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);CHECK(count==expectedCount && !start && UINT(d->topology)==expectedTopology);
      CHECK(d->stage[STAGE_VS].shader && d->stage[STAGE_PS].shader && d->vb[0].stride==expectedStride);
      ++nativeIo->draws;
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,
      0x02000001,0xc0010002,0xa0000000,0x02000001,0xe00f0000,0xa0e40001,0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x02000001,0x800f0800,0xb0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   const FLOAT constants[]{6,6,6,6,.25f,.5f,.75f,1};const D3DDDIARG_SETVERTEXSHADERCONST vc{0,2};
   CHECK(t.pfnSetVertexShaderConst(device,&vc,constants)==S_OK);
   const FLOAT positions[][4]{{0,0,.5f,1},{.5f,.5f,.5f,1},{-.5f,-.5f,.5f,1}};
   auto *buffer=native_buffer(f,positions,sizeof(positions));const D3DDDIARG_SETSTREAMSOURCE stream{0,buffer,0,16};
   CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,&element)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   const auto state=[&](D3DDDIRENDERSTATETYPE name,UINT value){const D3DDDIARG_RENDERSTATE s{name,value};return t.pfnSetRenderState(device,&s);};
   const auto bits=[](FLOAT f){UINT value;std::memcpy(&value,&f,4);return value;};
   const auto render=[&](D3DPRIMITIVETYPE topology,UINT primitives){
      expectedCount=topology==D3DPT_POINTLIST?primitives:primitives*3;expectedTopology=UINT(topology);
      const D3DDDIARG_DRAWPRIMITIVE draw{topology,0,primitives};return t.pfnDrawPrimitive(device,&draw,nullptr);
   };
   const auto words=[&](Stage stage) {
      std::array<UINT,4> value{};auto *resource=f.device.stage[stage].cb[UINT(ShaderBuffer::Point)];
      CHECK(resource && f.io.memory.count(resource));std::memcpy(value.data(),f.io.memory.at(resource).data(),sizeof(value));return value;
   };
   CHECK(state(D3DDDIRS_POINTSIZE,bits(8))==S_OK && state(D3DDDIRS_POINTSIZE_MIN,bits(2))==S_OK && state(D3DDDIRS_POINTSIZE_MAX,bits(16))==S_OK);
   CHECK(state(D3DDDIRS_POINTSPRITEENABLE,1)==S_OK);expectedStride=16;
   CHECK(render(D3DPT_POINTLIST,2)==S_OK && !f.io.vertexMaps);
   CHECK(words(STAGE_VS)==(std::array<UINT,4>{1,bits(8),bits(2),bits(16)}));CHECK(words(STAGE_PS)[0]==1);
   const UINT compiled=creates,maps=f.io.cbMapAttempts;
   CHECK(render(D3DPT_POINTLIST,2)==S_OK && creates==compiled && f.io.cbMapAttempts==maps);
   CHECK(state(D3DDDIRS_POINTSPRITEENABLE,0)==S_OK && render(D3DPT_POINTLIST,2)==S_OK);
   CHECK(words(STAGE_VS)[0]==1 && !words(STAGE_PS)[0] && f.io.cbMapAttempts==maps+1);
   CHECK(state(D3DDDIRS_POINTSPRITEENABLE,1)==S_OK && render(D3DPT_TRIANGLELIST,1)==S_OK);
   CHECK(!words(STAGE_VS)[0] && !words(STAGE_PS)[0] && f.io.cbMapAttempts==maps+2 && creates==compiled);
   CHECK(state(D3DDDIRS_POINTSIZE_MIN,bits(4))==S_OK);f.io.failConstantMap=true;const UINT draws=f.io.draws;
   CHECK(render(D3DPT_POINTLIST,2)==E_OUTOFMEMORY && f.io.draws==draws);
   CHECK(render(D3DPT_POINTLIST,2)==S_OK && words(STAGE_VS)[2]==bits(4) && words(STAGE_PS)[0]==1);
   const UINT warmMaps=f.io.cbMapAttempts;CHECK(state(D3DDDIRS_POINTSIZE_MAX,bits(3))==E_INVALIDARG && state(D3DDDIRS_POINTSIZE,0x7f800000)==E_INVALIDARG);
   CHECK(render(D3DPT_POINTLIST,2)==S_OK && f.io.cbMapAttempts==warmMaps && creates==compiled);
   const UINT16 indices[]{0,1};CHECK(t.pfnSetIndicesUm(device,2,indices)==S_OK);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{};indexed.PrimitiveType=D3DPT_POINTLIST;indexed.PrimitiveCount=2;indexed.NumVertices=3;
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==D3DERR_INVALIDCALL);
   const D3DDDIVERTEXELEMENT elements[]{
      {0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITIONT,0},
      {0,16,D3DDECLTYPE_FLOAT1,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_PSIZE,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL tl{};tl.NumVertexElements=2;
   CHECK(t.pfnCreateVertexShaderDecl(device,&tl,elements)==S_OK && t.pfnSetVertexShaderDecl(device,tl.ShaderHandle)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,nullptr)==S_OK);
   const FLOAT pointData[][5]{{8,8,.5f,1,0},{16,16,.5f,1,8},{24,24,.5f,1,32}};
   auto *tlBuffer=native_buffer(f,pointData,sizeof(pointData));const D3DDDIARG_SETSTREAMSOURCE tlStream{0,tlBuffer,0,20};
   CHECK(t.pfnSetStreamSource(device,&tlStream)==S_OK);expectedStride=20;
   CHECK(render(D3DPT_POINTLIST,3)==S_OK && f.device.inputLayout->count==2 && !f.io.vertexMaps);
   CHECK(!std::memcmp(f.io.memory.at(f.device.vb[0].buffer).data(),pointData,sizeof(pointData)));
   f.adapter.vk.caps.pointClippingUserOnly=false;CHECK(render(D3DPT_POINTLIST,3)==D3DERR_NOTAVAILABLE);
}

void native_all_streams()
{
   NativeFixture f;
   auto &t=f.table; const HANDLE device=&f.legacy;
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);
      CHECK(count==3 && !start && d->inputLayout && d->inputLayout->count==16 && d->inputLayout->registerMask==0xffff);
      for (UINT i=0;i<16;++i) {
         const auto &element=d->inputLayout->elements[i];
         CHECK(element.InputSlot==i && element.InputRegister==i && element.Format==DXGI_FORMAT_R32G32B32A32_FLOAT);
         const auto &vb=d->vb[i]; CHECK(vb.buffer && !vb.stride && !vb.offset);
         const FLOAT value[]{FLOAT(i),FLOAT(i)+.25f,FLOAT(i)+.5f,1};
         CHECK(nativeIo->memory.at(vb.buffer).size()==sizeof(value));
         CHECK(!std::memcmp(nativeIo->memory.at(vb.buffer).data(),value,sizeof(value)));
      }
      ++nativeIo->draws;
   };
   std::vector<UINT> code{0xfffe0300};
   D3DDDIVERTEXELEMENT elements[16];
   for (UINT i=0;i<16;++i) {
      const UINT semantic=i?0x80000005u|((i-1)<<16):0x80000000;
      code.insert(code.end(),{0x0200001f,semantic,0x900f0000u|i});
      elements[i]={WORD(i),0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,BYTE(i?D3DDECLUSAGE_TEXCOORD:D3DDECLUSAGE_POSITION),BYTE(i?i-1:0)};
      const FLOAT value[]{FLOAT(i),FLOAT(i)+.25f,FLOAT(i)+.5f,1};
      auto *buffer=native_buffer(f,value,sizeof(value));
      D3DDDIARG_SETSTREAMSOURCE stream{i,buffer,0,0}; CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   }
   code.insert(code.end(),{0x0200001f,0x80000000,0xe00f0000,0x0200001f,0x80000005,0xe00f0001,
      0x02000001,0xe00f0000,0x90e40000,0x02000001,0x800f0000,0x90e40001});
   for (UINT i=2;i<16;++i) code.insert(code.end(),{0x03000002,0x800f0000,0x80e40000,0x90e40000u|i});
   code.insert(code.end(),{0x02000001,0xe00f0001,0x80e40000,0xffff});
   const UINT ps[]{0xffff0300,0x0200001f,0x80000005,0x900f0000,0x02000001,0x800f0800,0x90e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{UINT(code.size()*4)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,code.data())==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=16;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,elements)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.io.residentCreates==16 && !f.io.vertexMaps);
   const UINT compiled=creates; const auto bytes=f.io.bufferUploadBytes;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.residentCreates==16 &&
      f.io.bufferUploadBytes==bytes && !f.io.vertexMaps);
}

void native_instancing()
{
   NativeFixture f;
   auto &t=f.table; const HANDLE device=&f.legacy;
   f.adapter.vk.caps.instanceDivisor=true;
   static struct {
      UINT instances=5,divisor=2,geometryStride=16,geometryOffset=20,instanceStride=12,instanceOffset=4;
      bool indexed=true;
      std::array<UINT,3> colors{};
   } expected;
   expected={};
   static auto verify=+[](D3D10DDI_HDEVICE h,UINT count,UINT instances,UINT start,INT base,UINT firstInstance,bool indexed) {
      auto *d=D(h);
      CHECK(count==3 && instances==expected.instances && !start && !firstInstance && indexed==expected.indexed);
      CHECK(base==(indexed?-2:0) && bool(d->indexBuffer)==indexed);
      const auto *layout=d->inputLayout;
      CHECK(layout && layout->count==2 && layout->registerMask==3);
      CHECK(layout->elements[0].InputSlotClass==D3D10_DDI_INPUT_PER_VERTEX_DATA);
      CHECK(layout->elements[1].InputSlot==15 && layout->elements[1].InputSlotClass==D3D10_DDI_INPUT_PER_INSTANCE_DATA);
      CHECK(layout->elements[1].InstanceDataStepRate==expected.divisor);
      const auto &geometry=d->vb[0],&instance=d->vb[15];
      CHECK(geometry.stride==expected.geometryStride && stream_offset(geometry, expected.geometryOffset));
      CHECK(instance.stride==expected.instanceStride && stream_offset(instance, expected.instanceOffset));
      const auto &vertices=nativeIo->memory.at(geometry.buffer),&colors=nativeIo->memory.at(instance.buffer);
      for (UINT i=0;i<3;++i) {
         INT vertex=i;
         if(indexed) { UINT16 value;std::memcpy(&value,nativeIo->memory.at(d->indexBuffer).data()+d->indexOffset+2*i,2);vertex=INT(value)+base; }
         CHECK(vertex>=0);
         const UINT at=geometry.offset+UINT(vertex)*geometry.stride;
         CHECK(at+12<=vertices.size() && !std::memcmp(vertices.data()+at,nativeIo->expected.data()+3*i,12));
      }
      for (UINT i=0;i<instances;++i) {
         const UINT row=i/expected.divisor,at=instance.offset+row*instance.stride+4;
         CHECK(row<expected.colors.size() && at+4<=colors.size());
         UINT color;std::memcpy(&color,colors.data()+at,4);CHECK(color==expected.colors[row]);
      }
      ++nativeIo->draws;
      if(indexed) ++nativeIo->indexedDraws;
   };
   f.legacy.graphics.pfnDrawIndexedInstanced=[](D3D10DDI_HDEVICE h,UINT count,UINT instances,UINT start,INT base,UINT first) APIENTRY {
      verify(h,count,instances,start,base,first,true);
   };
   f.legacy.graphics.pfnDrawInstanced=[](D3D10DDI_HDEVICE h,UINT count,UINT instances,UINT start,UINT first) APIENTRY {
      verify(h,count,instances,start,0,first,false);
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0x90e40000,0x02000001,0xe00f0000,0x90e40001,0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x02000001,0x800f0800,0xb0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT elements[]{
      {0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
      {15,4,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=2;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,elements)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   std::array<BYTE,128> positions{};std::array<BYTE,64> colors{};
   for(UINT i=0;i<5;++i) { const FLOAT xyz[]{FLOAT(i),FLOAT(i)+.25f,FLOAT(i)+.5f};std::memcpy(positions.data()+4+16*i,xyz,12); }
   for(UINT i=0;i<3;++i) {
      std::memcpy(f.io.expected.data()+3*i,positions.data()+4+16*(i+1),12);
      expected.colors[i]=0xff102030+i*0x00102030;std::memcpy(colors.data()+8+12*i,&expected.colors[i],4);
   }
   const auto originalColors=expected.colors;
   auto *geometry=native_buffer(f,positions.data(),positions.size());auto *instance=native_buffer(f,colors.data(),colors.size());
   const UINT16 indices[]{2,3,4};auto *ib=native_buffer(f,indices,sizeof(indices),false,2);
   D3DDDIARG_SETSTREAMSOURCE gs{0,geometry,4,16},is{15,instance,4,12};
   CHECK(t.pfnSetStreamSource(device,&gs)==S_OK && t.pfnSetStreamSource(device,&is)==S_OK);
   D3DDDIARG_SETINDICES si{};si.hIndexBuffer=ib;si.Stride=2;CHECK(t.pfnSetIndices(device,&si)==S_OK);
   const auto frequency=[&](UINT stream,UINT divider) { const D3DDDIARG_SETSTREAMSOURCEFREQ a{stream,divider};return t.pfnSetStreamSourceFreq(device,&a); };
   CHECK(t.pfnSetStreamSourceFreq && frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|5)==S_OK && frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|2)==S_OK);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;draw.BaseVertexIndex=-1;draw.MinIndex=2;draw.NumVertices=3;
   const auto render=[&]() { return t.pfnDrawIndexedPrimitive(device,&draw); };
   CHECK(render()==S_OK && f.io.residentCreates==3 && !f.io.vertexMaps);
   const auto *layout=f.device.inputLayout;const UINT compiled=creates;const auto bytes=f.io.bufferUploadBytes;
   auto *geometryGpu=f.device.vb[0].buffer,*indexGpu=f.device.indexBuffer;
   CHECK(render()==S_OK && f.device.inputLayout==layout && creates==compiled && f.io.bufferUploadBytes==bytes);
   expected.instances=3;CHECK(frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|3)==S_OK && render()==S_OK && f.device.inputLayout==layout);
   expected.divisor=1;CHECK(frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|1)==S_OK && render()==S_OK && f.device.inputLayout!=layout);
   expected.divisor=2;CHECK(frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|2)==S_OK && render()==S_OK && f.device.inputLayout==layout);
   CHECK(frequency(7,D3DSTREAMSOURCE_INSTANCEDATA|3)==S_OK && render()==S_OK && f.device.inputLayout==layout);
   CHECK(frequency(7,1)==S_OK && render()==S_OK && f.device.inputLayout==layout && creates==compiled);
   CHECK(frequency(16,1)==E_INVALIDARG && frequency(0,0)==E_INVALIDARG && frequency(15,0)==E_INVALIDARG);
   CHECK(frequency(0,D3DSTREAMSOURCE_INSTANCEDATA|1)==E_INVALIDARG && frequency(1,D3DSTREAMSOURCE_INDEXEDDATA|2)==E_INVALIDARG);
   CHECK(frequency(15,D3DSTREAMSOURCE_INDEXEDDATA|D3DSTREAMSOURCE_INSTANCEDATA|1)==E_INVALIDARG && frequency(15,3)==D3DERR_NOTAVAILABLE);
   f.adapter.vk.caps.instanceDivisor=false;CHECK(frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|3)==D3DERR_NOTAVAILABLE);f.adapter.vk.caps.instanceDivisor=true;
   expected.instances=5;CHECK(frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|5)==S_OK && render()==S_OK && f.device.inputLayout==layout);
   D3DDDIARG_DRAWPRIMITIVE plain{};plain.PrimitiveType=D3DPT_TRIANGLELIST;plain.PrimitiveCount=1;
   const UINT before=f.io.draws;CHECK(t.pfnDrawPrimitive(device,&plain,nullptr)==D3DERR_NOTAVAILABLE && f.io.draws==before);
   auto bad=is;bad.Offset=60;CHECK(t.pfnSetStreamSource(device,&bad)==S_OK && render()==E_INVALIDARG && f.io.draws==before);
   CHECK(t.pfnSetStreamSource(device,&is)==S_OK);
   D3DDDIARG_SETSTREAMSOURCEUM up{15,12};CHECK(t.pfnSetStreamSourceUm(device,&up,colors.data()+4)==S_OK);
   expected.instanceStride=8;expected.instanceOffset=0;f.io.failVertexMap=true;
   CHECK(render()==E_OUTOFMEMORY && f.io.draws==before);
   CHECK(render()==S_OK && f.io.vertexMaps==2 && f.device.vb[0].buffer==geometryGpu && f.device.indexBuffer==indexGpu);
   expected.colors[1]^=0x80;std::memcpy(colors.data()+20,&expected.colors[1],4);
   CHECK(render()==S_OK && f.io.vertexMaps==3 && f.device.vb[0].buffer==geometryGpu);
   CHECK(t.pfnSetStreamSource(device,&is)==S_OK);expected.colors=originalColors;expected.instanceStride=12;expected.instanceOffset=4;
   up={0,16};CHECK(t.pfnSetStreamSourceUm(device,&up,positions.data()+4)==S_OK);
   expected.indexed=true;expected.geometryStride=12;expected.geometryOffset=0;
   CHECK(render()==S_OK && f.io.vertexMaps==4 && f.device.vb[15].buffer==R(instance->resource()) && f.device.indexBuffer == indexGpu && !f.io.indexAppends && !f.io.indexDiscards);
   const UINT beforeReset=f.io.draws;
   CHECK(frequency(0,1)==S_OK && render()==D3DERR_INVALIDCALL && f.io.draws==beforeReset);
   CHECK(frequency(15,1)==S_OK && t.pfnSetStreamSource(device,&gs)==S_OK);
   is.Stride=0;CHECK(t.pfnSetStreamSource(device,&is)==S_OK);
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);CHECK(count==3 && !start && !d->indexBuffer && d->inputLayout->elements[1].InputSlotClass==D3D10_DDI_INPUT_PER_VERTEX_DATA);
      CHECK(!d->inputLayout->elements[1].InstanceDataStepRate && d->vb[0].offset==20 && !d->vb[15].stride);
      ++nativeIo->draws;
   };
   plain.VStart=1;CHECK(t.pfnDrawPrimitive(device,&plain,nullptr)==S_OK && f.io.draws==beforeReset+1 && creates==compiled);
   // Index bounds still apply when the VS has only an instance input and a
   // constant position, so there is no per-vertex snapshot loop to check them.
   const UINT instanceOnly[]{0xfffe0200,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0xa0e40000,0x02000001,0xe00f0000,0x90e40001,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC only{sizeof(instanceOnly)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&only,instanceOnly)==S_OK && t.pfnSetVertexShaderFunc(device,only.ShaderHandle)==S_OK);
   CHECK(frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|3)==S_OK && frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|1)==S_OK);
   CHECK(t.pfnSetIndicesUm(device,2,indices)==S_OK);
   draw.NumVertices=1;
   const UINT beforeInvalidIndex=f.io.draws;
   CHECK(render()==E_INVALIDARG && f.io.draws==beforeInvalidIndex);
   f.legacy.graphics.pfnDrawInstanced=[](D3D10DDI_HDEVICE h, UINT count, UINT instances, UINT first, UINT firstInstance) APIENTRY {
      auto *d = D(h);
      CHECK(count == 3 && instances == 3 && !first && !firstInstance && !d->indexBuffer);
      CHECK(d->inputLayout->elements[0].InputSlotClass == D3D10_DDI_INPUT_PER_INSTANCE_DATA);
      ++nativeIo->draws;
   };
   draw.NumVertices=3;
   CHECK(render()==S_OK && f.io.draws==beforeInvalidIndex+1);
}

void native_multisample_format_caps()
{
   Fixture f;
   auto &vk=f.adapter.vk;
   vk.caps.sampleLocations=vk.caps.sampleRateShading=true;
   static VkFormat expected;
   static VkImageUsageFlags usage;
   static UINT queries;
   static VkResult reply;
   queries=0;reply=VK_SUCCESS;
   vk.vk.GetPhysicalDeviceImageFormatProperties2=[](VkPhysicalDevice,
      const VkPhysicalDeviceImageFormatInfo2 *query,VkImageFormatProperties2 *out) VKAPI_CALL -> VkResult {
      ++queries;
      CHECK(query && out && query->format==expected && query->format!=VK_FORMAT_UNDEFINED &&
         query->type==VK_IMAGE_TYPE_2D && query->tiling==VK_IMAGE_TILING_OPTIMAL && query->usage==usage);
      if(reply!=VK_SUCCESS)return reply;
      out->imageFormatProperties.sampleCounts=VK_SAMPLE_COUNT_1_BIT|VK_SAMPLE_COUNT_2_BIT|
         VK_SAMPLE_COUNT_4_BIT|VK_SAMPLE_COUNT_8_BIT|VK_SAMPLE_COUNT_16_BIT;
      return VK_SUCCESS;
   };
   const struct {DXGI_FORMAT dxgi;UINT bind;VkFormat storage;} cases[]{
      {DXGI_FORMAT_D24_UNORM_S8_UINT,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D24_UNORM_S8_UINT},
      {DXGI_FORMAT_R24G8_TYPELESS,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D24_UNORM_S8_UINT},
      {DXGI_FORMAT_D32_FLOAT_S8X24_UINT,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D32_SFLOAT_S8_UINT},
      {DXGI_FORMAT_D16_UNORM,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D16_UNORM},
      {DXGI_FORMAT_D32_FLOAT,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D32_SFLOAT},
      {DXGI_FORMAT_R8G8B8A8_UNORM,D3D10_DDI_BIND_RENDER_TARGET,VK_FORMAT_R8G8B8A8_UNORM},
      {DXGI_FORMAT_B8G8R8A8_UNORM,D3D10_DDI_BIND_RENDER_TARGET,VK_FORMAT_B8G8R8A8_UNORM},
   };
   for(const auto &c:cases) {
      expected=c.storage;usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
      usage|=c.bind&D3D10_DDI_BIND_DEPTH_STENCIL?VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT:VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      CHECK(resource_vk_format(&f.device,c.dxgi,c.bind)==expected);
      const UINT before=queries;
      CHECK(target_sample_counts(&f.adapter,c.dxgi,c.bind)==15 && queries==before+1);
      reply=VK_ERROR_FORMAT_NOT_SUPPORTED;
      CHECK(!target_sample_counts(&f.adapter,c.dxgi,c.bind) && queries==before+2);
      reply=VK_SUCCESS;vk.caps.sampleRateShading=false;
      CHECK(target_sample_counts(&f.adapter,c.dxgi,c.bind)==1 && queries==before+3);
      vk.caps.sampleRateShading=true;
   }
   const UINT before=queries;
   CHECK(!target_sample_counts(&f.adapter,DXGI_FORMAT_UNKNOWN,D3D10_DDI_BIND_DEPTH_STENCIL));
   CHECK(!target_sample_counts(&f.adapter,DXGI_FORMAT_R8G8B8A8_UNORM,D3D10_DDI_BIND_DEPTH_STENCIL));
   CHECK(!target_sample_counts(&f.adapter,DXGI_FORMAT_D24_UNORM_S8_UINT,D3D10_DDI_BIND_RENDER_TARGET) && queries==before);
   std::puts("PASS: legacy MSAA capabilities query native depth storage, match resource format, retain physical failure and sample gates");
}

void native_depth_states()
{
   DepthParameters p;
   CHECK(!p.enabled && p.write && p.function==D3DCMP_LESSEQUAL && !p.stencil && !p.twoSided);
   for(UINT state:{D3DRS_ZFUNC,D3DRS_STENCILFUNC,D3DRS_CCW_STENCILFUNC}) {
      for(UINT value=1;value<=8;++value) {
         const auto result=p.update(state,value);CHECK(result==DepthUpdate::Changed || result==DepthUpdate::Unchanged);
         const auto d=p.description(true,true);
         if(state==D3DRS_ZFUNC) CHECK(UINT(d.DepthFunc)==value);
         if(state==D3DRS_STENCILFUNC) CHECK(UINT(d.FrontFace.StencilFunc)==value && UINT(d.BackFace.StencilFunc)==value);
         CHECK(p.update(state,value)==DepthUpdate::Unchanged);
      }
      CHECK(p.update(state,0)==DepthUpdate::Invalid && p.update(state,9)==DepthUpdate::Invalid);
   }
   const UINT ops[]{D3DRS_STENCILFAIL,D3DRS_STENCILZFAIL,D3DRS_STENCILPASS,
      D3DRS_CCW_STENCILFAIL,D3DRS_CCW_STENCILZFAIL,D3DRS_CCW_STENCILPASS};
   for(UINT state:ops) {
      CHECK(p.update(D3DRS_TWOSIDEDSTENCILMODE,1)!=DepthUpdate::Invalid);
      for(UINT value=1;value<=8;++value) {
         CHECK(p.update(state,value)!=DepthUpdate::Invalid);auto d=p.description(true,true);
         const auto &face=state>=D3DRS_CCW_STENCILFAIL?d.BackFace:d.FrontFace;
         const UINT i=state>=D3DRS_CCW_STENCILFAIL?state-D3DRS_CCW_STENCILFAIL:state-D3DRS_STENCILFAIL;
         CHECK(UINT(i==0?face.StencilFailOp:i==1?face.StencilDepthFailOp:face.StencilPassOp)==value);
         CHECK(p.update(state,value)==DepthUpdate::Unchanged);
      }
      CHECK(p.update(state,0)==DepthUpdate::Invalid && p.update(state,9)==DepthUpdate::Invalid);
   }
   CHECK(p.update(D3DRS_ZENABLE,D3DZB_USEW)==DepthUpdate::Unsupported && p.update(D3DRS_ZENABLE,9)==DepthUpdate::Invalid);
   CHECK(p.update(D3DRS_STENCILENABLE,17)==DepthUpdate::Changed && p.update(D3DRS_STENCILENABLE,2)==DepthUpdate::Unchanged);
   CHECK(p.update(D3DRS_STENCILREF,0x1a5)==DepthUpdate::Changed && p.reference==0xa5);
   CHECK(p.update(D3DRS_STENCILREF,0x2a5)==DepthUpdate::Unchanged);
   CHECK(p.update(D3DRS_STENCILMASK,0x12345678)==DepthUpdate::Changed && p.readMask==0x78);
   CHECK(p.update(D3DRS_STENCILWRITEMASK,0xffffff00)==DepthUpdate::Changed && !p.writeMask);
   CHECK(p.update(D3DRS_ZENABLE,D3DZB_TRUE)==DepthUpdate::Changed);
   CHECK(p.description(true,true).DepthEnable && p.description(true,true).StencilEnable);
   CHECK(!p.description(false,false).DepthEnable && !p.description(false,true).StencilEnable && !p.description(true,false).StencilEnable);
   CHECK(p.update(D3DRS_CULLMODE,0)==DepthUpdate::Unhandled);

   NativeFixture f;auto &t=f.table;HANDLE device=&f.legacy;
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER pixel{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&pixel,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,pixel.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,&element)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   f.io.expected={-1,-1,.5f,-1,3,.5f,3,-1,.5f};D3DDDIARG_SETSTREAMSOURCEUM up{0,12};
   CHECK(t.pfnSetStreamSourceUm(device,&up,f.io.expected.data())==S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
   const auto render=[&]() {return t.pfnDrawPrimitive(device,&draw,nullptr);};
   const auto set=[&](UINT state,UINT value) {const D3DDDIARG_RENDERSTATE a{D3DDDIRENDERSTATETYPE(state),value};return t.pfnSetRenderState(device,&a);};
   Surface depth{};depth.owner=&f.legacy;depth.depthTarget=depth.stencil=true;depth.width=96;depth.height=64;
   depth.format=DXGI_FORMAT_D24_UNORM_S8_UINT;
   depth.next=f.legacy.surfaces;f.legacy.surfaces=&depth;new(depth.view) View{};
   D3DDDIARG_SETDEPTHSTENCIL bind{&depth};CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK);
   CHECK(set(D3DRS_ZENABLE,TRUE)==S_OK && set(D3DRS_STENCILENABLE,TRUE)==S_OK && render()==S_OK);
   auto *state=f.device.depthStencil;CHECK(state && state->desc.DepthEnable && state->desc.StencilEnable);
   CHECK(state->desc.DepthWriteMask==D3D10_DDI_DEPTH_WRITE_MASK_ALL && state->desc.DepthFunc==D3D10_DDI_COMPARISON_LESS_EQUAL);
   CHECK(set(D3DRS_STENCILPASS,D3DSTENCILOP_REPLACE)==S_OK && set(D3DRS_CCW_STENCILPASS,D3DSTENCILOP_INVERT)==S_OK);
   CHECK(render()==S_OK && state->desc.BackFace.StencilPassOp==D3D10_DDI_STENCIL_OP_REPLACE);
   CHECK(set(D3DRS_TWOSIDEDSTENCILMODE,1)==S_OK && render()==S_OK && state->desc.BackFace.StencilPassOp==D3D10_DDI_STENCIL_OP_INVERT);
   CHECK(set(D3DRS_TWOSIDEDSTENCILMODE,0)==S_OK && render()==S_OK && state->desc.BackFace.StencilPassOp==D3D10_DDI_STENCIL_OP_REPLACE);
   CHECK(set(D3DRS_STENCILREF,0x123)==S_OK && render()==S_OK && f.device.stencilRef==0x23);
   f.device.dirty=DIRTY_TEXTURES;CHECK(set(D3DRS_STENCILREF,0x223)==S_OK && f.device.dirty==DIRTY_TEXTURES);
   CHECK(set(D3DRS_STENCILPASS,9)==E_INVALIDARG && f.device.dirty==DIRTY_TEXTURES);
   depth.locked=true;const UINT before=f.io.draws;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==before);depth.locked=false;
   depth.width=95;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==before);depth.width=96;
   bind.hZBuffer=nullptr;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK && !state->desc.DepthEnable && !state->desc.StencilEnable);
   bind.hZBuffer=&depth;depth.stencil=false;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK && state->desc.DepthEnable && !state->desc.StencilEnable);
   bind.hZBuffer=(HANDLE)(uintptr_t)1;CHECK(t.pfnSetDepthStencil(device,&bind)==D3DERR_INVALIDCALL && f.legacy.depthTarget==&depth);
   const auto bits=[](float value){UINT word;std::memcpy(&word,&value,4);return word;};
   CHECK(set(D3DRS_DEPTHBIAS,bits(.125f))==D3DERR_NOTAVAILABLE);
   f.adapter.vk.caps.exactUnormDepthBias=true;
   CHECK(set(D3DRS_DEPTHBIAS,bits(.125f))==S_OK && set(D3DRS_SLOPESCALEDEPTHBIAS,bits(-2.f))==S_OK && render()==S_OK);
   CHECK(f.device.rasterizer->exactUnormBias && f.device.rasterizer->depthBiasUnorm==2097152.f);
   CHECK(f.device.rasterizer->desc.DepthBias==0 && f.device.rasterizer->desc.SlopeScaledDepthBias==-2.f);
   f.device.dirty=DIRTY_TEXTURES;
   CHECK(set(D3DRS_DEPTHBIAS,bits(.125f))==S_OK && set(D3DRS_SLOPESCALEDEPTHBIAS,bits(-2.f))==S_OK && f.device.dirty==DIRTY_TEXTURES);
   for(UINT bad : {0x7f800000u,0xff800000u,0x7fc00000u,0x7f800001u}) {
      CHECK(set(D3DRS_DEPTHBIAS,bad)==E_INVALIDARG && set(D3DRS_SLOPESCALEDEPTHBIAS,bad)==E_INVALIDARG);
      CHECK(f.device.dirty==DIRTY_TEXTURES);
   }
   CHECK(set(D3DRS_DEPTHBIAS,0x7f7fffffu)==D3DERR_NOTAVAILABLE && f.device.dirty==DIRTY_TEXTURES);
   bind.hZBuffer=nullptr;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK);
   CHECK(!f.device.rasterizer->exactUnormBias && !f.device.rasterizer->depthBiasUnorm && !f.device.rasterizer->desc.SlopeScaledDepthBias);
   for(DXGI_FORMAT format : {DXGI_FORMAT_D16_UNORM,DXGI_FORMAT_D32_FLOAT,DXGI_FORMAT_D24_UNORM_S8_UINT}) {
      Surface other{};other.owner=&f.legacy;other.depthTarget=true;other.width=96;other.height=64;other.format=format;
      new(other.view) View{};other.next=f.legacy.surfaces;f.legacy.surfaces=&other;bind.hZBuffer=&other;
      CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK && f.device.rasterizer->exactUnormBias);
      CHECK(f.device.rasterizer->depthBiasUnorm==(format==DXGI_FORMAT_D16_UNORM?8192.f:2097152.f));
      CHECK(f.device.rasterizer->desc.SlopeScaledDepthBias==-2.f);
      bind.hZBuffer=&depth;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK);
      CHECK(f.device.rasterizer->depthBiasUnorm==2097152.f);
      f.legacy.surfaces=other.next;reinterpret_cast<View *>(other.view)->~View();
   }
   CHECK(set(D3DRS_DEPTHBIAS,bits(-.125f))==S_OK && render()==S_OK && f.device.rasterizer->depthBiasUnorm==-2097152.f);
   CHECK(set(D3DRS_DEPTHBIAS,bits(-0.f))==S_OK && set(D3DRS_SLOPESCALEDEPTHBIAS,bits(-0.f))==S_OK && render()==S_OK);
   CHECK(!f.device.rasterizer->exactUnormBias && !f.device.rasterizer->desc.SlopeScaledDepthBias);
   f.device.dirty=DIRTY_TEXTURES;
   CHECK(set(D3DRS_DEPTHBIAS,0)==S_OK && set(D3DRS_SLOPESCALEDEPTHBIAS,0)==S_OK && f.device.dirty==DIRTY_TEXTURES);
   Surface extra{};extra.owner=&f.legacy;extra.target=true;extra.width=96;extra.height=64;extra.format=DXGI_FORMAT_B8G8R8A8_UNORM;
   f.legacy.targets[3]=&extra;extra.shadowCurrent=f.target.shadowCurrent=true;
   CHECK(render()==S_OK && !extra.shadowCurrent && !f.target.shadowCurrent);
   const UINT beforeMrt=f.io.draws;
   extra.locked=true;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);extra.locked=false;
   extra.width=95;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);extra.width=96;
   extra.height=63;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);extra.height=64;
   extra.samples=4;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);extra.samples=1;
   depth.samples=4;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);
   f.target.samples=extra.samples=4;
   CHECK(set(D3DRS_MULTISAMPLEMASK,5)==S_OK && render()==S_OK && f.device.sampleMask==5);
   f.device.dirty=DIRTY_TEXTURES;
   CHECK(set(D3DRS_MULTISAMPLEMASK,5)==S_OK && f.device.dirty==DIRTY_TEXTURES);
   CHECK(set(D3DRS_MULTISAMPLEANTIALIAS,FALSE)==S_OK && render()==S_OK && f.device.rasterizer->legacyCenterSamples);
   f.device.dirty=DIRTY_TEXTURES;
   CHECK(set(D3DRS_MULTISAMPLEANTIALIAS,FALSE)==S_OK && f.device.dirty==DIRTY_TEXTURES);
   CHECK(set(D3DRS_MULTISAMPLEANTIALIAS,17)==S_OK && render()==S_OK && !f.device.rasterizer->legacyCenterSamples);
   CHECK(set(D3DRS_MULTISAMPLEMASK,0)==S_OK && render()==S_OK && f.device.sampleMask==0);
   f.target.samples=extra.samples=depth.samples=1;
   CHECK(render()==S_OK && f.device.sampleMask==UINT_MAX); // D3D9 ignores the mask on single-sample targets.
   CHECK(set(D3DRS_MULTISAMPLEMASK,UINT_MAX)==S_OK);
   CHECK(render()==S_OK);f.legacy.targets[3]=nullptr;
   bind.hZBuffer=nullptr;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK);
   f.legacy.surfaces=depth.next;reinterpret_cast<View *>(depth.view)->~View();
}

void native_shared_textures()
{
   for (bool displayable : {false, true})
   for (D3DDDIFORMAT format : {D3DDDIFMT_X8R8G8B8, D3DDDIFMT_A8R8G8B8, D3DDDIFMT_A8B8G8R8,
                              D3DDDIFMT_A2B10G10R10, D3DDDIFMT_A16B16G16R16F}) {
      if (displayable && format != D3DDDIFMT_X8R8G8B8 && format != D3DDDIFMT_A8R8G8B8) continue;
      NativeFixture f; auto &t = f.table; const HANDLE device = &f.legacy;
      const HANDLE original = reinterpret_cast<HANDLE>(uintptr_t(0x210));
      D3DDDI_SURFACEINFO info{}; info.Width = info.Height = 4; info.Depth = 1;
      D3DDDIARG_CREATERESOURCE2 desc{}; desc.Format = format;
      desc.Pool = displayable ? D3DDDIPOOL_LOCALVIDMEM : D3DDDIPOOL_VIDEOMEMORY;
      desc.pSurfList = &info; desc.SurfCount = desc.MipLevels = 1;
      desc.Flags.Texture = desc.Flags.RenderTarget = desc.Flags.SharedResource = 1;
      desc.Flags.NotLockable = displayable;
      desc.Flags2.IsDisplayable = displayable;
      desc.hResource = original;
      desc.Flags.RenderTarget = 0;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !f.io.imageCreateAttempts && desc.hResource == original);
      desc.Flags.RenderTarget = 1; desc.Flags.CubeMap = 1;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !f.io.imageCreateAttempts);
      desc.Flags.CubeMap = 0; desc.MipLevels = 2;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !f.io.imageCreateAttempts);
      desc.MipLevels = 1; desc.hResource = nullptr;
      CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
      desc.hResource = original; f.io.failViewCreate = true;
      CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && desc.hResource == original && f.io.images.empty());
      CHECK(f.io.imageCreates == f.io.imageDestroys);
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
      auto *source = static_cast<Surface *>(desc.hResource);
      f.io.openedSource = R(source->resource());
      CHECK(source->externallyWritable && source->texture && source->levels == 1 && !source->lockable);
      CHECK(f.io.lastRuntimeResource == original &&
            f.io.lastMisc == (displayable ? D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE : D3D10_DDI_RESOURCE_MISC_SHARED) &&
            f.io.openedSource->format == color_format(format)->format);
      CHECK(bool(f.io.openedSource->bind & D3D10_DDI_BIND_PRESENT) == displayable);
      f.legacy.graphics.pfnOpenResource = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_OPENRESOURCE *a,
                                           D3D10DDI_HRESOURCE out, D3D10DDI_HRTRESOURCE rt) APIENTRY {
         CHECK(a->hKMResource.handle == 0x53 && a->NumAllocations == 1 && rt.handle == reinterpret_cast<HANDLE>(uintptr_t(0x211)));
         const auto *in = nativeIo->openedSource;
         auto *r = new (out.pDrvPrivate) Resource();
         r->dev = D(h); r->format = in->format; r->width = in->width; r->height = in->height;
         r->depth = r->mips = r->arraySize = 1; r->bind = in->bind; r->kind = ResKind::Image;
         r->dim = D3D10DDIRESOURCE_TEXTURE2D; r->usage = D3D10_DDI_USAGE_DEFAULT;
         CHECK(nativeIo->images.emplace(r, nativeIo->images.at(const_cast<Resource *>(in))).second);
         ++nativeIo->imageCreates;
      };
      D3DDDI_OPENALLOCATIONINFO2 allocation{};
      D3DDDIARG_OPENRESOURCE open{}; open.NumAllocations = 1; open.pOpenAllocationInfo2 = &allocation;
      open.hKMResource = 0x53; open.PrivateDriverDataSize = 1;
      const HANDLE consumer = reinterpret_cast<HANDLE>(uintptr_t(0x211)); open.hResource = consumer;
      f.io.failViewCreate = true;
      CHECK(t.pfnOpenResource(device, &open) == E_OUTOFMEMORY && open.hResource == consumer && f.io.images.size() == 1);
      CHECK(f.legacy.surfaces == source && !source->next);
      CHECK(t.pfnOpenResource(device, &open) == S_OK);
      auto *opened = static_cast<Surface *>(open.hResource);
      CHECK(opened != source && opened->texture && opened->levels == 1 && opened->target &&
            opened->externallyWritable && !opened->lockable && opened->colorFormat == color_format(format));
      CHECK(t.pfnSetTexture(device, 0, opened) == S_OK);
      D3D10DDI_HSHADERRESOURCEVIEW view{};
      if (color_srgb_format(opened->format) != DXGI_FORMAT_UNKNOWN)
         CHECK(texture_view(opened, true, &view) == S_OK && opened->srgbReady);
      CHECK(texture_target_view(opened, 0) == S_OK && opened->texture[0].colorView);
      CHECK(t.pfnDestroyResource(device, source) == S_OK && f.legacy.sampled[0] == opened && f.io.images.size() == 1);
      CHECK(t.pfnDestroyResource(device, opened) == S_OK && !f.legacy.sampled[0] && f.io.images.empty());
      CHECK(f.io.imageCreates == f.io.imageDestroys && f.io.viewCreates == f.io.viewDestroys);
   }
   std::puts("PASS: legacy9 shared texture runtime handle/layout, reopen SRV/RTV, failed view cleanup and independent wrapper lifetime (CPU model, no shared GPU pixels)");
}

void native_system_surface_notifications()
{
   NativeFixture f;auto &t=f.table;const HANDLE d=&f.legacy;
   std::array<BYTE,48> pixels;for(UINT i=0;i<pixels.size();++i)pixels[i]=BYTE(3*i+7);
   D3DDDI_SURFACEINFO gpuInfo{4,3,1,pixels.data(),16,48};
   D3DDDIARG_CREATERESOURCE2 desc{};desc.Format=D3DDDIFMT_A8R8G8B8;
   desc.Pool=D3DDDIPOOL_VIDEOMEMORY;desc.pSurfList=&gpuInfo;desc.SurfCount=desc.MipLevels=1;desc.Flags.Texture=1;
   CHECK(t.pfnCreateResource2(d,&desc)==S_OK);auto *gpu=static_cast<Surface *>(desc.hResource);
   std::array<BYTE,72> external;external.fill(0xa5);
   D3DDDI_SURFACEINFO systemInfo{4,3,1,external.data(),24,72};
   desc.hResource=nullptr;desc.Pool=D3DDDIPOOL_SYSTEMMEM;desc.Flags.Value=0;desc.pSurfList=&systemInfo;
   CHECK(t.pfnCreateResource2(d,&desc)==S_OK);auto *system=static_cast<Surface *>(desc.hResource);
   CHECK(system->system && system->external==external.data() && system->externalPitch==24);
   D3DDDIARG_BLT copy{};copy.hSrcResource=gpu;copy.hDstResource=system;
   copy.SrcRect=copy.DstRect={0,0,4,3};copy.Flags.Point=1;
   CHECK(t.pfnBlt(d,&copy)==S_OK && f.io.readMaps==1 && f.io.imageCopies==1);
   for(UINT y=0;y<3;++y) {
      CHECK(!std::memcmp(external.data()+24*y,pixels.data()+16*y,16));
      for(UINT x=16;x<24;++x)CHECK(external[24*y+x]==0xa5);
   }
   D3DDDIARG_LOCK lock{};lock.hResource=system;lock.Flags.NotifyOnly=lock.Flags.ReadOnly=lock.Flags.AreaValid=1;
   lock.Area={1,1,3,3};CHECK(t.pfnLock(d,&lock)==S_OK && system->locked && !system->write);
   CHECK(lock.pSurfData==external.data()+28 && lock.Pitch==24 && f.io.readMaps==1 && !f.io.writeMaps);
   CHECK(t.pfnLock(d,&lock)==E_INVALIDARG && system->locked);
   D3DDDIARG_UNLOCK unlock{};unlock.hResource=system;unlock.Flags.NotifyOnly=1;
   CHECK(t.pfnUnlock(d,&unlock)==S_OK && !system->locked);
   CHECK(t.pfnUnlock(d,&unlock)==E_INVALIDARG);
   lock.Flags.ReadOnly=0;lock.Flags.WriteOnly=1;
   CHECK(t.pfnLock(d,&lock)==S_OK && system->write);
   std::memset(lock.pSurfData,0x6c,8);CHECK(t.pfnUnlock(d,&unlock)==S_OK);
   // A later GPU copy must consume updated borrowed bytes, including untouched
   // rows, while never retaining the application's pointer in a GPU command.
   copy.hSrcResource=system;copy.hDstResource=gpu;
   CHECK(t.pfnBlt(d,&copy)==S_OK && f.io.writeMaps==1 && f.io.imageCopies==2);
   const auto &updated=f.io.images.at(R(gpu->resource()))[0];
   for(UINT y=0;y<3;++y)CHECK(!std::memcmp(updated.data()+16*y,external.data()+24*y,16));
   lock.Flags.ReadOnly=1;CHECK(t.pfnLock(d,&lock)==D3DERR_NOTAVAILABLE && !system->locked);
   lock.Flags.WriteOnly=0;f.device.lost=D3DDDIERR_DEVICEREMOVED;
   CHECK(t.pfnLock(d,&lock)==D3DDDIERR_DEVICEREMOVED && !system->locked);
   f.device.lost=S_OK; // CPU fixture only.
   CHECK(t.pfnLock(d,&lock)==S_OK);f.device.lost=D3DDDIERR_DEVICEREMOVED;
   CHECK(t.pfnUnlock(d,&unlock)==D3DDDIERR_DEVICEREMOVED && !system->locked);
   f.device.lost=S_OK;
   // NotifyOnly is limited to preallocated SYSTEMMEM, not driver-owned staging.
   systemInfo.pSysMem=nullptr;desc.hResource=nullptr;
   CHECK(t.pfnCreateResource2(d,&desc)==S_OK);auto *owned=static_cast<Surface *>(desc.hResource);
   lock.hResource=owned;CHECK(t.pfnLock(d,&lock)==D3DERR_NOTAVAILABLE && !owned->locked);
   lock.Flags.NotifyOnly=0;CHECK(t.pfnLock(d,&lock)==S_OK);
   unlock.hResource=owned;CHECK(t.pfnUnlock(d,&unlock)==E_INVALIDARG && owned->locked);
   unlock.Flags.NotifyOnly=0;CHECK(t.pfnUnlock(d,&unlock)==S_OK && !owned->locked);
   CHECK(t.pfnDestroyResource(d,gpu)==S_OK && t.pfnDestroyResource(d,system)==S_OK && t.pfnDestroyResource(d,owned)==S_OK);
   std::puts("PASS: preallocated SYSTEMMEM notify Lock/Unlock, readback padding, CPU write snapshot, owned rejection and loss cleanup");
}

void native_color_formats()
{
   for (const auto &format : color_formats) for (UINT dim = 0; dim < 3; ++dim) {
      NativeFixture f; auto &t = f.table; HANDLE device = &f.legacy;
      const auto *storage = format_info(format.format);
      const UINT bytes = storage->bytes, block = (storage->flags & FMT_BC) ? 4 : 1, count = dim == 1 ? 18 : 3;
      std::vector<D3DDDI_SURFACEINFO> info(count);
      std::vector<std::vector<BYTE>> data(count);
      for (UINT i = 0; i < count; ++i) {
         const UINT mip = i % 3, w = 8 >> mip, h = (dim == 1 ? 8 : 4) >> mip, depth = dim == 2 ? 4 >> mip : 1;
         const UINT pitch = (texture_blocks(w, block) + 2) * bytes, slice = pitch * (texture_blocks(h, block) + 1);
         data[i].resize(slice * depth);
         for (UINT j = 0; j < data[i].size(); ++j) data[i][j] = BYTE(i * 13 + j * 7);
         info[i] = {w,h,depth,data[i].data(),pitch,dim == 2 ? slice : 0};
      }
      D3DDDIARG_CREATERESOURCE2 desc{}; desc.Format = format.legacy; desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
      desc.Flags.Texture = 1; desc.Flags.CubeMap = dim == 1; desc.Flags.Volume = dim == 2;
      desc.MipLevels = 3; desc.SurfCount = count; desc.pSurfList = info.data();
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
      auto *src = static_cast<Surface *>(desc.hResource);
      CHECK(src->format == format.format && src->colorFormat == &format && src->pixelBytes() == bytes);
      auto *view = reinterpret_cast<View *>(src->view);
      const auto &mapping = view->info.components;
      for (auto pair : {std::pair{mapping.r,format.components.r},std::pair{mapping.g,format.components.g},
                        std::pair{mapping.b,format.components.b},std::pair{mapping.a,format.components.a}})
         if (pair.second != VK_COMPONENT_SWIZZLE_IDENTITY) CHECK(pair.first == pair.second);
      for (UINT sub = 0; sub < count; ++sub) {
         const auto &level = src->texture[sub]; const auto &gpu = f.io.images.at(R(src->resource()))[sub];
         CHECK(level.pitch == texture_blocks(level.width, block) * bytes && level.depth == info[sub].Depth);
         for (UINT z = 0; z < level.depth; ++z) for (UINT y = 0; y < texture_blocks(level.height, block); ++y) {
            const auto *expected = data[sub].data() + z * info[sub].SysMemSlicePitch + y * info[sub].SysMemPitch;
            CHECK(!std::memcmp(level.bytes + z * level.slicePitch + y * level.pitch, expected, level.pitch));
            CHECK(!std::memcmp(gpu.data() + (z * texture_blocks(level.height, block) + y) * level.pitch, expected, level.pitch));
         }
      }
      D3D10DDI_HSHADERRESOURCEVIEW srgb{}; f.legacy.begin();
      if (color_srgb_format(format.format) == DXGI_FORMAT_UNKNOWN) {
         CHECK(texture_view(src, true, &srgb) == D3DERR_NOTAVAILABLE && !src->srgbReady);
      } else {
         CHECK(texture_view(src, true, &srgb) == S_OK && src->srgbReady);
         CHECK(reinterpret_cast<View *>(srgb.pDrvPrivate)->format == color_srgb_format(format.format));
      }
      D3DDDIARG_LOCK lock{}; lock.hResource = src; lock.SubResourceIndex = count - 1;
      lock.Flags.WriteOnly = 1; CHECK(t.pfnLock(device, &lock) == S_OK && lock.Pitch == src->texture[count - 1].pitch);
      std::memset(lock.pSurfData, 0x3c, bytes);
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource = src; unlock.SubResourceIndex = count - 1;
      CHECK(t.pfnUnlock(device, &unlock) == S_OK);
      const auto &last = f.io.images.at(R(src->resource()))[count - 1];
      for (UINT i = 0; i < bytes; ++i) CHECK(last[i] == 0x3c);
      if (dim == 2) continue;
      desc.hResource = nullptr; CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
      auto *dst = static_cast<Surface *>(desc.hResource);
      D3DDDIARG_BLT copy{}; copy.hSrcResource = src; copy.hDstResource = dst;
      copy.SrcSubResourceIndex = copy.DstSubResourceIndex = count - 1;
      copy.SrcRect = copy.DstRect = src->bounds(count - 1);
      CHECK(t.pfnBlt(device, &copy) == S_OK && !dst->texture[count - 1].cpuCurrent);
      lock.hResource = dst; lock.Flags.WriteOnly = 0; lock.Flags.ReadOnly = 1;
      CHECK(t.pfnLock(device, &lock) == S_OK);
      CHECK(!std::memcmp(lock.pSurfData, last.data(), last.size()));
      unlock.hResource = dst; CHECK(t.pfnUnlock(device, &unlock) == S_OK);
      desc.Flags.RenderTarget = 1; desc.hResource = nullptr;
      if (!format.target || format.format == DXGI_FORMAT_A8_UNORM) {
         CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !desc.hResource);
      } else {
         CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
         auto *target = static_cast<Surface *>(desc.hResource);
         const D3DDDIARG_SETRENDERTARGET bind{0,target,count - 1};
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
         CHECK(bool(f.device.rtv[0]->formatFlags & FMT_ALPHA_ONE) == target->alphaOne());
      }
   }
}

void native_compressed_updates()
{
   for (D3DDDIFORMAT format : {D3DDDIFMT_DXT1, D3DDDIFMT_DXT5}) {
      NativeFixture f; auto &t = f.table; HANDLE device = &f.legacy;
      const UINT bytes = format == D3DDDIFMT_DXT1 ? 8 : 16;
      std::array<D3DDDI_SURFACEINFO,4> info{}; std::array<std::vector<BYTE>,4> source{}, zeros{};
      for (UINT mip = 0; mip < 4; ++mip) {
         const UINT w = std::max(1u,12u >> mip), h = std::max(1u,8u >> mip), pitch = ((w + 3) / 4 + 1) * bytes;
         source[mip].assign(pitch * ((h + 3) / 4), BYTE(0x30 + mip)); zeros[mip].assign(source[mip].size(), 0);
         info[mip] = {w,h,1,source[mip].data(),pitch,0};
      }
      D3DDDIARG_CREATERESOURCE2 desc{}; desc.Format = format; desc.Pool = D3DDDIPOOL_SYSTEMMEM;
      desc.Flags.Texture = 1; desc.SurfCount = desc.MipLevels = 4; desc.pSurfList = info.data();
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK); auto *src = static_cast<Surface *>(desc.hResource);
      for (UINT i = 0; i < 4; ++i) info[i].pSysMem = zeros[i].data();
      desc.Pool = D3DDDIPOOL_VIDEOMEMORY; desc.hResource = nullptr;
      f.adapter.vk.caps.textureCompressionBC = false;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !desc.hResource);
      f.adapter.vk.caps.textureCompressionBC = true;
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK); auto *dst = static_cast<Surface *>(desc.hResource);
      D3DDDIARG_TEXBLT1 copy{}; copy.hSrcResource = src; copy.hDstResource = dst;
      copy.SrcRect = {4,0,12,8}; copy.DstPoint = {4,0};
      CHECK(t.pfnTexBlt1(device, &copy) == S_OK && f.io.imageUpdateBoxes.size() == 4);
      const auto &gpu = f.io.images.at(R(dst->resource()));
      for (UINT mip = 0; mip < 4; ++mip) {
         CHECK(f.io.imageUpdateBoxes[mip].left == (mip ? 0 : 4));
         CHECK(f.io.imageUpdateBoxes[mip].right == LONG(std::max(1u,12u >> mip)));
         for (UINT i = 0; i < gpu[mip].size(); ++i) {
            const BYTE expected = !mip && (i / bytes) % 3 == 0 ? 0 : BYTE(0x30 + mip);
            CHECK(gpu[mip][i] == expected);
         }
      }
      D3DDDIARG_LOCK lock{}; lock.hResource = dst; lock.Flags.WriteOnly = lock.Flags.AreaValid = 1;
      lock.Area = {1,0,4,4}; CHECK(t.pfnLock(device, &lock) == E_INVALIDARG && !lock.pSurfData);
      lock.Area = {4,4,8,8}; CHECK(t.pfnLock(device, &lock) == S_OK && lock.Pitch == 3 * bytes);
      std::memset(lock.pSurfData, 0x5c, bytes);
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource = dst; CHECK(t.pfnUnlock(device, &unlock) == S_OK);
      for (UINT i = 0; i < bytes; ++i) CHECK(gpu[0][4 * bytes + i] == 0x5c);
      D3DDDIARG_UPDATESUBRESOURCEUP up{}; up.hResource = dst; up.Flags.BoxValid = 1;
      up.DstBox = {1,0,4,4,0,1}; up.RowPitch = bytes; up.pSysMemUP = source[0].data();
      const UINT uploads = f.io.textureUploads;
      CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_INVALIDARG && f.io.textureUploads == uploads);
      copy.DstPoint = {0,0};
      CHECK(t.pfnTexBlt1(device, &copy) == D3DERR_NOTAVAILABLE && f.io.textureUploads == uploads);
   }
}

void native_render_target_textures()
{
   for (bool cube : {false, true}) {
      NativeFixture f; auto &t = f.table; HANDLE device = &f.legacy;
      std::vector<D3DDDI_SURFACEINFO> info(cube ? 24 : 4);
      for (UINT i = 0; i < info.size(); ++i) { info[i].Width = info[i].Height = 8u >> (i % 4); }
      D3DDDIARG_CREATERESOURCE2 desc{};
      desc.Format = D3DDDIFMT_A8R8G8B8; desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
      desc.Flags.Texture = desc.Flags.RenderTarget = 1; desc.Flags.CubeMap = cube;
      desc.SurfCount = UINT(info.size()); desc.MipLevels = 4; desc.pSurfList = info.data();
      auto make = [&]() {
         desc.hResource = nullptr; CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
         return static_cast<Surface *>(desc.hResource);
      };
      f.io.failImageCreate = true;
      CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && !desc.hResource);
      auto *target = make();
      CHECK(target->target && !target->lockable && !target->texture[0].bytes && !target->needsTextureUpload);
      desc.Pool = D3DDDIPOOL_SYSTEMMEM;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE);
      desc.Pool = D3DDDIPOOL_VIDEOMEMORY; desc.Flags.Dynamic = 1;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE); desc.Flags.Dynamic = 0;
      desc.Flags.RenderTarget = 0; desc.Pool = D3DDDIPOOL_SYSTEMMEM;
      auto *readback = make(); desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
      auto *sampled = make();
      D3DDDIARG_SETRENDERTARGET bind{0, target, 0};
      f.io.failViewCreate = true;
      CHECK(t.pfnSetRenderTarget(device, &bind) == E_OUTOFMEMORY && !target->texture[0].colorView && f.legacy.targets[0] == &f.target);
      for (UINT sub = 0; sub < target->subresources(); ++sub) {
         bind.SubResourceIndex = sub;
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
         CHECK(f.legacy.targets[0] == target && f.legacy.targetSubresources[0] == sub);
         const auto *v = f.device.rtv[0];
         CHECK(v && v->type == ViewType::RTV && v != reinterpret_cast<View *>(target->view));
         CHECK(v->info.subresourceRange.baseMipLevel == sub % 4 && v->info.subresourceRange.baseArrayLayer == sub / 4);
         const UINT views = f.io.targetViews;
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK && views == f.io.targetViews);
         D3DDDIARG_LOCK locked{}; locked.hResource = target; locked.SubResourceIndex = sub;
         CHECK(t.pfnLock(device, &locked) == D3DERR_INVALIDCALL && !locked.pSurfData);
         D3DDDIARG_CLEAR clear{}; clear.Flags = D3DCLEAR_TARGET | 8; clear.FillColor = 0xff123400u + sub;
         CHECK(t.pfnClear(device, &clear, 0, nullptr) == S_OK);
         const auto &bytes = f.io.images.at(R(target->resource()))[sub];
         for (size_t i = 0; i < bytes.size(); i += 4) {
            UINT pixel = 0; std::memcpy(&pixel, bytes.data() + i, 4); CHECK(pixel == clear.FillColor);
         }
         D3DDDIARG_BLT copy{}; copy.hSrcResource = target; copy.hDstResource = readback;
         copy.SrcSubResourceIndex = copy.DstSubResourceIndex = sub;
         copy.SrcRect = copy.DstRect = target->bounds(sub);
         CHECK(t.pfnBlt(device, &copy) == S_OK);
         CHECK(!std::memcmp(readback->texture[sub].bytes, bytes.data(), bytes.size()));
         copy.hDstResource = sampled;
         CHECK(t.pfnBlt(device, &copy) == S_OK && !sampled->texture[sub].cpuCurrent);
         locked.hResource = sampled; locked.Flags.ReadOnly = locked.Flags.DoNotWait = 1;
         f.io.failReadMap = true;
         CHECK(t.pfnLock(device, &locked) == D3DERR_WASSTILLDRAWING && !sampled->texture[sub].locked && !sampled->texture[sub].cpuCurrent);
         CHECK(t.pfnLock(device, &locked) == S_OK && sampled->texture[sub].cpuCurrent);
         CHECK(!std::memcmp(locked.pSurfData, bytes.data(), bytes.size()));
         D3DDDIARG_UNLOCK unlock{}; unlock.hResource = sampled; unlock.SubResourceIndex = sub;
         CHECK(t.pfnUnlock(device, &unlock) == S_OK);
         const UINT maps = f.io.readMaps;
         CHECK(t.pfnLock(device, &locked) == S_OK && f.io.readMaps == maps);
         CHECK(t.pfnUnlock(device, &unlock) == S_OK);
      }
      bind.SubResourceIndex = target->subresources();
      CHECK(t.pfnSetRenderTarget(device, &bind) == E_INVALIDARG);
      bind.SubResourceIndex = 2; CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
      D3DDDIARG_VIEWPORTINFO viewport{0, 0, 3, 2};
      CHECK(t.pfnSetViewport(device, &viewport) == D3DERR_INVALIDCALL);
      viewport.Width = 2; CHECK(t.pfnSetViewport(device, &viewport) == S_OK);
      bind.RenderTargetIndex = 1;
      CHECK(t.pfnSetRenderTarget(device, &bind) == D3DERR_INVALIDCALL);
      if (cube) {
         bind.SubResourceIndex = 6;
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK && f.legacy.targetSubresources[1] == 6);
      }
      // Per-level UP and SYSTEMMEM uploads retain the other rendered levels.
      const UINT marker = 0xffabcdef;
      D3DDDIARG_UPDATESUBRESOURCEUP up{}; up.hResource = target; up.SubResourceIndex = 3;
      up.pSysMemUP = &marker; up.RowPitch = 4;
      CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK);
      CHECK(!std::memcmp(f.io.images.at(R(target->resource()))[3].data(), &marker, 4));
      D3DDDIARG_BLT copy{}; copy.hSrcResource = readback; copy.hDstResource = target;
      copy.SrcSubResourceIndex = copy.DstSubResourceIndex = 3; copy.SrcRect = copy.DstRect = {0, 0, 1, 1};
      CHECK(t.pfnBlt(device, &copy) == S_OK && !std::memcmp(f.io.images.at(R(target->resource()))[3].data(), readback->texture[3].bytes, 4));
      // Overlap retains the common copy semantics, and a failed copy does not invalidate
      // the destination's still-current mirror or report success.
      auto &bytes = f.io.images.at(R(target->resource()))[0];
      for (UINT i = 0; i < 64; ++i) std::memcpy(bytes.data() + i * 4, &i, 4);
      const auto before = bytes;
      copy.hSrcResource = copy.hDstResource = target; copy.SrcSubResourceIndex = copy.DstSubResourceIndex = 0;
      copy.SrcRect = {0, 0, 7, 8}; copy.DstRect = {1, 0, 8, 8};
      CHECK(t.pfnBlt(device, &copy) == S_OK);
      for (UINT y = 0; y < 8; ++y) CHECK(!std::memcmp(bytes.data() + (y * 8 + 1) * 4, before.data() + y * 32, 28));
      copy.hDstResource = sampled; copy.SrcRect = copy.DstRect = {0, 0, 8, 8};
      f.io.failCopy = true;
      CHECK(t.pfnBlt(device, &copy) == E_OUTOFMEMORY && sampled->texture[0].cpuCurrent);
      CHECK(t.pfnBlt(device, &copy) == S_OK && !sampled->texture[0].cpuCurrent);
      // Partial UP after GPU writes must not turn an incomplete CPU mirror valid.
      up.hResource = sampled; up.SubResourceIndex = 0; up.Flags.BoxValid = 1; up.DstBox = {0, 0, 1, 1, 0, 1};
      CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK && !sampled->texture[0].cpuCurrent);
      D3DDDIARG_LOCK lock{}; lock.hResource = sampled; lock.Flags.WriteOnly = lock.Flags.AreaValid = 1; lock.Area = {7, 7, 8, 8};
      CHECK(t.pfnLock(device, &lock) == S_OK && sampled->texture[0].cpuCurrent);
      CHECK(!std::memcmp(sampled->texture[0].bytes, &marker, 4));
      std::memcpy(lock.pSurfData, &marker, 4);
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource = sampled;
      f.io.failTextureUpload = true;
      CHECK(t.pfnUnlock(device, &unlock) == E_OUTOFMEMORY && sampled->needsTextureUpload);
      f.legacy.begin(); CHECK(prepare_texture(sampled) == S_OK && !sampled->needsTextureUpload);
      D3DDDIARG_TEXBLT1 tex{}; tex.hSrcResource = target; tex.hDstResource = sampled; tex.SrcRect = {0, 0, 8, 8};
      CHECK(t.pfnTexBlt1(device, &tex) == S_OK);
      for (UINT i = 0; i < 4; ++i) CHECK(!sampled->texture[i].cpuCurrent &&
         f.io.images.at(R(sampled->resource()))[i] == f.io.images.at(R(target->resource()))[i]);
      CHECK(t.pfnSetTexture(device, 0, target) == S_OK);
      // Exercise actual shader preparation, active feedback rejection and warm
      // sampling after switching the attachment to a different GPU-only texture.
      const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
         0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xe00f0000, 0xa0e40000, 0xffff};
      const UINT ps[]{0xffff0200, 0x0200001f, 0x80000000, 0xb00f0000,
         0x0200001f, cube ? 0x98000000u : 0x90000000u, 0xa00f0800,
         0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800, 0x02000001, 0x800f0800, 0x80e40000, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC vertex{sizeof(vs)}; D3DDDIARG_CREATEPIXELSHADER pixel{sizeof(ps)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &vertex, vs) == S_OK && t.pfnCreatePixelShader(device, &pixel, ps) == S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device, vertex.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, pixel.ShaderHandle) == S_OK);
      const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      f.io.expected = {-1,-1,.5f,-1,3,.5f,3,-1,.5f}; const D3DDDIARG_SETSTREAMSOURCEUM stream{0,12};
      CHECK(t.pfnSetStreamSourceUm(device, &stream, f.io.expected.data()) == S_OK);
      bind = {1, nullptr, 0}; CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
      bind = {0, target, 0}; CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
      D3DDDIARG_DRAWPRIMITIVE draw{}; draw.PrimitiveType = D3DPT_TRIANGLELIST; draw.PrimitiveCount = 1;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && !f.io.draws);
      desc.Flags.RenderTarget = 1; auto *output = make();
      bind.hRenderTarget = output; CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
      const UINT uploads = f.io.textureUploads, compiled = creates, maps = f.io.cbMapAttempts, views = f.io.viewCreates;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.textureUploads == uploads &&
         creates == compiled && f.io.cbMapAttempts == maps && f.io.viewCreates == views);
      CHECK(t.pfnDestroyResource(device, output) == S_OK);
      CHECK(t.pfnDestroyResource(device, target) == S_OK && !f.legacy.targets[0] && !f.legacy.targets[1] && !f.legacy.sampled[0]);
      CHECK(!f.legacy.targetSubresources[0] && !f.legacy.targetSubresources[1]);
   }
}

void native_mrt_outputs()
{
   NativeFixture f;auto &t=f.table;HANDLE device=&f.legacy;
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC vertex{sizeof(vs)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&vertex,vs)==S_OK && t.pfnSetVertexShaderFunc(device,vertex.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,&element)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   f.io.expected={-1,-1,.5f,-1,3,.5f,3,-1,.5f};const D3DDDIARG_SETSTREAMSOURCEUM stream{0,12};
   CHECK(t.pfnSetStreamSourceUm(device,&stream,f.io.expected.data())==S_OK);
   Surface targets[3]{};
   for(UINT i=0;i<3;++i) {
      targets[i].owner=&f.legacy;targets[i].target=true;targets[i].width=96;targets[i].height=64;
      targets[i].format=DXGI_FORMAT_B8G8R8A8_UNORM;f.legacy.targets[i+1]=&targets[i];
   }
   D3DDDIARG_DRAWPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
   for(UINT version:{0xffff0200u,0xffff0300u}) for(UINT mask:{1u,2u,3u,4u,7u,8u,15u}) {
      std::vector<UINT> ps{version};
      for(UINT i=0;i<4;++i) if(mask&(1u<<i)) ps.insert(ps.end(),{0x02000001,0x800f0800|i,0xa0e40000|i});
      ps.push_back(0xffff);D3DDDIARG_CREATEPIXELSHADER pixel{UINT(ps.size()*4)};
      if(version==0xffff0200u && (mask&(mask+1u))) {
         CHECK(t.pfnCreatePixelShader(device,&pixel,ps.data())==E_INVALIDARG && !pixel.ShaderHandle);
         continue;
      }
      CHECK(t.pfnCreatePixelShader(device,&pixel,ps.data())==S_OK && t.pfnSetPixelShader(device,pixel.ShaderHandle)==S_OK);
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK);
      CHECK(f.device.stage[STAGE_PS].shader && f.device.stage[STAGE_PS].shader->outputRegisters==mask);
      const UINT compiled=creates,maps=f.io.cbMapAttempts,draws=f.io.draws;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.cbMapAttempts==maps && f.io.draws==draws+1);
   }
   const UINT invalid[]{0xffff0200,0x02000001,0x800f0804,0xa0e40000,0xffff};
   D3DDDIARG_CREATEPIXELSHADER rejected{sizeof(invalid)};
   CHECK(t.pfnCreatePixelShader(device,&rejected,invalid)==E_INVALIDARG && !rejected.ShaderHandle);
   for(UINT i=1;i<4;++i) f.legacy.targets[i]=nullptr;
}

void native_dynamic_textures()
{
   for (UINT minor : {1u, 2u, 3u, 4u}) {
      NativeFixture f;
      auto &t = f.table;
      HANDLE device = &f.legacy;
      const UINT slot = minor == 4 ? 5 : 3;
      Surface *textures[4]{}; // 2D, cube, volume, a second volume.
      for (UINT i = 0; i < 4; ++i) {
         const UINT dimension = std::min(i, 2u);
         D3DDDI_SURFACEINFO surfaces[6]{};
         D3DDDIARG_CREATERESOURCE2 create{};
         create.Format = D3DDDIFMT_A8R8G8B8;
         create.Pool = D3DDDIPOOL_VIDEOMEMORY;
         create.MipLevels = 1;
         create.SurfCount = dimension == 1 ? 6 : 1;
         create.Flags.Texture = 1;
         create.Flags.CubeMap = dimension == 1;
         create.Flags.Volume = dimension == 2;
         create.pSurfList = surfaces;
         for (UINT n = 0; n < create.SurfCount; ++n) {
            surfaces[n].Width = surfaces[n].Height = 2;
            surfaces[n].Depth = dimension == 2 ? 2 : 1;
         }
         CHECK(t.pfnCreateResource2(device, &create) == S_OK);
         textures[i] = static_cast<Surface *>(create.hResource);
      }
      const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
         0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xe00f0000 | slot, 0xa0e40000, 0xffff};
      const std::vector<UINT> ps = minor == 4 ?
         std::vector<UINT>{0xffff0104, 0x42, 0x800f0005, 0xb0e40005, 1, 0x800f0000, 0x80e40005, 0xffff} :
         std::vector<UINT>{0xffff0100 | minor, 0x42, 0xb00f0003, 1, 0x800f0000, 0xb0e40003, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{UINT(ps.size() * 4)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps.data()) == S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
      const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
      decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
      const auto vertices = f.io.expected;
      D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
      CHECK(t.pfnSetStreamSourceUm(device, &stream, vertices.data()) == S_OK);
      const FLOAT coordinates[]{0.25f, 0.5f, 0.75f, 1};
      D3DDDIARG_SETVERTEXSHADERCONST constant{0, 1};
      CHECK(t.pfnSetVertexShaderConst(device, &constant, coordinates) == S_OK);
      D3DDDIARG_DRAWPRIMITIVE draw{};
      draw.PrimitiveType = D3DPT_TRIANGLELIST;
      draw.PrimitiveCount = 1;
      const auto render = [&]() { return t.pfnDrawPrimitive(device, &draw, nullptr); };
      const auto word = [&](UINT field) {
         auto *buffer = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Sampler)];
         CHECK(buffer && f.io.memory.count(buffer));
         const auto &bytes = f.io.memory.at(buffer);
         const UINT offset = (slot * 7 + field) * 4;
         CHECK(offset + 4 <= bytes.size());
         UINT value;
         std::memcpy(&value, bytes.data() + offset, 4);
         return value;
      };
      const auto bound = [&](Surface *texture, bool srgb = false) {
         for (UINT dimension = 0; dimension < 3; ++dimension) {
            auto *view = texture && texture->textureDimension() == dimension ?
               reinterpret_cast<View *>(srgb ? texture->srgbView : texture->view) : nullptr;
            CHECK(f.device.stage[STAGE_PS].srv[shader_texture_slot(slot, dimension)] == view);
         }
         CHECK(word(0) == (texture ? shader_sampler_type(texture->textureDimension()) : 0));
         CHECK(word(3) == (texture ? 0u : 1u));
      };
      CHECK(render() == S_OK && f.io.samplerCreates == 1);
      bound(nullptr);
      const UINT compiled = creates;
      CHECK(legacy_pixel_projection(&f.legacy) == (minor <= 3));
      const UINT projectionMaps = f.io.cbMapAttempts;
      D3DDDIARG_TEXTURESTAGESTATE projection{slot,D3DDDITSS_TEXTURETRANSFORMFLAGS,D3DTTFF_PROJECTED};
      CHECK(t.pfnSetTextureStageState(device,&projection)==S_OK && f.legacy.projectedSamplers==(1u<<slot));
      CHECK(render()==S_OK && word(2)==1 && f.io.cbMapAttempts==projectionMaps+1 && creates==compiled);
      CHECK(t.pfnSetTextureStageState(device,&projection)==S_OK && render()==S_OK && f.io.cbMapAttempts==projectionMaps+1);
      projection.Value=0;CHECK(t.pfnSetTextureStageState(device,&projection)==S_OK && render()==S_OK);
      CHECK(!word(2) && !f.legacy.projectedSamplers && f.io.cbMapAttempts==projectionMaps+2 && creates==compiled);
      for (UINT i = 0; i < 4; ++i) {
         const UINT maps = f.io.cbMapAttempts;
         CHECK(t.pfnSetTexture(device, slot, textures[i]) == S_OK);
         CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)] == (i == 3 ? 0u : 1u << slot));
         CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)]);
         CHECK(render() == S_OK);
         bound(textures[i]);
         CHECK(f.io.cbMapAttempts == maps + (i == 3 ? 0 : 1));
         CHECK(creates == compiled && f.io.samplerCreates == 1);
         const UINT warm = f.io.cbMapAttempts;
         CHECK(t.pfnSetTexture(device, slot, textures[i]) == S_OK && render() == S_OK);
         CHECK(f.io.cbMapAttempts == warm && creates == compiled && f.io.samplerCreates == 1);
         D3DDDIARG_TEXTURESTAGESTATE srgb{slot, D3DDDITSS_SRGBTEXTURE, 1};
         CHECK(t.pfnSetTextureStageState(device, &srgb) == S_OK && render() == S_OK);
         bound(textures[i], true);
         srgb.Value = 0;
         CHECK(t.pfnSetTextureStageState(device, &srgb) == S_OK && render() == S_OK);
         bound(textures[i]);
         CHECK(f.io.cbMapAttempts == warm && creates == compiled && f.io.samplerCreates == 1);
      }
      CHECK(t.pfnSetTexture(device, slot, textures[1]) == S_OK);
      f.io.failConstantMap = true;
      const UINT before = f.io.draws;
      CHECK(render() == E_OUTOFMEMORY && f.io.draws == before);
      CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)]); // CPU snapshot captured, GPU dirty retained.
      CHECK(render() == S_OK);
      bound(textures[1]);
      CHECK(t.pfnDestroyResource(device, textures[1]) == S_OK);
      CHECK(render() == S_OK);
      bound(nullptr);
      CHECK(t.pfnSetTexture(device, slot, textures[1]) == D3DERR_INVALIDCALL); // Stale handle does not mutate binding.
      CHECK(render() == S_OK && creates == compiled && f.io.samplerCreates == 1);
      bound(nullptr);
      CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   }
}

void common_sampler_cube_mode()
{
   Fixture f;
   D3D10DDI_DEVICEFUNCS table{};
   state_fill_table(&table);
   static struct {
      VkSamplerCreateInfo info;
      UINT created, destroyed;
      HRESULT error;
   } observed;
   f.device.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *info,
         const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
      observed.info = *info;
      ++observed.created;
      *out = (VkSampler)(uintptr_t)1;
      return VK_SUCCESS;
   };
   f.device.vk.DestroySampler = [](VkDevice, VkSampler sampler, const VkAllocationCallbacks *) VKAPI_CALL {
      CHECK(sampler == (VkSampler)(uintptr_t)1);
      ++observed.destroyed;
   };
   f.device.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { observed.error = hr; };
   for (bool supported : {false, true}) {
      f.adapter.vk.caps.nonSeamlessCubeMap = supported;
      for (bool legacy : {false, true}) {
         observed = {};
         Sampler sampler{};
         D3D10_DDI_SAMPLER_DESC desc{};
         desc.Filter = static_cast<D3D10_DDI_FILTER>(legacy ? sampler_non_seamless_cube_bit : 0);
         desc.AddressU = desc.AddressV = desc.AddressW = D3D10_DDI_TEXTURE_ADDRESS_CLAMP;
         table.pfnCreateSampler(f.legacy.handle(), &desc, {&sampler}, {});
         if (legacy && !supported) {
            CHECK(observed.error == DXGI_ERROR_UNSUPPORTED && !observed.created && !sampler.sampler);
            continue;
         }
         CHECK(observed.error == S_OK && observed.created == 1);
         CHECK(observed.info.flags == (legacy ? VK_SAMPLER_CREATE_NON_SEAMLESS_CUBE_MAP_BIT_EXT : 0));
         CHECK(observed.info.minFilter == VK_FILTER_NEAREST && observed.info.magFilter == VK_FILTER_NEAREST &&
               observed.info.mipmapMode == VK_SAMPLER_MIPMAP_MODE_NEAREST);
         CHECK(observed.info.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
         table.pfnDestroySampler(f.legacy.handle(), {&sampler});
         retire(&f.device, true);
         CHECK(observed.destroyed == 1);
      }
   }
}

void native_sampler_states()
{
   // Both alpha families and all image dimensions share sampler semantics but
   // need different linear/sRGB views. These controls still require Windows.
   for (UINT kind = 0; kind < 6; ++kind) {
      NativeFixture f;
      auto &t = f.table;
      HANDLE device = &f.legacy;
      const UINT dimension = kind % 3;
      std::array<D3DDDI_SURFACEINFO, 12> info{};
      D3DDDIARG_CREATERESOURCE2 create{};
      create.Format = kind < 3 ? D3DDDIFMT_A8R8G8B8 : D3DDDIFMT_X8R8G8B8;
      create.Pool = D3DDDIPOOL_VIDEOMEMORY;
      create.MipLevels = 2;
      create.SurfCount = dimension == 1 ? 12 : 2;
      create.Flags.Texture = 1;
      create.Flags.CubeMap = dimension == 1;
      create.Flags.Volume = dimension == 2;
      create.pSurfList = info.data();
      for (UINT sub = 0; sub < create.SurfCount; ++sub) {
         info[sub].Width = info[sub].Height = 4 >> (sub % 2);
         info[sub].Depth = dimension == 2 ? info[sub].Width : 0;
      }
      CHECK(t.pfnCreateResource2(device, &create) == S_OK);
      auto *texture = static_cast<Surface *>(create.hResource);
      if (dimension == 1) {
         f.adapter.vk.caps.nonSeamlessCubeMap = false;
         CHECK(t.pfnSetTexture(device, 15, texture) == D3DERR_NOTAVAILABLE && !f.legacy.sampled[15]);
         CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)]);
         CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER3, texture) == D3DERR_NOTAVAILABLE &&
               !f.legacy.sampled[pixel_sampler_count + 3]);
         CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)]);
         f.adapter.vk.caps.nonSeamlessCubeMap = true;
      }
      auto *linear = reinterpret_cast<View *>(texture->view);
      CHECK(!texture->srgbReady && f.io.imageCreates == 1 && f.io.viewCreates == 1);
      CHECK(linear->format == texture->format && (format_info(R(texture->resource())->format)->flags & FMT_TYPELESS));
      const UINT type = dimension == 0 ? 0x90000000 : dimension == 1 ? 0x98000000 : 0xa0000000;
      UINT vs[]{0xfffe0300,
         0x0200001f, 0x80000000, 0x900f0000,
         0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
         0x0200001f, type, 0xa00f0803,
         0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
         0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff};
      UINT ps[]{0xffff0300,
         0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, type, 0xa00f080f,
         0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
         0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
      const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
      decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
      const auto vertices = f.io.expected;
      D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
      CHECK(t.pfnSetStreamSourceUm(device, &stream, vertices.data()) == S_OK);
      const FLOAT coordinates[]{0.25f, 0.5f, 0.75f, 0}, tint[]{0.5f, 0.25f, 0.75f, 1};
      D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
      D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
      CHECK(t.pfnSetVertexShaderConst(device, &vc, coordinates) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
      CHECK(t.pfnSetTexture(device, 15, texture) == S_OK && t.pfnSetTexture(device, 20, texture) == S_OK);
      D3DDDIARG_DRAWPRIMITIVE draw{};
      draw.PrimitiveType = D3DPT_TRIANGLELIST;
      draw.PrimitiveCount = 1;
      const auto render = [&]() { return t.pfnDrawPrimitive(device, &draw, nullptr); };
      const auto set = [&](D3DDDITEXTURESTAGESTATETYPE id, UINT value, UINT slot = 15) {
         const D3DDDIARG_TEXTURESTAGESTATE state{slot, id, value};
         return t.pfnSetTextureStageState(device, &state);
      };
      const auto bits = [](float value) { UINT result; std::memcpy(&result, &value, sizeof(result)); return result; };
      const auto sampler = [&](Stage stage, UINT slot) -> const D3D10_DDI_SAMPLER_DESC & {
         return f.io.samplerDescriptions.at(f.device.stage[stage].sampler[slot]);
      };
      CHECK(render() == S_OK && f.io.samplerCreates == 1);
      CHECK((UINT(sampler(STAGE_PS, 15).Filter) & sampler_non_seamless_cube_bit) &&
            (UINT(sampler(STAGE_VS, 3).Filter) & sampler_non_seamless_cube_bit));
      const UINT compiled = creates, maps = f.io.cbMapAttempts, uploads = f.io.textureUploads;
      auto *vsSampler = f.device.stage[STAGE_VS].sampler[3];
      const VkSampler vsHandle = vsSampler->sampler;
      const UINT psSlot = shader_texture_slot(15, dimension), vsSlot = shader_texture_slot(3, dimension);
      CHECK(f.device.stage[STAGE_PS].srv[psSlot] == linear && f.device.stage[STAGE_VS].srv[vsSlot] == linear);
      CHECK(set(D3DDDITSS_MAXANISOTROPY, 8) == S_OK && set(D3DDDITSS_BORDERCOLOR, 0x80402010) == S_OK);
      CHECK(render() == S_OK && f.io.samplerCreates == 1 && !f.io.samplerDestroys); // Stored but inactive.
      CHECK(set(D3DDDITSS_MAXMIPLEVEL, 3) == S_OK && render() == S_OK && f.io.samplerCreates == 1);
      CHECK(sampler(STAGE_PS, 15).MinLOD == 0 && sampler(STAGE_PS, 15).MaxLOD == 0);
      CHECK(set(D3DDDITSS_MAXMIPLEVEL, 1) == S_OK && render() == S_OK && f.io.samplerCreates == 1);
      CHECK(sampler(STAGE_PS, 15).MinLOD == 0 && sampler(STAGE_PS, 15).MaxLOD == 0);
      CHECK(set(D3DDDITSS_ADDRESSU, D3DTADDRESS_MIRROR) == S_OK && set(D3DDDITSS_ADDRESSV, D3DTADDRESS_BORDER) == S_OK);
      CHECK(set(D3DDDITSS_ADDRESSW, D3DTADDRESS_MIRRORONCE) == S_OK && set(D3DDDITSS_MINFILTER, D3DTEXF_ANISOTROPIC) == S_OK);
      CHECK(set(D3DDDITSS_MIPFILTER, D3DTEXF_POINT) == S_OK && set(D3DDDITSS_MIPMAPLODBIAS, bits(-2.5f)) == S_OK);
      CHECK(set(D3DDDITSS_MAXMIPLEVEL, 1) == S_OK && render() == S_OK);
      const auto &a = sampler(STAGE_PS, 15);
      const auto decoded = sampler_filter(UINT(a.Filter));
      CHECK(a.AddressU == D3D10_DDI_TEXTURE_ADDRESS_MIRROR && a.AddressV == D3D10_DDI_TEXTURE_ADDRESS_BORDER && a.AddressW == D3D10_DDI_TEXTURE_ADDRESS_MIRRORONCE);
      CHECK(decoded.anisotropic && decoded.minLinear && !decoded.magLinear && !decoded.mipLinear && !decoded.comparison);
      // MinGW's public D3D10 macro is an unsuffixed double literal; the DDI
      // field and the WDK constant are FLOAT. Compare after the API conversion.
      const bool expectedLod = a.MaxAnisotropy == 8 && a.MipLODBias == -2.5f && a.MinLOD == 1 && a.MaxLOD == FLOAT(D3D10_FLOAT32_MAX);
      if (!expectedLod)
         std::fprintf(stderr, "sampler kind=%u aniso=%u bias=%a min=%a max=%a expectedMax=%a\n",
            kind, a.MaxAnisotropy, double(a.MipLODBias), double(a.MinLOD), double(a.MaxLOD), double(FLOAT(D3D10_FLOAT32_MAX)));
      CHECK(expectedLod);
      CHECK(a.BorderColor[0] == 64.f / 255 && a.BorderColor[1] == 32.f / 255 && a.BorderColor[2] == 16.f / 255 && a.BorderColor[3] == 128.f / 255);
      CHECK(f.device.stage[STAGE_VS].sampler[3] == vsSampler && vsSampler->sampler == vsHandle);
      CHECK(UINT(sampler(STAGE_VS, 3).Filter) == sampler_non_seamless_cube_bit && sampler(STAGE_VS, 3).MaxAnisotropy == 1);
      CHECK(set(D3DDDITSS_MINFILTER, D3DTEXF_POINT) == S_OK && set(D3DDDITSS_MAGFILTER, D3DTEXF_ANISOTROPIC) == S_OK);
      CHECK(set(D3DDDITSS_MIPFILTER, D3DTEXF_LINEAR) == S_OK && render() == S_OK);
      const auto mag = sampler_filter(UINT(sampler(STAGE_PS, 15).Filter));
      CHECK(mag.anisotropic && !mag.minLinear && mag.magLinear && mag.mipLinear);
      for (UINT mode = D3DTADDRESS_WRAP; mode <= D3DTADDRESS_MIRRORONCE; ++mode) {
         CHECK(set(D3DDDITSS_ADDRESSU, mode) == S_OK && set(D3DDDITSS_ADDRESSV, mode) == S_OK && set(D3DDDITSS_ADDRESSW, mode) == S_OK);
         CHECK(render() == S_OK);
         const auto &d = sampler(STAGE_PS, 15);
         CHECK(UINT(d.AddressU) == mode && UINT(d.AddressV) == mode && UINT(d.AddressW) == mode);
         CHECK(d.BorderColor[0] == (mode == D3DTADDRESS_BORDER ? 64.f / 255 : 0));
      }
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(20.f)) == S_OK && render() == S_OK && sampler(STAGE_PS, 15).MipLODBias == 16);
      const UINT clamped = f.io.samplerCreates;
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(30.f)) == S_OK && render() == S_OK && f.io.samplerCreates == clamped);
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(-20.f)) == S_OK && render() == S_OK && sampler(STAGE_PS, 15).MipLODBias == -16);
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(-0.f)) == S_OK && render() == S_OK);
      const UINT zero = f.io.samplerCreates;
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(0.f)) == S_OK && render() == S_OK && f.io.samplerCreates == zero);
      for (auto id : {D3DDDITSS_ADDRESSU, D3DDDITSS_ADDRESSV, D3DDDITSS_ADDRESSW})
         CHECK(set(id, 0) == E_INVALIDARG && set(id, 6) == E_INVALIDARG);
      CHECK(set(D3DDDITSS_MAXANISOTROPY, 0) == E_INVALIDARG && set(D3DDDITSS_MAXANISOTROPY, 17) == E_INVALIDARG);
      for (UINT value : {0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u}) CHECK(set(D3DDDITSS_MIPMAPLODBIAS, value) == E_INVALIDARG);
      CHECK(set(D3DDDITSS_MIPFILTER, D3DTEXF_ANISOTROPIC) == D3DERR_NOTAVAILABLE && set(D3DDDITSS_MAGFILTER, D3DTEXF_NONE) == D3DERR_NOTAVAILABLE);
      for (auto id : {D3DDDITSS_BUMPENVMAT00, D3DDDITSS_BUMPENVMAT01, D3DDDITSS_BUMPENVMAT10, D3DDDITSS_BUMPENVMAT11,
                      D3DDDITSS_BUMPENVLSCALE, D3DDDITSS_BUMPENVLOFFSET, D3DDDITSS_CONSTANT, D3DDDITSS_ELEMENTINDEX, D3DDDITSS_DMAPOFFSET})
         CHECK(set(id, 0x80402010) == D3DERR_NOTAVAILABLE);
      CHECK(render() == S_OK && f.io.samplerCreates == zero); // Invalid state did not mutate the effective descriptor.

      const UINT beforeFailure = f.io.draws;
      CHECK(set(D3DDDITSS_MAXMIPLEVEL, 0) == S_OK);
      f.io.failSamplerCreate = true;
      CHECK(render() == E_OUTOFMEMORY && f.io.draws == beforeFailure && !f.device.stage[STAGE_PS].sampler[15]);
      CHECK(render() == S_OK && sampler(STAGE_PS, 15).MinLOD == 0);
      const UINT ready = f.io.samplerCreates;
      f.io.failViewCreate = true;
      CHECK(set(D3DDDITSS_SRGBTEXTURE, 1) == S_OK && render() == E_OUTOFMEMORY);
      CHECK(!texture->srgbReady && f.io.viewCreates == 1 && f.io.samplerCreates == ready);
      CHECK(render() == S_OK && texture->srgbReady && f.io.viewCreates == 2);
      auto *srgb = reinterpret_cast<View *>(texture->srgbView);
      const DXGI_FORMAT expectedSrgb = kind < 3 ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
      CHECK(srgb->format == expectedSrgb && srgb->res == linear->res && f.io.imageViews.at(srgb) == UINT(R(texture->resource())->dim));
      CHECK(f.device.stage[STAGE_PS].srv[psSlot] == srgb && f.device.stage[STAGE_VS].srv[vsSlot] == linear);
      VkFormat format;
      VkImageAspectFlags aspect;
      VkComponentMapping swizzle;
      CHECK(view_vk_format(&f.device, R(texture->resource())->format, R(texture->resource())->bind, expectedSrgb, &format, &aspect, &swizzle));
      CHECK(format == VK_FORMAT_B8G8R8A8_SRGB && swizzle.a == (kind < 3 ? VK_COMPONENT_SWIZZLE_IDENTITY : VK_COMPONENT_SWIZZLE_ONE));
      CHECK(set(D3DDDITSS_SRGBTEXTURE, 7, D3DVERTEXTEXTURESAMPLER3) == S_OK && set(D3DDDITSS_SRGBTEXTURE, 0) == S_OK && render() == S_OK);
      CHECK(f.device.stage[STAGE_PS].srv[psSlot] == linear && f.device.stage[STAGE_VS].srv[vsSlot] == srgb);
      CHECK(set(D3DDDITSS_ADDRESSU, D3DTADDRESS_BORDER, D3DVERTEXTEXTURESAMPLER3) == S_OK && render() == S_OK);
      CHECK(sampler(STAGE_VS, 3).AddressU == D3D10_DDI_TEXTURE_ADDRESS_BORDER && sampler(STAGE_PS, 15).AddressU == D3D10_DDI_TEXTURE_ADDRESS_MIRRORONCE);
      const UINT warm = f.io.samplerCreates;
      CHECK(render() == S_OK && f.io.viewCreates == 2 && f.io.samplerCreates == warm && warm == ready + 1);
      CHECK(creates == compiled && f.io.cbMapAttempts == maps && f.io.textureUploads == uploads);
      CHECK(set(D3DDDITSS_SRGBTEXTURE, 1) == S_OK && t.pfnSetTexture(device, 15, nullptr) == S_OK && render() == S_OK);
      CHECK(!f.device.stage[STAGE_PS].srv[psSlot] && f.device.stage[STAGE_VS].srv[vsSlot] == srgb && f.io.viewCreates == 2);
      CHECK(t.pfnSetTexture(device, 15, texture) == S_OK && render() == S_OK && f.device.stage[STAGE_PS].srv[psSlot] == srgb);
      if (kind == 0) {
         // Distinct border colors fill the cache. Eviction must preserve the
         // other stage's live immutable sampler, and the current key on repeat.
         Sampler *held = f.device.stage[STAGE_VS].sampler[3];
         CHECK(set(D3DDDITSS_ADDRESSU, D3DTADDRESS_BORDER) == S_OK);
         for (UINT i = 0; i < 160; ++i) {
            CHECK(set(D3DDDITSS_BORDERCOLOR, 0xff000000u | i) == S_OK && render() == S_OK);
            CHECK(sampler(STAGE_PS, 15).BorderColor[2] == float(i) / 255);
            CHECK(f.io.samplerDescriptions.size() <= 128 && f.device.stage[STAGE_VS].sampler[3] == held);
         }
         const UINT count = f.io.samplerCreates;
         CHECK(f.io.samplerDestroys && render() == S_OK && f.io.samplerCreates == count);
      }
      CHECK(t.pfnDestroyResource(device, texture) == S_OK && f.io.imageViews.empty() && f.io.images.empty());
      CHECK(f.io.viewDestroys == 2 && f.io.imageDestroys == 1 && !f.legacy.sampled[15] && !f.legacy.sampled[19]);
      CHECK(!f.device.stage[STAGE_PS].srv[psSlot] && !f.device.stage[STAGE_VS].srv[vsSlot] && render() == S_OK);
      CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   }
}

void native_sampler_slots()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0x90000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff};
   const UINT ps[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x90000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   const UINT multi[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000,
      0x0200001f, 0x90000000, 0xa00f0800, 0x0200001f, 0x90000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800,
      0x03000042, 0x800f0001, 0x90e40000, 0xa0e4080f,
      0x03000002, 0x800f0800, 0x80e40000, 0x80e40001, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)}, m{sizeof(multi)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK);
   CHECK(t.pfnCreatePixelShader(device, &p, ps) == S_OK && t.pfnCreatePixelShader(device, &m, multi) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto source = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, source.data()) == S_OK);
   const FLOAT uv[]{0.25f, 0.75f, 0, 0}, tint[]{0.5f, 0.25f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, uv) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
   auto &first = native_texture(f);
   auto &second = native_texture(f);
   auto *firstView = reinterpret_cast<View *>(first.view);
   auto *secondView = reinterpret_cast<View *>(second.view);
   const auto ddiStage = [](UINT i) { return i < pixel_sampler_count ? i : ddi_vertex_sampler_first + i - pixel_sampler_count; };
   for (UINT i = 0; i < legacy_sampler_count; ++i) CHECK(t.pfnSetTexture(device, ddiStage(i), &first) == S_OK);
   for (UINT i = 0; i < vertex_sampler_count; ++i)
      CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER0 + i, &first) == S_OK && f.legacy.sampled[pixel_sampler_count + i] == &first);
   CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)] == 0xf);
   CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)] == 0xffff);
   CHECK(t.pfnSetTexture(device, 21, &first) == E_INVALIDARG && t.pfnSetTexture(device, UINT_MAX, nullptr) == E_INVALIDARG);
   CHECK(t.pfnSetTexture(device, 16, &first) == D3DERR_NOTAVAILABLE && t.pfnSetTexture(device, 16, nullptr) == S_OK);
   CHECK(t.pfnSetTexture(device, D3DDMAPSAMPLER, &first) == D3DERR_NOTAVAILABLE);
   CHECK(t.pfnSetTexture(device, D3DDMAPSAMPLER, nullptr) == S_OK);
   D3DDDIARG_TEXTURESTAGESTATE mag{ddi_vertex_sampler_first + 3, D3DDDITSS_MAGFILTER, D3DTEXF_LINEAR};
   D3DDDIARG_TEXTURESTAGESTATE address{D3DVERTEXTEXTURESAMPLER3, D3DDDITSS_ADDRESSU, D3DTADDRESS_CLAMP};
   CHECK(t.pfnSetTextureStageState(device, &mag) == S_OK && t.pfnSetTextureStageState(device, &address) == S_OK);
   first.needsTextureUpload = true;
   first.texture[0].pendingUpload = {0, 0, 2, 2};
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.textureUploads == 1 && f.io.samplerCreates == 2); // Shared image uploads once; unused bindings allocate nothing.
   CHECK(f.device.stage[STAGE_VS].srv[9] == firstView && f.device.stage[STAGE_PS].srv[45] == firstView);
   auto *vsSampler = f.device.stage[STAGE_VS].sampler[3];
   auto *psSampler = f.device.stage[STAGE_PS].sampler[15];
   CHECK(vsSampler && psSampler && !f.device.stage[STAGE_PS].sampler[3]);
   CHECK(UINT(f.io.samplerDescriptions.at(vsSampler).Filter) == (sampler_non_seamless_cube_bit | 4) && f.io.samplerDescriptions.at(vsSampler).AddressU == D3D10_DDI_TEXTURE_ADDRESS_CLAMP);
   CHECK(UINT(f.io.samplerDescriptions.at(psSampler).Filter) == sampler_non_seamless_cube_bit && f.io.samplerDescriptions.at(psSampler).AddressU == D3D10_DDI_TEXTURE_ADDRESS_WRAP);
   const auto word = [&](Stage stage, UINT index) {
      auto *buffer = f.device.stage[stage].cb[UINT(ShaderBuffer::Sampler)];
      CHECK(buffer && f.io.memory.count(buffer));
      const auto &bytes = f.io.memory.at(buffer);
      CHECK(index * 4 + 4 <= bytes.size());
      UINT value;
      std::memcpy(&value, bytes.data() + index * 4, 4);
      return value;
   };
   const auto allNullFlags = [&](UINT expected) {
      for (UINT stage = 0; stage < 2; ++stage)
         for (UINT i = 0; i < shader_sampler_count(ShaderStage(stage)); ++i)
            CHECK(word(stage == UINT(ShaderStage::Vertex) ? STAGE_VS : STAGE_PS, i * 7 + 3) == expected);
   };
   allNullFlags(0);
   CHECK(!f.legacy.samplerBindingDirty[0] && !f.legacy.samplerBindingDirty[1]);
   const UINT maps = f.io.cbMapAttempts, compiled = creates;
   for (UINT i = 0; i < legacy_sampler_count; ++i) CHECK(t.pfnSetTexture(device, ddiStage(i), &first) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.cbMapAttempts == maps && f.io.samplerCreates == 2 && f.io.textureUploads == 1 && creates == compiled);
   CHECK(t.pfnSetTexture(device, 15, &second) == S_OK);
   CHECK(!f.legacy.samplerBindingDirty[0] && !f.legacy.samplerBindingDirty[1]);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.device.stage[STAGE_PS].srv[45] == secondView);
   CHECK(f.io.cbMapAttempts == maps && f.io.samplerCreates == 2 && creates == compiled);
   D3DDDIARG_TEXTURESTAGESTATE filter{15, D3DDDITSS_MINFILTER, D3DTEXF_LINEAR};
   const VkSampler vsHandle = vsSampler->sampler;
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.samplerCreates == 3 && !f.io.samplerDestroys && vsSampler->sampler == vsHandle);
   CHECK(f.device.stage[STAGE_PS].sampler[15] != psSampler); // The prior immutable description remains reusable.
   psSampler = f.device.stage[STAGE_PS].sampler[15];
   CHECK(UINT(f.io.samplerDescriptions.at(psSampler).Filter) == (sampler_non_seamless_cube_bit | 0x10) &&
         UINT(f.io.samplerDescriptions.at(vsSampler).Filter) == (sampler_non_seamless_cube_bit | 4));
   CHECK(f.io.cbMapAttempts == maps && creates == compiled);
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.samplerCreates == 3 && f.io.cbMapAttempts == maps);

   CHECK(t.pfnSetTexture(device, 15, nullptr) == S_OK);
   CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)] == 0x8000 && !f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)]);
   f.io.failConstantMap = true;
   const UINT before = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == before);
   CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)]); // Captured CPU values; GPU dirty retry must survive.
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == maps + 2);
   CHECK(word(STAGE_PS, 15 * 7 + 3) == 1 && word(STAGE_VS, 3 * 7 + 3) == 0);
   CHECK(!f.device.stage[STAGE_PS].srv[45] && f.device.stage[STAGE_VS].srv[9] == firstView && creates == compiled);
   CHECK(t.pfnSetTexture(device, 15, &first) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   allNullFlags(0);
   CHECK(t.pfnSetPixelShader(device, m.ShaderHandle) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].srv[0] == firstView && f.device.stage[STAGE_PS].srv[45] == firstView && f.io.samplerCreates == 3);
   const UINT multiMaps = f.io.cbMapAttempts, multiCompiled = creates;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == multiMaps && creates == multiCompiled);
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   auto *color = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(color && !std::memcmp(f.io.memory.at(color).data(), tint, sizeof(tint)));
   CHECK(t.pfnDestroyResource(device, &second) == S_OK);
   HANDLE stale = &first;
   CHECK(t.pfnDestroyResource(device, &first) == S_OK && !f.legacy.surfaces);
   for (auto *bound : f.legacy.sampled) CHECK(!bound);
   CHECK(!f.device.stage[STAGE_PS].srv[0] && !f.device.stage[STAGE_PS].srv[45] && !f.device.stage[STAGE_VS].srv[9]);
   CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)] == 0xf && f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)] == 0xffff);
   CHECK(t.pfnSetTexture(device, 15, stale) == D3DERR_INVALIDCALL && t.pfnDestroyResource(device, stale) == E_INVALIDARG);
   const UINT beforeNull = f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == beforeNull + 2);
   allNullFlags(1);
   const UINT warmed = f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == warmed);
   CHECK(f.io.samplerCreates == 3 && f.io.textureUploads == 1 && creates == multiCompiled);
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
}
#include "legacy9_index_window.inc"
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
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL);
      CHECK(!f.device.stage[STAGE_VS].shader && !f.device.stage[STAGE_PS].shader);
      // Missing target/stream/declaration must not invoke a fixed-function substitute.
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
   native_draw_controls();
   native_resident_buffers();
   shader_storage_rebind();
   native_index_windows(true);
   native_index_residency();
   CHECK(destroys == creates);
   native_texture_controls();
   native_cube_controls();
   native_volume_controls();
   CHECK(destroys == creates);
   native_sampler_slots();
   CHECK(destroys == creates);
   native_sampler_states();
   common_sampler_cube_mode();
   native_dynamic_textures();
   native_missing_vertex_inputs();
   native_diffuse_input();
   native_vertex_formats();
   native_multiple_streams();
   native_small_topology(D3DPT_TRIANGLEFAN);
   native_small_topology(D3DPT_LINELIST);
   native_small_topology(D3DPT_LINESTRIP);
   native_inclusive_lines();
   native_scene_capture();
   native_w_info();
   native_validate_device();
   native_fixed_stages();
   native_fragment_states();
   native_points();
   native_all_streams();
   native_instancing();
   native_depth_states();
   native_multisample_format_caps();
   native_mrt_outputs();
   native_render_target_textures();
   native_shared_textures();
   native_color_formats();
   native_system_surface_notifications();
   native_compressed_updates();
   CHECK(destroys == creates);
   std::printf("legacy9 shader DDI: %u CPU checks passed (counting backend, no pixels)\n", checks);
}
