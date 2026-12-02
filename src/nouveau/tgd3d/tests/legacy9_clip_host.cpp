/* SPDX-License-Identifier: MIT */
#define TGD3D_LEGACY9_FRAGMENT_ONLY
#include "legacy9_fixed_host.cpp"
#include "tgd3d_legacy9_clip.h"
#include "native/legacy9_point_cases.h"

namespace {
void clip_oracle(const Fixture &fixture,const ClipParameters &state,const Color &position) {
   auto source=snapshot(fixture);auto module=source->convert();require(bool(module),"clip vertex conversion");
   require(source->reflection()->bufferBytes[uint32_t(ShaderBuffer::ClipPlanes)]==100,"clip plane scalar-block ABI");
   FixedInputs input;input.position=position;input.clipWords=state.words();
   bind_reference_inputs(*module,input);ir::legalizeIr(*module,{});
   std::vector<float> expected;
   for(unsigned i=0;i<6;++i)if(state.mask & (1u<<i)) {
      float distance=0;for(unsigned c=0;c<4;++c)distance+=state.planes[i][c]*position[c];
      expected.push_back(distance);
   }
   expected.resize(6,0);unsigned mask=0;ir::SsaDef owner;
   for(auto [it,end]=module->getCode();it!=end;++it) {
      if(it->getOpCode()==ir::OpCode::eFunction)owner=it->getDef();
      if(it->getOpCode()!=ir::OpCode::eOutputStore)continue;
      const auto &decl=module->getOpForOperand(*it,0);
      if(decl.getOpCode()!=ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1))!=ir::BuiltIn::eClipDistance)continue;
      const auto address=evaluate_value(*module,ir::SsaDef(it->getOperand(1)));
      require(address.size()==1 && address[0]<7,"clip output index");
      if(address[0]==6)continue; // Independent point-size clip plane.
      // Clipping is a side-effecting helper called once by these vertex
      // fixtures. Bind its actual position argument before evaluating stores.
      Arguments parameters;unsigned calls=0;
      const auto &function=module->getOp(owner);
      for(const auto &call:*module)if(call.getOpCode()==ir::OpCode::eFunctionCall && ir::SsaDef(call.getOperand(0))==owner) {
         require(call.getOperandCount()==function.getOperandCount()+1,"clip helper call shape");++calls;
         for(unsigned i=0;i<function.getOperandCount();++i)
            parameters.emplace_back(ir::SsaDef(function.getOperand(i)),evaluate_value(*module,ir::SsaDef(call.getOperand(i+1))));
      }
      require(calls==1,"one clipping helper invocation");
      const auto value=evaluate_value(*module,ir::SsaDef(it->getOperand(2)),parameters);
      require(value.size()==1 && std::abs(number(value[0])-expected[address[0]])<1e-6f,"homogeneous user plane distance");
      mask|=1u<<address[0];
   }
   require(mask==63,"six user clip distances");++numericalOracles;
}
}

int main(int argc,char **argv) {
   require(argc==2,"clip fixture directory");std::setvbuf(stdout,nullptr,_IONBF,0);
   ClipParameters state;
   const Color planes[]{{1,0,0,0},{-1,0,0,0},{0,1,0,0},{0,-1,0,0},{0,0,1,-.5f},{0,0,-1,.5f}};
   const auto initial=state.words();
   for(unsigned i=0;i<6;++i)require(state.set(i,planes[i].data())==ClipUpdate::Changed,"set independent plane");
   require(state.words()==initial,"disabled plane edits leave effective buffer unchanged");
   const auto version=state.version;const auto saved=state.planes;
   auto invalid=planes[0];invalid[2]=std::numeric_limits<float>::infinity();
   require(state.set(6,planes[0].data())==ClipUpdate::Invalid && state.set(0,nullptr)==ClipUpdate::Invalid &&
      state.set(0,invalid.data())==ClipUpdate::Invalid && state.enable(64)==ClipUpdate::Invalid,"invalid plane state rejected");
   require(state.version==version && state.planes==saved && state.set(5,planes[5].data())==ClipUpdate::Unchanged,"failed and duplicate plane updates preserve state");
   for(auto mode:{legacy9_point_test::VertexMode::Shader1,legacy9_point_test::VertexMode::Shader2,legacy9_point_test::VertexMode::Shader3}) {
      const std::string name="clip-vs"+std::to_string(unsigned(mode));
      Fixture fixture{name.c_str(),ShaderStage::Vertex,legacy9_point_test::vertex_shader(mode,false)};
      compile_fixture(fixture,argv[1]);
      for(unsigned mask:{0u,1u,32u,21u,42u,63u}) {
         state.enable(mask);const auto words=state.words();unsigned count=0;
         for(unsigned i=0;i<6;++i)if(mask&(1u<<i)) {
            require(!std::memcmp(words.data()+1+4*count,planes[i].data(),16),"sparse API mask packs original equations");++count;
         }
         require(words[0]==count,"effective clip count");
         for(const auto &position:std::array<Color,3>{{{0,0,.5f,1},{.25f,-.5f,.75f,1},{.5f,-1,1.5f,2}}})
            clip_oracle(fixture,state,position);
      }
   }
   std::printf("clip host: %zu checks;%u homogeneous plane oracles;not Windows/GPU\n",checks,numericalOracles);
}
