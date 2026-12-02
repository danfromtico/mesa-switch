/* SPDX-License-Identifier: MIT
 * Test-only state cases and scalar references, independent of the production
 * bytecode generator. Shared by the GPU client and its portable qualification.
 */
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace legacy9_fixed_test {
using Color = std::array<float,4>;
inline constexpr Color diffuse{.25f,.5f,.75f,.375f},specular{.125f,.25f,.375f,.625f},texel{.75f,.125f,.5f,.25f};
inline constexpr uint32_t factorArgb=0xa08040e0,constantArgb=0xc060e040;
inline Color argb(uint32_t value) {return {float((value>>16)&255)/255,float((value>>8)&255)/255,float(value&255)/255,float(value>>24)/255};}
inline std::array<uint8_t,4> rgba(Color color) {
   std::array<uint8_t,4> result{};
   for(uint32_t i=0;i<4;++i)result[i]=uint8_t(std::lround(255*std::clamp(color[i],0.f,1.f)));
   return result;
}
inline Color operation(uint32_t op,const Color &a,const Color &b,const Color &c,const Color &current) {
   Color out=current;const auto factor=argb(factorArgb);
   float dot=0;for(uint32_t i=0;i<3;++i)dot+=4*(a[i]-.5f)*(b[i]-.5f);
   for(uint32_t i=0;i<4;++i) {
      float value=current[i];bool clamp=true;
      switch(op) {
      case 1:case 22:case 23:clamp=false;break;
      case 2:case 17:value=a[i];clamp=false;break;
      case 3:value=b[i];clamp=false;break;
      case 4:value=a[i]*b[i];break;case 5:value=2*a[i]*b[i];break;case 6:value=4*a[i]*b[i];break;
      case 7:value=a[i]+b[i];break;case 8:value=a[i]+b[i]-.5f;break;case 9:value=2*(a[i]+b[i]-.5f);break;
      case 10:value=a[i]-b[i];break;case 11:value=a[i]+b[i]-a[i]*b[i];break;
      case 12:case 13:case 14:case 16: {
         const float weight=op==12?diffuse[3]:op==13?texel[3]:op==14?factor[3]:current[3];
         value=weight*a[i]+(1-weight)*b[i];clamp=false;break;
      }
      case 15:value=a[i]+(1-texel[3])*b[i];break;
      case 18:value=a[i]+a[3]*b[i];break;case 19:value=a[i]*b[i]+a[3];break;
      case 20:value=a[i]+(1-a[3])*b[i];break;case 21:value=(1-a[i])*b[i]+a[3];break;
      case 24:value=dot;break;case 25:value=a[i]*b[i]+c[i];break;
      case 26:value=c[i]*a[i]+(1-c[i])*b[i];clamp=false;break;
      }
      out[i]=clamp?std::clamp(value,0.f,1.f):value;
   }
   return out;
}
struct Stage {
   std::array<uint32_t,4> color{1,2,1,1},alpha{1,2,1,1};
   uint32_t result=1,dimension=0;
};
struct Case {
   std::string name;
   std::array<Stage,8> stages{};
   std::array<uint32_t,8> constants{};
   Color expected{};
   bool specular=false;
   Case() {constants.fill(constantArgb);}
};
inline std::vector<Case> cases() {
   std::vector<Case> all;const auto factor=argb(factorArgb),constant=argb(constantArgb);
   for(uint32_t op=1;op<=26;++op) {
      Case c;c.name="fixed-op-"+std::to_string(op);auto &s=c.stages[0];s.color={op,2,3,0};s.alpha={2,2,1,1};s.dimension=2;
      c.expected=operation(op,texel,factor,diffuse,diffuse);
      if(op!=1 && op!=24)c.expected[3]=texel[3];all.push_back(c);
      if(op>=18 && op<=23)continue;
      c.name="fixed-alpha-"+std::to_string(op);s.color={2,0,1,1};s.alpha={op,2,3,0};
      c.expected=diffuse;c.expected[3]=operation(op,texel,factor,diffuse,diffuse)[3];all.push_back(c);
   }
   for(uint32_t selector=0;selector<7;++selector)for(uint32_t flags=0;flags<4;++flags) {
      Case c;c.name="fixed-arg-"+std::to_string(selector)+"-"+std::to_string(flags);
      c.stages[0].color={2,6,1,1};c.stages[0].alpha={2,6,1,1};c.stages[0].result=5;
      const uint32_t argument=selector|(flags<<4);
      c.stages[1].color={2,argument,1,1};c.stages[1].alpha={2,argument,1,1};c.stages[1].dimension=2;
      c.expected=selector<=1?diffuse:selector==2?texel:selector==3?factor:selector==4?specular:constant;
      if(flags&1)for(auto &v:c.expected)v=1-v;
      if(flags&2)c.expected.fill(c.expected[3]);all.push_back(c);
   }
   for(uint32_t mask=1;mask<4;++mask) {
      Case c;c.name="fixed-premodulate-"+std::to_string(mask);
      c.stages[0].color={mask&1?17u:2u,0,1,1};c.stages[0].alpha={mask&2?17u:2u,0,1,1};
      c.stages[1].color={4,1,3,1};c.stages[1].alpha={4,1,6,1};c.stages[1].dimension=2;
      for(uint32_t i=0;i<3;++i)c.expected[i]=diffuse[i]*factor[i]*(mask&1?texel[i]:1);
      c.expected[3]=diffuse[3]*constant[3]*(mask&2?texel[3]:1);all.push_back(c);
   }
   for(uint32_t changed=0;changed<2;++changed) {
      Case c;c.name=changed?"fixed-eight-stages-updated":"fixed-eight-stages";c.expected=diffuse;
      for(uint32_t i=0;i<8;++i) {
         auto &s=c.stages[i];s.color={7,1,6,1};s.alpha={2,6,1,1};
         const uint32_t value=4+i+(changed && i==7?6:0);
         c.constants[i]=0x80000000|(value<<16)|(value<<8)|value;
         for(uint32_t j=0;j<3;++j)c.expected[j]=std::min(1.f,c.expected[j]+float(value)/255);
      }
      c.expected[3]=128.f/255;all.push_back(c);
   }
   {
      Case c;c.name="fixed-specular";c.stages[0].color={2,0,1,1};c.stages[0].alpha={2,0,1,1};c.specular=true;c.expected=diffuse;
      for(uint32_t i=0;i<3;++i)c.expected[i]+=specular[i];all.push_back(c);
   }
   for(uint32_t null=0;null<2;++null) {
      Case c;c.name=null?"fixed-null-tail":"fixed-disabled-tail";
      c.stages[0].color={2,6,1,1};c.stages[0].alpha={2,6,1,1};c.stages[1].color[0]=null?4:1;
      c.stages[2].color={2,3,1,1};c.stages[2].alpha={2,3,1,1};c.expected=constant;all.push_back(c);
   }
   return all;
}
inline std::vector<uint32_t> vertex_shader() {
   return {0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0x02000001,0xe00f0000,0xa0e40000,0xffff};
}
inline std::vector<uint32_t> constant_pixel_shader(uint32_t major) {
   return {0xffff0000u|(major<<8),0x02000001,0x800f0800,0xa0e40000,0xffff};
}
inline std::vector<uint32_t> sample_pixel_shader(uint32_t minor) {
   return minor<4?std::vector<uint32_t>{0xffff0100u|minor,0x42,0xb00f0000,1,0x800f0000,0xb0e40000,0xffff}:
      std::vector<uint32_t>{0xffff0104,0x42,0x800f0000,0xb0e40000,0xffff};
}
inline constexpr uint32_t combiner_images=82,extra_images=4+16+4+6+1+24+12+18;
inline constexpr uint32_t images=combiner_images+extra_images;
} // namespace legacy9_fixed_test
