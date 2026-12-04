/* SPDX-License-Identifier: MIT
 * Runs the native front-end and shared IR/SPIR-V compiler, never a GPU/runtime.
 */
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_constants.h"
#include "tgd3d_legacy9_buffer.h"
#include "tgd3d_legacy9_texture.h"
#include "tgd3d_legacy9_multisample.h"
#include "tgd3d_legacy9_sampler.h"
#include "ir/ir_legalize.h"
#include "ir/ir_disasm.h"
#include "ir/passes/ir_pass_lower_io.h"
#include "spirv/spirv_builder.h"
#include "spirv/spirv_mapping.h"
#include "util/util_log.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>

namespace {
using namespace tgd3d::legacy9;
using namespace dxbc_spv;
size_t checks;
void require(bool value, const char *message) {
   ++checks;
   if (!value) { std::fprintf(stderr, "legacy9 shader: %s\n", message); std::abort(); }
}

struct QuietLog : util::Logger {
   util::LogLevel getMinimumSeverity() override { return util::LogLevel::eError; }
   void message(util::LogLevel, const char *) override { }
};

struct Mapping : spirv::ResourceMapping {
   std::set<uint32_t> cb, samplers, textures;
   spirv::DescriptorBinding mapDescriptor(ir::ScalarType type, uint32_t space, uint32_t slot) override {
      require(space == 0, "resource namespaces remapped");
      switch (type) {
      case ir::ScalarType::eCbv:
         require(slot < shader_buffer_count, "constant buffer slot"); cb.insert(slot); return {0, slot};
      case ir::ScalarType::eSampler:
         require(slot < 16, "sampler slot"); samplers.insert(slot); return {1, slot};
      case ir::ScalarType::eSrv:
         require(slot < 48, "texture slot"); textures.insert(slot); return {2, slot};
      default: require(false, "unexpected descriptor type"); return {};
      }
   }
   uint32_t mapPushData(ir::ShaderStageMask) override { require(false, "no private push-data dependency"); return 0; }
};

struct Fixture { const char *name; ShaderStage stage; std::vector<uint32_t> code; };

// Dynamic constants keep the control flow alive through legalization. The
// constant variant is used separately to check the actual selected branches.
Fixture predicate_flow(const char *name, ShaderStage stage, uint32_t opcode,
                       uint32_t component, bool negate, bool constants = false, uint32_t major = 3) {
   const bool vs = stage == ShaderStage::Vertex;
   Fixture f{name, stage, {(vs ? 0xfffe0000u : 0xffff0000u) | (major << 8)}};
   auto emit = [&](std::initializer_list<uint32_t> words) { f.code.insert(f.code.end(), words); };
   if (vs && major == 3) emit({0x0200001f, 0x80000000, 0xe00f0000}); // dcl_position o0
   if (constants) {
      emit({0x05000051, 0xa00f0000, 0x3f800000, 0, 0x3f800000, 0}); // c0=(1,0,1,0)
      emit({0x05000051, 0xa00f0001, 0x3f000000, 0x3f000000, 0x3f000000, 0x3f000000});
      emit({0x05000051, 0xa00f0002, 0x40000000, 0x40000000, 0x40000000, 0x40000000}); // 2
      emit({0x05000051, 0xa00f0003, 0x40400000, 0x40400000, 0x40400000, 0x40400000}); // 3
   }
   emit({0x05000030, 0xf00f0000, 3, 0, 1, 0}); // defi i0,3,0,1,0
   emit({0x0301005e, 0xb00f1000, 0xa0e40000, 0xa0e40001}); // setp_gt p0,c0,c1
   emit({0x02000001, 0x800f0000, 0xa0e40002}); // mov r0,c2
   const uint32_t predicate = 0xb0001000 | (component * 0x55 << 16) | (negate ? 0x0d000000 : 0);
   if (opcode == 1) {
      emit({0x13000001, 0x800f0000, predicate, 0xa0e40003}); // (p0.component) mov r0,c3
   } else if (opcode == 0x28) {
      emit({0x01000028, predicate, 0x02000001, 0x800f0000, 0xa0e40003, 0x2b});
   } else if (opcode == 0x1a) {
      emit({0x0200001a, 0xa0e41000, predicate}); // callnz l0,p0.component
   } else {
      emit({0x01000026, 0xf0e40000}); // rep i0
      emit({0x01000026, 0xf0e40000}); // nested rep: break must target the inner loop
      emit({0x01000060, predicate, 0x02000001, 0x800f0000, 0xa0e40003, 0x27, 0x27});
   }
   emit({0x02000001, vs ? (major == 3 ? 0xe00f0000u : 0xc00f0000u) : 0x800f0800u, 0x80e40000});
   if (opcode == 0x1a) {
      emit({0x1c, 0x0100001e, 0xa0001000, 0x02000001, 0x800f0000, 0xa0e40003, 0x1c});
   }
   emit({0xffff});
   return f;
}

const std::vector<Fixture> fixtures = {
   {"vs_1_1", ShaderStage::Vertex, {0xfffe0101, 1, 0xc00f0000, 0x90e40000, 0xffff}},
   {"vs_1_1_declared", ShaderStage::Vertex, {0xfffe0101,
      0x1f, 0x80000000, 0x900f0000, 1, 0xc00f0000, 0x90e40000, 0xffff}},
   {"ps_1_1", ShaderStage::Pixel, {0xffff0101, 1, 0x800f0000, 0xa0e40000, 0xffff}},
   {"ps_1_4_texture", ShaderStage::Pixel, {0xffff0104, 0x42, 0x800f0000, 0xb0e40000, 0xffff}},
   {"ps_1_1_dynamic3", ShaderStage::Pixel, {0xffff0101, 0x42, 0xb00f0003, 1, 0x800f0000, 0xb0e40003, 0xffff}},
   {"ps_1_2_dynamic3", ShaderStage::Pixel, {0xffff0102, 0x42, 0xb00f0003, 1, 0x800f0000, 0xb0e40003, 0xffff}},
   {"ps_1_3_dynamic3", ShaderStage::Pixel, {0xffff0103, 0x42, 0xb00f0003, 1, 0x800f0000, 0xb0e40003, 0xffff}},
   {"ps_1_4_dynamic5", ShaderStage::Pixel, {0xffff0104, 0x42, 0x800f0005, 0xb0e40005, 1, 0x800f0000, 0x80e40005, 0xffff}},
   {"ps_1_4_dynamic_multi", ShaderStage::Pixel, {0xffff0104,
      0x42, 0x800f0000, 0xb0e40000, 0x42, 0x800f0005, 0xb0e40005,
      2, 0x800f0000, 0x80e40000, 0x80e40005, 0xffff}},
   {"vs_2_0", ShaderStage::Vertex, {0xfffe0200,
      0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000, 0xffff}},
   {"vs_2_0_texcoord", ShaderStage::Vertex, {0xfffe0200,
      0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000,
      0x02000001, 0xe00f0000, 0xa0e40000, 0xffff}},
   {"ps_2_0", ShaderStage::Pixel, {0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff}},
   {"ps_2_0_mrt", ShaderStage::Pixel, {0xffff0200,
      0x02000001,0x800f0800,0xa0e40000,0x02000001,0x800f0801,0xa0e40001,
      0x02000001,0x800f0802,0xa0e40002,0x02000001,0x800f0803,0xa0e40003,0xffff}},
   {"ps_3_0_resource_2d", ShaderStage::Pixel, {0xffff0300,
      0x0200001f,0x80000005,0x900f0000,0x0200001f,0x90000000,0xa00f0800,
      0x0300005f,0x800f0000,0x90e40000,0xa0e40800,
      0x04000004,0x800f0800,0x80e40000,0xa0e40000,0xa0e40001,0xffff}},
   {"ps_3_0_resource_cube", ShaderStage::Pixel, {0xffff0300,
      0x0200001f,0x80000005,0x900f0000,0x0200001f,0x98000000,0xa00f0800,
      0x0300005f,0x800f0000,0x90e40000,0xa0e40800,
      0x04000004,0x800f0800,0x80e40000,0xa0e40000,0xa0e40001,0xffff}},
   {"ps_3_0_resource_volume", ShaderStage::Pixel, {0xffff0300,
      0x0200001f,0x80000005,0x900f0000,0x0200001f,0xa0000000,0xa00f0800,
      0x0300005f,0x800f0000,0x90e40000,0xa0e40800,
      0x04000004,0x800f0800,0x80e40000,0xa0e40000,0xa0e40001,0xffff}},
   {"ps_3_0_rt1", ShaderStage::Pixel, {0xffff0300,0x02000001,0x800f0801,0xa0e40000,0xffff}},
   {"ps_3_0_rt2", ShaderStage::Pixel, {0xffff0300,0x02000001,0x800f0802,0xa0e40000,0xffff}},
   {"ps_3_0_rt3", ShaderStage::Pixel, {0xffff0300,0x02000001,0x800f0803,0xa0e40000,0xffff}},
   {"ps_2_0_texture_modulate", ShaderStage::Pixel, {0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0x90000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}},
   {"ps_2_0_texture", ShaderStage::Pixel, {0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0x90000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x02000001, 0x800f0800, 0x80e40000, 0xffff}},
   {"vs_3_0_sampler3", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0x90000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff}},
   {"ps_3_0_sampler15", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x90000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}},
   {"vs_3_0_cube_sampler3", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0x98000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff}},
   {"ps_3_0_cube_sampler15", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x98000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}},
   {"vs_3_0_volume_sampler3", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0xa0000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff}},
   {"ps_3_0_volume_sampler15", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0xa0000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}},
   {"ps_3_0_multi_sampler", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000,
      0x0200001f, 0x90000000, 0xa00f0800, 0x0200001f, 0x90000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800,
      0x03000042, 0x800f0001, 0x90e40000, 0xa0e4080f,
      0x03000002, 0x800f0800, 0x80e40000, 0x80e40001, 0xffff}},
   {"vs_3_0", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x8000000a, 0x900f0001,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x8000000a, 0xe00f0001,
      0x02000001, 0xe00f0000, 0x90e40000,
      0x03000005, 0xe00f0001, 0x90e40001, 0xa0e40000, 0xffff}},
   {"ps_3_0", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x8000000a, 0x900f0000,
      0x02000001, 0x800f0800, 0x90e40000, 0xffff}},
   {"vs_3_0_custom", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
      0x0200001f, 0x80000006, 0xe00f0002, 0x0200001f, 0x80000007, 0xe00f0001,
      0x02000001, 0xe00f0000, 0x90e40000,
      0x02000001, 0xe00f0002, 0xa0e40000, 0x02000001, 0xe00f0001, 0xa0e40001, 0xffff}},
   {"vs_3_0_custom_reordered", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
      0x0200001f, 0x80000007, 0xe00f0001, 0x0200001f, 0x80000006, 0xe00f0002,
      0x02000001, 0xe00f0000, 0x90e40000,
      0x02000001, 0xe00f0002, 0xa0e40000, 0x02000001, 0xe00f0001, 0xa0e40001, 0xffff}},
   {"ps_3_0_custom", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000007, 0x900f0000, 0x0200001f, 0x80000006, 0x900f0001,
      0x03000003, 0x800f0800, 0x90e40000, 0x90e40001, 0xffff}},
   {"vs_3_0_input_order", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x8000000a, 0x900f0005, 0x0200001f, 0x80000000, 0x900f0003,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x8000000a, 0xe00f0001,
      0x02000001, 0xe00f0000, 0x90e40003, 0x02000001, 0xe00f0001, 0x90e40005, 0xffff}},
   {"vs_3_0_relative", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
      0x0200002e, 0xb0010000, 0x90000000,
      0x03000001, 0xe00f0000, 0xa0e42000, 0xb0000000, 0xffff}},
   {"ps_3_0_flow", ShaderStage::Pixel, {0xffff0300,
      0x02000001, 0x800f0000, 0xa0e40000,
      0x01000026, 0xf0e40000, // rep i0
      0x03000002, 0x800f0000, 0x80e40000, 0xa0e40001, 0x27,
      0x01000028, 0xe0e40800, // if b0
      0x03000005, 0x800f0000, 0x80e40000, 0xa0e40002, 0x2a,
      0x03000002, 0x800f0000, 0x80e40000, 0xa0e40003, 0x2b,
      0x02000001, 0x800f0800, 0x80e40000, 0xffff}},
   {"vs_2_0_loop", ShaderStage::Vertex, {0xfffe0200,
      0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000,
      0x0200001b, 0xf0000800, 0xf0e40000,
      0x03000002, 0xc00f0000, 0x90e40000, 0xa0e40000, 0x1d, 0xffff}},
   {"vs_2_x_temp31", ShaderStage::Vertex, {0xfffe0200,
      0x02000001, 0x800f001f, 0xa0e40000,
      0x02000001, 0xc00f0000, 0x80e4001f, 0xffff}},
   {"vs_2_1_ff2vs", ShaderStage::Vertex, {0xfffe0201,
      0x02000001, 0xc00f0000, 0xa0e400ff, 0xffff}},
   {"vs_2_1_sincos", ShaderStage::Vertex, {0xfffe0201,
      0x04000025, 0x80030000, 0xa0000000, 0xa0e40001, 0xa0e40002, // sincos r0.xy, c0.x, c1, c2
      0x02000001, 0xc00f0000, 0x80000000, 0xffff}},
   {"vs_2_0_ff2vs_lighting_loop", ShaderStage::Vertex, {0xfffe0200,
      0x02000001, 0x800f0000, 0xa0e40000,
      0x0200001b, 0xf0e40800, 0xf0e40000, // loop aL, i0
      0x04000002, 0x800f0000, 0x80e40000, 0xa0e42001, 0xf0e40800, // add r0, r0, c[aL + 1]
      0x1d, 0x02000001, 0xc00f0000, 0x80e40000, 0xffff}},
   {"vs_2_0_subroutine", ShaderStage::Vertex, {0xfffe0200,
      0x0200001f, 0x80000000, 0x900f0000,
      0x01000019, 0xa0e41000, 0x1c, 0x0100001e, 0xa0001000,
      0x02000001, 0xc00f0000, 0x90e40000, 0x1c, 0xffff}},
   {"vs_3_0_predicated", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
      0x0301005e, 0xb00f1000, 0x90000000, 0xa0000000,
      0x02000001, 0xe00f0000, 0x90e40000,
      0x13000001, 0xe00f0000, 0xb0001000, 0xa0e40001, 0xffff}},
   {"vs_2_0_legacy_zero", ShaderStage::Vertex, {0xfffe0200,
      0x05000051, 0xa00f0000, 0, 0x80000000, 0x40400000, 0xbf800000,
      0x05000051, 0xa00f0001, 0x7f800000, 0x7fc00000, 0x40800000, 0x40000000,
      0x03000005, 0xc00f0000, 0xa0e40000, 0xa0e40001, 0xffff}},
   {"ps_2_0_cube", ShaderStage::Pixel, {0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0x98000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x02000001, 0x800f0800, 0x80e40000, 0xffff}},
   {"ps_2_0_volume", ShaderStage::Pixel, {0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0xa0000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x02000001, 0x800f0800, 0x80e40000, 0xffff}},
   predicate_flow("vs_3_0_if_pred", ShaderStage::Vertex, 0x28, 1, true),
   predicate_flow("ps_3_0_if_pred", ShaderStage::Pixel, 0x28, 2, false),
   predicate_flow("vs_3_0_callnz_pred", ShaderStage::Vertex, 0x1a, 3, true),
   predicate_flow("ps_3_0_callnz_pred", ShaderStage::Pixel, 0x1a, 0, false),
   predicate_flow("vs_3_0_breakp", ShaderStage::Vertex, 0x60, 2, true),
   predicate_flow("ps_3_0_breakp", ShaderStage::Pixel, 0x60, 1, false),
};

