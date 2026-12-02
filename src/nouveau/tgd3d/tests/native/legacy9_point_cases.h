/* SPDX-License-Identifier: MIT
 * Point inputs and independent pixel-grid references for the native GPU client.
 */
#pragma once
#include "legacy9_fixed_cases.h"

namespace legacy9_point_test {
using Color = legacy9_fixed_test::Color;
using Pixel = std::array<uint8_t,4>;
using Grid = std::vector<Pixel>;
enum class VertexMode { Transformed, Shader1, Shader2, Shader3 };
enum class PixelMode { Fixed, Texture11, Texture14, Texture2, Texture3, Coordinates2, Coordinates3 };
struct Point {
   float x=16,y=16,z=.5f,w=1,size=8;
   Color color{1,1,1,1},coordinate{.75f,.25f,.5f,1};
};
struct Vertex { Color position;float size;Color color,coordinate; };
static_assert(sizeof(Vertex)==52);
struct Case {
   std::string name;
   VertexMode vertex=VertexMode::Transformed;
   PixelMode pixel=PixelMode::Fixed;
   bool attribute=false,texture=false,sprite=false,twoTextures=false;
   float size=8,minimum=1,maximum=32;
   std::array<uint32_t,4> viewport{0,0,32,32};
   std::vector<Point> points{{}};
};
inline Vertex pack(const Case &c,const Point &p) {
   Vertex v{{p.x,p.y,p.z,p.w?p.w==1?1.f:1.f/p.w:0.f},p.size,p.color,p.coordinate};
   if(c.vertex!=VertexMode::Transformed) {
      v.position={((p.x-c.viewport[0])*2.f/c.viewport[2]-1)*p.w,
         (1-(p.y-c.viewport[1])*2.f/c.viewport[3])*p.w,p.z*p.w,p.w};
   }
   return v;
}
inline Grid reference(const Case &c) {
   Grid grid(32*32,Pixel{});
   constexpr Pixel checker[]{{255,0,0,255},{0,255,0,255},{0,0,255,255},{255,255,255,255}};
   for(const auto &p:c.points) {
      const float size=std::clamp(c.attribute?p.size:c.size,c.minimum,c.maximum);
      const float clipW=c.vertex==VertexMode::Transformed && p.w==0?1:p.w;
      if(size<=0 || clipW<=0 || p.z<0 || p.z>1)continue;
      const int left=int(std::ceil(p.x-size/2)),right=int(std::ceil(p.x+size/2));
      const int top=int(std::ceil(p.y-size/2)),bottom=int(std::ceil(p.y+size/2));
      for(int y=0;y<32;++y)for(int x=0;x<32;++x) {
         if(x<left || x>=right || y<top || y>=bottom || x<int(c.viewport[0]) || y<int(c.viewport[1]) ||
            x>=int(c.viewport[0]+c.viewport[2]) || y>=int(c.viewport[1]+c.viewport[3]))continue;
         Color coordinate=c.sprite?Color{(x-p.x+size/2)/size,(y-p.y+size/2)/size,0,0}:p.coordinate;
         Pixel color=legacy9_fixed_test::rgba(p.color);
         if(c.pixel==PixelMode::Coordinates2 || c.pixel==PixelMode::Coordinates3)color=legacy9_fixed_test::rgba(coordinate);
         else if(c.texture) {
            const unsigned u=coordinate[0]>=.5f,v=coordinate[1]>=.5f;color=checker[v*2+u];
            // The second checker is identical. Multiplication retains the
            // checker only if its point coordinates also reach that stage.
         }
         grid[y*32+x]=color;
      }
   }
   return grid;
}
inline std::vector<Case> cases() {
   std::vector<Case> all;
   for(unsigned i=0;i<6;++i) {
      Case c;c.name="point-state-"+std::to_string(i);
      c.size=std::array<float,6>{1,8,16,0,32,1}[i];c.minimum=i==3?0:i==5?8:1;c.maximum=i==4?8:32;all.push_back(c);
   }
   const std::vector<Point> mixed{{8,8,.5f,1,0,{1,0,0,1}},{8,24,.5f,1,8,{0,1,0,1}},{24,8,.5f,1,32,{0,0,1,1}}};
   {
      Case c;c.name="point-tl-attributes";c.attribute=true;c.minimum=0;c.maximum=8;c.points=mixed;all.push_back(c);
      c.name="point-tl-minimum";c.minimum=4;c.maximum=16;c.points={Point{16,16,.5f,1,0}};all.push_back(c);
   }
   for(VertexMode mode:{VertexMode::Shader1,VertexMode::Shader2,VertexMode::Shader3}) {
      Case c;c.vertex=mode;c.points=mixed;c.minimum=0;c.maximum=8;
      for(unsigned kind=0;kind<3;++kind) {
         c.name="point-vs"+std::to_string(unsigned(mode))+"-"+std::to_string(kind);
         c.attribute=kind==0;c.size=kind==1?0:8;all.push_back(c);
      }
   }
   for(VertexMode mode:{VertexMode::Transformed,VertexMode::Shader3}) {
      Case c;c.vertex=mode;const std::string suffix=mode==VertexMode::Transformed?"tl":"vs3";
      c.name="point-depth-"+suffix;
      c.points={{8,8,-.25f,1,8,{1,1,1,1}},{24,8,1.25f,1,8,{1,1,1,1}},
         {8,24,0,1,8,{1,0,0,1}},{24,24,1,1,8,{0,1,0,1}}};all.push_back(c);
      c.name="point-homogeneous-"+suffix;
      c.points={{8,8,.5f,-1,8,{1,0,0,1}},{24,8,.5f,0,8,{0,1,0,1}},{16,24,.5f,.5f,8,{0,0,1,1}}};all.push_back(c);
      c.name="point-xy-clip-"+suffix;
      c.points={{-2,8,.5f,1,8,{1,0,0,1}},{34,24,.5f,1,8,{0,1,0,1}},
         {8,-2,.5f,1,8,{0,0,1,1}},{24,34,.5f,1,8,{1,1,1,1}}};all.push_back(c);
   }
   {
      Case c;c.name="point-offset-viewport";c.viewport={4,6,24,20};c.points={{4,6,.5f,1,8,{1,0,0,1}},{28,26,.5f,1,8,{0,1,0,1}}};all.push_back(c);
      c=Case{};c.name="point-fractional";c.size=2.5f;c.points[0].x=16.25f;c.points[0].y=15.75f;all.push_back(c);
   }
   for(PixelMode mode:{PixelMode::Fixed,PixelMode::Texture11,PixelMode::Texture14,PixelMode::Texture2,PixelMode::Texture3,
                      PixelMode::Coordinates2,PixelMode::Coordinates3})for(bool sprite:{false,true}) {
      Case c;c.name="point-coordinates-"+std::to_string(unsigned(mode))+"-"+std::to_string(sprite);
      c.pixel=mode;c.texture=mode!=PixelMode::Coordinates2 && mode!=PixelMode::Coordinates3;c.sprite=sprite;c.size=16;all.push_back(c);
   }
   for(PixelMode mode:{PixelMode::Fixed,PixelMode::Texture2,PixelMode::Texture3}) {
      Case c;c.name="point-two-textures-"+std::to_string(unsigned(mode));c.pixel=mode;c.texture=c.sprite=c.twoTextures=true;c.size=16;all.push_back(c);
   }
   return all;
}
inline std::vector<uint32_t> vertex_shader(VertexMode mode,bool attribute) {
   if(mode==VertexMode::Transformed)return {};
   const uint32_t major=uint32_t(mode);std::vector<uint32_t> code{major==1?0xfffe0101u:0xfffe0000u|(major<<8)};
   const auto op=[&](uint32_t opcode,std::initializer_list<uint32_t> args){code.push_back(opcode|(major==1?0u:uint32_t(args.size())<<24));code.insert(code.end(),args);};
   op(31,{0x80000000,0x900f0000});if(attribute)op(31,{0x80000004,0x90010001});
   op(31,{0x8000000a,0x900f0002});op(31,{0x80000005,0x900f0003});
   if(major==3) {
      op(31,{0x80000000,0xe00f0000});if(attribute)op(31,{0x80000004,0xe0010001});
      op(31,{0x8000000a,0xe00f0002});op(31,{0x80000005,0xe00f0003});op(31,{0x80010005,0xe00f0004});
      op(1,{0xe00f0000,0x90e40000});if(attribute)op(1,{0xe0010001,0x90000001});
      op(1,{0xe00f0002,0x90e40002});op(1,{0xe00f0003,0x90e40003});op(1,{0xe00f0004,0x90e40003});
   } else {
      op(1,{0xc00f0000,0x90e40000});if(attribute)op(1,{0xc0010002,0x90000001});
      op(1,{0xd00f0000,0x90e40002});op(1,{0xe00f0000,0x90e40003});op(1,{0xe00f0001,0x90e40003});
   }
   code.push_back(0xffff);return code;
}
inline std::vector<uint32_t> pixel_shader(PixelMode mode,bool twoTextures=false) {
   if(mode==PixelMode::Fixed)return {};
   if(mode==PixelMode::Texture11 || mode==PixelMode::Texture14)return legacy9_fixed_test::sample_pixel_shader(mode==PixelMode::Texture11?1:4);
   const bool v3=mode==PixelMode::Texture3 || mode==PixelMode::Coordinates3;
   const bool sample=mode==PixelMode::Texture2 || mode==PixelMode::Texture3;
   std::vector<uint32_t> code{v3?0xffff0300u:0xffff0200u};
   const auto op=[&](uint32_t opcode,std::initializer_list<uint32_t> args){code.push_back(opcode|(uint32_t(args.size())<<24));code.insert(code.end(),args);};
   op(31,{v3?0x80000005u:0x80000000u,v3?0x900f0000u:0xb00f0000u});
   const uint32_t coord=v3?0x90e40000:0xb0e40000;
   if(sample) {
      op(31,{0x90000000,0xa00f0800});
      if(twoTextures){op(31,{v3?0x80010005u:0x80000000u,v3?0x900f0001u:0xb00f0001u});op(31,{0x90000000,0xa00f0801});}
      op(66,{0x800f0000,coord,0xa0e40800});
      if(twoTextures){op(66,{0x800f0001,coord|1u,0xa0e40801});op(5,{0x800f0000,0x80e40000,0x80e40001});}
      op(1,{0x800f0800,0x80e40000});
   } else op(1,{0x800f0800,coord});
   code.push_back(0xffff);return code;
}
inline constexpr uint32_t case_count=42,transition_images=3,images=case_count+transition_images;
} // namespace legacy9_point_test
