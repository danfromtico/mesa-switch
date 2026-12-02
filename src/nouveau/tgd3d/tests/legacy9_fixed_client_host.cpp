/* SPDX-License-Identifier: MIT */
#define TGD3D_LEGACY9_FRAGMENT_ONLY
#include "legacy9_fixed_host.cpp"
#include "native/legacy9_fixed_cases.h"

int main(int argc,char **argv) {
   std::setvbuf(stdout,nullptr,_IONBF,0);const char *out=argc==2?argv[1]:nullptr;
   namespace ft=legacy9_fixed_test;
   const auto cases=ft::cases();require(cases.size()==ft::combiner_images,"GPU combiner case count");
   FILE *reference=nullptr;
   if(out){const auto name=std::string(out)+"/reference.tsv";reference=std::fopen(name.c_str(),"wb");require(reference,"open GPU reference");}
   for(const auto &c:cases) {
      FixedPixelKey key;key.specular=c.specular;FixedInputs values;values.constants[0]=ft::argb(ft::factorArgb);
      for(uint32_t i=0;i<8;++i) {
         key.stages[i].color=c.stages[i].color;key.stages[i].alpha=c.stages[i].alpha;
         key.stages[i].result=c.stages[i].result;key.stages[i].dimension=c.stages[i].dimension;
         values.constants[i+1]=ft::argb(c.constants[i]);values.samples[i]=ft::texel;
      }
      Fixture f{c.name.c_str(),ShaderStage::Pixel,fixed_pixel_code(key)};compile_fixture(f,out);
      output_oracle(f,values,c.expected);
      if(reference){const auto rgba=ft::rgba(c.expected);std::fprintf(reference,"%s\t%u\t%u\t%u\t%u\n",c.name.c_str(),rgba[0],rgba[1],rgba[2],rgba[3]);}
   }
   if(reference)std::fclose(reference);
   Fixture vertex{"fixed-client-vs",ShaderStage::Vertex,ft::vertex_shader()};auto vs=snapshot(vertex);compile_fixture(vertex,out,vs);
   FixedTransformedKey key;key.colors=3;key.coordinates=255;
   Fixture transformed{"fixed-client-tl",ShaderStage::Vertex,fixed_transformed_vertex_code(key)};auto tl=snapshot(transformed);compile_fixture(transformed,out,tl);
   for(uint32_t major:{2u,3u}) {
      const std::string name="fixed-client-ps"+std::to_string(major);Fixture f{name.c_str(),ShaderStage::Pixel,ft::constant_pixel_shader(major)};
      compile_fixture(f,out,ShaderSource::link_pixel(snapshot(f),tl->reflection()->outputs));
   }
   for(uint32_t minor=1;minor<=4;++minor) {
      const std::string name="fixed-client-ps1-"+std::to_string(minor);Fixture f{name.c_str(),ShaderStage::Pixel,ft::sample_pixel_shader(minor)};
      compile_fixture(f,out,ShaderSource::link_pixel(snapshot(f),tl->reflection()->outputs));
   }
   FixedPixelKey sample;sample.stages[0].color={2,2,1,1};sample.stages[0].alpha={2,2,1,1};sample.stages[0].dimension=2;sample.stages[0].projected=4;
   Fixture linked{"fixed-client-projected-appvs",ShaderStage::Pixel,fixed_pixel_code(sample)};
   compile_fixture(linked,out,ShaderSource::link_pixel(snapshot(linked),vs->reflection()->outputs));
   for(uint32_t colors:{0u,2u,3u})for(uint32_t coordinates:{0u,255u}) {
      FixedTransformedKey fogKey;fogKey.colors=colors;fogKey.coordinates=coordinates;fogKey.fog=true;
      const std::string name="fixed-client-separate-fog-"+std::to_string(colors)+"-"+std::to_string(coordinates);
      Fixture f{name.c_str(),ShaderStage::Vertex,fixed_transformed_vertex_code(fogKey)};compile_fixture(f,out);
      FixedInputs values;values.separateFog=true;
      for(float fog:{-.25f,.25f,1.25f}) {values.fogValue=fog;vertex_oracle(f,fogKey,values);}
   }
   std::printf("fixed client host: %zu checks;%u numerical output oracles;97 exact generated/client/link fixtures;not Windows/GPU\n",checks,numericalOracles);
}
