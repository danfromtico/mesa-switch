/* SPDX-License-Identifier: MIT */
#pragma once

#include "tgd3d.h"
#include "util/disk_cache.h"

namespace tgd3d {

/* Pointer-free metadata for the initial VS/PS variant without UAV or SO.
 * The binary remains in the existing, UUID-qualified shader-object cache. */
struct GraphicsShaderRecord {
   cache_key binaryKey;
   uint32_t cbMask, samplerMask, inputRegisters, outputRegisters;
   uint32_t srvMask[4], srvBufferMask[4];
   uint8_t srvKind[D3D_SRV_SLOTS];
};

struct GraphicsShaderShortcut {
   Shader *source = nullptr;
   cache_key key;
   GraphicsShaderRecord record;
};

bool lookup_graphics_shader(Shader *shader, uint64_t variant, const StreamOutput *capture,
                            const std::vector<uint8_t> &container, GraphicsShaderShortcut &shortcut);
VkResult import_graphics_shader(GraphicsShaderShortcut &shortcut, const VkShaderCreateInfoEXT &info,
                                VkShaderEXT *handle);

}
