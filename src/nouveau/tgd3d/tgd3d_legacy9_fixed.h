/* SPDX-License-Identifier: MIT */
#pragma once
#include <array>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace tgd3d::legacy9 {

constexpr uint32_t fixed_texture_stages = 8;

// Numeric values follow D3DTEXTUREOP/D3DTA. Keep this generator independent of
// Windows headers so the actual production bytecode can be compiled on a host.
struct FixedPixelStage {
   std::array<uint32_t, 4> color{1, 2, 1, 1}; // operation, arg1, arg2, arg0
   std::array<uint32_t, 4> alpha{1, 2, 1, 1};
   uint32_t result = 1; // CURRENT or TEMP
   uint32_t dimension = 0; // null, or SM DCL type: 2D=2, cube=3, volume=4
   uint32_t projected = 0; // zero or the coordinate count (2..4)
   bool operator==(const FixedPixelStage &s) const {
      return color == s.color && alpha == s.alpha && result == s.result &&
             dimension == s.dimension && projected == s.projected;
   }
};

struct FixedPixelKey {
   std::array<FixedPixelStage, fixed_texture_stages> stages{};
   bool specular = false;
   bool operator==(const FixedPixelKey &key) const {
      return stages == key.stages && specular == key.specular;
   }
};

// Float register bank: factor c0; stage constants c1..c8; bump matrices
// c9..c16 = (m00,m01,m10,m11); luminance (scale,offset) c17..c24.
// c28..c31 are shader-local DEF constants and never use application storage.
constexpr uint32_t fixed_factor_register = 0;
constexpr uint32_t fixed_stage_register = 1;
constexpr uint32_t fixed_bump_register = 9;
constexpr uint32_t fixed_luminance_register = 17;

constexpr bool fixed_argument_valid(uint32_t arg) {
   return !(arg & ~0x3fu) && (arg & 15) <= 6;
}

constexpr bool fixed_operation_valid(uint32_t op, bool alpha) {
   return op >= 1 && op <= 26 && (!alpha || op < 18 || op > 23);
}

