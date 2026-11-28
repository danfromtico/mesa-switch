/* SPDX-License-Identifier: MIT
 * Shader objects bypass Vulkan pipeline caches. Persist their opaque binaries
 * through Mesa's existing Win32 blob cache; never share a live VkShader handle.
 */
#include "tgd3d_shader_shortcut.h"
#include "ir/ir.h"
#include "util/disk_cache.h"
#include "util/hex.h"
#include "util/mesa-blake3.h"

#include <malloc.h>
#include <stdio.h>

namespace tgd3d {

disk_cache *create_shader_cache(const VkPhysicalDeviceShaderObjectPropertiesEXT &properties)
{
   char uuid[VK_UUID_SIZE * 2 + 1], driver[96];
   mesa_bytes_to_hex(uuid, properties.shaderBinaryUUID, VK_UUID_SIZE);
   /* This version describes tgd3d's descriptor/push-constant layout, not
    * Vulkan's opaque format. Bump it when that layout's semantics change. */
   snprintf(driver, sizeof(driver), "tgd3d-layout-1-%s-%u", uuid, properties.shaderBinaryVersion);
   return disk_cache_create_custom("tgd3d", driver, 0, "tgd3d-shader-objects", 128u * 1024 * 1024);
}

static constexpr size_t maxBinary = 16u * 1024 * 1024;

static VkResult import_binary(Device *dev, const VkShaderCreateInfoEXT &info,
                              const cache_key key, VkShaderEXT *shader)
{
   disk_cache *cache = dev->adapter->vk.shaderCache;
   size_t size = 0;
   void *stored = disk_cache_get(cache, key, &size);
   if (stored && size && size <= maxBinary) {
      /* Vulkan requires 16-byte alignment for both binary input and output. */
      void *aligned = _aligned_malloc(size, 16);
      if (aligned) {
         memcpy(aligned, stored, size);
         VkShaderCreateInfoEXT binary = info;
         binary.codeType = VK_SHADER_CODE_TYPE_BINARY_EXT;
         binary.codeSize = size;
         binary.pCode = aligned;
         VkResult result = dev->vk.CreateShadersEXT(dev->vkdev, 1, &binary, nullptr, shader);
         _aligned_free(aligned);
         free(stored);
         if (result == VK_SUCCESS) {
            trace(TGD3D_TRACE_SHADER_CACHE, S_OK, 1, size);
            return result;
         }
         /* Only an incompatible binary is a cache miss. OOM/device loss
          * must reach the existing DDI error path without another compile. */
         if (result != VK_INCOMPATIBLE_SHADER_BINARY_EXT)
            return result;
         disk_cache_remove(cache, key);
         stored = nullptr;
      }
   }
   free(stored);
   return VK_INCOMPATIBLE_SHADER_BINARY_EXT;
}

/* The linker identity covers both the UMD and its statically linked DXBC
 * converter. Unidentified toolchains take the normal compile path. */
extern "C" IMAGE_DOS_HEADER __ImageBase;
static const uint8_t *shader_build_id()
{
   const auto *base = reinterpret_cast<const uint8_t *>(&__ImageBase);
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + __ImageBase.e_lfanew);
   const auto &h = nt->OptionalHeader;
   if (h.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG) return nullptr;
   const auto &dir = h.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
   if (!dir.VirtualAddress || dir.VirtualAddress > h.SizeOfImage ||
       dir.Size > h.SizeOfImage - dir.VirtualAddress) return nullptr;
   const auto *entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY *>(base + dir.VirtualAddress);
   for (size_t i = 0; i < dir.Size / sizeof(*entries); i++) {
      const auto &entry = entries[i];
      if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || entry.SizeOfData < 24 ||
          !entry.AddressOfRawData || entry.AddressOfRawData > h.SizeOfImage - 24) continue;
      const uint8_t *cv = base + entry.AddressOfRawData;
      const uint8_t zero[16] = {};
      if (!memcmp(cv, "RSDS", 4) && memcmp(cv + 4, zero, sizeof(zero))) return cv + 4;
   }
   return nullptr;
}

