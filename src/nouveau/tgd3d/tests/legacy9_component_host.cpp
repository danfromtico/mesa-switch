/* SPDX-License-Identifier: MIT */
#define TGD3D_LEGACY9_FRAGMENT_ONLY
#include "legacy9_fixed_host.cpp"
#include "tgd3d_legacy9_line.h"
#include "native/legacy9_semantic_cases.h"

namespace {
const Color first{.125f,.25f,.375f,.5f},second{.0625f,.125f,.1875f,.25f};
void emit(std::vector<uint32_t> &code,std::initializer_list<uint32_t> words) {code.insert(code.end(),words);}
void dcl(std::vector<uint32_t> &code,uint32_t usage,uint32_t index,uint32_t reg,uint32_t mask,bool pixel=false) {
   emit(code,{0x0200001f,0x80000000u|(index<<16)|usage,(pixel?0x90000000u:0xe0000000u)|(mask<<16)|reg});
}
void def(std::vector<uint32_t> &code,uint32_t reg,const Color &value) {
   emit(code,{0x05000051,0xa00f0000u|reg,bits(value[0]),bits(value[1]),bits(value[2]),bits(value[3])});
}
Fixture vertex(bool reverse=false,bool dynamic=false) {
   Fixture f{reverse?"components-vs-reordered":dynamic?"components-vs-relative":"components-vs",ShaderStage::Vertex,{0xfffe0300}};
   dcl(f.code,0,0,0,15);
   if(reverse){dcl(f.code,5,2,3,8);dcl(f.code,5,1,3,6);dcl(f.code,5,0,3,1);}
   else {dcl(f.code,5,0,3,1);dcl(f.code,5,1,3,6);dcl(f.code,5,2,3,8);}
   dcl(f.code,5,3,4,5);dcl(f.code,5,4,4,10);
   def(f.code,0,{0,0,.5f,1});def(f.code,1,first);def(f.code,2,second);
   if(dynamic)emit(f.code,{0x05000030,0xf00f0000,2,0,1,0});
   emit(f.code,{0x02000001,0xe00f0000,0xa0e40000});
   if(dynamic)emit(f.code,{0x0200001b,0xf0000800,0xf0e40000,0x03000001,0xe00f2003,0xf0000800,0xa0e40001,0x1d});
   else emit(f.code,{0x02000001,0xe00f0003,0xa0e40001,0x02000001,0xe00f0004,0xa0e40002});
   emit(f.code,{0xffff});return f;
}
Fixture pixel(bool subset=false,bool dynamic=false) {
   Fixture f{subset?"components-ps-subset":dynamic?"components-ps-relative":"components-ps",ShaderStage::Pixel,{0xffff0300}};
   const uint32_t a=dynamic?3:7,b=dynamic?4:1;
   dcl(f.code,5,2,a,8,true);dcl(f.code,5,1,a,subset?4:6,true);dcl(f.code,5,0,a,1,true);
   dcl(f.code,5,4,b,10,true);dcl(f.code,5,3,b,5,true);
   if(dynamic) {
      def(f.code,0,{0,0,0,0});emit(f.code,{0x05000030,0xf00f0000,2,0,1,0});
      emit(f.code,{0x02000001,0x800f0000,0xa0e40000,0x0200001b,0xf0000800,0xf0e40000,
         0x04000002,0x800f0000,0x80e40000,0x90e42003,0xf0000800,0x1d,0x02000001,0x800f0800,0x80e40000});
   } else if(subset) {
      def(f.code,0,{0,0,0,0});emit(f.code,{0x02000001,0x800f0800,0xa0e40000,0x02000001,0x80040800,0x90aa0000u|a});
   } else emit(f.code,{0x03000002,0x800f0800,0x90e40000u|a,0x90e40000u|b});
   emit(f.code,{0xffff});return f;
}
using Grid=std::map<std::pair<uint32_t,uint32_t>,float>;
Grid outputs(const ir::Builder &module) {
   Grid result;
   for(const auto &[def,data]:trace_function(module,{}, {},0).outputs) {
      const auto &store=module.getOp(def),&decl=module.getOpForOperand(store,0);
      if(decl.getOpCode()!=ir::OpCode::eDclOutput)continue;
      const uint32_t start=ir::SsaDef(store.getOperand(1))?evaluate_value(module,ir::SsaDef(store.getOperand(1)))[0]:0;
      for(uint32_t i=0;i<data.size();++i)result[{uint32_t(decl.getOperand(1)),uint32_t(decl.getOperand(2))+start+i}]=number(data[i]);
   }
   return result;
}
void bind_inputs(ir::Builder &module,const Grid *producer=nullptr) {
   std::vector<ir::SsaDef> loads;
   for(const auto &op:module)if(op.getOpCode()==ir::OpCode::eInputLoad && module.getOpForOperand(op,0).getOpCode()==ir::OpCode::eDclInput)loads.push_back(op.getDef());
   for(auto id:loads) {
      const auto op=module.getOp(id),decl=module.getOpForOperand(op,0);
      const auto semantic=ir::IoMap::getSemanticForOp(module,decl);
      const uint32_t start=ir::SsaDef(op.getOperand(1))?evaluate_value(module,ir::SsaDef(op.getOperand(1)))[0]:0;
      auto value=ir::Op(ir::OpCode::eConstant,op.getType());
      for(uint32_t i=0;i<op.getType().computeFlattenedScalarCount();++i) {
         const uint32_t component=uint32_t(decl.getOperand(2))+start+i;
         const float data=producer?producer->at({uint32_t(decl.getOperand(1)),component}):(semantic.index<3?first:second)[component];
         value.addOperand(data);
      }
      module.rewriteDef(id,module.add(std::move(value)));
   }
   bind_reference_inputs(module,FixedInputs{});
}
Grid vertex_values(const Fixture &f) {
   auto source=snapshot(f);auto module=source->convert();require(bool(LineGeometry::create(*module)),"packed output fits line geometry interface");
   ir::legalizeIr(*module,{});const auto values=outputs(*module);require(values.size()==8,"eight distinct vertex components");
   for(const auto &entry:*source->reflection()->outputs)if(entry.getType()!=ir::IoEntryType::eBuiltIn) {
      const auto semantic=source->reflection()->outputs->getSemanticForEntry(entry);
      for(uint32_t c=0;c<4;++c)if(entry.getComponentMask()&(1u<<c))
         require(values.at({entry.getLocationIndex(),c})==(semantic.index<3?first:second)[c],"vertex semantic owns original component");
   }
   ++numericalOracles;return values;
}
void pixel_values(const Fixture &f,const std::shared_ptr<const ShaderSource> &linked,const Grid &producer,const Color &expected) {
   auto module=linked->convert();bind_inputs(*module,&producer);ir::legalizeIr(*module,{});
   const auto value=outputs(*module);require(value.size()==4,"four pixel outputs");
   for(uint32_t c=0;c<4;++c)require(value.at({0,c})==expected[c],"linked pixel retains requested component");
   ++numericalOracles;
}
void dynamic_dispatch(const Fixture &v,const Fixture &p) {
   unsigned storesFound=0,loadsFound=0;
   auto vs=snapshot(v)->convert();ir::ConvertControlFlowPass::runPass(*vs);ir::CleanupControlFlowPass::runPass(*vs);
   std::map<uint32_t,std::pair<uint32_t,uint32_t>> destinations;
   for(const auto &op:*vs)if(op.getOpCode()==ir::OpCode::eOutputStore) {
      const auto &decl=vs->getOpForOperand(op,0);if(decl.getOpCode()!=ir::OpCode::eDclOutput)continue;
      const auto &load=vs->getOpForOperand(op,2);require(load.getOpCode()==ir::OpCode::eTmpLoad,"unpromoted output temporary");
      destinations[ir::SsaDef(load.getOperand(0)).getId()]={ir::IoMap::getSemanticForOp(*vs,decl).index,uint32_t(decl.getOperand(2))};
   }
   for(const auto &op:*vs)if(op.getOpCode()==ir::OpCode::eFunction && op.getOperandCount()==2 &&
      vs->getOpForOperand(op,0).getType()==ir::ScalarType::eU32 && vs->getOpForOperand(op,1).getType()==ir::ScalarType::eF32) {
      ++storesFound;
      for(uint32_t reg:{3u,4u,11u})for(uint32_t c=0;c<4;++c) {
         Arguments args{{ir::SsaDef(op.getOperand(0)),{reg*4+c}},{ir::SsaDef(op.getOperand(1)),{bits(.875f)}}};
         const auto trace=trace_function(*vs,op.getDef(),args,0);require(trace.temporaries.size()==(reg==11?0u:1u),"relative output selects one declared lane");
         if(reg!=11) {
            const auto target=destinations.at(trace.temporaries[0].first.getId());
            require(target.first==(reg==3?(c==0?0u:c==3?2u:1u):(c%2?4u:3u)) && target.second==c && trace.temporaries[0].second==Bits{bits(.875f)},"relative output retains semantic and scalar value");
         }
         ++numericalOracles;
      }
   }
   auto ps=snapshot(p)->convert();bind_inputs(*ps);ir::ConvertControlFlowPass::runPass(*ps);ir::CleanupControlFlowPass::runPass(*ps);
   for(const auto &op:*ps)if(op.getOpCode()==ir::OpCode::eFunction && op.getOperandCount()==1 &&
      ps->getOpForOperand(op,0).getType()==ir::ScalarType::eU32 && op.getType()==ir::Type(ir::ScalarType::eF32,4)) {
      ++loadsFound;
      for(uint32_t reg:{3u,4u,9u}) {
         const auto trace=trace_function(*ps,op.getDef(),{{ir::SsaDef(op.getOperand(0)),{reg}}},0);
         const auto expected=reg==4?second:reg==3?first:Color{};require(trace.returned.size()==4,"relative input returns full register");
         for(uint32_t c=0;c<4;++c)require(number(trace.returned[c])==expected[c],"relative input gathers component owners");
         ++numericalOracles;
      }
   }
   require(storesFound==1 && loadsFound==1,"both actual relative-index dispatchers executed");
}
}