const Fixture &fixture(const char *name) {
   for (const auto &f : fixtures) if (!std::strcmp(f.name, name)) return f;
   require(false, "named bytecode fixture exists");
   return fixtures.front();
}

using ScalarArgs = std::vector<std::pair<ir::SsaDef, uint32_t>>;

uint32_t evaluate_scalar(const ir::Builder &module, ir::SsaDef def, const ScalarArgs &args = {}, uint32_t depth = 0,
                         uint32_t component = UINT32_MAX) {
   // Deliberately small independent evaluator for this numerical fixture. It
   // evaluates emitted operations, not an assumed host version of legacy MUL.
   require(depth < 64, "bounded scalar expression");
   for (const auto &[value, bits] : args)
      if (value == def) return bits;
   const auto &op = module.getOp(def);
   require(op.getType().isScalarType() || component != UINT32_MAX, "scalar or selected composite numerical expression");
   auto eval = [&](uint32_t operand) {
      return evaluate_scalar(module, ir::SsaDef(op.getOperand(operand)), args, depth + 1);
   };
   auto as_float = [](uint32_t bits) { float value; std::memcpy(&value, &bits, 4); return value; };
   switch (op.getOpCode()) {
   case ir::OpCode::eConstant: return uint32_t(op.getOperand(component == UINT32_MAX ? 0 : component));
   case ir::OpCode::eCompositeConstruct:
      require(component < op.getOperandCount(), "composite selection is in range");
      return eval(component);
   case ir::OpCode::eCompositeExtract:
      return evaluate_scalar(module, ir::SsaDef(op.getOperand(0)), args, depth + 1, eval(1));
   case ir::OpCode::eParamLoad:
      for (const auto &[param, value] : args)
         if (param == ir::SsaDef(op.getOperand(1))) return value;
      break;
   case ir::OpCode::eFEq: return as_float(eval(0)) == as_float(eval(1));
   case ir::OpCode::eIEq: return eval(0) == eval(1);
   case ir::OpCode::eISub: return eval(0) - eval(1);
   case ir::OpCode::eSelect: return eval(0) ? eval(1) : eval(2);
   case ir::OpCode::eFMul: {
      const float value = as_float(eval(0)) * as_float(eval(1));
      uint32_t bits;
      std::memcpy(&bits, &value, 4);
      return bits;
   }
   case ir::OpCode::eFunctionCall: {
      const auto &function = module.getOpForOperand(op, 0);
      require(function.getOpCode() == ir::OpCode::eFunction && function.getOperandCount() + 1 == op.getOperandCount(),
         "numerical helper arguments");
      ScalarArgs call;
      for (uint32_t i = 0; i < function.getOperandCount(); ++i)
         call.emplace_back(ir::SsaDef(function.getOperand(i)), eval(i + 1));
      for (auto it = module.iter(function.getDef()); it != module.end(); ++it) {
         if (it->getOpCode() == ir::OpCode::eReturn)
            return evaluate_scalar(module, ir::SsaDef(it->getOperand(0)), call, depth + 1, component);
         if (it->getOpCode() == ir::OpCode::eFunctionEnd) break;
      }
      break;
   }
   default: break;
   }
   require(false, "unsupported operation in scalar numerical fixture");
   return 0;
}

void constant_position_oracle(const ir::Builder &module) {
   // Exercise the real compiler's DEF + MUL path, independently check its
   // constant outputs. D3D9 zero*Inf and zero*NaN must be zero, not IEEE NaN.
   const float expected[]{0, 0, 12, -2};
   unsigned found = 0;
   for (auto [it, end] = module.getCode(); it != end; ++it) {
      if (it->getOpCode() != ir::OpCode::eOutputStore) continue;
      const auto &decl = module.getOpForOperand(*it, 0);
      if (decl.getOpCode() != ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1)) != ir::BuiltIn::ePosition)
         continue;
      const auto &value = module.getOpForOperand(*it, 2);
      uint32_t start = 0;
      if (ir::SsaDef(it->getOperand(1))) {
         const auto &address = module.getOpForOperand(*it, 1);
         require(address.isConstant() && address.getOperandCount() == 1, "constant position address");
         start = uint32_t(address.getOperand(0));
      }
      require(start < 4 && value.getType().isScalarType(), "scalarized position output");
      const uint32_t bits = evaluate_scalar(module, value.getDef());
      float actual;
      std::memcpy(&actual, &bits, 4);
      require(actual == expected[start], "legacy multiply numerical oracle");
      require(!(found & (1u << start)), "single write per output component");
      found |= 1u << start;
   }
   require(found == 15, "position oracle observes all compiler outputs");
}

std::shared_ptr<const ShaderSource> snapshot(const Fixture &f) {
   ShaderError error{};
   auto source = ShaderSource::snapshot(f.code.data(), f.code.size() * 4, f.stage, error);
   require(bool(source) && error == ShaderError::None, f.name);
   return source;
}

