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

namespace dxbc_spv::ir { class Builder; class IoMap; }

namespace tgd3d::legacy9 {

enum class ShaderStage : uint32_t { Vertex, Pixel, Geometry };
enum class ShaderError { None, Invalid, Unsupported };
class LineGeometry;

constexpr uint32_t pixel_sampler_count = 16, vertex_sampler_count = 4;
constexpr uint32_t legacy_sampler_count = pixel_sampler_count + vertex_sampler_count;
constexpr uint32_t ddi_displacement_sampler = pixel_sampler_count;
constexpr uint32_t ddi_vertex_sampler_first = ddi_displacement_sampler + 1;
constexpr uint32_t api_displacement_sampler = 256, api_vertex_sampler_first = 257;

// WDDM DDI uses 16 for DMAP and 17..20 for VS; retain API-style 256/257..260
// aliases too. Neither displacement-map encoding may alias vertex sampler zero.
constexpr bool legacy_displacement_sampler(uint32_t stage) {
   return stage == ddi_displacement_sampler || stage == api_displacement_sampler;
}
constexpr uint32_t legacy_sampler_index(uint32_t stage) {
   if (stage < pixel_sampler_count) return stage;
   if (stage >= ddi_vertex_sampler_first && stage < ddi_vertex_sampler_first + vertex_sampler_count)
      return pixel_sampler_count + stage - ddi_vertex_sampler_first;
   if (stage >= api_vertex_sampler_first && stage < api_vertex_sampler_first + vertex_sampler_count)
      return pixel_sampler_count + stage - api_vertex_sampler_first;
   return legacy_sampler_count;
}
constexpr uint32_t shader_sampler_count(ShaderStage stage) {
   return stage == ShaderStage::Vertex ? vertex_sampler_count : pixel_sampler_count;
}
constexpr uint32_t shader_sampler_base(ShaderStage stage) {
   return stage == ShaderStage::Vertex ? pixel_sampler_count : 0;
}
constexpr uint32_t shader_sampler_mask(ShaderStage stage) {
   return (1u << shader_sampler_count(stage)) - 1;
}

// Separate typed CBVs preserve independent float/int/bool register namespaces.
// Legacy render-state types use scalar block layout, already required by tgd3d.
enum class ShaderBuffer : uint32_t {
   Float, Int, Bool, AlphaTest, Fog, ClipPlanes, Point, Sampler, TextureStage, Count
};
constexpr uint32_t shader_buffer_count = uint32_t(ShaderBuffer::Count);
constexpr size_t max_shader_bytes = 4 * 1024 * 1024;
constexpr uint32_t shader_abi = 3;

struct ShaderInput {
   uint32_t usage = 0, index = 0, location = 0;
   bool operator==(const ShaderInput &other) const {
      return usage == other.usage && index == other.index && location == other.location;
   }
};

struct ShaderInterface {
   std::array<uint32_t, shader_buffer_count> bufferBytes{};
   std::shared_ptr<const dxbc_spv::ir::IoMap> inputs, outputs;
   std::vector<uint8_t> outputIdentity; // Serialize once, not on each VS switch/draw.
   std::array<ShaderInput, 16> attributes{};
   uint32_t attributeCount = 0;
};

// Snapshot once, validate that snapshot, and compile/hash only its owned bytes.
// The caller cannot mutate a successfully constructed source after validation.
class ShaderSource {
public:
   static std::shared_ptr<const ShaderSource> snapshot(const void *code, size_t bytes,
      ShaderStage expected, ShaderError &error);
   // Specializations share the immutable snapshot, never copy/rewrite its tokens.
   static std::shared_ptr<const ShaderSource> link_pixel(const std::shared_ptr<const ShaderSource> &source,
      const std::shared_ptr<const dxbc_spv::ir::IoMap> &producerOutputs, bool linePerspective = false);
   static std::shared_ptr<const ShaderSource> line_geometry(const std::shared_ptr<const ShaderSource> &vertex);
   ShaderStage stage() const { return m_stage; }
   bool explicit_vertex_inputs() const { return m_original ? m_original->explicit_vertex_inputs() : m_explicitVertexInputs; }
   uint32_t major() const { return (code()[0] >> 8) & 0xff; }
   uint32_t minor() const { return code()[0] & 0xff; }
   const std::vector<uint32_t> &code() const { return m_original ? m_original->code() : m_code; }
   // Derived immutable I/O metadata is retained after conversion, or generated
   // lazily if creation took the existing persistent binary shortcut.
   std::shared_ptr<const ShaderInterface> reflection() const;