static void client_controls(const char *directory) {
   namespace st=legacy9_semantic_test;
   for(bool reverse:{false,true})for(bool dynamic:{false,true}) {
      const std::string name="client-components-vs-"+std::to_string(reverse)+"-"+std::to_string(dynamic);
      const Fixture v{name.c_str(),ShaderStage::Vertex,st::vertex(reverse,dynamic)};
      compile_fixture(v,directory);const auto source=snapshot(v);auto module=source->convert();
      bind_reference_inputs(*module,FixedInputs{});ir::legalizeIr(*module,{});const auto data=outputs(*module);
      require(data.size()==8,"client vertex emits eight packed lanes");
      for(const auto &entry:*source->reflection()->outputs)if(entry.getType()!=ir::IoEntryType::eBuiltIn) {
         const auto semantic=source->reflection()->outputs->getSemanticForEntry(entry);
         for(uint32_t c=0;c<4;++c)if(entry.getComponentMask()&(1u<<c))
            require(data.at({entry.getLocationIndex(),c})==((dynamic || semantic.index<3)?first:second)[c],"client vertex numeric lane");
      }
      ++numericalOracles;
      for(unsigned mode=0;mode<3;++mode) {
         const std::string pixelName=name+"-ps-"+std::to_string(mode);
         const Fixture p{pixelName.c_str(),ShaderStage::Pixel,st::pixel(mode)};
         const auto linked=ShaderSource::link_pixel(snapshot(p),source->reflection()->outputs);require(bool(linked),"client varying linkage");
         compile_fixture(p,directory,linked);
         const Color expected=mode==1?Color{0,0,.375f,0}:dynamic?Color{.25f,.5f,.75f,1}:Color{.1875f,.375f,.5625f,.75f};
         pixel_values(p,linked,data,expected);
      }
   }
   for(bool vertex:{false,true})for(unsigned component=0;component<4;++component)for(bool negate:{false,true}) {
      const std::string name="client-sm2-r31-"+std::to_string(vertex)+"-"+std::to_string(component)+"-"+std::to_string(negate);
      const Fixture f{name.c_str(),vertex?ShaderStage::Vertex:ShaderStage::Pixel,st::sm2(vertex,component,negate)};
      compile_fixture(f,directory);
      for(bool flip:{false,true}) {
         FixedInputs in;in.constants[0]={1,0,1,0};in.constants[1]={.5f,.5f,.5f,.5f};in.constants[2]={1,0,0,1};in.constants[3]={0,1,0,1};
         if(flip)for(auto &x:in.constants[0])x=1-x;
         const auto source=snapshot(f);auto module=source->convert();bind_reference_inputs(*module,in);ir::legalizeIr(*module,{});const auto data=outputs(*module);
         const bool green=((!(component&1))!=flip)!=negate;const Color expected=green?in.constants[3]:in.constants[2];
         uint32_t location=0;
         if(vertex){
            bool found=false;
            for(const auto &entry:*source->reflection()->outputs)if(entry.getType()!=ir::IoEntryType::eBuiltIn){
               const auto semantic=source->reflection()->outputs->getSemanticForEntry(entry);
               if(semantic.name=="texcoord" && !semantic.index){location=entry.getLocationIndex();found=true;}
            }
            require(found,"SM2 client texcoord output");
         }else require(data.size()==4,"SM2 client pixel output");
         for(unsigned c=0;c<4;++c)require(data.at({location,c})==expected[c],"SM2 client r31/predicate color");
         ++numericalOracles;
      }
   }
   std::printf("semantic client host: %zu checks;%u numeric oracles;not Windows/GPU\n",checks,numericalOracles);
}