void predicate_output_oracle(const ir::Builder &module, ShaderStage stage, uint32_t expected) {
   // Interpret only the scalar branch/phi subset emitted by these constant
   // fixtures. This follows the actual IR edges (including nested loop exits),
   // not the bytecode's expected branch structure. Unrelated clip/point work
   // and alpha-test coverage are not evaluated; all four main output values
   // are checked, independently of whether the fragment would be discarded.
   ir::SsaDef entry;
   for (auto [it, end] = module.getDeclarations(); it != end; ++it)
      if (it->getOpCode() == ir::OpCode::eEntryPoint) entry = ir::SsaDef(it->getOperand(0));
   require(bool(entry), "predicate oracle entry point");
   ScalarArgs values;
   ir::SsaDef label, previous;
   uint32_t found = 0, steps = 0;
   for (auto it = module.iter(entry); it != module.end(); ++it) {
      require(++steps < 2048, "predicate oracle has a finite control-flow trace");
      const auto eval = [&](ir::SsaDef def) { return evaluate_scalar(module, def, values); };
      if (it->getOpCode() == ir::OpCode::eLabel) {
         label = it->getDef();
         ScalarArgs updates;
         auto next = it;
         for (++next; next != module.end() && next->getOpCode() == ir::OpCode::ePhi; ++next) {
            bool matched = false;
            for (uint32_t i = 0; i < next->getOperandCount(); i += 2) {
               if (ir::SsaDef(next->getOperand(i)) != previous) continue;
               updates.emplace_back(next->getDef(), eval(ir::SsaDef(next->getOperand(i + 1))));
               matched = true;
            }
            require(matched, "phi has an incoming value for the executed edge");
         }
         // Phi values are simultaneous; evaluate all incoming values first.
         for (const auto &update : updates) {
            const auto old = std::find_if(values.begin(), values.end(), [&](const auto &v) { return v.first == update.first; });
            if (old == values.end()) values.push_back(update); else *old = update;
         }
      } else if (it->getOpCode() == ir::OpCode::eBranch || it->getOpCode() == ir::OpCode::eBranchConditional) {
         uint32_t target = 0;
         if (it->getOpCode() == ir::OpCode::eBranchConditional) {
            auto discarded = module.iter(ir::SsaDef(it->getOperand(1)));
            ++discarded;
            const bool demote = discarded->getOpCode() == ir::OpCode::eDemote;
            ++discarded;
            // The compiler's alpha-test branch only demotes then rejoins; it
            // cannot change a color value. No application branch is skipped.
            const bool coverageOnly = stage == ShaderStage::Pixel && demote &&
               discarded->getOpCode() == ir::OpCode::eBranch && discarded->getOperand(0) == it->getOperand(2);
            target = coverageOnly ? 2 : eval(ir::SsaDef(it->getOperand(0))) ? 1 : 2;
         }
         previous = label;
         it = module.iter(ir::SsaDef(it->getOperand(target)));
         --it; // Process the target label and its phis on the next iteration.
      } else if (it->getOpCode() == ir::OpCode::eOutputStore) {
         const auto &decl = module.getOpForOperand(*it, 0);
         if (stage == ShaderStage::Vertex ?
             (decl.getOpCode() != ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1)) != ir::BuiltIn::ePosition) :
             decl.getOpCode() != ir::OpCode::eDclOutput) continue;
         require(eval(ir::SsaDef(it->getOperand(2))) == expected,
            "predicate component/negation selects the specified branch value");
         ++found;
      } else if (it->getOpCode() == ir::OpCode::eReturn) break;
   }
   require(found == 4, "predicate oracle observes all four scalar output components");
}

void compile_fixture(const Fixture &f, const char *out, std::shared_ptr<const ShaderSource> source = {}, uint32_t classes = 0,
                     uint32_t expectedOutput = 0) {
   if (!source) source = snapshot(f);
   ShaderInterface reflection;
   auto module = source->convert(&reflection);
   require(bool(module), f.name);
   if (classes) require(lower_vertex_input_w(*module, classes), "packed vertex input lowering");
   require(reflection.bufferBytes[uint32_t(ShaderBuffer::Float)] ==
      (f.stage == ShaderStage::Vertex ? 256 : 224) * 16, "float bank layout");
   require(reflection.bufferBytes[uint32_t(ShaderBuffer::Int)] == 16 * 16, "int bank layout");
   require(reflection.bufferBytes[uint32_t(ShaderBuffer::Bool)] == 16 * 4, "32-bit bool bank layout");
   for (auto [it, end] = module->getDeclarations(); it != end; ++it) {
      if (it->getOpCode() != ir::OpCode::eDclCbv) continue;
      for (uint32_t i = 0; i < it->getType().getStructMemberCount(); ++i)
         require(!it->getType().getBaseType(i).isBoolType(), "no bool in Uniform storage");
   }
   for (auto [it, end] = module->getCode(); it != end; ++it)
      if (it->getOpCode() == ir::OpCode::eBufferLoad)
         require(uint32_t(it->getOperand(2)) == 4, "scalar-layout load alignment, not vector size");
   ir::legalizeIr(*module, {});
   if (out) {
      std::ofstream file(std::string(out) + "/" + f.name + ".ir");
      ir::Disassembler(*module, {}).disassemble(file);
      require(file.good(), "legalized IR evidence write");
   }
   if (!std::strcmp(f.name, "vs_2_0_legacy_zero")) constant_position_oracle(*module);
   if (expectedOutput && f.stage == ShaderStage::Pixel && (f.code[0] & 0xff00) == 0x0200) {
      // SM2 has the fixed fog epilogue. Evaluate predicate results with fog
      // disabled, while retaining the unspecialized production SPIR-V below.
      auto oracle = source->convert();
      std::vector<ir::SsaDef> fogLoads;
      for (const auto &op : *oracle) if (op.getOpCode() == ir::OpCode::eBufferLoad) {
         const auto &descriptor = oracle->getOpForOperand(op, 0);
         const auto &declaration = oracle->getOpForOperand(descriptor, 0);
         if (uint32_t(declaration.getOperand(2)) == uint32_t(ShaderBuffer::Fog)) fogLoads.push_back(op.getDef());
      }
      for (auto def : fogLoads) {
         const auto type = oracle->getOp(def).getType();
         auto zero = ir::Op(ir::OpCode::eConstant, type);
         for (uint32_t i = 0; i < type.computeFlattenedScalarCount(); ++i) zero.addOperand(0u);
         oracle->rewriteDef(def, oracle->add(std::move(zero)));
      }
      ir::legalizeIr(*oracle, {});
      predicate_output_oracle(*oracle, f.stage, expectedOutput);
   } else if (expectedOutput) predicate_output_oracle(*module, f.stage, expectedOutput);
   for (auto [it, end] = module->getDeclarations(); it != end; ++it)
      if (it->getOpCode() == ir::OpCode::eDclInputBuiltIn)
         require(uint32_t(it->getOperand(1)) < uint32_t(ir::BuiltIn::eLegacyAlphaTest), "no legacy inputs escape lowering");
   Mapping mapping;
   spirv::SpirvBuilder::Options options{};
   options.floatControls2 = false;
   spirv::SpirvBuilder builder(*module, mapping, options);
   builder.buildSpirvBinary();
   const auto &binary = builder.getSpirvBinary();
   require(binary.size() > 5 && binary[0] == 0x07230203, "SPIR-V emitted");
   if (std::strstr(f.name, "texture")) {
      require(mapping.samplers.count(0), "texture sampler reflected");
      require(mapping.textures.count(shader_texture_slot(0, 0)), "2D image descriptor");
   }
   if (std::strstr(f.name, "sampler")) {
      std::set<uint32_t> expectedSamplers;
      if (std::strstr(f.name, "sampler3")) expectedSamplers = {3};
      else if (std::strstr(f.name, "sampler15")) expectedSamplers = {15};
      else expectedSamplers = {0, 15};
      require(mapping.samplers == expectedSamplers, "high/multiple sampler indices preserved");
      std::set<uint32_t> expectedTextures;
      uint32_t samplerMask = 0, srvMask[4]{};
      for (auto i : expectedSamplers) {
         const auto slot = shader_texture_slot(i, std::strstr(f.name, "cube") ? 1 : std::strstr(f.name, "volume") ? 2 : 0);
         expectedTextures.insert(slot);
         samplerMask |= 1u << i;
         srvMask[slot / 32] |= 1u << (slot % 32);
      }
      require(mapping.textures == expectedTextures, "dimension-distinct high SRV slots");
      require(shader_native_bindings(f.stage, samplerMask, srvMask), "native static dimension binding qualification");
      require(reflection.bufferBytes[uint32_t(ShaderBuffer::Sampler)] == shader_sampler_count(f.stage) * 28,
         "maximum per-stage sampler parameter layout");
   }
   if (source->stage() == ShaderStage::Pixel && source->major() == 1 && !mapping.samplers.empty()) {
      const std::set<uint32_t> expectedSamplers = std::strstr(f.name, "dynamic3") ? std::set<uint32_t>{3} :
         std::strstr(f.name, "dynamic5") ? std::set<uint32_t>{5} :
         std::strstr(f.name, "dynamic_multi") ? std::set<uint32_t>{0, 5} : std::set<uint32_t>{0};
      require(mapping.samplers == expectedSamplers, "SM1 TEX/TEXLD destination selects the sampler stage");
      uint32_t samplerMask = 0, srvMask[4]{};
      std::set<uint32_t> expectedTextures;
      for (uint32_t i : expectedSamplers) {
         samplerMask |= 1u << i;
         for (uint32_t dimension = 0; dimension < 3; ++dimension) {
            const auto slot = shader_texture_slot(i, dimension);
            expectedTextures.insert(slot);
            srvMask[slot / 32] |= 1u << (slot % 32);
         }
         require(shader_texture_dimension(i, srvMask) == dynamic_texture_dimension, "complete SM1 typed trio");
      }
      require(mapping.textures == expectedTextures, "SM1 has separate 2D/cube/volume descriptors for each stage");
      require(shader_native_bindings(f.stage, samplerMask, srvMask, true), "SM1 dynamic reflection qualifies");
      require(!shader_native_bindings(f.stage, samplerMask, srvMask), "SM2+ cannot opt into dynamic trios accidentally");
      require(reflection.bufferBytes[uint32_t(ShaderBuffer::Sampler)] == pixel_sampler_count * 28,
         "SM1 uses the same type/null constant layout as static samplers");
   }
   if (!std::strcmp(f.name, "ps_2_0_cube"))
      require(mapping.textures == std::set<uint32_t>{shader_texture_slot(0, 1)}, "cube resource slot");
   if (std::strstr(f.name, "cube") || std::strstr(f.name, "volume")) {
      bool typedImage = false;
      const uint32_t expectedDim = std::strstr(f.name, "cube") ? 3 : 2;
      for (size_t i = 5; i < binary.size();) {
         const uint32_t words = binary[i] >> 16;
         require(words && words <= binary.size() - i, "bounded SPIR-V instructions");
         if ((binary[i] & 0xffff) == 25 && words >= 9 && binary[i + 3] == expectedDim)
            typedImage = true; // Actual OpTypeImage cube/3D dimension, not a 2D alias.
         i += words;
      }
      require(typedImage, "actual SPIR-V cube/volume image type emitted");
   }
   if (!std::strcmp(f.name, "ps_2_0_volume"))
      require(mapping.textures == std::set<uint32_t>{shader_texture_slot(0, 2)}, "volume resource slot");
   if (!std::strcmp(f.name, "ps_3_0_flow")) {
      require(mapping.cb.count(uint32_t(ShaderBuffer::Float)), "flow float constants");
      require(mapping.cb.count(uint32_t(ShaderBuffer::Int)), "flow integer constants");
      require(mapping.cb.count(uint32_t(ShaderBuffer::Bool)), "flow bool constants");
   }
   if (out) {
      std::ofstream file(std::string(out) + "/" + f.name + ".spv", std::ios::binary);
      file.write(reinterpret_cast<const char *>(binary.data()), binary.size() * 4);
      require(file.good(), "SPIR-V file write");
   }
   std::printf("compiled %s (%zu SPIR-V words)\n", f.name, binary.size());
}