static bool valid_record(const GraphicsShaderRecord &r, Stage stage)
{
   if ((r.cbMask >> D3D_CB_SLOTS) || (r.samplerMask >> D3D_SAMPLER_SLOTS) ||
       (r.inputRegisters >> 16) || (r.outputRegisters >> 8) ||
       (stage == STAGE_VS ? r.outputRegisters != 0 : r.inputRegisters != 0))
      return false;
   using Kind = dxbc_spv::ir::ResourceKind;
   for (unsigned i = 0; i < D3D_SRV_SLOTS; i++) {
      const uint32_t bit = 1u << (i % 32);
      const bool used = (r.srvMask[i / 32] & bit) != 0;
      const bool buffer = (r.srvBufferMask[i / 32] & bit) != 0;
      const auto kind = static_cast<Kind>(r.srvKind[i]);
      if ((!used && (r.srvKind[i] || buffer)) ||
          (used && (kind > Kind::eImage3D || buffer != (kind == Kind::eBufferTyped ||
             kind == Kind::eBufferRaw || kind == Kind::eBufferStructured))))
         return false;
   }
   return true;
}

bool lookup_graphics_shader(Shader *shader, uint64_t variant, const StreamOutput *capture,
                            const std::vector<uint8_t> &container, GraphicsShaderShortcut &s)
{
   s.source = nullptr;
   auto &vk = shader->dev->adapter->vk;
   if (!vk.graphicsShaderShortcut || !vk.shaderCache || variant || capture || shader->so ||
       shader->reflected || (shader->stage != STAGE_VS && shader->stage != STAGE_PS)) return false;
   static const uint8_t *const build = shader_build_id();
   if (!build) return false;
   const auto &caps = *shader->dev->caps;
   const uint32_t options[] = {1, uint32_t(shader->stage), caps.cbSlots, caps.graphicsSetCount(),
      caps.graphicsUavSlots, caps.graphicsUavStages, caps.geometryShader, caps.tessellationShader,
      caps.roundRTE, caps.roundRTZ, caps.denormPreserve, caps.denormFlush, caps.zeroInfNanPreserve};
   static const char domain[] = "tgd3d-initial-vs-ps";
   blake3_hasher hash;
   _mesa_blake3_init(&hash);
   _mesa_blake3_update(&hash, domain, sizeof(domain));
   _mesa_blake3_update(&hash, build, 20); /* CodeView GUID and age */
   _mesa_blake3_update(&hash, options, sizeof(options));
   _mesa_blake3_update(&hash, container.data(), container.size());
   blake3_hash digest;
   _mesa_blake3_final(&hash, digest);
   disk_cache_compute_key(vk.shaderCache, digest, sizeof(digest), s.key);
   s.source = shader;
   size_t size = 0;
   void *data = disk_cache_get(vk.shaderCache, s.key, &size);
   if (!data) return false;
   const bool sized = size == sizeof(s.record);
   if (sized) memcpy(&s.record, data, size);
   free(data);
   return sized && valid_record(s.record, shader->stage);
}

VkResult import_graphics_shader(GraphicsShaderShortcut &s, const VkShaderCreateInfoEXT &info,
                                VkShaderEXT *handle)
{
   Shader &shader = *s.source;
   const auto &r = s.record;
   VkResult result = import_binary(shader.dev, info, r.binaryKey, handle);
   if (result == VK_SUCCESS) {
      shader.cbMask = r.cbMask;
      shader.samplerMask = r.samplerMask;
      shader.inputRegisters = r.inputRegisters;
      shader.outputRegisters = r.outputRegisters;
      memcpy(shader.srvMask, r.srvMask, sizeof(r.srvMask));
      memcpy(shader.srvBufferMask, r.srvBufferMask, sizeof(r.srvBufferMask));
      memcpy(shader.srvKind, r.srvKind, sizeof(r.srvKind));
      shader.usesTexelBuffers = r.srvBufferMask[0] || r.srvBufferMask[1] ||
                                r.srvBufferMask[2] || r.srvBufferMask[3];
      shader.reflected = true;
      trace(TGD3D_TRACE_GRAPHICS_SHADER_SHORTCUT, S_OK, shader.stage, 0);
   }
   return result;
}

static void remember_graphics_shader(const GraphicsShaderShortcut *s, const cache_key binary)
{
   if (!s || !s->source) return;
   const Shader &shader = *s->source;
   if (!shader.reflected || !shader.bindings.empty() || shader.uavMask || shader.uavBufferMask ||
       shader.tessIoMask || shader.inputControlPoints || shader.tessDomain || shader.groupSize) return;
   GraphicsShaderRecord r{};
   memcpy(r.binaryKey, binary, sizeof(r.binaryKey));
   r.cbMask = shader.cbMask;
   r.samplerMask = shader.samplerMask;
   r.inputRegisters = shader.inputRegisters;
   r.outputRegisters = shader.outputRegisters;
   memcpy(r.srvMask, shader.srvMask, sizeof(r.srvMask));
   memcpy(r.srvBufferMask, shader.srvBufferMask, sizeof(r.srvBufferMask));
   memcpy(r.srvKind, shader.srvKind, sizeof(r.srvKind));
   if (valid_record(r, shader.stage))
      disk_cache_put(shader.dev->adapter->vk.shaderCache, s->key, &r, sizeof(r), nullptr);
}