namespace fixed_bytecode {
constexpr uint32_t reg(uint32_t type, uint32_t index) {
   return 0x80000000u | ((type & 7) << 28) | ((type & 24) << 8) | index;
}
constexpr uint32_t dst(uint32_t type, uint32_t index, uint32_t mask = 15, bool saturate = false) {
   return reg(type, index) | (mask << 16) | (saturate ? 0x100000u : 0);
}
constexpr uint32_t src(uint32_t type, uint32_t index, uint32_t swizzle = 0xe4) {
   return reg(type, index) | (swizzle << 16);
}
constexpr uint32_t r(uint32_t index, uint32_t swizzle = 0xe4) { return src(0, index, swizzle); }
constexpr uint32_t c(uint32_t index, uint32_t swizzle = 0xe4) { return src(2, index, swizzle); }
constexpr uint32_t v(uint32_t index, uint32_t swizzle = 0xe4) { return src(1, index, swizzle); }
constexpr uint32_t negate(uint32_t operand) { return operand | 0x01000000u; }
constexpr uint32_t alpha(uint32_t operand) { return (operand & ~0x00ff0000u) | 0x00ff0000u; }

struct Writer {
   std::vector<uint32_t> code;
   void op(uint32_t opcode, std::initializer_list<uint32_t> operands) {
      code.push_back(opcode | (uint32_t(operands.size()) << 24));
      code.insert(code.end(), operands);
   }
   void mov(uint32_t destination, uint32_t value) { op(1, {destination, value}); }
   void add(uint32_t destination, uint32_t a, uint32_t b) { op(2, {destination, a, b}); }
   void sub(uint32_t destination, uint32_t a, uint32_t b) { op(3, {destination, a, b}); }
   void mad(uint32_t destination, uint32_t a, uint32_t b, uint32_t d) { op(4, {destination, a, b, d}); }
   void mul(uint32_t destination, uint32_t a, uint32_t b) { op(5, {destination, a, b}); }
};

inline uint32_t argument_mask(uint32_t operation) {
   if (operation == 1 || operation == 22 || operation == 23) return 0;
   if (operation == 2 || operation == 17) return 2;
   if (operation == 3) return 4;
   return operation == 25 || operation == 26 ? 7 : 6;
}

inline bool uses_texture(const std::array<uint32_t, 4> &state, bool premodulate) {
   const auto op = state[0];
   if (op == 13 || op == 15 || op == 22 || op == 23) return true;
   const auto mask = argument_mask(op);
   for (uint32_t i = 0; i < 3; ++i) {
      if (!(mask & (1u << i))) continue;
      const uint32_t arg = state[i == 0 ? 3 : i] & 15;
      if (arg == 2 || (arg == 1 && premodulate)) return true;
   }
   return false;
}

// r0=CURRENT,r1=TEMP,r2=sample,r3/r4/r5=args1/2/0,r6=next,
// r7=scratch,r8=coordinates,r9=previous sample,r10=premodulated CURRENT.
inline void argument(Writer &w, uint32_t stage, uint32_t arg, uint32_t target, bool premodulate) {
   uint32_t value = 0;
   switch (arg & 15) {
   case 0: value = v(0); break;
   case 1: value = r(premodulate ? 10 : 0); break;
   case 2: value = r(2); break;
   case 3: value = c(fixed_factor_register); break;
   case 4: value = v(1); break;
   case 5: value = r(1); break;
   case 6: value = c(fixed_stage_register + stage); break;
   }
   if (arg & 32) value = alpha(value);
   if (arg & 16) w.sub(dst(0, target), c(29), value);
   else w.mov(dst(0, target), value);
}

inline void combine(Writer &w, uint32_t stage, const std::array<uint32_t, 4> &state,
                    uint32_t mask, bool premodulate) {
   const uint32_t op = state[0], used = argument_mask(op);
   if (!used) return; // DISABLE preserves alpha; bump operations only affect the next sample.
   for (uint32_t i = 0; i < 3; ++i)
      if (used & (1u << i)) argument(w, stage, state[i == 0 ? 3 : i], i == 0 ? 5 : i + 2, premodulate);
   const auto result = dst(0, 6, mask), sat = dst(0, 6, mask, true);
   const auto scratch = dst(0, 7, mask);
   switch (op) {
   case 2: case 17: w.mov(result, r(3)); break;
   case 3: w.mov(result, r(4)); break;
   case 4: w.mul(sat, r(3), r(4)); break;
   case 5: case 6:
      w.mul(scratch, r(3), r(4)); w.mul(sat, r(7), c(op == 5 ? 30 : 31)); break;
   case 7: w.add(sat, r(3), r(4)); break;
   case 8: case 9:
      w.add(scratch, r(3), r(4));
      w.sub(op == 8 ? sat : scratch, r(7), c(28));
      if (op == 9) w.mul(sat, r(7), c(30));
      break;
   case 10: w.sub(sat, r(3), r(4)); break;
   case 11:
      w.sub(scratch, c(29), r(3)); w.mad(sat, r(7), r(4), r(3)); break;
   case 12: case 13: case 14: case 16: {
      const uint32_t weight = alpha(op == 12 ? v(0) : op == 13 ? r(2) : op == 14 ? c(0) : r(0));
      w.op(18, {result, weight, r(3), r(4)}); // LRP
      break;
   }
   case 15:
      w.sub(scratch, c(29), alpha(r(2))); w.mad(sat, r(7), r(4), r(3)); break;
   case 18: w.mad(sat, alpha(r(3)), r(4), r(3)); break;
   case 19: w.mad(sat, r(3), r(4), alpha(r(3))); break;
   case 20:
      w.sub(scratch, c(29), alpha(r(3))); w.mad(sat, r(7), r(4), r(3)); break;
   case 21:
      w.sub(scratch, c(29), r(3)); w.mad(sat, r(7), r(4), alpha(r(3))); break;
   case 24:
      w.sub(dst(0, 3, 7), r(3), c(28)); w.sub(dst(0, 4, 7), r(4), c(28));
      w.op(8, {dst(0, 7), r(3), r(4)}); // DP3
      w.mul(sat, r(7), c(31)); break;
   case 25: w.mad(sat, r(3), r(4), r(5)); break;
   case 26: w.op(18, {result, r(5), r(3), r(4)}); break;
   }
}
} // namespace fixed_bytecode