void vertex_input_controls(const char *out) {
   for (const char *name : {"vs_1_1_declared", "vs_2_0", "vs_3_0"}) {
      auto f = fixture(name);
      const std::string label = std::string(name) + "_packed_w";
      f.name = label.c_str();
      compile_fixture(f, out, {}, 3);
   }
   const Fixture relative{"vs_3_0_relative_input_packed_w", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000005, 0x900f0001,
      0x0200001f, 0x80000000, 0xe00f0000,
      0x0200002e, 0xb0010000, 0xa0000000,
      0x03000001, 0xe00f0000, 0x90e42000, 0xb0000000, 0xffff}};
   compile_fixture(relative, out, {}, 15);

   // Evaluate the actual lowered position outputs with independently supplied
   // fetched components. This checks W replacement, not hardware format decode.
   const auto source = snapshot(fixture("vs_2_0"));
   const auto identity = source->identity();
   for (uint32_t location = 0; location < 16; ++location) {
      for (bool force : {false, true}) for (float inputW : {-1.0f, 0.0f, 3.0f}) {
         auto module = source->convert();
         for (auto [it, end] = module->getDeclarations(); it != end; ++it)
            if (it->getOpCode() == ir::OpCode::eDclInput)
               module->rewriteOp(it->getDef(), ir::Op(*it).setOperand(it->getFirstLiteralOperandIndex(), location));
         require(lower_vertex_input_w(*module, force ? 3u << (2 * location) : 0), "full input-location key range");
         require(!lower_vertex_input_w(*module, 1u << (2 * location)) &&
                 !lower_vertex_input_w(*module, 2u << (2 * location)), "integer legacy classes stay invalid");
         ir::legalizeIr(*module, {});
         const float fetched[]{-17.0f, 0.125f, 99.0f, inputW};
         std::vector<std::pair<ir::SsaDef, float>> loads;
         for (auto [it, end] = module->getCode(); it != end; ++it) {
            if (it->getOpCode() != ir::OpCode::eInputLoad) continue;
            const auto &decl = module->getOpForOperand(*it, 0);
            if (decl.getOpCode() != ir::OpCode::eDclInput) continue;
            require(it->getType().isScalarType(), "legalized scalar vertex fetch");
            uint32_t c = uint32_t(decl.getOperand(decl.getFirstLiteralOperandIndex() + 1));
            if (ir::SsaDef(it->getOperand(1))) {
               const auto &address = module->getOpForOperand(*it, 1);
               require(address.isConstant() && address.getType().isScalarType(), "constant fetch component");
               c += uint32_t(address.getOperand(0));
            }
            require(c < 4 && (!force || c != 3), "packed W never reads the source's top two bits");
            loads.emplace_back(it->getDef(), fetched[c]);
         }
         for (const auto &[def, value] : loads) module->rewriteDef(def, module->makeConstant(value));
         uint32_t written = 0;
         for (auto [it, end] = module->getCode(); it != end; ++it) {
            if (it->getOpCode() != ir::OpCode::eOutputStore) continue;
            const auto &decl = module->getOpForOperand(*it, 0);
            if (decl.getOpCode() != ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1)) != ir::BuiltIn::ePosition) continue;
            const auto &address = module->getOpForOperand(*it, 1);
            const uint32_t c = address ? uint32_t(address.getOperand(0)) : 0;
            require(c < 4 && !(written & (1u << c)), "position output component");
            const uint32_t bits = evaluate_scalar(*module, ir::SsaDef(it->getOperand(2)));
            float actual; std::memcpy(&actual, &bits, 4);
            require(actual == (c == 3 && force ? 1.0f : fetched[c]), "XYZ unchanged and W selected by format key");
            written |= 1u << c;
         }
         require(written == 15, "all four position components checked");
      }
   }
   require(source->identity() == identity, "format variants preserve original shader identity");
   auto pixel = snapshot(fixture("ps_2_0"))->convert();
   require(!lower_vertex_input_w(*pixel, 3), "vertex format lowering cannot alter pixel stages");
}

void constant_controls() {
   ShaderConstants values;
   for (auto stage : {ShaderStage::Vertex, ShaderStage::Pixel}) {
      for (auto bank : {ShaderBuffer::Float, ShaderBuffer::Int, ShaderBuffer::Bool}) {
         const uint32_t limit = ShaderConstants::register_limit(stage, bank);
         uint32_t bits[4]{0x7fc01234, 0x80000000, 0, 0xffffffff};
         require(values.dirty(stage, bank), "initial constants require upload");
         values.uploaded(stage, bank);
         require(!values.dirty(stage, bank), "only completed upload clears bank");
         require(values.update(stage, bank, limit, 0, nullptr) == ConstantUpdate::Unchanged, "empty boundary update");
         require(values.update(stage, bank, limit, 1, bits) == ConstantUpdate::Invalid, "constant end bound");
         require(values.update(stage, bank, UINT32_MAX, 1, bits) == ConstantUpdate::Invalid, "constant first overflow");
         require(values.update(stage, bank, 0, UINT32_MAX, bits) == ConstantUpdate::Invalid, "constant count overflow");
         require(values.update(stage, bank, 0, 1, nullptr) == ConstantUpdate::Invalid && !values.dirty(stage, bank),
            "invalid update leaves bank unchanged");
         require(values.update(stage, bank, limit - 1, 1, bits) == ConstantUpdate::Changed, "last legal register");
         values.uploaded(stage, bank);
         require(values.update(stage, bank, limit - 1, 1, bits) == ConstantUpdate::Unchanged && !values.dirty(stage, bank),
            "exact duplicate does not trigger another GPU upload");
         require(values.bytes(stage, bank) == limit * (bank == ShaderBuffer::Bool ? 4 : 16), "API units match scalar CBV layout");
      }
   }
   const uint32_t raw[]{0, 2, 0xffffffff, 0x80000000};
   const uint32_t normalized[]{0, 1, 1, 1};
   require(values.update(ShaderStage::Vertex, ShaderBuffer::Bool, 0, 4, raw) == ConstantUpdate::Changed, "boolean truth values");
   require(!std::memcmp(values.data(ShaderStage::Vertex, ShaderBuffer::Bool), normalized, sizeof(raw)), "normalized scalar U32 bool bank");
   values.uploaded(ShaderStage::Vertex, ShaderBuffer::Bool);
   require(values.update(ShaderStage::Vertex, ShaderBuffer::Bool, 0, 4, normalized) == ConstantUpdate::Unchanged &&
      !values.dirty(ShaderStage::Vertex, ShaderBuffer::Bool), "equivalent BOOL encodings do not upload");
   uint32_t exact[]{0x7fc01234, 0x80000000, 0xff800000, 0x3f800001};
   require(values.update(ShaderStage::Vertex, ShaderBuffer::Float, 0, 1, exact) == ConstantUpdate::Changed, "float payload snapshot");
   const auto *stored = static_cast<const uint32_t *>(values.data(ShaderStage::Vertex, ShaderBuffer::Float));
   require(!std::memcmp(stored, exact, sizeof(exact)), "NaN payload, signed zero and precision are not normalized");
   exact[0] = 0;
   require(stored[0] == 0x7fc01234 && !values.dirty(ShaderStage::Pixel, ShaderBuffer::Float), "owned data and stage isolation");
   require(values.update(ShaderStage(2), ShaderBuffer::Float, 0, 1, raw) == ConstantUpdate::Invalid &&
      values.update(ShaderStage::Vertex, ShaderBuffer::Fog, 0, 1, raw) == ConstantUpdate::Invalid, "typed bank validation");
}