VkResult create_shader_cached(Device *dev, const VkShaderCreateInfoEXT &info, VkShaderEXT *shader,
                              const Shader *compute, const GraphicsShaderShortcut *shortcut)
{
   disk_cache *cache = dev->adapter->vk.shaderCache;
   if (!cache)
      return dev->vk.CreateShadersEXT(dev->vkdev, 1, &info, nullptr, shader);

   /* Hash SPIR-V after reflection/conversion so all float controls, IO
    * classes, dual-source outputs and resource mappings enter the key.
    * Layout handles are device-local and must never be hashed or persisted. */
   assert(info.codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && !info.pNext &&
          !info.pSpecializationInfo && !info.pushConstantRangeCount &&
          info.setLayoutCount == (compute ? 1u : dev->caps->graphicsSetCount()) && !strcmp(info.pName, "main"));
   const uint32_t state[] = {info.flags, info.stage, info.nextStage,
      info.setLayoutCount, dev->caps->cbSlots, D3D_SRV_SLOTS, D3D_SAMPLER_SLOTS, SET1_STRIDE};
   blake3_hasher hash;
   _mesa_blake3_init(&hash);
   _mesa_blake3_update(&hash, state, sizeof(state));
   if (!compute && dev->caps->tessellationShader) {
      const uint32_t stages = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
      _mesa_blake3_update(&hash, &stages, sizeof(stages));
   }
   if (compute) {
      for (const ShaderBinding &b : compute->bindings) {
         const uint32_t layout[] = {b.binding, static_cast<uint32_t>(b.type)};
         _mesa_blake3_update(&hash, layout, sizeof(layout));
      }
   } else if (dev->caps->graphicsUavSlots) {
      // Version two shares buffer and counter descriptors among graphics stages.
      const uint32_t layout[] = {2, dev->caps->graphicsUavSlots, dev->caps->graphicsUavStages};
      _mesa_blake3_update(&hash, layout, sizeof(layout));
   }
   _mesa_blake3_update(&hash, info.pCode, info.codeSize);
   blake3_hash digest;
   _mesa_blake3_final(&hash, digest);
   cache_key key;
   disk_cache_compute_key(cache, digest, sizeof(digest), key);

   VkResult cached = import_binary(dev, info, key, shader);
   if (cached != VK_INCOMPATIBLE_SHADER_BINARY_EXT) {
      if (cached == VK_SUCCESS) remember_graphics_shader(shortcut, key);
      return cached;
   }
   trace(TGD3D_TRACE_SHADER_CACHE, S_OK, 0, 0);

   VkResult result = dev->vk.CreateShadersEXT(dev->vkdev, 1, &info, nullptr, shader);
   if (result != VK_SUCCESS)
      return result;
   size_t size = 0;
   VkResult exported = dev->vk.GetShaderBinaryDataEXT(dev->vkdev, *shader, &size, nullptr);
   if (exported == VK_SUCCESS && size && size <= maxBinary) {
      const size_t capacity = size;
      void *binary = _aligned_malloc(capacity, 16);
      if (binary) {
         exported = dev->vk.GetShaderBinaryDataEXT(dev->vkdev, *shader, &size, binary);
         if (exported == VK_SUCCESS && size && size <= capacity) {
            /* The cache copies the bytes before queueing its low-priority
             * writer. Neither a VkDevice nor a runtime callback is retained. */
            disk_cache_put(cache, key, binary, size, nullptr);
            remember_graphics_shader(shortcut, key);
            trace(TGD3D_TRACE_SHADER_CACHE, S_OK, 2, size);
         }
         _aligned_free(binary);
      }
   }
   if (exported == VK_ERROR_DEVICE_LOST) {
      /* The new object has never been submitted. Cache export is optional,
       * but discovering device loss must not turn into successful creation. */
      dev->vk.DestroyShaderEXT(dev->vkdev, *shader, nullptr);
      *shader = VK_NULL_HANDLE;
      return exported;
   }
   return result;
}

}