inline std::vector<uint32_t> fixed_pixel_code(const FixedPixelKey &key) {
   using namespace fixed_bytecode;
   Writer w;
   w.code.push_back(0xffff0200); // Retain common D3D9 alpha-test and fog lowering.
   w.op(31, {0x80000000, dst(1, 0)});
   w.op(31, {0x80000000, dst(1, 1)});
   uint32_t active = 0, samples = 0;
   bool preColor = false, preAlpha = false;
   for (uint32_t i = 0; i < fixed_texture_stages; ++i) {
      const auto &s = key.stages[i];
      if (s.color[0] == 1 || (!s.dimension && (s.color[1] & 15) == 2)) break;
      if (!fixed_operation_valid(s.color[0], false) || !fixed_operation_valid(s.alpha[0], true) ||
          (s.result != 1 && s.result != 5) || (s.dimension && (s.dimension < 2 || s.dimension > 4)) ||
          (s.projected && (s.projected < 2 || s.projected > 4))) return {};
      for (uint32_t j = 1; j < 4; ++j)
         if (!fixed_argument_valid(s.color[j]) || !fixed_argument_valid(s.alpha[j])) return {};
      const bool sampled = s.dimension && (uses_texture(s.color, preColor) ||
         (s.color[0] != 24 && uses_texture(s.alpha, preAlpha)));
      if (sampled) {
         samples |= 1u << i;
         w.op(31, {0x80000000, dst(3, i)}); // t# coordinates
         w.op(31, {0x80000000u | (s.dimension << 27), dst(10, i)});
      }
      preColor = s.color[0] == 17; preAlpha = s.alpha[0] == 17;
      ++active;
   }
   for (uint32_t i = 0; i < 4; ++i) {
      const uint32_t bits = i == 0 ? 0x3f000000 : i == 1 ? 0x3f800000 : i == 2 ? 0x40000000 : 0x40800000;
      w.op(81, {dst(2, 28 + i), bits, bits, bits, bits});
   }
   w.mov(dst(0, 0), v(0));
   w.sub(dst(0, 1), c(29), c(29)); // TEMP starts at zero.
   preColor = preAlpha = false;
   for (uint32_t i = 0; i < active; ++i) {
      const auto &s = key.stages[i];
      if (samples & (1u << i)) {
         w.mov(dst(0, 8), src(3, i));
         if (s.projected) {
            w.op(6, {dst(0, 7, 8), src(3, i, (s.projected - 1) * 0x55)});
            w.mul(dst(0, 8), r(8), alpha(r(7)));
         }
         if (i && (key.stages[i - 1].color[0] == 22 || key.stages[i - 1].color[0] == 23)) {
            const auto matrix = fixed_bump_register + i - 1;
            w.mul(dst(0, 7, 3), r(9, 0), c(matrix, 0x88)); // xx * (m00,m10)
            w.mad(dst(0, 7, 3), r(9, 0x55), c(matrix, 0xdd), r(7)); // yy * (m01,m11) + prior term
            w.add(dst(0, 8, 3), r(8), r(7)); // Offsets apply after projection.
         }
         w.op(66, {dst(0, 2), r(8), src(10, i)});
         if (i && key.stages[i - 1].color[0] == 23) {
            const auto luminance = fixed_luminance_register + i - 1;
            w.mad(dst(0, 7, 1, true), r(9, 0xaa), c(luminance, 0), c(luminance, 0x55));
            w.mul(dst(0, 2), r(2), r(7, 0));
         }
      } else w.sub(dst(0, 2), c(29), c(29)); // Null implicit/alpha sample is zero.
      if (preColor || preAlpha) w.mul(dst(0, 10), r(0), r(2));
      const uint32_t target = s.result == 5 ? 1 : 0;
      w.mov(dst(0, 6), r(target));
      combine(w, i, s.color, s.color[0] == 24 ? 15 : 7, preColor);
      if (s.color[0] != 24) combine(w, i, s.alpha, 8, preAlpha);
      w.mov(dst(0, target), r(6));
      w.mov(dst(0, 9), r(2));
      preColor = s.color[0] == 17; preAlpha = s.alpha[0] == 17;
   }
   if (key.specular) w.add(dst(0, 0, 7), r(0), v(1));
   w.mov(dst(8, 0), r(0));
   w.code.push_back(0xffff);
   return w.code;
}