void buffer_controls() {
   BufferUploadState upload;
   require(!upload.ready && !upload.dirty(), "buffer starts unallocated and clean");
   for (uint32_t first : {0u, 1u, 7u, 48u, UINT32_MAX - 16}) {
      for (uint32_t bytes : {0u, 1u, 4u, 16u}) {
         upload.clean();
         upload.written(first, bytes);
         require(upload.dirty() == bool(bytes), "zero-sized writes do not dirty buffers");
         if (bytes) {
            require(upload.first == first && upload.end == first + bytes, "exact validated write interval");
            upload.written(4, 4);
            require(upload.first == (first < 4 ? first : 4) && upload.end == (first + bytes > 8 ? first + bytes : 8),
               "accumulated overlap/disjoint buffer writes");
         }
      }
   }
   upload.ready = true;
   upload.clean();
   require(upload.ready && !upload.dirty(), "successful upload clears dirty range, not allocation");
   require(resident_vertex_range(256, 16, 32) && resident_vertex_range(256, 0, 0), "direct padded/zero stride bindings");
   require(resident_vertex_range(4096, 2048, 4), "native stride boundary");
   require(!resident_vertex_range(0, 12, 0) && !resident_vertex_range(UINT32_MAX, 12, 0), "signed update-box size boundary");
   require(!resident_vertex_range(256, 12, 256) && !resident_vertex_range(256, 12, UINT64_MAX), "resident offset bounds");
   require(!resident_vertex_range(256, 2052, 0) && !resident_vertex_range(256, 14, 0), "wide/unaligned strides retain snapshot");
   require(!resident_vertex_range(256, 12, 1), "unaligned binding retains snapshot");
   require(resident_index_range(10, 2, 4) && resident_index_range(20, 4, 8), "16/32-bit index byte offsets");
   require(!resident_index_range(10, 2, 3) && !resident_index_range(20, 4, 6), "unaligned index snapshots");
   require(!resident_index_range(0, 2, 0) && !resident_index_range(UINT32_MAX, 2, 0), "index signed-box size bounds");
   require(!resident_index_range(10, 2, 10) && !resident_index_range(10, 2, UINT64_MAX), "index offset bounds");
   require(!resident_index_range(10, 0, 0) && !resident_index_range(10, 3, 0), "invalid index size never divides");
   require(index_strip_cut(UINT16_MAX, 2) && !index_strip_cut(UINT16_MAX, 4) && index_strip_cut(UINT32_MAX, 4),
      "D3D10 strip-cut values must not silently change D3D9 topology");
   const uint32_t strip32[]{UINT32_MAX-3, UINT32_MAX-1, UINT32_MAX, UINT32_MAX-2};
   IndexValidationKey window{1,0,4,4,UINT32_MAX-3,4,0};
   auto high = scan_index_window(reinterpret_cast<const uint8_t *>(strip32), window, true);
   require(high.valid && high.stripCut, "full-width strip marker selects the gather path in a representable window");
   high = scan_index_window(reinterpret_cast<const uint8_t *>(strip32), window, false);
   require(high.valid && !high.stripCut, "full-width list marker remains an ordinary vertex");
   window.minimum = 0; window.vertices = 0x100000;
   require(!scan_index_window(reinterpret_cast<const uint8_t *>(strip32), window, true).valid,
      "published 20-bit vertex window rejects out-of-range 32-bit indices");
   for (uint32_t minimum : {0u, 1u, 65535u})
      for (uint32_t vertices : {0u, 1u, 2u, 65536u})
         for (uint32_t value : {0u, 1u, 65534u, 65535u, UINT32_MAX}) {
            const bool reference = uint64_t(value) >= minimum && uint64_t(value) < uint64_t(minimum) + vertices;
            require(index_in_range(value, minimum, vertices) == reference, "index subtraction bounds match wide reference");
         }
}

void sampler_controls() {
   require(shader_sampler_type(0) == 0 && shader_sampler_type(1) == 2 && shader_sampler_type(2) == 1,
      "sampler state type maps 2D/cube/volume to compiler ABI 0/2/1");
   for (uint32_t i = 0; i < legacy_sampler_count; ++i) {
      const uint32_t ddi = i < pixel_sampler_count ? i : ddi_vertex_sampler_first + i - pixel_sampler_count;
      require(legacy_sampler_index(ddi) == i, "canonical DDI pixel/vertex sampler encoding");
      if (i >= pixel_sampler_count)
         require(legacy_sampler_index(api_vertex_sampler_first + i - pixel_sampler_count) == i, "API vertex alias matches DDI slot");
   }
   for (uint32_t dmap : {16u, 256u})
      require(legacy_displacement_sampler(dmap) && legacy_sampler_index(dmap) == legacy_sampler_count,
         "neither displacement sampler aliases VS0");
   for (uint32_t invalid : {21u, 255u, 261u, UINT32_MAX})
      require(!legacy_displacement_sampler(invalid) && legacy_sampler_index(invalid) == legacy_sampler_count,
         "invalid API/DDI sampler number rejected");
   require(legacy_sampler_count == 20 && shader_sampler_base(ShaderStage::Pixel) == 0 &&
      shader_sampler_base(ShaderStage::Vertex) == 16, "independent pixel/vertex sampler namespaces");
   for (auto stage : {ShaderStage::Vertex, ShaderStage::Pixel}) {
      uint32_t allSrv[4]{}, mixedSrv[4]{}, unused[4]{};
      require(shader_native_bindings(stage, shader_sampler_mask(stage), unused), "unused declarations need no image");
      const uint32_t count = shader_sampler_count(stage);
      for (uint32_t i = 0; i < count; ++i) {
         uint32_t srv[4]{};
         const uint32_t slot = shader_texture_slot(i, 0);
         srv[slot / 32] = 1u << (slot % 32);
         allSrv[slot / 32] |= srv[slot / 32];
         require(shader_native_bindings(stage, 1u << i, srv), "every stage-valid 2D sampler accepted");
         require(shader_texture_dimension(i, srv) == 0 && shader_texture_dimension(i, unused) == 3,
            "2D and unused reflection remain distinct");
         const uint32_t mixedSlot = shader_texture_slot(i, i % 3);
         mixedSrv[mixedSlot / 32] |= 1u << (mixedSlot % 32);
         require(!shader_native_bindings(stage, 0, srv), "orphan SRV rejected");
         for (uint32_t dimension : {1u, 2u}) {
            uint32_t other[4]{};
            const auto index = shader_texture_slot(i, dimension);
            other[index / 32] = 1u << (index % 32);
            require(shader_native_bindings(stage, 1u << i, other), "static cube/volume accepted at every slot");
            require(shader_texture_dimension(i, other) == dimension, "actual immutable dimension lookup");
            other[slot / 32] |= 1u << (slot % 32);
            require(!shader_native_bindings(stage, 1u << i, other), "dynamic/multiple dimensions rejected");
         }
         for (uint32_t bits : {3u, 5u, 6u, 7u}) {
            const uint64_t mask = uint64_t(bits) << slot;
            const uint32_t bad[4]{uint32_t(mask), uint32_t(mask >> 32), 0, 0};
            require(!shader_native_bindings(stage, 1u << i, bad), "all multi-dimension masks rejected");
            require(shader_native_bindings(stage, 1u << i, bad, true) == (stage == ShaderStage::Pixel && bits == 7),
               "only a complete pixel dynamic trio is accepted; partial and vertex trios remain invalid");
            require(shader_texture_dimension(i, bad) == (bits == 7 ? dynamic_texture_dimension : 3),
               "dynamic and invalid partial dimensions remain distinct");
         }
      }
      require(shader_native_bindings(stage, shader_sampler_mask(stage), allSrv), "all stage samplers simultaneously fit");
      require(shader_native_bindings(stage, shader_sampler_mask(stage), mixedSrv), "mixed static 2D/cube/volume slots fit");
      require(!shader_native_bindings(stage, 1u << count, allSrv), "stage sampler overflow rejected");
      allSrv[3] = 1;
      require(!shader_native_bindings(stage, shader_sampler_mask(stage), allSrv), "unmapped high SRV rejected");
   }
}

void sampler_state_controls() {
   const auto bits = [](float value) {
      uint32_t result;
      std::memcpy(&result, &value, sizeof(result));
      return result;
   };
   for (uint32_t value = 0; value < 10; ++value) {
      require(sampler_address_valid(value) == (value >= 1 && value <= 5), "all D3D9 address modes and invalid values");
      require(sampler_filter_valid(value, false) == (value >= 1 && value <= 3), "independent min/mag filter validation");
      require(sampler_filter_valid(value, true) == (value <= 2), "mip NONE/POINT/LINEAR, never anisotropic/quad");
   }
   require(!sampler_address_valid(UINT32_MAX) && !sampler_filter_valid(UINT32_MAX, false), "invalid wide sampler enum");
   for (uint32_t value : {0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u, 0xffffffffu})
      require(!sampler_bias_valid(value), "infinite/quiet/signalling NaN LOD bias rejected before state mutation");
   for (float value : {0.f, -0.f, 2.f, -2.f, 100.f, -100.f, std::numeric_limits<float>::max()})
      require(sampler_bias_valid(bits(value)) && sampler_float(bits(value)) == value, "finite DWORD float bias round trip");

   // Execute the actual common CreateSampler decoder. Every public low-bit
   // filter/reduction combination and TEXT_1BIT bit retain the old behavior.
   for (uint32_t high : {0u, 0x80000000u})
      for (uint32_t value = 0; value < 512; ++value) {
         const auto d = tgd3d::sampler_filter(high | value);
         const bool a = (value & 0x40) != 0;
         require(d.anisotropic == a && d.comparison == bool(value & 0x80), "public aniso/comparison decode unchanged");
         require(d.minLinear == (a || bool(value & 0x10)), "public min filter decode unchanged");
         require(d.magLinear == (a || bool(value & 4)), "public mag filter decode unchanged");
         require(d.mipLinear == (a || bool(value & 1)), "public mip filter decode unchanged");
      }
   for (uint32_t min = 1; min <= 3; ++min)
      for (uint32_t mag = 1; mag <= 3; ++mag)
         for (uint32_t mip = 0; mip <= 2; ++mip) {
            SamplerParameters p;
            p.minFilter = min;
            p.magFilter = mag;
            p.mipFilter = mip;
            p.maxAnisotropy = 8;
            const auto d = p.description(16, 16);
            const auto f = tgd3d::sampler_filter(d.filter);
            const bool a = min == 3 || mag == 3;
            require(f.minLinear == (min >= 2) && f.magLinear == (mag >= 2) && f.mipLinear == (mip == 2),
               "D3D9 anisotropy preserves independent point/linear/NONE axes");
            require(f.anisotropic == a && !f.comparison && d.maxAnisotropy == (a ? 8u : 1u), "effective anisotropy and no comparison");
            require(bool(d.filter & tgd3d::sampler_independent_filter_bit) == a, "private independent flag used only for legacy anisotropy");
            require(d.minLOD == 0 && d.maxLOD == (mip ? std::numeric_limits<float>::max() : 0), "no-mip clamps versus mip chain");
            auto cube = p.description(16, 16, true);
            require((cube.filter & tgd3d::sampler_non_seamless_cube_bit) &&
                    !(d.filter & tgd3d::sampler_non_seamless_cube_bit), "legacy cube mode is explicit");
            const auto cf = tgd3d::sampler_filter(cube.filter);
            require(cf.minLinear == f.minLinear && cf.magLinear == f.magLinear && cf.mipLinear == f.mipLinear &&
                    cf.anisotropic == f.anisotropic && cf.comparison == f.comparison, "cube edge mode preserves filter axes");
            cube.filter &= ~tgd3d::sampler_non_seamless_cube_bit;
            require(cube == d, "cube edge mode preserves all other effective sampler fields");
         }
   SamplerParameters p;
   const auto initial = p.description(16, 16);
   require(initial.filter == 0 && initial.addressU == 1 && initial.addressV == 1 && initial.addressW == 1 &&
      initial.maxAnisotropy == 1 && initial.bias == 0 && initial.minLOD == 0 && initial.maxLOD == 0 &&
      initial.border == std::array<float, 4>{}, "native sampler defaults");
   p.maxAnisotropy = 8;
   p.borderColor = 0x80402010;
   p.srgb = true;
   require(p.description(16, 16) == initial, "inactive anisotropy/border and sRGB view do not rebuild sampler");
   p.lodBias = bits(-0.f);
   require(p.description(16, 16) == initial, "signed zero bias is same effective sampler");
   for (uint32_t axis = 0; axis < 3; ++axis) {
      SamplerParameters color = p;
      (axis == 0 ? color.addressU : axis == 1 ? color.addressV : color.addressW) = 4;
      const auto d = color.description(16, 16);
      require(d.border == std::array<float, 4>{64.f / 255, 32.f / 255, 16.f / 255, 128.f / 255}, "ARGB border to normalized RGBA on any axis");
      require(d != initial, "active border is part of actual sampler identity");
   }
   p.minFilter = 3;
   p.maxMip = 3;
   p.lodBias = bits(20.f);
   auto d = p.description(4, 16);
   require(d.maxAnisotropy == 4 && d.bias == 16 && d.minLOD == 0 && d.maxLOD == 0, "physical aniso/bias limits and disabled mip chain");
   for (uint32_t level : {0u, 1u, 2u, 3u, UINT32_MAX}) {
      auto noMip = p;
      noMip.maxMip = level;
      require(noMip.description(4, 16) == d, "NONE ignores MAXMIPLEVEL without changing the effective sampler");
   }
   p.lodBias = bits(30.f);
   require(p.description(4, 16) == d, "different raw clamped bias retains sampler identity");
   p.lodBias = bits(-20.f);
   require(p.description(4, 16).bias == -16, "negative bias clamp");
   p.mipFilter = 1;
   require(p.description(4, 16).minLOD == 3 && p.description(4, 16).maxLOD == std::numeric_limits<float>::max(),
      "point mip re-enables the chain with the retained MAXMIPLEVEL");
   require(p.description(0, 0).maxAnisotropy == 1 && p.description(0, 0).bias == 0, "unit anisotropy lower bound even in zero-cap fixture");
}

