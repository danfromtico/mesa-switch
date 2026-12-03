/* SPDX-License-Identifier: MIT */
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_line.h"

#include "ir/ir_builder.h"
#include "ir/passes/ir_pass_lower_io.h"
#include "sm3/sm3_converter.h"
#include "sm3/sm3_parser.h"
#include "sm3/sm3_resources.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <set>
#include <utility>

namespace tgd3d::legacy9 {
namespace {
using namespace dxbc_spv;
using sm3::OpCode;
using sm3::OperandKind;
using sm3::RegisterType;
static_assert(shader_sampler_type(0) == uint32_t(sm3::SamplerStateType::eTexture2D));
static_assert(shader_sampler_type(1) == uint32_t(sm3::SamplerStateType::eTextureCube));
static_assert(shader_sampler_type(2) == uint32_t(sm3::SamplerStateType::eTexture3D));

RegisterType register_type(uint32_t token)
{
   return RegisterType(((token >> 28) & 7) | ((token >> 8) & 24));
}

bool register_in_range(uint32_t token, const sm3::ShaderInfo &info)
{
   const bool vs = info.getType() == sm3::ShaderType::eVertex;
   const auto [major, minor] = info.getVersion();
   const uint32_t index = token & 0x7ff;
   uint32_t limit = 0;
   switch (register_type(token)) {
   case RegisterType::eTemp: limit = vs ? (major < 2 ? 12 : 32) : major == 1 ? (minor < 4 ? 2 : 6) : 32; break;
   case RegisterType::eInput: limit = vs ? 16 : major >= 3 ? 10 : 2; break;
   case RegisterType::eConst: limit = vs ? 256 : major >= 3 ? 224 : major == 2 ? 32 : 8; break;
   case RegisterType::eAddr: limit = vs ? 1 : major == 1 ? (minor < 4 ? 4 : 6) : major == 2 ? 8 : 0; break;
   case RegisterType::eRasterizerOut: limit = vs && major < 3 ? 3 : 0; break;
   case RegisterType::eAttributeOut: limit = vs && major < 3 ? 2 : 0; break;
   case RegisterType::eOutput: limit = vs ? (major < 3 ? 8 : 12) : 0; break;
   case RegisterType::eConstInt: case RegisterType::eConstBool: limit = major >= 2 ? 16 : 0; break;
   case RegisterType::eColorOut: limit = !vs && major >= 2 ? 4 : 0; break;
   case RegisterType::eDepthOut: limit = !vs && major >= 2 ? 1 : 0; break;
   case RegisterType::eSampler: limit = vs ? (major >= 3 ? 4 : 0) : major >= 2 ? 16 : 0; break;
   case RegisterType::eLoop: limit = major >= 2 ? 1 : 0; break;
   case RegisterType::ePredicate: limit = major >= 2 ? 1 : 0; break;
   case RegisterType::eMiscType: limit = !vs && major >= 3 ? 2 : 0; break;
   case RegisterType::eLabel: limit = major >= 2 ? 2048 : 0; break;
   default: return false; // SWVP c2048+ and internal-only register files are not HW bytecode.
   }
   return (token & 0x80000000u) && index < limit;
}

bool writable(RegisterType type, OpCode op, bool vs)
{
   if (op == OpCode::eDef) return type == RegisterType::eConst;
   if (op == OpCode::eDefI) return type == RegisterType::eConstInt;
   if (op == OpCode::eDefB) return type == RegisterType::eConstBool;
   if (op == OpCode::eLoop) return type == RegisterType::eLoop;
   if (op == OpCode::eLabel) return type == RegisterType::eLabel;
   if (op == OpCode::eMova) return vs && type == RegisterType::eAddr;
   if (op == OpCode::eSetP) return type == RegisterType::ePredicate;
   if (op == OpCode::eDcl)
      return type == RegisterType::eInput || type == RegisterType::eOutput ||
             type == RegisterType::eSampler || (!vs && (type == RegisterType::eTexture || type == RegisterType::eMiscType));
   switch (type) {
   case RegisterType::eTemp: case RegisterType::eAddr: return true;
   case RegisterType::eRasterizerOut: case RegisterType::eAttributeOut: case RegisterType::eOutput: return vs;
   case RegisterType::eColorOut: case RegisterType::eDepthOut: return !vs;
   case RegisterType::ePredicate: return op == OpCode::eSetP;
   default: return false;
   }
}

bool opcode_stage(OpCode op, bool vs, uint32_t major, uint32_t minor)
{
   switch (op) {
   case OpCode::eTexCrd: case OpCode::eCnd: return !vs && major == 1;
   case OpCode::eTexBem: case OpCode::eTexBemL: case OpCode::eTexReg2Ar: case OpCode::eTexReg2Gb:
   case OpCode::eTexReg2Rgb: case OpCode::eTexM3x2Pad: case OpCode::eTexM3x2Tex:
   case OpCode::eTexM3x3Pad: case OpCode::eTexM3x3Tex: case OpCode::eTexM3x3Spec:
   case OpCode::eTexM3x3VSpec: case OpCode::eTexDp3Tex: case OpCode::eTexM3x2Depth:
   case OpCode::eTexDp3: case OpCode::eTexM3x3: return !vs && major == 1 && minor < 4;
   case OpCode::eBem: case OpCode::eTexDepth: return !vs && major == 1 && minor == 4;
   case OpCode::eTexKill: case OpCode::eTexLd: return !vs;
   case OpCode::eDsX: case OpCode::eDsY: case OpCode::eTexLdd: return !vs && major >= 2;
   case OpCode::eTexLdl: return major >= 3;
   case OpCode::eLoop: case OpCode::eEndLoop: return vs ? major >= 2 : major >= 3;
   case OpCode::eSetP: case OpCode::eBreakP: return major >= 2;
   case OpCode::eMova: return vs && major >= 2;
   case OpCode::eDcl: return vs || major >= 2;
   case OpCode::eDefI: case OpCode::eDefB:
   case OpCode::eCall: case OpCode::eCallNz: case OpCode::eRet:
   case OpCode::eLabel: case OpCode::eRep: case OpCode::eEndRep: case OpCode::eIf: case OpCode::eIfC:
   case OpCode::eElse: case OpCode::eEndIf: case OpCode::eBreak: case OpCode::eBreakC:
   case OpCode::ePow: case OpCode::eCrs: case OpCode::eSgn: case OpCode::eAbs: case OpCode::eNrm:
   case OpCode::eSinCos: return major >= 2;
   default: return true;
   }
}

bool replicated(sm3::Swizzle swizzle)
{
   return swizzle == sm3::Swizzle(swizzle.x());
}

// Check the operand roles on which the converter relies. An index can be in
// range yet belong to the wrong register file (e.g. sampling through r31).
bool operand_roles(const sm3::Instruction &op, const sm3::ShaderInfo &info,
                   const std::set<uint32_t> &declarations)
{
   const auto opcode = op.getOpCode();
   const auto [major, minor] = info.getVersion();
   const bool vs = info.getType() == sm3::ShaderType::eVertex;
   const bool sample = opcode == OpCode::eTexLd || opcode == OpCode::eTexLdl || opcode == OpCode::eTexLdd;
   for (uint32_t i = 0; i < op.getSrcCount(); ++i) {
      const auto &src = op.getSrc(i);
      const auto type = src.getRegisterType();
      const auto modifier = src.getModifier();
      const bool boolean = opcode == OpCode::eIf || opcode == OpCode::eBreakP || (opcode == OpCode::eCallNz && i == 1);
      if ((opcode == OpCode::eCall || opcode == OpCode::eCallNz) && !i) {
         if (type != RegisterType::eLabel || modifier != sm3::OperandModifier::eNone || src.hasRelativeAddressing()) return false;
         continue;
      }
      if (boolean) {
         if ((type != RegisterType::eConstBool && type != RegisterType::ePredicate) ||
             (modifier != sm3::OperandModifier::eNone && modifier != sm3::OperandModifier::eNot))
            return false;
         if (opcode == OpCode::eBreakP && type != RegisterType::ePredicate) return false;
         if (type == RegisterType::ePredicate && !replicated(src.getSwizzle(info))) return false;
      } else if (opcode == OpCode::eLoop || opcode == OpCode::eRep) {
         if (type != RegisterType::eConstInt || modifier != sm3::OperandModifier::eNone) return false;
      } else if (sample && major >= 2 && i == 1) {
         if (type != RegisterType::eSampler || modifier != sm3::OperandModifier::eNone ||
             !declarations.count((uint32_t(type) << 16) | src.getIndex())) return false;
      } else {
         if (type != RegisterType::eTemp && type != RegisterType::eInput && type != RegisterType::eConst &&
             !(type == RegisterType::eTexture && !vs) && type != RegisterType::eMiscType) return false;
         if (modifier == sm3::OperandModifier::eNot) return false;
         if ((modifier == sm3::OperandModifier::eDz || modifier == sm3::OperandModifier::eDw) &&
             (vs || major != 1 || minor != 4 || (opcode != OpCode::eTexLd && opcode != OpCode::eTexCrd) ||
              type != RegisterType::eTexture)) return false;
      }
      if (major >= 2 && (type == RegisterType::eInput || type == RegisterType::eMiscType || type == RegisterType::eTexture) &&
          !declarations.count((uint32_t(type) << 16) | src.getIndex())) return false;
   }
   if (!op.hasDst()) return true;
   const auto &dst = op.getDst();
   const auto type = dst.getRegisterType();
   const uint32_t mask = uint8_t(dst.getWriteMask(info));
   if (opcode == OpCode::eLabel || opcode == OpCode::eLoop) return !dst.hasRelativeAddressing() && !op.isPredicated();
   if (!mask) return false;
   if (type == RegisterType::eAddr && vs && opcode != OpCode::eMova && !(major == 1 && opcode == OpCode::eMov)) return false;
   if (type == RegisterType::eTexture && !vs && opcode != OpCode::eDcl &&
       !(major == 1 && minor < 4)) return false;
   if ((type == RegisterType::eAddr && vs) || opcode == OpCode::eSetP || op.hasImm()) {
      if (dst.isSaturated() || dst.isPartialPrecision() || dst.getShift()) return false;
   }
   if (dst.isCentroid() && (opcode != OpCode::eDcl || vs)) return false;
   if (dst.getShift() && (vs || major != 1 || dst.getShift() < -3 || dst.getShift() > 3)) return false;
   if (opcode == OpCode::eSinCos && ((mask & 12) || !replicated(op.getSrc(0).getSwizzle(info)))) return false;
   if (opcode == OpCode::ePow && (!replicated(op.getSrc(0).getSwizzle(info)) || !replicated(op.getSrc(1).getSwizzle(info)))) return false;
   if (opcode == OpCode::eCrs && (mask & 8)) return false;
   if (opcode == OpCode::eBem && (mask != 3 || dst.getIndex() >= 6)) return false;
   if (opcode == OpCode::eTexDepth && (type != RegisterType::eTemp || dst.getIndex() != 5)) return false;
   if (opcode == OpCode::eTexKill && type != RegisterType::eTemp && type != RegisterType::eTexture) return false;
   if (major == 1 && (opcode == OpCode::eTexLd || opcode == OpCode::eTexCrd) &&
       type != (minor < 4 ? RegisterType::eTexture : RegisterType::eTemp)) return false;
   if ((opcode == OpCode::eTexM3x2Tex || opcode == OpCode::eTexM3x2Depth) && dst.getIndex() < 1) return false;
   if ((opcode == OpCode::eTexM3x3Tex || opcode == OpCode::eTexM3x3Spec || opcode == OpCode::eTexM3x3VSpec ||
        opcode == OpCode::eTexM3x3) && dst.getIndex() < 2) return false;
   if (opcode >= OpCode::eM4x4 && opcode <= OpCode::eM3x2) {
      const uint32_t rows = opcode == OpCode::eM4x4 || opcode == OpCode::eM3x4 ? 4 : opcode == OpCode::eM3x2 ? 2 : 3;
      if ((mask & ~((1u << rows) - 1)) || op.getSrc(1).getRegisterType() != RegisterType::eConst ||
          op.getSrc(1).getIndex() + rows > (vs ? 256 : major >= 3 ? 224 : 32)) return false;
   }
   return true;
}

// The upstream parser assumes a runtime-validated stream and asserts on extra
// instruction words. Bound and count every operand before invoking it. This is
// not a replacement for the runtime's complete shader-model semantic validator.
bool validate(const std::vector<uint32_t> &code, ShaderStage stage,
              bool &explicitVertexInputs, bool &withoutColor0, bool &componentIo)
{
   util::ByteReader reader(code.data(), code.size() * sizeof(uint32_t));
   const sm3::ShaderInfo info(reader);
   if (!info || (info.getType() == sm3::ShaderType::eVertex) != (stage == ShaderStage::Vertex))
      return false;
   const auto [major, minor] = info.getVersion();
   const bool vs = stage == ShaderStage::Vertex;
   // The D3D9 fixed-function converter can emit 0xfffe0201. It still has
   // to fit the hardware register files checked by register_in_range().
   if (major == 2 && minor > (vs ? 1u : 0u)) return false;
   std::vector<std::pair<OpCode, bool>> flow;
   std::set<uint32_t> declarations, definitions, semantics, labels;
   std::map<uint32_t, uint32_t> declarationMasks;
   std::map<uint32_t, std::vector<uint32_t>> calls;
   uint32_t function = UINT32_MAX, phases = 0, colorOutputs = 0;
   bool ended = false, executable = false, positionOutput = vs && major < 3;
   size_t pos = 1;
   while (pos < code.size()) {
      const size_t start = pos;
      const uint32_t token = code[pos++], opcode = token & 0xffff;
      const auto op = OpCode(opcode);
      if (opcode > uint32_t(OpCode::eDefI) &&
          !(opcode >= uint32_t(OpCode::eTexCrd) && opcode <= uint32_t(OpCode::eBreakP)) &&
          opcode < uint32_t(OpCode::ePhase)) return false;
      if (op == OpCode::eReserved0 || (token & 0x80000000u)) return false;
      if (op == OpCode::eComment) {
         const size_t words = (token >> 16) & 0x7fff;
         if (words > code.size() - pos) return false;
         pos += words;
         continue;
      }
      if (op == OpCode::eEnd) {
         if (token != 0xffff || pos != code.size() || !flow.empty()) return false;
         ended = true;
         break;
      }
      if (op == OpCode::ePhase && (vs || major != 1 || minor != 4 || ++phases > 1)) return false;
      if (!opcode_stage(op, vs, major, minor)) return false;
      const bool declaration = op == OpCode::eDcl || op == OpCode::eDef || op == OpCode::eDefI || op == OpCode::eDefB;
      if (declaration && executable) return false;
      executable |= !declaration;
      if ((token & 0x20000000u) || ((token & 0x40000000u) && (vs || major != 1 || minor >= 4))) return false;
      if ((token & 0x10000000u) && (declaration || op == OpCode::eLoop || op == OpCode::eLabel)) return false;
      const uint32_t control = (token >> 16) & 0xff;
      if (op == OpCode::eIfC || op == OpCode::eBreakC || op == OpCode::eSetP) {
         if (control < 1 || control > 6) return false;
      } else if (op == OpCode::eTexLd ? control > 2 : control != 0) return false;
      sm3::Instruction shape(token);
      const auto layout = shape.getLayout(info);
      const size_t count = shape.getOperandTokenCount(info, layout);
      if (count > code.size() - pos) return false;
      const size_t end = pos + count;
      bool hasDst = false;
      for (const auto &operand : layout.operands) {
         if (operand.kind == OperandKind::eImm32) {
            const size_t words = operand.type == ir::ScalarType::eBool ? 1 : 4;
            if (words > end - pos || (operand.type == ir::ScalarType::eBool && code[pos] > 1)) return false;
            pos += words;
            continue;
         }
         if (pos == end) return false;
         const uint32_t value = code[pos++];
         if (operand.kind == OperandKind::eDcl) {
            if (!(value & 0x80000000u)) return false;
            continue;
         }
         if (operand.kind != OperandKind::eDstReg && operand.kind != OperandKind::eSrcReg) return false;
         // The parser represents LOOP's implicit counter as a destination.
         // The runtime assembler writes aL as a source with identity swizzle.
         const bool loopCounter = op == OpCode::eLoop && value == 0xf0e40800u;
         if (!register_in_range(value, info) || (value & 0xc000u) ||
             (operand.kind == OperandKind::eDstReg && (value & (1u << 23)) && !loopCounter)) return false;
         const RegisterType type = register_type(value);
         if (operand.kind == OperandKind::eDstReg) {
            hasDst = true;
            if (!writable(type, op, vs)) return false;
         } else {
            const uint32_t modifier = (value >> 24) & 15;
            if (modifier > uint32_t(sm3::OperandModifier::eNot)) return false;
            if (type == RegisterType::eLabel && op != OpCode::eLabel && op != OpCode::eCall && op != OpCode::eCallNz)
               return false;
         }
         if (value & (1u << 13)) {
            if (declaration || (type != RegisterType::eConst && type != RegisterType::eInput && type != RegisterType::eOutput) ||
                (type == RegisterType::eInput && major < 3) ||
                (type == RegisterType::eOutput && (!vs || major < 3 || operand.kind != OperandKind::eDstReg)))
               return false;
            if (sm3::hasExtraRelativeAddressingToken(operand.kind, info)) {
               if (pos == end) return false;
               const uint32_t address = code[pos++];
               const auto addressType = register_type(address);
               const uint32_t swizzle = (address >> 16) & 0xff;
               if (!register_in_range(address, info) || (address & 0x0f00e000u)) return false;
               if (addressType == RegisterType::eLoop) {
                  // The converter can read only a lexically enclosing LOOP's counter.
                  // D3D9 also permits a counter inherited by a subroutine from every caller.
                  if ((address != 0xf0000800u && address != 0xf0e40800u) ||
                      std::none_of(flow.begin(), flow.end(), [](const auto &p) { return p.first == OpCode::eLoop; }))
                     return false;
               } else if (addressType != RegisterType::eAddr || !vs || swizzle != (swizzle & 3) * 0x55) return false;
            }
         }
         if (operand.kind == OperandKind::eDstReg && shape.isPredicated()) {
            if (major < 2 || pos == end || op == OpCode::eDcl || op == OpCode::eDef || op == OpCode::eDefI || op == OpCode::eDefB)
               return false;
            const uint32_t predicate = code[pos++];
            const uint32_t modifier = (predicate >> 24) & 15;
            if (!register_in_range(predicate, info) || register_type(predicate) != RegisterType::ePredicate ||
                (predicate & 0xe000u) || (modifier && modifier != uint32_t(sm3::OperandModifier::eNot)))
               return false;
         }
      }
      if (pos != end || (shape.isPredicated() && !hasDst)) return false;
      util::ByteReader bounded(code.data() + start, (end - start) * sizeof(uint32_t));
      const sm3::Instruction parsed(bounded, info);
      if (!parsed || !operand_roles(parsed, info, declarations)) return false;
      if (!vs && hasDst && parsed.getDst().getRegisterType() == RegisterType::eColorOut)
         colorOutputs |= 1u << parsed.getDst().getIndex();
      if (vs && major == 1)
         for (uint32_t i = 0; i < parsed.getSrcCount(); ++i)
            if (parsed.getSrc(i).getRegisterType() == RegisterType::eInput &&
                !declarations.count((uint32_t(RegisterType::eInput) << 16) | parsed.getSrc(i).getIndex()))
               explicitVertexInputs = false;
      if (parsed.hasImm() && !definitions.insert((uint32_t(parsed.getDst().getRegisterType()) << 16) | parsed.getDst().getIndex()).second)
         return false;
      if (op == OpCode::eDcl) {
         const auto &dst = parsed.getDst();
         const auto type = dst.getRegisterType();
         if ((type == RegisterType::eOutput && (!vs || major < 3)) ||
             (type == RegisterType::eTexture && (vs || major != 2)) ||
             (type == RegisterType::eMiscType && (vs || major < 3)) || dst.isSaturated() || dst.getShift()) return false;
         const uint32_t registerKey = (uint32_t(type) << 16) | dst.getIndex();
         const uint32_t mask = uint8_t(dst.getWriteMask(info));
         const bool varying = major >= 3 && (vs ? type == RegisterType::eOutput : type == RegisterType::eInput);
         if (!declarations.insert(registerKey).second && (!varying || (declarationMasks[registerKey] & mask))) return false;
         declarationMasks[registerKey] |= mask;
         const auto &dcl = parsed.getDcl();
         if (type == RegisterType::eSampler) {
            const uint32_t texture = uint32_t(dcl.getTextureType());
            if (texture < 2 || texture > 4) return false;
         } else if (vs || major >= 3) {
            if (uint32_t(dcl.getSemanticUsage()) > uint32_t(sm3::SemanticUsage::eSample)) return false;
            const uint32_t semantic = (type == RegisterType::eOutput ? 1u << 16 : 0) |
               (uint32_t(dcl.getSemanticUsage()) << 8) | dcl.getSemanticIndex();
            if (type != RegisterType::eMiscType && !semantics.insert(semantic).second) return false;
            if (varying) {
               const auto usage = dcl.getSemanticUsage();
               const auto index = dcl.getSemanticIndex();
               const bool builtin = vs && !index && (usage == sm3::SemanticUsage::ePosition || usage == sm3::SemanticUsage::ePointSize);
               if (builtin) {
                  if (declarationMasks[registerKey] != mask ||
                      (usage == sm3::SemanticUsage::ePosition && mask != 15)) return false;
                  declarationMasks[registerKey] = 15; // A built-in owns the whole register.
               }
               const bool fixedLocation = (usage == sm3::SemanticUsage::eTexCoord && index < 8) ||
                  (usage == sm3::SemanticUsage::eColor && index < 2) || (usage == sm3::SemanticUsage::eFog && !index);
               componentIo |= !builtin && (mask != 15 || !fixedLocation);
            }
            positionOutput |= vs && type == RegisterType::eOutput && dcl.getSemanticUsage() == sm3::SemanticUsage::ePosition &&
               !dcl.getSemanticIndex();
         }
      }
      switch (op) {
      case OpCode::eIf: case OpCode::eIfC: case OpCode::eLoop: case OpCode::eRep:
         if (flow.size() == 64) return false;
         flow.emplace_back(op, false);
         break;
      case OpCode::eElse:
         if (flow.empty() || (flow.back().first != OpCode::eIf && flow.back().first != OpCode::eIfC) || flow.back().second)
            return false;
         flow.back().second = true;
         break;
      case OpCode::eEndIf: case OpCode::eEndLoop: case OpCode::eEndRep:
         if (flow.empty()) return false;
         if (op == OpCode::eEndIf ? (flow.back().first != OpCode::eIf && flow.back().first != OpCode::eIfC) :
             flow.back().first != (op == OpCode::eEndLoop ? OpCode::eLoop : OpCode::eRep)) return false;
         flow.pop_back();
         break;
      case OpCode::eBreak: case OpCode::eBreakC: case OpCode::eBreakP:
         if (std::none_of(flow.begin(), flow.end(), [](const auto &p) { return p.first == OpCode::eLoop || p.first == OpCode::eRep; }))
            return false;
         break;
      case OpCode::eLabel:
         function = parsed.getDst().getIndex();
         if (!flow.empty() || parsed.getDst().getRegisterType() != RegisterType::eLabel || !labels.insert(function).second)
            return false;
         break;
      case OpCode::eCall: case OpCode::eCallNz:
         if (parsed.getSrc(0).getRegisterType() != RegisterType::eLabel) return false;
         calls[function].push_back(parsed.getSrc(0).getIndex());
         break;
      default: break;
      }
   }
   // The converter consumes the declared vertex position for clip planes and
   // point processing; VS3 must not reach it without a POSITION0 output.
   if (!ended || (vs && !positionOutput)) return false;
   // SM2 requires oC0 and contiguous color outputs. Reject malformed streams
   // before the compiler's pixel finalization; SM3 permits sparse outputs.
   if (!vs && major == 2 && (!colorOutputs || (colorOutputs & (colorOutputs + 1u)))) return false;
   // Reject missing labels and recursive call graphs before IR inlining.
   std::map<uint32_t, uint32_t> incoming;
   incoming[UINT32_MAX] = 0;
   for (auto label : labels) incoming[label] = 0;
   for (const auto &[caller, targets] : calls)
      for (auto target : targets) {
         if (!labels.count(target)) return false;
         ++incoming[target];
      }
   std::vector<uint32_t> ready;
   for (auto [label, count] : incoming) if (!count) ready.push_back(label);
   for (size_t i = 0; i < ready.size(); ++i)
      for (auto target : calls[ready[i]]) if (!--incoming[target]) ready.push_back(target);
   if (ready.size() != incoming.size()) return false;
   withoutColor0 = !vs && major >= 3 && !(colorOutputs & 1u);
   return true;
}

ir::Type buffer_type(const ir::Type &input)
{
   ir::Type result;
   for (uint32_t i = 0; i < input.getStructMemberCount(); ++i) {
      const auto type = input.getBaseType(i);
      result.addStructMember(type.isBoolType() ? ir::BasicType(ir::ScalarType::eU32, type.getVectorSize()) : type);
   }
   for (uint32_t i = 0; i < input.getArrayDimensions(); ++i)
      result.addArrayDimension(input.getArraySize(i));
   return result;
}

uint32_t buffer_slot(ir::BuiltIn builtin)
{
   switch (builtin) {
   case ir::BuiltIn::eLegacyConstFloat: return uint32_t(ShaderBuffer::Float);
   case ir::BuiltIn::eLegacyConstInt: return uint32_t(ShaderBuffer::Int);
   case ir::BuiltIn::eLegacyConstBool: return uint32_t(ShaderBuffer::Bool);
   case ir::BuiltIn::eLegacyAlphaTest: return uint32_t(ShaderBuffer::AlphaTest);
   case ir::BuiltIn::eLegacyFog: return uint32_t(ShaderBuffer::Fog);
   case ir::BuiltIn::eLegacyClipPlanes: return uint32_t(ShaderBuffer::ClipPlanes);
   case ir::BuiltIn::eLegacyPointArgs: return uint32_t(ShaderBuffer::Point);
   case ir::BuiltIn::eLegacySamplerState: return uint32_t(ShaderBuffer::Sampler);
   case ir::BuiltIn::eLegacyTextureStage: return uint32_t(ShaderBuffer::TextureStage);
   default: return UINT32_MAX;
   }
}

void append_u32(std::vector<uint8_t> &out, uint32_t value)
{
   for (uint32_t i = 0; i < 4; ++i) out.push_back(uint8_t(value >> (8 * i)));
}

bool lower_inputs(ir::Builder &builder, ShaderInterface &reflection)
{
   std::vector<ir::SsaDef> declarations;
   for (auto [it, end] = builder.getDeclarations(); it != end; ++it) declarations.push_back(it->getDef());
   for (auto def : declarations) {
      const auto op = builder.getOp(def);
      if (op.getOpCode() == ir::OpCode::eDclSampler) {
         builder.rewriteOp(def, ir::Op(op).setOperand(1, 0u));
      } else if (op.getOpCode() == ir::OpCode::eDclSrv) {
         uint32_t dimension;
         switch (ir::ResourceKind(op.getOperand(4))) {
         case ir::ResourceKind::eImage2D: dimension = 0; break;
         case ir::ResourceKind::eImageCube: dimension = 1; break;
         case ir::ResourceKind::eImage3D: dimension = 2; break;
         default: return false;
         }
         builder.rewriteOp(def, ir::Op(op).setOperand(2, shader_texture_slot(uint32_t(op.getOperand(2)), dimension)));
      } else if (op.getOpCode() == ir::OpCode::eDclInputBuiltIn) {
         const uint32_t slot = buffer_slot(ir::BuiltIn(op.getOperand(1)));
         if (slot == UINT32_MAX) continue;
         const auto type = buffer_type(op.getType());
         reflection.bufferBytes[slot] = type.byteSize();
         util::small_vector<ir::SsaDef, 64> uses;
         builder.getUses(def, uses);
         builder.rewriteOp(def, ir::Op::DclCbv(type, ir::SsaDef(op.getOperand(0)), 0u, slot, 1u));
         for (auto use : uses) {
            const auto load = builder.getOp(use);
            if (load.getOpCode() == ir::OpCode::eDebugName) continue;
            if (load.getOpCode() != ir::OpCode::eInputLoad) return false;
            const auto access = buffer_type(load.getType());
            auto descriptor = builder.addBefore(use, ir::Op::DescriptorLoad(ir::ScalarType::eCbv, def, builder.makeConstant(0u)));
            auto value = ir::Op::BufferLoad(access, descriptor, ir::SsaDef(load.getOperand(1)), access.byteAlignment());
            // Do not promise InBounds: a relative constant index may be outside
            // its register bank. The existing robustBufferAccess2 path applies.
            if (load.getType().getBaseType(0).isBoolType()) {
               const auto raw = builder.addBefore(use, std::move(value));
               builder.rewriteOp(use, ir::Op::INe(load.getType(), raw, builder.makeConstantZero(access)));
            } else {
               builder.rewriteOp(use, std::move(value));
            }
         }
      }
   }
   return true;
}
bool lower_line_perspective(ir::Builder &builder)
{
   std::vector<ir::SsaDef> loads;
   for (const auto &op : builder)
      if (op.getOpCode() == ir::OpCode::eInputLoad) loads.push_back(op.getDef());
   ir::SsaDef reciprocals[line_reciprocal_count]{};
   for (auto use : loads) {
      const auto load = builder.getOp(use);
      const auto decl = builder.getOpForOperand(load, 0);
      const bool generic = decl.getOpCode() == ir::OpCode::eDclInput;
      const bool position = decl.getOpCode() == ir::OpCode::eDclInputBuiltIn &&
         ir::BuiltIn(decl.getOperand(1)) == ir::BuiltIn::ePosition;
      if (!generic && !position) continue;
      const auto type = load.getType().getBaseType(0);
      const uint32_t count = type.getVectorSize();
      if (!load.getType().isBasicType() || type.getBaseType() != ir::ScalarType::eF32 || !count || count > 4)
         return false;
      uint32_t first = 0, mode = 0;
      if (generic) {
         if (uint32_t(decl.getOperand(1)) >= line_reciprocal_location) return false;
         const uint32_t flags = decl.getOperandCount() > 3 ? uint32_t(decl.getOperand(3)) : 0;
         if (flags & ~uint32_t(ir::InterpolationMode::eCentroid)) return false;
         mode = flags != 0;
      } else {
         if (ir::SsaDef(load.getOperand(1))) {
            const auto &address = builder.getOpForOperand(load, 1);
            if (!address.isConstant() || !address.getType().isScalarType()) return false;
            first = uint32_t(address.getOperand(0));
         }
         if (first + count > 4) return false;
         if (first + count <= 3) continue;
      }
      if (!reciprocals[mode]) {
         const auto interpolation = mode ? ir::InterpolationModes(ir::InterpolationMode::eCentroid) : ir::InterpolationModes();
         reciprocals[mode] = builder.add(ir::Op::DclInput(ir::ScalarType::eF32, ir::SsaDef(decl.getOperand(0)),
            line_reciprocal_location + mode, 0, interpolation));
      }
      const auto reciprocal = builder.addBefore(use, ir::Op::InputLoad(ir::ScalarType::eF32, reciprocals[mode], {}));
      if (position) {
         if (count == 1) builder.rewriteDef(use, reciprocal);
         else {
            ir::Op value(ir::OpCode::eCompositeConstruct, load.getType());
            for (uint32_t c = first; c < first + count; ++c)
               value.addOperand(c == 3 ? reciprocal : builder.addBefore(use,
                  ir::Op::InputLoad(ir::ScalarType::eF32, decl.getDef(), builder.makeConstant(c))));
            builder.rewriteOp(use, std::move(value));
         }
      } else {
         const auto raw = builder.addBefore(use, ir::Op::InputLoad(load.getType(), decl.getDef(),
            ir::SsaDef(load.getOperand(1))).setFlags(load.getFlags()));
         auto denominator = reciprocal;
         if (count > 1) {
            ir::Op value(ir::OpCode::eCompositeConstruct, load.getType());
            for (uint32_t c = 0; c < count; ++c) value.addOperand(reciprocal);
            denominator = builder.addBefore(use, std::move(value));
         }
         // A true projective pole retains IEEE division semantics. It must
         // not change geometry W or be silently replaced with endpoint data.
         builder.rewriteOp(use, ir::Op(ir::OpCode::eFDiv, load.getType()).addOperand(raw).addOperand(denominator));
      }
   }
   return true;
}
} // namespace

bool lower_vertex_input_w(ir::Builder &builder, uint32_t classes)
{
   for (uint32_t i = 0; i < 16; ++i) {
      const uint32_t type = (classes >> (2 * i)) & 3;
      if (type && type != 3) return false;
   }
   if (!classes) return true;
   if (ir::IoMap::getStageForBuilder(builder) != ir::ShaderStage::eVertex) return false;
   for (auto [it, end] = builder.getDeclarations(); it != end; ++it) {
      if (it->getOpCode() != ir::OpCode::eDclInput) continue;
      const auto decl = *it;
      const uint32_t firstLiteral = decl.getFirstLiteralOperandIndex();
      const uint32_t location = uint32_t(decl.getOperand(firstLiteral));
      if (location >= 16 || !((classes >> (2 * location)) & 3)) continue;
      const uint32_t baseComponent = uint32_t(decl.getOperand(firstLiteral + 1));
      if (decl.getType().getArrayDimensions() || baseComponent > 3) return false;
      util::small_vector<ir::SsaDef, 32> uses;
      builder.getUses(decl.getDef(), uses);
      for (auto use : uses) {
         const auto load = builder.getOp(use);
         if (load.isDeclarative()) continue;
         if (load.getOpCode() != ir::OpCode::eInputLoad) return false;
         uint32_t component = baseComponent;
         if (ir::SsaDef(load.getOperand(1))) {
            const auto &address = builder.getOpForOperand(load, 1);
            if (!address.isConstant() || !address.getType().isScalarType()) return false;
            component += uint32_t(address.getOperand(0));
         }
         const auto type = load.getType().getBaseType(0);
         const uint32_t count = type.getVectorSize();
         if (type.getBaseType() != ir::ScalarType::eF32 || component + count > 4) return false;
         if (component + count <= 3) continue;
         const auto one = builder.makeConstant(1.0f);
         if (count == 1) {
            builder.rewriteDef(use, one);
         } else {
            ir::Op value(ir::OpCode::eCompositeConstruct, load.getType());
            for (uint32_t c = component; c < component + count; ++c)
               value.addOperand(c == 3 ? one : builder.addBefore(use,
                  ir::Op::InputLoad(ir::ScalarType::eF32, decl.getDef(), builder.makeConstant(c - baseComponent))));
            builder.rewriteOp(use, std::move(value));
         }
      }
   }
   return true;
}

std::shared_ptr<const ShaderSource> ShaderSource::snapshot(const void *code, size_t bytes,
   ShaderStage expected, ShaderError &error)
{
   error = ShaderError::Invalid;
   if (!code || bytes < 8 || bytes > max_shader_bytes || bytes % 4 ||
       (expected != ShaderStage::Vertex && expected != ShaderStage::Pixel)) return {};
   auto source = std::shared_ptr<ShaderSource>(new ShaderSource());
   source->m_stage = expected;
   source->m_code.resize(bytes / 4);
   std::memcpy(source->m_code.data(), code, bytes);
   if (!validate(source->m_code, expected, source->m_explicitVertexInputs, source->m_withoutColor0, source->m_componentIo)) return {};
   error = ShaderError::None;
   return source;
}

std::vector<uint8_t> shader_link_identity(const dxbc_spv::ir::IoMap &outputs)
{
   using namespace dxbc_spv;
   std::vector<uint8_t> out{'T', 'G', 'I', 'O', 1, 0, 0, 0};
   append_u32(out, outputs.getCount());
   for (const auto &entry : outputs) {
      append_u32(out, uint32_t(entry.getType()));
      append_u32(out, entry.getType() == ir::IoEntryType::eBuiltIn ? uint32_t(entry.getBuiltIn()) : entry.getLocationIndex());
      append_u32(out, entry.getComponentMask());
      const auto semantic = outputs.getSemanticForEntry(entry);
      append_u32(out, semantic.index);
      append_u32(out, uint32_t(semantic.name.size()));
      out.insert(out.end(), semantic.name.begin(), semantic.name.end());
   }
   return out;
}

std::shared_ptr<const ShaderSource> ShaderSource::link_pixel(const std::shared_ptr<const ShaderSource> &source,
   const std::shared_ptr<const dxbc_spv::ir::IoMap> &producerOutputs, bool linePerspective)
{
   if (!source || source->stage() != ShaderStage::Pixel || !producerOutputs) return {};
   auto linked = std::shared_ptr<ShaderSource>(new ShaderSource());
   linked->m_stage = ShaderStage::Pixel;
   linked->m_original = source->m_original ? source->m_original : source;
   linked->m_producerOutputs = producerOutputs;
   linked->m_linePerspective = linePerspective;
   return linked;
}

std::shared_ptr<const ShaderSource> ShaderSource::line_geometry(const std::shared_ptr<const ShaderSource> &vertex)
{
   if (!vertex || vertex->stage() != ShaderStage::Vertex) return {};
   auto module = vertex->convert();
   if (!module) return {};
   auto geometry = LineGeometry::create(*module);
   // Vulkan's required GS limits cover four vertices with this many outputs.
   if (!geometry || geometry->components() > 64) return {};
   auto source = std::shared_ptr<ShaderSource>(new ShaderSource());
   source->m_stage = ShaderStage::Geometry;
   source->m_lineGeometry = std::move(geometry);
   source->m_code = source->m_lineGeometry->identity();
   return source;
}

std::vector<uint8_t> ShaderSource::identity() const
{
   const auto &tokens = code();
   std::vector<uint8_t> out{'T', 'G', 'S', 'M', '3', 0, 0, 0};
   out.reserve(20 + tokens.size() * sizeof(uint32_t));
   append_u32(out, shader_abi);
   append_u32(out, uint32_t(m_stage));
   append_u32(out, uint32_t(tokens.size()));
   for (uint32_t word : tokens) append_u32(out, word);
   if ((m_original ? m_original.get() : this)->m_withoutColor0) {
      // Earlier compiler finalization assumed oC0 existed. Isolate only these
      // newly supported sources from old cache entries; preserve other keys.
      append_u32(out, 0x30434f4e); // NOC0
      append_u32(out, 1u);
   }
   if ((m_original ? m_original.get() : this)->m_componentIo) {
      append_u32(out, 0x50434f49); // IOCP: component declarations and compact SM3 locations.
      append_u32(out, 1u);
   }
   if (m_producerOutputs) {
      append_u32(out, 0x4b4e494c); // LINK, after the exact bounded token stream.
      append_u32(out, 1u); // Full I/O signature serialization ABI.
      const auto signature = shader_link_identity(*m_producerOutputs);
      out.insert(out.end(), signature.begin(), signature.end());
   }
   if (m_linePerspective) {
      append_u32(out, 0x50524e4c); // LNRP: affine f/W and reciprocal-W inputs.
      append_u32(out, 1u);
   }
   return out;
}

std::shared_ptr<const ShaderInterface> ShaderSource::reflection() const
{
   auto result = std::atomic_load(&m_reflection);
   if (!result) {
      const auto ir = convert();
      result = std::atomic_load(&m_reflection);
   }
   return result;
}

std::unique_ptr<dxbc_spv::ir::Builder> ShaderSource::convert(ShaderInterface *reflection) const
{
   using namespace dxbc_spv;
   auto builder = m_lineGeometry ? m_lineGeometry->convert() : std::make_unique<ir::Builder>();
   ShaderInterface result{};
   if (m_lineGeometry) {
      result.bufferBytes[uint32_t(ShaderBuffer::Float)] = 32;
   } else {
      sm3::Converter::Options options{};
      options.name = "main";
      // Preserve exact legacy zero/NaN multiplication and full 32-bit semantics.
      const auto &tokens = code();
      sm3::Converter converter({tokens.data(), tokens.size() * sizeof(uint32_t)}, options);
      if (!converter.convertShader(*builder) || !lower_inputs(*builder, result)) return {};
   }
   if (m_producerOutputs) {
      ir::LowerIoPass pass(*builder);
      pass.resolveSemanticIo(*m_producerOutputs, true);
      pass.resolveMismatchedIo(ir::ShaderStage::eVertex, *m_producerOutputs);
   }
   if (m_linePerspective && !lower_line_perspective(*builder)) return {};
   auto known = std::atomic_load(&m_reflection);
   if (!known) {
      result.inputs = std::make_shared<const ir::IoMap>(ir::IoMap::forInputs(*builder));
      result.outputs = std::make_shared<const ir::IoMap>(ir::IoMap::forOutputs(*builder, 0));
      result.outputIdentity = shader_link_identity(*result.outputs);
      if (m_stage == ShaderStage::Vertex) {
         static const char *const names[]{"position", "weight", "blend", "normal", "psize", "texcoord", "tangent",
            "binormal", "tessfactor", "position_t", "color", "fog", "depth", "sample"};
         for (const auto &input : *result.inputs) {
            if (input.getType() == ir::IoEntryType::eBuiltIn) continue;
            const auto semantic = result.inputs->getSemanticForEntry(input);
            uint32_t usage = 0;
            while (usage < std::size(names) && semantic.name != names[usage]) ++usage;
            if (usage == std::size(names) || input.getLocationIndex() >= 16 || result.attributeCount == 16) return {};
            result.attributes[result.attributeCount++] = {usage, semantic.index, input.getLocationIndex()};
         }
      }
      std::shared_ptr<const ShaderInterface> metadata = std::make_shared<const ShaderInterface>(std::move(result));
      std::atomic_compare_exchange_strong(&m_reflection, &known, metadata);
      known = std::atomic_load(&m_reflection);
   }
   if (reflection) *reflection = *known;
   return builder;
}
} // namespace tgd3d::legacy9