   // Includes the adapter ABI and exact bytecode. Not a DXBC/SM4 container.
   std::vector<uint8_t> identity() const;
   // Produces unlegalized IR, ready for the existing common compiler pipeline.
   std::unique_ptr<dxbc_spv::ir::Builder> convert(ShaderInterface *reflection = nullptr) const;

private:
   ShaderSource() = default;
   ShaderStage m_stage{};
   std::vector<uint32_t> m_code;
   std::shared_ptr<const ShaderSource> m_original;
   std::shared_ptr<const dxbc_spv::ir::IoMap> m_producerOutputs;
   std::shared_ptr<const LineGeometry> m_lineGeometry;
   bool m_explicitVertexInputs = true;
   bool m_withoutColor0 = false;
   bool m_linePerspective = false;
   bool m_componentIo = false;
   mutable std::shared_ptr<const ShaderInterface> m_reflection;
};

// Full semantic/location/component identity, not an owning shader pointer or a
// truncated hash. Used for linked shader reuse and appended to the cache source.
std::vector<uint8_t> shader_link_identity(const dxbc_spv::ir::IoMap &outputs);

// The otherwise unused numeric class 3 means a native packed XYZ input must
// supply W=1. The existing per-register variant key also keys persistent caches.
// Classes 1/2 remain invalid for legacy float-register shaders.
bool lower_vertex_input_w(dxbc_spv::ir::Builder &builder, uint32_t classes);

// Each logical texture has 2D/cube/volume descriptor slots. SM1 can select a
// dimension dynamically, so aliasing all three declarations to one slot is wrong.
constexpr uint32_t shader_texture_slot(uint32_t sampler, uint32_t dimension) {
   return 3 * sampler + dimension;
}

constexpr uint32_t dynamic_texture_dimension = 4;

// The sampler constant ABI follows sm3::SamplerStateType, whose cube/volume
// order is different from the typed SRV slot order above.
constexpr uint32_t shader_sampler_type(uint32_t dimension) {
   return dimension == 1 ? 2 : dimension == 2 ? 1 : 0;
}

// Three means no image (or an invalid partial mask). All three typed images
// identify the dynamic SM1 branch, not an alias for a 2D image.
constexpr uint32_t shader_texture_dimension(uint32_t sampler, const uint32_t srv[4]) {
   const uint64_t actual = uint64_t(srv[0]) | (uint64_t(srv[1]) << 32);
   const uint32_t bits = (actual >> shader_texture_slot(sampler, 0)) & 7;
   return bits == 1 ? 0 : bits == 2 ? 1 : bits == 4 ? 2 : bits == 7 ? dynamic_texture_dimension : 3;
}

// Qualify immutable reflection once per shader object, not on every draw. Only
// static SRVs or a complete SM1 pixel-shader dynamic trio use this bridge.
constexpr bool shader_native_bindings(ShaderStage stage, uint32_t samplers, const uint32_t srv[4],
                                      bool dynamic = false) {
   if (samplers & ~shader_sampler_mask(stage)) return false;
   const uint64_t actual = uint64_t(srv[0]) | (uint64_t(srv[1]) << 32);
   uint64_t allowed = 0;
   for (uint32_t i = 0; i < shader_sampler_count(stage); ++i) {
      if (!(samplers & (1u << i))) continue;
      const auto slot = shader_texture_slot(i, 0);
      const uint32_t bits = (actual >> slot) & 7;
      if (bits && (bits & (bits - 1)) && !(dynamic && stage == ShaderStage::Pixel && bits == 7)) return false;
      allowed |= uint64_t(7) << slot;
   }
   return !(actual & ~allowed) && !srv[2] && !srv[3];
}

} // namespace tgd3d::legacy9
