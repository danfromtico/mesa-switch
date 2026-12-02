/* SPDX-License-Identifier: MIT */
#define TGD3D_LEGACY9_FRAGMENT_ONLY
#include "legacy9_fixed_host.cpp"
#include "tgd3d_legacy9_point.h"
#include "native/legacy9_fixed_cases.h"

namespace {
void size_oracle(const Fixture &f,FixedInputs input,float expected,bool clipped=false) {
   auto module=snapshot(f)->convert();require(bool(module),"point-size conversion");
   bind_reference_inputs(*module,input);ir::legalizeIr(*module,{});uint32_t found=0,clipFound=0;
   for(auto [it,end]=module->getCode();it!=end;++it) {
      if(it->getOpCode()!=ir::OpCode::eOutputStore)continue;
      const auto &decl=module->getOpForOperand(*it,0);
      if(decl.getOpCode()!=ir::OpCode::eDclOutputBuiltIn)continue;
      if(ir::BuiltIn(decl.getOperand(1))==ir::BuiltIn::eClipDistance) {
         const auto index=module->getOpForOperand(*it,1);if(!index.isConstant() || uint32_t(index.getOperand(0))!=6)continue;
         const auto actual=evaluate_value(*module,ir::SsaDef(it->getOperand(2)));
         require(actual.size()==1 && number(actual[0])==(clipped?-1.f:1.f),"zero-sized points clip without affecting triangles");++clipFound;continue;
      }
      if(ir::BuiltIn(decl.getOperand(1))!=ir::BuiltIn::ePointSize)continue;
      const auto actual=evaluate_value(*module,ir::SsaDef(it->getOperand(2)));
      require(actual.size()==1 && number(actual[0])==expected,"point size source and clamp match reference");++found;
   }
   require(found==1 && clipFound==1,"one point-size and private clip output");++numericalOracles;
}
}
#ifndef TGD3D_LEGACY9_POINT_HELPERS_ONLY
int main(int argc,char **argv) {
   std::setvbuf(stdout,nullptr,_IONBF,0);const char *out=argc==2?argv[1]:nullptr;
   PointParameters state;require(state.update(154,bits(9))==PointUpdate::Changed,"point size state");
   require(state.update(155,bits(3))==PointUpdate::Changed && state.update(166,bits(6))==PointUpdate::Changed,"point size bounds");
   const auto before=state.version;
   require(state.update(154,0x7f800000)==PointUpdate::Invalid && state.update(155,bits(7))==PointUpdate::Invalid && state.update(166,bits(2))==PointUpdate::Invalid,"invalid point bounds");
   require(state.version==before && state.update(154,bits(9))==PointUpdate::Unchanged,"point invalid/duplicate keeps version");
   require(state.update(156,1)==PointUpdate::Changed && state.words(true,64)[0]==0,"sprites do not affect non-point draws");
   state.topology(true);require(state.words(true,64)[0]==1 && state.words(false,64)[0]==1,"point sprite and point-primitive flags");
   state.topology(false);require(state.words(true,64)[0]==0,"topology restores vertex coordinates");
   state.topology(true);
   const std::vector<Fixture> vertices{
      {"point-vs1",ShaderStage::Vertex,{0xfffe0101,31,0x80000000,0x900f0000,1,0xc00f0000,0x90e40000,1,0xc0010002,0xa0000000,0xffff}},
      {"point-vs2",ShaderStage::Vertex,{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0x02000001,0xc0010002,0xa0000000,0xffff}},
      {"point-vs3",ShaderStage::Vertex,{0xfffe0300,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000000,0xe00f0000,0x0200001f,0x80000004,0xe0010001,0x02000001,0xe00f0000,0x90e40000,0x02000001,0xe0010001,0xa0000000,0xffff}},
   };
   for(const auto &f:vertices) {
      compile_fixture(f,out);
      for(float input:{1.f,4.f,10.f}) {FixedInputs values;values.constants[0][0]=input;values.pointWords=state.words(false,64);size_oracle(f,values,std::clamp(input,3.f,6.f));}
      for(float z:{-.25f,0.f,.5f,1.f,1.25f}) {
         FixedInputs values;values.constants[0][0]=4;values.position={100,100,z,1};values.pointWords=state.words(false,64);
         size_oracle(f,values,4,z<0 || z>1); // XY may overlap the viewport even if the center lies outside it.
      }
      FixedInputs behind;behind.constants[0][0]=4;behind.position={0,0,0,-1};behind.pointWords=state.words(false,64);size_oracle(f,behind,4,true);
   }
   FixedTransformedKey key;
   for(bool attribute:{false,true}) {
      key.pointSize=attribute;Fixture f{attribute?"point-tl-attribute":"point-tl-state",ShaderStage::Vertex,fixed_transformed_vertex_code(key)};compile_fixture(f,out);
      for(float input:{1.f,4.f,10.f}) {FixedInputs values;values.pointSize=input;values.pointWords=state.words(false,64);size_oracle(f,values,attribute?std::clamp(input,3.f,6.f):6.f);}
      PointParameters zero;zero.update(155,bits(0));zero.update(154,bits(0));zero.topology(true);
      FixedInputs values;values.pointSize=0;values.pointWords=zero.words(false,64);size_oracle(f,values,1,true);
      zero.topology(false);values.pointWords=zero.words(false,64);size_oracle(f,values,1,false);
   }
   for(uint32_t minor:{1u,4u}) {
      const std::string name="point-ps1-"+std::to_string(minor);Fixture f{name.c_str(),ShaderStage::Pixel,legacy9_fixed_test::sample_pixel_shader(minor)};compile_fixture(f,out);
      FixedInputs values;values.coordinateSamples=1;values.coordinates[0]={.25f,.5f,.75f,1};
      state.topology(false);values.pointWords=state.words(true,64);output_oracle(f,values,{.25f,.5f,0,1});
      state.topology(true);values.pointWords=state.words(true,64);output_oracle(f,values,{.125f,.875f,0,1});
   }
   for(uint32_t major:{2u,3u}) {
      const std::string name="point-ps"+std::to_string(major);
      const uint32_t input=major==2?0xb00f0000:0x900f0000,source=major==2?0xb0e40000:0x90e40000;
      Fixture f{name.c_str(),ShaderStage::Pixel,{0xffff0000u|(major<<8),0x0200001f,0x80000005,input,0x02000001,0x800f0800,source,0xffff}};compile_fixture(f,out);
      FixedInputs values;values.coordinates[0]={.25f,.5f,.75f,1};state.topology(false);values.pointWords=state.words(true,64);output_oracle(f,values,values.coordinates[0]);
      state.topology(true);values.pointWords=state.words(true,64);output_oracle(f,values,values.pointCoordinate);
   }
   std::printf("point host: %zu checks;%u numeric IR oracles;zero-size rasterization and projected sprites not GPU qualified\n",checks,numericalOracles);
}
#endif
