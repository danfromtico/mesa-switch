/* SPDX-License-Identifier: MIT */
#pragma once

#include "tgd3d.h"
#include "util/disk_cache.h"

namespace tgd3d {

/* v2 wire header. The tail contains one kind per used SRV, followed by
 * (type, slot, kind) triples in the original descriptor-layout order. */
struct GraphicsShaderRecord {
   uint64_t uavMask, uavBufferMask, tessIoMask;
   cache_key binaryKey;
   uint32_t cbMask, samplerMask, inputRegisters, outputRegisters;
   uint32_t srvMask[4], srvBufferMask[4];
   uint16_t bindingCount, groupSize;
   uint8_t inputControlPoints, tessDomain, stage, reserved;
};
static_assert(sizeof(GraphicsShaderRecord) == 112);

struct GraphicsShaderShortcut {
   Shader *source = nullptr;
   cache_key key;
   GraphicsShaderRecord record;
   uint8_t srvKind[D3D_SRV_SLOTS];
   std::vector<ShaderBinding> bindings;
};

struct ShaderProgramRequest {
   Shader *source;
   uint64_t variant;
   const StreamOutput *capture;
   ShaderProgram **program;
};

VkResult create_compute_shader_layout(Device *dev, const std::vector<ShaderBinding> &bindings,
                                      VkDescriptorSetLayout &set, VkPipelineLayout &pipeline);
bool lookup_graphics_shader(Shader *shader, uint64_t variant, const StreamOutput *capture,
                            const std::vector<uint8_t> &container, GraphicsShaderShortcut &shortcut);
VkResult import_graphics_shader(GraphicsShaderShortcut &shortcut, const VkShaderCreateInfoEXT &info,
                                VkShaderEXT *handle, ShaderProgramRequest *program = nullptr);

}
