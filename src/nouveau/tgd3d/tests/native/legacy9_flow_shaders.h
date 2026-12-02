/* SPDX-License-Identifier: MIT
 * Shared bytecode generator for host compilation and the hardware pixel client.
 * c0/c1 determine p0; c2/c3 are the false/true branch colors. All are runtime
 * constants so the GPU must execute both paths without recompiling the shader.
 */
#pragma once
#include <cstdint>
#include <vector>

inline std::vector<uint32_t> legacy9_flow_shader(bool vertex, uint32_t opcode,
                                               uint32_t component, bool negate)
{
   std::vector<uint32_t> code{vertex ? 0xfffe0300u : 0xffff0300u};
   const auto emit = [&](std::initializer_list<uint32_t> words) { code.insert(code.end(), words); };
   if (vertex) {
      emit({0x0200001f,0x80000000,0x900f0000}); // dcl_position v0
      emit({0x0200001f,0x80000000,0xe00f0000}); // dcl_position o0
      emit({0x0200001f,0x80000005,0xe00f0001}); // dcl_texcoord0 o1
   }
   emit({0x05000030,0xf00f0000,3,0,1,0}); // defi i0,3,0,1,0
   if (vertex) emit({0x02000001,0xe00f0000,0x90e40000});
   emit({0x0301005e,0xb00f1000,0xa0e40000,0xa0e40001}); // setp_gt p0,c0,c1
   emit({0x02000001,0x800f0000,0xa0e40002}); // mov r0,c2
   const uint32_t predicate=0xb0001000u|(component*0x55u<<16)|(negate?0x0d000000u:0);
   if (opcode==0x28) {
      emit({0x01000028,predicate,0x02000001,0x800f0000,0xa0e40003,0x2b});
   } else if (opcode==0x1a) {
      emit({0x0200001a,0xa0e41000,predicate});
   } else {
      emit({0x01000026,0xf0e40000,0x01000026,0xf0e40000}); // nested rep
      emit({0x01000060,predicate,0x02000001,0x800f0000,0xa0e40003,0x27,0x27});
   }
   emit({0x02000001,vertex?0xe00f0001u:0x800f0800u,0x80e40000});
   if (opcode==0x1a) emit({0x1c,0x0100001e,0xa0001000,0x02000001,0x800f0000,0xa0e40003,0x1c});
   emit({0xffff});
   return code;
}