void texture_layout_controls() {
   for (uint32_t levels = 1; levels <= 32; ++levels) {
      require(texture_subresource_count(levels, false) == levels, "2D subresource count preserved");
      require(texture_subresource_count(levels, true) == 6 * levels, "all six face mip chains counted");
   }
   for (uint32_t invalid : {0u, 33u, UINT32_MAX})
      require(!texture_subresource_count(invalid, true), "invalid levels rejected before multiplication");
   for (uint32_t size : {1u, 2u, 3u, 4u, 7u, 16384u}) {
      uint32_t maximum = 1;
      while ((size >> maximum) && maximum < 31) ++maximum;
      for (uint32_t levels = 1; levels <= maximum; ++levels) {
         const auto count = texture_subresource_count(levels, true);
         require(texture_shape_valid(size, size, levels, count, true, 16384), "square partial/full NPOT cube chain accepted");
         require(!texture_shape_valid(size, size, levels, count - 1, true, 16384) &&
                 !texture_shape_valid(size, size, levels, count + 1, true, 16384), "incomplete/extra cube faces rejected");
         require(!texture_shape_valid(size, size, levels, count, true, size - 1), "device limit checked");
      }
      require(!texture_shape_valid(size, size, maximum + 1, 6 * (maximum + 1), true, 16384), "excess mip levels rejected");
   }
   require(!texture_shape_valid(4, 2, 2, 12, true, 16384), "nonsquare cube rejected");
   require(texture_shape_valid(4, 2, 2, 2, false, 16384), "nonsquare 2D remains valid");
   require(!texture_shape_valid(0, 4, 1, 6, true, 16384) &&
           !texture_shape_valid(4, 0, 1, 6, true, 16384), "empty dimensions rejected");
   require(!texture_shape_valid(UINT32_MAX, UINT32_MAX, 32, 192, true, UINT32_MAX), "row byte overflow rejected");
   require(!texture_shape_valid(1, UINT32_MAX, 32, 32, false, UINT32_MAX), "signed rectangle height checked");
   require(!texture_shape_valid(4, 4, UINT32_MAX, 0, true, 16384), "invalid level count cannot alias empty storage");
}

void texture_block_controls()
{
   require(texture_blocks(1, 4) == 1 && texture_blocks(4, 4) == 1 && texture_blocks(5, 4) == 2 &&
      texture_blocks(UINT32_MAX, 4) == 1073741824u, "encoded rows include mip tails without addition overflow");
   require(texture_region_valid(4, 0, 12, 8, 12, 8, 4), "aligned compressed region");
   require(texture_region_valid(0, 0, 3, 2, 3, 2, 4), "full sub-block mip tail");
   require(texture_region_valid(4, 0, 6, 4, 6, 4, 4), "right-edge partial encoded block");
   require(!texture_region_valid(1, 0, 4, 4, 8, 8, 4) && !texture_region_valid(0, 1, 4, 4, 8, 8, 4) &&
      !texture_region_valid(0, 0, 6, 4, 8, 8, 4) && !texture_region_valid(0, 0, 4, 6, 8, 8, 4), "interior partial blocks rejected");
   require(!texture_region_valid(0, 0, 0, 4, 8, 8, 4) && !texture_region_valid(0, 0, 12, 4, 8, 8, 4), "empty/out-of-range compressed region");
   uint32_t sx = 2, sy = 0, dx = 2, dy = 0, width = 4, height = 4;
   require(texture_align_copy(6, 4, 6, 4, 4, sx, sy, dx, dy, width, height) &&
      sx == 0 && dx == 0 && width == 6 && height == 4, "scaled NPOT dirty region expands to matching blocks");
   sx = dx = 1; sy = dy = 1; width = 2; height = 1;
   require(texture_align_copy(3, 2, 3, 2, 4, sx, sy, dx, dy, width, height) &&
      !sx && !sy && !dx && !dy && width == 3 && height == 2, "dirty tail covers its one physical block");
   sx = 2; sy = dx = dy = 0; width = height = 4;
   require(!texture_align_copy(8, 8, 8, 8, 4, sx, sy, dx, dy, width, height), "unaligned translated encoded texels cannot be silently relocated");
   sx = 4; dx = 8; sy = dy = 0; width = height = 4;
   require(texture_align_copy(16, 8, 16, 8, 4, sx, sy, dx, dy, width, height) &&
      sx == 4 && dx == 8 && width == 4 && height == 4, "aligned block translation preserved");
   sx = dx = UINT32_MAX - 7; sy = dy = 0; width = 7; height = 1;
   require(texture_align_copy(UINT32_MAX, 1, UINT32_MAX, 1, 4, sx, sy, dx, dy, width, height) &&
      width == 7 && sx == UINT32_MAX - 7, "large last block rounds without uint32 wrap");
   sx = 1; dx = 3; sy = dy = 0; width = 2; height = 1;
   require(texture_align_copy(5, 2, 5, 2, 1, sx, sy, dx, dy, width, height) &&
      sx == 1 && dx == 3 && width == 2, "uncompressed copy remains texel exact");
}

void texture_volume_controls() {
   require(texture_shape_valid(1, 1, 4, 4, false, 2048, 8), "depth determines legal volume mip count");
   require(texture_shape_valid(7, 3, 3, 3, false, 2048, 5), "NPOT volume chain is not a mip array of slices");
   require(!texture_shape_valid(7, 3, 4, 4, false, 2048, 5), "excess volume mips rejected");
   require(!texture_shape_valid(4, 4, 3, 18, true, 2048, 4), "cube and volume dimensions cannot mix");
   require(!texture_shape_valid(4, 4, 3, 3, false, 2048, 0) &&
           !texture_shape_valid(4, 4, 3, 3, false, 2048, 2049), "empty/out-of-limit depth rejected");
   require(!texture_shape_valid(1, 1, 32, 32, false, UINT32_MAX, UINT32_MAX), "signed box depth bounded");
   // Independent small-address arithmetic covers padded rows and slice gaps,
   // exact last texel, one-too-short pitch and modeled x86 pointer wrapping.
   for (uint32_t bytes : {4u, 8u})
      for (uint32_t rows : {1u, 2u, 3u})
         for (uint32_t slices : {1u, 2u, 3u})
            for (uint32_t rowPitch : {bytes - 1, bytes, bytes + 4}) {
               const uint32_t rowSpan = (rows - 1) * rowPitch + bytes;
               for (uint32_t slicePitch : {0u, rowSpan - 1, rowSpan, rowSpan + 8})
                  for (uint64_t address : {uint64_t(0x1000), uint64_t(UINT32_MAX) - 31}) {
                     const uint64_t last = address + uint64_t(slices - 1) * slicePitch + rowSpan - 1;
                     const bool valid = rowPitch >= bytes && (slices == 1 || slicePitch >= rowSpan) && last <= UINT32_MAX;
                     require(texture_memory_valid(bytes, rows, slices, rowPitch, slicePitch, address, UINT32_MAX) == valid,
                        "actual production span helper matches independent x86 address oracle");
                  }
            }
   require(texture_memory_valid(8, 2, 2, 16, 24, 0x1000, 0x102f), "last addressed byte, not trailing padding");
   require(!texture_memory_valid(8, 2, 2, 16, 24, 0x1000, 0x102e), "one missing byte rejected");
   require(texture_memory_valid(4, 1, 1, 4, 0, UINT64_MAX - 3, UINT64_MAX), "exact 64-bit last byte accepted");
   require(!texture_memory_valid(4, 1, 1, 4, 0, UINT64_MAX - 2, UINT64_MAX), "64-bit pointer wrap rejected");
   require(texture_memory_valid(4, 1, 2, 4, 4, UINT64_MAX - 7, UINT64_MAX), "exact 64-bit last slice accepted");
   require(!texture_memory_valid(4, 1, 2, 4, 4, UINT64_MAX - 6, UINT64_MAX), "64-bit slice wrap rejected");
   require(!texture_memory_valid(4, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 1, UINT64_MAX), "huge row/slice products cannot wrap");
   require(!texture_memory_valid(0, 1, 1, 4, 4, 1, UINT64_MAX) &&
           !texture_memory_valid(4, 0, 1, 4, 4, 1, UINT64_MAX) &&
           !texture_memory_valid(4, 1, 0, 4, 4, 1, UINT64_MAX), "empty memory extents rejected");
   require(!texture_memory_valid(4, 1, 1, 4, 0, 0, UINT64_MAX) &&
           !texture_memory_valid(4, 1, 1, 4, 0, uint64_t(UINT32_MAX) + 1, UINT32_MAX), "null/out-of-model pointer rejected");
}

