/* SPDX-License-Identifier: MIT
 * SM3 packed/disjoint varyings and extended SM2 register/predicate programs.
 * Values are exact binary fractions; pixel references are independent UNORM8.
 */
#pragma once
#include <cstdint>
#include <vector>

namespace legacy9_semantic_test {
constexpr unsigned images = 53; // 12 packed-I/O, 9 user clip, 32 SM2 predicate.
inline std::vector<uint32_t> vertex(bool reverse,bool dynamic) {
   std::vector<uint32_t> code{0xfffe0300};
   const auto emit=[&](std::initializer_list<uint32_t> x){code.insert(code.end(),x);};
   const auto dcl=[&](uint32_t usage,uint32_t index,uint32_t reg,uint32_t mask){emit({0x0200001f,0x80000000u|(index<<16)|usage,0xe0000000u|(mask<<16)|reg});};
   emit({0x0200001f,0x80000000,0x900f0000});dcl(0,0,0,15);
   if(reverse){dcl(5,2,3,8);dcl(5,1,3,6);dcl(5,0,3,1);}
   else{dcl(5,0,3,1);dcl(5,1,3,6);dcl(5,2,3,8);}
   dcl(5,3,4,5);dcl(5,4,4,10);
   emit({0x05000051,0xa00f0001,0x3e000000,0x3e800000,0x3ec00000,0x3f000000});
   emit({0x05000051,0xa00f0002,0x3d800000,0x3e000000,0x3e400000,0x3e800000});
   if(dynamic)emit({0x05000030,0xf00f0000,2,0,1,0});
   emit({0x02000001,0xe00f0000,0x90e40000});
   if(dynamic)emit({0x0200001b,0xf0000800,0xf0e40000,0x03000001,0xe00f2003,0xf0000800,0xa0e40001,0x1d});
   else emit({0x02000001,0xe00f0003,0xa0e40001,0x02000001,0xe00f0004,0xa0e40002});
   emit({0xffff});return code;
}
inline std::vector<uint32_t> pixel(unsigned mode) {
   const bool subset=mode==1,dynamic=mode==2;const uint32_t a=dynamic?3:7,b=dynamic?4:1;
   std::vector<uint32_t> code{0xffff0300};
   const auto emit=[&](std::initializer_list<uint32_t> x){code.insert(code.end(),x);};
   const auto dcl=[&](uint32_t index,uint32_t reg,uint32_t mask){emit({0x0200001f,0x80000005u|(index<<16),0x90000000u|(mask<<16)|reg});};
   dcl(2,a,8);dcl(1,a,subset?4:6);dcl(0,a,1);dcl(4,b,10);dcl(3,b,5);
   if(dynamic){
      emit({0x05000051,0xa00f0000,0,0,0,0,0x05000030,0xf00f0000,2,0,1,0});
      emit({0x02000001,0x800f0000,0xa0e40000,0x0200001b,0xf0000800,0xf0e40000,
         0x04000002,0x800f0000,0x80e40000,0x90e42003,0xf0000800,0x1d,0x02000001,0x800f0800,0x80e40000});
   }else if(subset){
      emit({0x05000051,0xa00f0000,0,0,0,0,0x02000001,0x800f0800,0xa0e40000,0x02000001,0x80040800,0x90aa0000u|a});
   }else emit({0x03000002,0x800f0800,0x90e40000u|a,0x90e40000u|b});
   emit({0xffff});return code;
}
inline std::vector<uint32_t> sm2(bool vertex,uint32_t component,bool negate) {
   std::vector<uint32_t> code{vertex?0xfffe0200u:0xffff0200u};
   const auto emit=[&](std::initializer_list<uint32_t> x){code.insert(code.end(),x);};
   if(vertex)emit({0x0200001f,0x80000000,0x900f0000});
   emit({0x0301005e,0xb00f1000,0xa0e40000,0xa0e40001,0x02000001,0x800f001f,0xa0e40002});
   const uint32_t predicate=0xb0001000u|(component*0x55u<<16)|(negate?0x0d000000u:0);
   emit({0x13000001,0x800f001f,predicate,0xa0e40003});
   if(vertex)emit({0x02000001,0xc00f0000,0x90e40000});
   emit({0x02000001,vertex?0xe00f0000u:0x800f0800u,0x80e4001f,0xffff});return code;
}
} // namespace legacy9_semantic_test