struct FixedTransformedKey {
   uint32_t colors = 0, coordinates = 0;
   bool pointSize = false, fog = false;
   std::array<uint32_t, fixed_texture_stages> coordinateIndex{0,1,2,3,4,5,6,7};
   std::array<uint32_t, fixed_texture_stages> projected{}; // PS 1.1..1.3 expects the divisor in W.
   bool operator==(const FixedTransformedKey &key) const {
      return colors == key.colors && coordinates == key.coordinates && pointSize == key.pointSize &&
             fog == key.fog && coordinateIndex == key.coordinateIndex && projected == key.projected;
   }
};

// POSITIONT has already undergone application/runtime transform and lighting.
// Only reverse the viewport transform here; the common viewport supplies the
// D3D9 half-pixel shift. This lets original VB/IB data use the native fetch path.
// c0=(2/width,-2/height,1/depthInterval,0), c1=(-1-2*x/width,
// 1+2*y/height,-minZ/depthInterval,0). Texture matrices do not apply to POSITIONT.
inline std::vector<uint32_t> fixed_transformed_vertex_code(const FixedTransformedKey &key) {
   using namespace fixed_bytecode;
   if (key.colors & ~3u || key.coordinates & ~255u) return {};
   Writer w; w.code.push_back(0xfffe0200);
   w.op(31, {0x80000009, dst(1, 0)}); // POSITIONT
   for (uint32_t i = 0; i < 2; ++i)
      if (key.colors & (1u << i)) w.op(31, {0x8000000au | (i << 16), dst(1, i + 1)});
   for (uint32_t i = 0; i < 8; ++i)
      if (key.coordinates & (1u << i)) w.op(31, {0x80000005u | (i << 16), dst(1, i + 3)});
   if (key.pointSize) w.op(31, {0x80000004, dst(1, 11)});
   if (key.fog) w.op(31, {0x8000000b, dst(1, 12)}); // Runtime's separate FOG0 element.
   w.op(81, {dst(2, 254), 0, 0, 0, 0});
   w.op(81, {dst(2, 255), 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000});
   w.op(41 | (2u << 16), {alpha(v(0)), c(254, 0)}); // IFC_EQ: retain existing RHW=0 behavior.
   w.mov(dst(0, 0, 8), c(255));
   w.op(42, {});
   w.op(6, {dst(0, 0, 8), alpha(v(0))});
   w.op(43, {});
   w.mad(dst(0, 1, 7), v(0), c(0), c(1));
   w.mul(dst(4, 0, 7), r(1), alpha(r(0)));
   w.mov(dst(4, 0, 8), alpha(r(0)));
   w.mov(dst(5, 0), key.colors & 1 ? v(1) : c(255));
   w.mov(dst(5, 1), key.colors & 2 ? v(2) : c(254));
   // Public XYZRHW uses specular alpha; the runtime can instead supply a
   // separate FOG0 element after software vertex processing (FOGINFVF).
   w.mov(dst(4, 1, 1), key.fog ? v(12, 0) : key.colors & 2 ? alpha(v(2)) : c(255, 0));
   if (key.pointSize) w.mov(dst(4, 2, 1), v(11, 0));
   for (uint32_t i = 0; i < 8; ++i) {
      const auto source = key.coordinateIndex[i];
      const auto projected = key.projected[i];
      if (source >= 8 || (projected && (projected < 2 || projected > 4))) return {};
      w.mov(dst(0, 1), key.coordinates & (1u << source) ? v(source + 3) : c(254));
      if (projected) w.mov(dst(0, 1, 8), r(1, (projected - 1) * 0x55));
      w.mov(dst(6, i), r(1));
   }
   w.code.push_back(0xffff);
   return w.code;
}
} // namespace tgd3d::legacy9