void link_controls(const char *out) {
   auto vs = snapshot(fixture("vs_3_0_custom"));
   auto ps = snapshot(fixture("ps_3_0_custom"));
   auto vs2 = snapshot(fixture("vs_3_0_custom_reordered"));
   const auto ordered = snapshot(fixture("vs_3_0_input_order"))->reflection();
   require(ordered && ordered->attributeCount == 2, "vertex input semantic metadata");
   for (const auto &input : {ordered->attributes[0], ordered->attributes[1]})
      require((input.usage == 10 && input.location == 0) || (input.usage == 0 && input.location == 1),
         "vertex declaration links semantic to actual location, not v-register index");
   const auto producer = vs->reflection(); // Covers lazy metadata after a cache shortcut.
   const auto producer2 = vs2->reflection();
   require(bool(producer) && bool(producer2), "producer interfaces");
   require(vs->reflection() == producer && producer->outputIdentity == shader_link_identity(*producer->outputs),
      "stable cached full output identity avoids serialization on each draw");
   auto linked = ShaderSource::link_pixel(ps, producer->outputs);
   auto linked2 = ShaderSource::link_pixel(ps, producer2->outputs);
   require(bool(linked) && bool(linked2) && linked->code().data() == ps->code().data(), "links share immutable tokens");
   require(linked->identity() != ps->identity() && linked->identity() != linked2->identity(), "semantic source identity");
   const auto inputs = linked->reflection();
   const auto inputs2 = linked2->reflection();
   require(bool(inputs) && bool(inputs2), "linked interfaces");
   for (const char *name : {"tangent", "binormal"}) {
      const auto semantic = ir::IoSemantic{name, 0};
      const auto a = producer->outputs->getLocationForSemantic(semantic);
      const auto b = inputs->inputs->getLocationForSemantic(semantic);
      const auto c = producer2->outputs->getLocationForSemantic(semantic);
      const auto d = inputs2->inputs->getLocationForSemantic(semantic);
      require(a && b && c && d && a->getLocationIndex() == b->getLocationIndex() &&
         c->getLocationIndex() == d->getLocationIndex() && a->getLocationIndex() != c->getLocationIndex(),
         "semantic linking is independent of declaration order");
   }
   require(!snapshot(fixture("vs_1_1"))->explicit_vertex_inputs() &&
      snapshot(fixture("vs_1_1_declared"))->explicit_vertex_inputs(), "implicit VS1 register semantics are not guessed at draw time");
   require(ShaderSource::link_pixel(linked, producer2->outputs)->identity() == linked2->identity(), "relink canonicalizes the base snapshot");
   require(!ShaderSource::link_pixel(vs, producer->outputs), "pixel-only link specialization");
   auto missing = ShaderSource::link_pixel(ps, std::make_shared<const ir::IoMap>());
   require(missing && missing->reflection()->inputs->getCount() == 0, "absent producer semantics lower to zero, not undefined locations");
   Fixture a = fixture("ps_3_0_custom"), b = a, c = a;
   a.name = "ps_3_0_linked"; b.name = "ps_3_0_linked_reordered"; c.name = "ps_3_0_linked_missing";
   compile_fixture(a, out, linked);
   compile_fixture(b, out, linked2);
   compile_fixture(c, out, missing);
   const auto texProducer = snapshot(fixture("vs_2_0_texcoord"))->reflection();
   const auto texSource = snapshot(fixture("ps_2_0_texture_modulate"));
   require(texProducer && texProducer->outputs, "native textured vertex interface");
   const auto texLinked = ShaderSource::link_pixel(texSource, texProducer->outputs);
   require(bool(texLinked), "native 2D texture stage links");
   const auto texInterface = texLinked->reflection();
   require(texInterface && texInterface->inputs, "native textured pixel interface");
   const auto produced = texProducer->outputs->getLocationForSemantic({"texcoord", 0});
   const auto consumed = texInterface->inputs->getLocationForSemantic({"texcoord", 0});
   require(produced && consumed && produced->getLocationIndex() == consumed->getLocationIndex(),
      "SM2 texture coordinates remain a real linked varying");
   require(texInterface->bufferBytes[uint32_t(ShaderBuffer::Sampler)] == 16 * 7 * 4 &&
      texInterface->bufferBytes[uint32_t(ShaderBuffer::Float)] == 224 * 16,
      "texture sampler U32 state and pixel float constants use separate ABI banks");
   Fixture tex = fixture("ps_2_0_texture_modulate");
   tex.name = "ps_2_0_texture_linked_modulate";
   compile_fixture(tex, out, texLinked);
   const auto vertexSampled = snapshot(fixture("vs_3_0_sampler3"))->reflection();
   require(vertexSampled && vertexSampled->outputs, "vertex sampling producer interface");
   const auto pixelSampled = ShaderSource::link_pixel(snapshot(fixture("ps_3_0_sampler15")), vertexSampled->outputs);
   require(bool(pixelSampled), "vertex-to-pixel sampling link");
   Fixture high = fixture("ps_3_0_sampler15");
   high.name = "ps_3_0_sampler15_linked";
   compile_fixture(high, out, pixelSampled);
   const auto cubeProducer = snapshot(fixture("vs_3_0_cube_sampler3"))->reflection();
   require(cubeProducer && cubeProducer->outputs, "cube vertex sampling producer interface");
   Fixture cube = fixture("ps_3_0_cube_sampler15");
   cube.name = "ps_3_0_cube_sampler15_linked";
   auto cubeLinked = ShaderSource::link_pixel(snapshot(cube), cubeProducer->outputs);
   require(bool(cubeLinked), "cube VS to cube PS semantic link");
   compile_fixture(cube, out, cubeLinked);
   const auto volumeProducer = snapshot(fixture("vs_3_0_volume_sampler3"))->reflection();
   require(volumeProducer && volumeProducer->outputs, "volume vertex sampling producer interface");
   Fixture volume = fixture("ps_3_0_volume_sampler15");
   volume.name = "ps_3_0_volume_sampler15_linked";
   auto volumeLinked = ShaderSource::link_pixel(snapshot(volume), volumeProducer->outputs);
   require(bool(volumeLinked), "volume VS to volume PS semantic link");
   compile_fixture(volume, out, volumeLinked);
}

void predicate_controls(const char *out) {
   for (uint32_t major : {2u,3u}) for (auto stage : {ShaderStage::Vertex, ShaderStage::Pixel}) {
      for (uint32_t opcode : {1u,0x28u,0x1au,0x60u}) {
         for (uint32_t component = 0; component < 4; ++component) {
            for (bool negate : {false, true}) {
               const std::string name = std::string(stage == ShaderStage::Vertex ? "vs" : "ps") +
                  "_" + std::to_string(major) + "_0_pred_oracle_" + std::to_string(opcode) + "_" + std::to_string(component) + (negate ? "_not" : "");
               const auto f = predicate_flow(name.c_str(), stage, opcode, component, negate, true, major);
               // SETP has the known vector (true,false,true,false). IF/CALLNZ
               // select 3 when taken; BREAKP retains 2 when taken before MOV.
               const bool taken = (!(component & 1)) != negate;
               const bool wroteThree = opcode == 0x60 ? !taken : taken;
               compile_fixture(f, out, {}, 0, wroteThree ? 0x40400000 : 0x40000000);
               const auto source = snapshot(f);
               require(source->identity().size() == 20 + f.code.size() * 4,
                  "newly accepted predicate sources use the exact bytecode identity; no older successful cache entry exists");
            }
         }
         const auto original = predicate_flow("predicate_invalid", stage, opcode, 0, false, false, major);
         const auto position = std::find(original.code.begin(), original.code.end(), 0xb0001000u);
         require(position != original.code.end(), "flow predicate operand located");
         const auto offset = size_t(position - original.code.begin());
         for (uint32_t invalid : {0xb0e41000u, 0xb0001001u, 0xb1001000u, 0xb0003000u,
                                 0xa0000000u, 0x90000000u, 0xb0005000u}) {
            if (opcode == 1 && invalid == 0xb0e41000u) continue; // Per-component MOV predication permits p0.xyzw.
            auto bad = original;
            bad.code[offset] = invalid;
            ShaderError error;
            require(!ShaderSource::snapshot(bad.code.data(), bad.code.size() * 4, stage, error) &&
               error == ShaderError::Invalid, "bad predicate swizzle/index/modifier/relative/type/reserved bits rejected");
         }
         if (opcode == 0x60) {
            auto bad = original;
            bad.code[offset] = 0xe0e40800; // b0 is legal for IF/CALLNZ, never BREAKP.
            ShaderError error;
            require(!ShaderSource::snapshot(bad.code.data(), bad.code.size() * 4, stage, error), "BREAKP requires p0");
         }
      }
   }
}

