/* SPDX-License-Identifier: MIT
 * Native D3D9 bytecode front-end; no D3D9 runtime/proxy or Vulkan device here.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dxbc_spv::ir { class Builder; }

namespace tgd3d::legacy9 {

enum class ShaderStage : uint32_t { Vertex, Pixel };
enum class ShaderError { None, Invalid, Unsupported };

// Separate typed CBVs preserve independent float/int/bool register namespaces.
// Legacy render-state types use scalar block layout, already required by tgd3d.
enum class ShaderBuffer : uint32_t {
   Float, Int, Bool, AlphaTest, Fog, ClipPlanes, Point, Sampler, TextureStage, Count
};
constexpr uint32_t shader_buffer_count = uint32_t(ShaderBuffer::Count);
constexpr size_t max_shader_bytes = 4 * 1024 * 1024;
constexpr uint32_t shader_abi = 1;

struct ShaderInterface {
   std::array<uint32_t, shader_buffer_count> bufferBytes{};
};

// Snapshot once, validate that snapshot, and compile/hash only its owned bytes.
// The caller cannot mutate a successfully constructed source after validation.
class ShaderSource {
public:
   static std::shared_ptr<const ShaderSource> snapshot(const void *code, size_t bytes,
      ShaderStage expected, ShaderError &error);
   ShaderStage stage() const { return m_stage; }
   uint32_t major() const { return (m_code[0] >> 8) & 0xff; }
   uint32_t minor() const { return m_code[0] & 0xff; }
   const std::vector<uint32_t> &code() const { return m_code; }

   // Includes the adapter ABI and exact bytecode. Not a DXBC/SM4 container.
   std::vector<uint8_t> identity() const;
   // Produces unlegalized IR, ready for the existing common compiler pipeline.
   std::unique_ptr<dxbc_spv::ir::Builder> convert(ShaderInterface *reflection = nullptr) const;

private:
   ShaderSource() = default;
   ShaderStage m_stage{};
   std::vector<uint32_t> m_code;
};

// Each logical texture has 2D/cube/volume descriptor slots. SM1 can select a
// dimension dynamically, so aliasing all three declarations to one slot is wrong.
constexpr uint32_t shader_texture_slot(uint32_t sampler, uint32_t dimension) {
   return 3 * sampler + dimension;
}

} // namespace tgd3d::legacy9