int main(int argc,char **argv) {
   if(argc==3 && !std::strcmp(argv[2],"--client")){std::setvbuf(stdout,nullptr,_IONBF,0);client_controls(argv[1]);return 0;}
   require(argc==2,"component output directory");std::setvbuf(stdout,nullptr,_IONBF,0);
   const Color sum{.1875f,.375f,.5625f,.75f};
   for(bool reverse:{false,true}) {
      const auto v=vertex(reverse);compile_fixture(v,argv[1]);const auto producer=snapshot(v);const auto data=vertex_values(v);
      for(bool subset:{false,true}) {
         auto p=pixel(subset);const std::string name=std::string(p.name)+(reverse?"-reordered-vs":"-vs");p.name=name.c_str();
         const auto linked=ShaderSource::link_pixel(snapshot(p),producer->reflection()->outputs);require(bool(linked),"component semantic link");
         compile_fixture(p,argv[1],linked);pixel_values(p,linked,data,subset?Color{0,0,first[2],0}:sum);
      }
   }
   compile_fixture(vertex(false,true),argv[1]);
   const auto dynamicPixel=pixel(false,true),staticVertex=vertex();const auto producer=snapshot(staticVertex);
   const auto linked=ShaderSource::link_pixel(snapshot(dynamicPixel),producer->reflection()->outputs);
   compile_fixture(dynamicPixel,argv[1],linked);pixel_values(dynamicPixel,linked,vertex_values(staticVertex),sum);
   dynamic_dispatch(vertex(false,true),dynamicPixel);
   auto crowded=vertex();crowded.name="components-vs-forty";crowded.code={0xfffe0300};dcl(crowded.code,0,0,0,15);
   for(uint32_t i=0;i<40;++i)dcl(crowded.code,i<16?5u:i<32?10u:3u,i%16,1+i/4,1u<<(i%4));
   def(crowded.code,0,{0,0,.5f,1});def(crowded.code,1,first);emit(crowded.code,{0x02000001,0xe00f0000,0xa0e40000});
   for(uint32_t i=1;i<=10;++i)emit(crowded.code,{0x02000001,0xe00f0000u|i,0xa0e40001});emit(crowded.code,{0xffff});
   compile_fixture(crowded,argv[1]);auto source=snapshot(crowded);unsigned components=0;
   for(const auto &entry:*source->reflection()->outputs)if(entry.getType()!=ir::IoEntryType::eBuiltIn) {
      require(entry.getLocationIndex()<16,"crowded semantics fit hardware locations");components+=entry.computeComponentCount();
   }
   require(components==40,"all forty varying components remain distinct");require(bool(LineGeometry::create(*source->convert())),"crowded line geometry remains supported");
   {
      auto geometry=ShaderSource::line_geometry(source);require(bool(geometry),"crowded geometry source");auto module=geometry->convert();ir::legalizeIr(*module,{});
      Mapping mapping;spirv::SpirvBuilder::Options options{};spirv::SpirvBuilder builder(*module,mapping,options);builder.buildSpirvBinary();const auto binary=builder.getSpirvBinary();
      std::ofstream file(std::string(argv[1])+"/components-gs-forty.spv",std::ios::binary);file.write(reinterpret_cast<const char *>(binary.data()),binary.size()*4);file.close();require(file.good(),"geometry SPIR-V evidence");
      std::ofstream text(std::string(argv[1])+"/components-gs-forty.ir");ir::Disassembler(*module,{}).disassemble(text);text.close();
      std::printf("compiled components-gs-forty (%zu SPIR-V words)\n",binary.size());
   }
   const auto identity=source->identity();require(identity.size()==20+source->code().size()*4+8,"component sources have scoped cache revision");
   const auto original=vertex();auto reject=[&](std::vector<uint32_t> code){ShaderError e;require(!ShaderSource::snapshot(code.data(),code.size()*4,ShaderStage::Vertex,e),"overlapping or repeated semantic rejected");};
   auto bad=original.code;bad[9]=0xe0030003;reject(bad); // texcoord1 overlaps texcoord0.x
   bad=original.code;bad[8]=0x80000005;reject(bad); // texcoord0 repeated
   bad=original.code;bad[3]=0xe0070000;reject(bad); // position must own all four lanes
   std::printf("component host: %zu checks;%u numeric/dispatch oracles;not Windows/GPU\n",checks,numericalOracles);
}