void invalid_controls() {
   QuietLog log;
   ShaderError error;
   const auto &f = fixture("vs_3_0");
   require(!ShaderSource::snapshot(nullptr, 8, f.stage, error), "null bytes");
   require(!ShaderSource::snapshot(f.code.data(), max_shader_bytes + 4, f.stage, error), "size budget before copy");
   require(!ShaderSource::snapshot(f.code.data(), f.code.size() * 4 - 1, f.stage, error), "unaligned byte length");
   require(!ShaderSource::snapshot(f.code.data(), f.code.size() * 4, ShaderStage::Pixel, error), "stage mismatch");
   for (const auto &fixture : fixtures) {
      for (size_t bytes = 0; bytes < fixture.code.size() * 4; ++bytes)
         require(!ShaderSource::snapshot(fixture.code.data(), bytes, fixture.stage, error), "all truncated prefixes rejected");
   }
   for (uint32_t mask : {0u, 2u, 4u, 5u, 8u, 9u, 13u}) {
      std::vector<uint32_t> words{0xffff0200};
      for (uint32_t i = 0; i < 4; ++i)
         if (mask & (1u << i)) words.insert(words.end(), {0x02000001, 0x800f0800 | i, 0xa0e40000});
      words.push_back(0xffff);
      require(!ShaderSource::snapshot(words.data(), words.size() * 4, ShaderStage::Pixel, error) &&
              error == ShaderError::Invalid, "SM2 requires contiguous outputs starting at oC0");
   }
   auto reject = [&](std::vector<uint32_t> code) {
      require(!ShaderSource::snapshot(code.data(), code.size() * 4, ShaderStage::Vertex, error), "malformed source rejected");
      require(error == ShaderError::Invalid, "invalid result classified");
   };
   reject({0xfffe0300, 0x7ffffffe, 0xffff}); // oversized comment
   reject({0xfffe0300, 0x0000002b, 0xffff}); // unmatched endif
   reject({0xfffe0202, 0x02000001, 0xc00f0000, 0xa0e40000, 0xffff}); // unknown minor
   reject({0xfffe0201, 0x02000001, 0xc00f0000, 0xa0e40100, 0xffff}); // c256
   reject({0xfffe0201, 0x02000001, 0xc00f0000, 0xb0e40800, 0xffff}); // software constant bank
   reject({0xfffe0200, 0x0200001b, 0xf0e40801, 0xf0e40000, 0x1d, 0xffff}); // aL1
   reject({0xfffe0200, 0x0200001b, 0xf1e40800, 0xf0e40000, 0x1d, 0xffff}); // modified aL
   reject({0xfffe0201, 0x03000001, 0xc00f0000, 0xa0e42000, 0xf0e40800, 0xffff}); // no enclosing LOOP
   reject({0xfffe0201, 0x03000001, 0xc00f0000, 0xa0e42000, 0xf0000800, 0xffff}); // same scalar aL, .xxxx
   reject({0xfffe0201, 0x01000026, 0xf0e40000, 0x03000001, 0xc00f0000, 0xa0e42000, 0xf0000800, 0x27, 0xffff}); // REP has no aL
   reject({0xfffe0201, 0x0200001f, 0x80000005, 0xe00f0000, 0xffff}); // dcl_texcoord o0
   reject({0xfffe0201, 0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40800, 0xffff}); // texldl r0, c0, s0
   reject({0xfffe0201, 0x0200001f, 0x90000000, 0xa00f0800, 0xffff}); // dcl_2d s0
   reject({0xfffe0201, 0x02000025, 0x80030000, 0xa0000000, 0xffff}); // SM3 single-source sincos
   reject({0xfffe0201, 0x02000001, 0xf00f0800, 0x80e40000, 0xffff}); // mov aL, r0
   reject({0xfffe0101, 0x1b, 0xf0e40800, 0xf0e40000, 0x1d, 0xffff}); // vs_1_1 loop
   const uint32_t ps2Loop[]{0xffff0200, 0x0200001b, 0xf0e40800, 0xf0e40000, 0x1d,
      0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   require(!ShaderSource::snapshot(ps2Loop, sizeof(ps2Loop), ShaderStage::Pixel, error) &&
           error == ShaderError::Invalid, "ps_2_0 has no LOOP instruction");
   reject({0xfffe0200, 0x0200001b, 0xf0e40800, 0xf0e40000,
      0x03000001, 0xc00f0000, 0xa0e42000, 0xf0550800, 0x1d, 0xffff}); // c[aL.y]
   reject({0xfffe0300, 0x0000002a, 0xffff}); // unmatched else
   reject({0xfffe0300, 0x0000002c, 0xffff}); // break outside loop
   reject({0xfffe0300, 0x01000019, 0xa0e41000, 0xffff}); // missing call label
   reject({0xfffe0300, 0x0100001e, 0xa0e41000, 0x01000019, 0xa0e41000, 0x1c, 0xffff}); // recursion
   reject({0xfffe0300, 0x0200001f, 0x80000000, 0x900f0000,
                       0x0200001f, 0x80000000, 0x900f0000, 0xffff});
   reject({0xfffe0300, 0x02000001, 0xe00f0000, 0xa0e40100, 0xffff}); // c256
   reject({0xfffe0200, 0x02000001, 0x800f0020, 0xa0e40000, 0x02000001, 0xc00f0000, 0x80e40020, 0xffff}); // r32
   reject({0xfffe0101, 1, 0x800f000c, 0xa0e40000, 1, 0xc00f0000, 0x80e4000c, 0xffff}); // VS1 still has 12 temps
   reject({0xfffe0300, 0x03000001, 0xe00f0000, 0xa0e40000, 0, 0xffff}); // extra operand
   reject({0xfffe0300, 0xffff}); // missing declared POSITION0 would assert in the converter
   reject({0xfffe0300, 0xffff, 0}); // trailing bytes
   reject({0xfffe0300, 0x03000042, 0x800f0000, 0xa0e40000, 0x80e4001f, 0xffff}); // sample through r31
   reject({0xfffe0300, 0x0200001b, 0xf0000800, 0xa0e40000, 0x1d, 0xffff}); // loop needs i0, not c0
   reject({0xfffe0300, 0x0301005e, 0x800f0000, 0xa0000000, 0xa0000001, 0xffff}); // setp must write p0
   reject({0xfffe0300, 0x02000001, 0x80000000, 0xa0e40000, 0xffff}); // empty destination mask
   reject({0xfffe0300, 0x02000025, 0x800f0000, 0xa0e40000, 0xffff}); // sincos mask/swizzle
   reject({0xfffe0300, 0x02000001, 0x800f0000, 0xa0e42000, 0xb0002000, 0xffff}); // nested relative address
   reject({0xfffe0300, 0x02000001, 0x800f0000, 0x90e42000, 0xb0000000, 0xffff}); // undeclared relative input
   reject({0xfffe0300, 0x02000001, 0x800f0000, 0xa0e40000,
                       0x0200001f, 0x80000000, 0x900f0000, 0xffff}); // late declaration
   reject({0xfffe0300, 0x01000060, 0xb0001000, 0xffff}); // breakp outside loop
   // Probe all opcode values with a zero-operand stream. Only structural
   // snapshots are requested; this is not a complete semantic shader verifier.
   for (uint32_t opcode = 0; opcode < 65536; ++opcode) {
      const uint32_t words[]{0xfffe0300, opcode, 0xffff};
      auto source = ShaderSource::snapshot(words, sizeof(words), ShaderStage::Vertex, error);
      require(source ? error == ShaderError::None : error == ShaderError::Invalid || error == ShaderError::Unsupported,
         "opcode scan result");
   }
   auto original = f;
   auto owned = snapshot(original);
   const auto identity = owned->identity();
   original.code[0] = 0;
   require(owned->code() == f.code && owned->identity() == identity, "owned snapshot stable");
   require(identity.size() == 20 + f.code.size() * 4 && !std::memcmp(identity.data(), "TGSM3", 5), "typed cache identity");
   auto sparse = snapshot(fixture("ps_3_0_rt3"));
   const auto sparseIdentity = sparse->identity();
   const size_t tag = 20 + sparse->code().size() * 4;
   require(sparseIdentity.size() == tag + 8 && !std::memcmp(sparseIdentity.data() + tag, "NOC0", 4),
      "absent oC0 compiler fix has a scoped cache identity");
   auto sparseLinked = ShaderSource::link_pixel(sparse, owned->reflection()->outputs);
   const auto linkedIdentity = sparseLinked->identity();
   require(linkedIdentity.size() > sparseIdentity.size() &&
      !std::memcmp(linkedIdentity.data(), sparseIdentity.data(), sparseIdentity.size()), "linked source retains no-color0 cache revision");
   auto changed = f;
   changed.code[changed.code.size() - 2] ^= 1; // different valid source constant
   require(snapshot(changed)->identity() != identity, "bytecode changes cache identity");
}
}

static void multisample_controls() {
   using namespace tgd3d::legacy9;
   struct Mode { uint32_t available, mask, levels, counts[3]; };
   const Mode modes[]{
      {0,0,0,{}}, {1,0,0,{}}, {2,3,1,{2}}, {5,9,1,{4}},
      {9,129,1,{8}}, {13,137,2,{4,8}}, {15,139,3,{2,4,8}},
      {0xfffffff0u,0,0,{}}, {0xffffffffu,139,3,{2,4,8}},
   };
   for (const auto &mode : modes) {
      require(multisample_type_mask(mode.available)==mode.mask,"D3D9 FORMATOP sample-type bits");
      require(multisample_quality_levels(mode.available,1)==mode.levels,"NONMASKABLE quality count");
      for (uint32_t quality=0;quality<mode.levels;++quality)
         require(multisample_count(mode.available,1,quality)==mode.counts[quality],"NONMASKABLE quality selects actual sample count");
      require(!multisample_count(mode.available,1,mode.levels),"quality index past available modes rejected");
      for (uint32_t type : {0u,1u,2u,4u,8u,3u,5u,16u,UINT32_MAX})
         require(!multisample_count(mode.available,type,UINT32_MAX),"oversized quality never wraps to a mode");
   }
   require(multisample_count(15,0,0)==1 && !multisample_count(15,0,1),"NONE has exactly its single-sample mode");
   require(multisample_count(15,2,0)==2 && multisample_count(15,4,0)==4 && multisample_count(15,8,0)==8,"explicit maskable sample counts");
   for (uint32_t type : {3u,5u,6u,7u,9u,16u,UINT32_MAX})
      require(!multisample_quality_levels(15,type) && !multisample_count(15,type,0),"unsupported sample counts rejected");
}

void legacy9_shader_contracts() {
   for (const auto &fixture : fixtures) compile_fixture(fixture, nullptr);
   predicate_controls(nullptr);
   vertex_input_controls(nullptr);
   link_controls(nullptr);
   sampler_controls();
   sampler_state_controls();
   buffer_controls();
   texture_layout_controls();
   texture_volume_controls();
   texture_block_controls();
   multisample_controls();
   constant_controls();
   invalid_controls();
   std::printf("legacy9 shader: %zu CPU assertions passed; no Windows/GPU execution\n", checks);
}

#ifdef TGD3D_LEGACY9_SHADER_STANDALONE
int main(int argc, char **argv) {
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   const char *out = argc == 2 ? argv[1] : nullptr;
   for (const auto &fixture : fixtures) compile_fixture(fixture, out);
   predicate_controls(out);
   vertex_input_controls(out);
   link_controls(out);
   sampler_controls();
   sampler_state_controls();
   buffer_controls();
   texture_layout_controls();
   texture_volume_controls();
   texture_block_controls();
   multisample_controls();
   constant_controls();
   invalid_controls();
   std::printf("legacy9 shader: %zu CPU assertions passed; no Windows/GPU execution\n", checks);
}
#endif
