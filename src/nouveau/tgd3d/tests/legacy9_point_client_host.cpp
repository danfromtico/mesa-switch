/* SPDX-License-Identifier: MIT */
#define TGD3D_LEGACY9_POINT_HELPERS_ONLY
#include "legacy9_point_host.cpp"
#include "native/legacy9_point_cases.h"
#include <map>

int main(int argc,char **argv) {
   namespace pt=legacy9_point_test;
   std::setvbuf(stdout,nullptr,_IONBF,0);const char *out=argc==2?argv[1]:nullptr;
   const auto cases=pt::cases();require(cases.size()==pt::case_count,"point client case count");
   std::map<std::pair<uint32_t,bool>,std::shared_ptr<const ShaderSource>> vertices;
   std::vector<std::vector<uint8_t>> pixels;
   uint32_t fixtures=0;
   const auto save=[&](const std::string &name,const pt::Grid &grid) {
      if(!out)return;
      const auto path=std::string(out)+"/"+name+".reference.bgra";FILE *file=std::fopen(path.c_str(),"wb");require(file,"point reference file");
      for(const auto &rgba:grid){const uint8_t bgra[]{rgba[2],rgba[1],rgba[0],rgba[3]};require(std::fwrite(bgra,1,4,file)==4,"point reference bytes");}
      std::fclose(file);
   };
   for(const auto &c:cases) {
      save(c.name,pt::reference(c));
      const auto key=std::make_pair(uint32_t(c.vertex),c.attribute);
      if(!vertices.count(key)) {
         auto code=pt::vertex_shader(c.vertex,c.attribute);
         if(code.empty()){FixedTransformedKey fixed;fixed.colors=1;fixed.coordinates=1;fixed.pointSize=c.attribute;code=fixed_transformed_vertex_code(fixed);}
         const std::string name="point-client-vs-"+std::to_string(key.first)+"-"+std::to_string(key.second);
         Fixture f{name.c_str(),ShaderStage::Vertex,code};auto source=snapshot(f);compile_fixture(f,out,source);vertices.emplace(key,source);++fixtures;
         FixedInputs values;values.constants[0]={2.f/32,-2.f/32,1,0};values.constants[1]={-1,1,0,0};values.pointSize=6;values.pointWords={1,bits(8),bits(0),bits(16)};
         size_oracle(f,values,c.attribute?6:8);
      }
      auto code=pt::pixel_shader(c.pixel,c.twoTextures);
      if(code.empty()) {
         FixedPixelKey fixed;auto &s=fixed.stages[0];s.color={2,c.texture?2u:0u,1,1};s.alpha=s.color;s.dimension=c.texture?2:0;
         if(c.twoTextures){fixed.stages[1].color={4,1,2,1};fixed.stages[1].alpha={4,1,2,1};fixed.stages[1].dimension=2;}
         code=fixed_pixel_code(fixed);
      }
      const std::string name="point-client-ps-"+std::to_string(pixels.size());Fixture f{name.c_str(),ShaderStage::Pixel,code};
      auto source=ShaderSource::link_pixel(snapshot(f),vertices.at(key)->reflection()->outputs);
      if(std::find(pixels.begin(),pixels.end(),source->identity())==pixels.end()){compile_fixture(f,out,source);pixels.push_back(source->identity());++fixtures;}
      FixedInputs values;values.coordinates[0]={.25f,.5f,.75f,1};values.coordinateSamples=c.twoTextures?3:1;
      values.pointWords={c.sprite?1u:0u,bits(1),bits(1),bits(1)};Color expected=values.diffuse;
      if(c.texture) {
         const auto xy=c.sprite?values.pointCoordinate:values.coordinates[0];expected={xy[0],xy[1],0,1};
         if(c.twoTextures)for(auto &v:expected)v*=v;
      } else if(c.pixel==pt::PixelMode::Coordinates2 || c.pixel==pt::PixelMode::Coordinates3)expected=c.sprite?values.pointCoordinate:values.coordinates[0];
      output_oracle(f,values,expected);
   }
   pt::Case transition;transition.vertex=pt::VertexMode::Shader2;transition.pixel=pt::PixelMode::Texture2;transition.texture=transition.sprite=true;transition.size=16;transition.minimum=0;
   save("point-transition-before",pt::reference(transition));save("point-transition-zero-size-triangle",pt::Grid(32*32,{0,255,0,255}));save("point-transition-after",pt::reference(transition));
   std::printf("point client host: %zu checks;%u numerical IR oracles;%u shader/link fixtures;%u reference grids;not Windows/GPU\n",checks,numericalOracles,fixtures,pt::images);
}
