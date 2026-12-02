/* SPDX-License-Identifier: MIT */
#define TGD3D_LEGACY9_FRAGMENT_ONLY
#include "legacy9_fixed_host.cpp"
#include "tgd3d_legacy9_line.h"
#include "native/legacy9_point_cases.h"
#include <map>

namespace {
struct LineInputs {
   std::array<Color,2> position;
   std::array<std::array<float,7>,2> clip;
   uint32_t primitive=0,lastPrimitive=~0u;
   LineInputs(){for(auto &v:clip)v.fill(1);}
};
using Vertex=std::map<uint32_t,Bits>;
std::vector<Vertex> trace_line(const ir::Builder &module,const LineInputs &input) {
   Arguments values;
   for(const auto &op:module) {
      if(op.getOpCode()==ir::OpCode::eInputLoad) {
         const auto &decl=module.getOpForOperand(op,0);
         if(decl.getOpCode()==ir::OpCode::eDclInputBuiltIn && ir::BuiltIn(decl.getOperand(1))==ir::BuiltIn::ePrimitiveId) {
            values.emplace_back(op.getDef(),Bits{input.primitive});continue;
         }
         const auto address=evaluate_value(module,ir::SsaDef(op.getOperand(1)));
         require(!address.empty() && address[0]<2,"line vertex input address");
         const uint32_t vertex=address[0],component=address.size()>1?address[1]:0;float value;
         if(decl.getOpCode()==ir::OpCode::eDclInputBuiltIn) {
            const auto builtin=ir::BuiltIn(decl.getOperand(1));
            value=builtin==ir::BuiltIn::ePosition?input.position[vertex][component]:input.clip[vertex][component];
         } else value=float(vertex); // independent 0 -> 1 interpolation marker
         values.emplace_back(op.getDef(),Bits{bits(value)});
      } else if(op.getOpCode()==ir::OpCode::eBufferLoad) {
         const auto address=evaluate_value(module,ir::SsaDef(op.getOperand(1)));require(address.size()==1 && address[0]<5,"line parameter CB address");
         const uint32_t parameters[]{bits(16),bits(-16),bits(16.5f),bits(16.5f),input.lastPrimitive};
         values.emplace_back(op.getDef(),Bits{parameters[address[0]]});
      }
   }
   ir::SsaDef function;for(auto [it,end]=module.getDeclarations();it!=end;++it)if(it->getOpCode()==ir::OpCode::eEntryPoint)function=ir::SsaDef(it->getOperand(0));
   std::vector<Vertex> vertices;Vertex current;uint32_t steps=0;
   for(auto it=module.iter(function);it!=module.end();++it) {
      require(++steps<4096,"line control flow bound");const auto &op=*it;
      if(op.getOpCode()==ir::OpCode::eBranch || op.getOpCode()==ir::OpCode::eBranchConditional) {
         const uint32_t target=op.getOpCode()==ir::OpCode::eBranch?0:evaluate_value(module,ir::SsaDef(op.getOperand(0)),values)[0]?1:2;
         it=module.iter(ir::SsaDef(op.getOperand(target)));--it;
      } else if(op.getOpCode()==ir::OpCode::eOutputStore) {
         const auto &decl=module.getOpForOperand(op,0);auto &data=current[decl.getDef().getId()];data.resize(decl.getType().computeFlattenedScalarCount());
         const auto address=ir::SsaDef(op.getOperand(1));const uint32_t index=address?evaluate_value(module,address,values)[0]:0;
         const auto out=evaluate_value(module,ir::SsaDef(op.getOperand(2)),values);require(index+out.size()<=data.size(),"line output bounds");
         std::copy(out.begin(),out.end(),data.begin()+index);
      } else if(op.getOpCode()==ir::OpCode::eEmitVertex) {vertices.push_back(current);current.clear();}
      else if(op.getOpCode()==ir::OpCode::eReturn)break;
      else if(op.getOpCode()==ir::OpCode::eCast)values.emplace_back(op.getDef(),evaluate_value(module,ir::SsaDef(op.getOperand(0)),values));
      else if(op.getType()!=ir::Type() && op.getOpCode()!=ir::OpCode::eInputLoad && op.getOpCode()!=ir::OpCode::eBufferLoad && op.getOpCode()!=ir::OpCode::eDescriptorLoad) {
         values.emplace_back(op.getDef(),evaluate_value(module,op.getDef(),values));
      }
   }
   return vertices;
}
Color screen(float x,float y,float z=.5f,float w=1){return {(x/16-1)*w,(1-y/16)*w,z*w,w};}
Color position(const ir::Builder &module,const Vertex &v) {
   for(auto [it,end]=module.getDeclarations();it!=end;++it)if(it->getOpCode()==ir::OpCode::eDclOutputBuiltIn && ir::BuiltIn(it->getOperand(1))==ir::BuiltIn::ePosition) {
      const auto &p=v.at(it->getDef().getId());return {number(p[0]),number(p[1]),number(p[2]),number(p[3])};
   }
   require(false,"line position output");return {};
}
float reciprocal(const ir::Builder &module,const Vertex &v) {
   float result=0;unsigned found=0;
   for(auto [it,end]=module.getDeclarations();it!=end;++it)if(it->getOpCode()==ir::OpCode::eDclOutput &&
      uint32_t(it->getOperand(1))>=line_reciprocal_location) {
      const float value=number(v.at(it->getDef().getId())[0]);if(found)require(value==result,"centroid and center reciprocal outputs match");
      result=value;++found;
   }
   require(found==line_reciprocal_count,"private reciprocal outputs");return result;
}
std::array<double,2> window(const Color &p,bool expanded=false){const double s=expanded?17:16;return {s*p[0]/p[3]+16.5,-s*p[1]/p[3]+16.5};}
bool covers(std::array<double,2> a,std::array<double,2> b,int x,int y,bool inclusive) {
   // NVK advertises eight subpixel bits. Comparing unsnapped host doubles at
   // exact diamond tips makes harmless viewport roundoff change ownership.
   // This models that declared grid; actual GPU coverage still needs testing.
   for(unsigned i=0;i<2;++i){a[i]=std::nearbyint(a[i]*256)/256;b[i]=std::nearbyint(b[i]*256)/256;}
   constexpr double epsilon=1e-7;
   a[0]-=epsilon;a[1]-=epsilon*epsilon;b[0]-=epsilon;b[1]-=epsilon*epsilon;
   const double cx=x+.5,cy=y+.5;
   const bool terminal=std::abs(b[0]-cx)+std::abs(b[1]-cy)<.5;
   if(terminal && !inclusive)return false;
   double enter=0,leave=1;
   for(int sx:{-1,1})for(int sy:{-1,1}) {
      const double fa=.5-sx*(a[0]-cx)-sy*(a[1]-cy),fb=.5-sx*(b[0]-cx)-sy*(b[1]-cy);
      if(fa<0 && fb<0)return false;
      if(fa<0)enter=std::max(enter,fa/(fa-fb));
      if(fb<0)leave=std::min(leave,fa/(fa-fb));
   }
   return enter<=leave;
}
void oracle(const LineGeometry &geometry,const LineInputs &input,bool visible,float x=0,float y=0,bool coverage=false) {
   auto module=geometry.convert();ir::ConvertControlFlowPass::runPass(*module);ir::CleanupControlFlowPass::runPass(*module);
   const auto vertices=trace_line(*module,input);require(vertices.size()==(visible?2u:0u),"line emitted vertex count");
   if(!visible){++numericalOracles;return;}
   const auto pa=position(*module,vertices[0]),pb=position(*module,vertices[1]);
   require(pa[3]==1 && pb[3]==1,"bounded geometry W across projective poles");
   const float ra=reciprocal(*module,vertices[0]),rb=reciprocal(*module,vertices[1]);
   const auto a=window(input.position[0]),b=window(input.position[1]),ga=window(pa,true),gb=window(pb,true);
   const auto parameter=[](auto a,auto b,double x,double y) {
      const double dx=b[0]-a[0],dy=b[1]-a[1],length=dx*dx+dy*dy;return length?((x-a[0])*dx+(y-a[1])*dy)/length:1.;
   };
   // Adjacent helper locations test the interpolation function, including
   // texture derivatives; checking only the terminal center would miss errors.
   for(const auto offset:std::array<std::array<double,2>,3>{{{0,0},{1,0},{0,1}}}) {
      const double px=x+.5+offset[0],py=y+.5+offset[1],t=parameter(a,b,px,py),gt=parameter(ga,gb,px,py);
      const double wa=(1-t)/input.position[0][3],wb=t/input.position[1][3],expected=wb/(wa+wb);
      const double gwa=(1-gt)/pa[3],gwb=gt/pb[3];
      const double denominator=ra*gwa+rb*gwb;
      require(std::abs(denominator-(wa+wb))<1e-4*std::max(1.,std::abs(wa+wb)),"reciprocal interpolation at helper locations");
      for(auto [it,last]=module->getDeclarations();it!=last;++it)if(it->getOpCode()==ir::OpCode::eDclOutput && uint32_t(it->getOperand(1))<line_reciprocal_location) {
         const auto &av=vertices[0].at(it->getDef().getId()),&bv=vertices[1].at(it->getDef().getId());
         for(size_t c=0;c<av.size();++c) {
            const double actual=(number(av[c])*gwa+number(bv[c])*gwb)/denominator;
            if(std::abs(actual-expected)>=4e-4)std::fprintf(stderr,"perspective at %g,%g expected=%g actual=%g original-W=%g,%g geometry-W=%g,%g\n",px,py,expected,actual,input.position[0][3],input.position[1][3],pa[3],pb[3]);
            require(std::abs(actual-expected)<4e-4,"endpoint and helper perspective interpolation");
         }
      }
      const auto clamp=[](double z){return std::clamp(z,0.,1.);};
      const double expectedZ=(1-t)*input.position[0][2]/input.position[0][3]+t*input.position[1][2]/input.position[1][3];
      const double actualZ=(1-gt)*pa[2]/pa[3]+gt*pb[2]/pb[3];
      require(std::abs(clamp(expectedZ)-clamp(actualZ))<1e-4,"endpoint depth interpolation and clamp");
   }
   const bool inclusive=input.lastPrimitive==~0u || input.primitive==input.lastPrimitive;
   if(coverage)for(int py=0;py<32;++py)for(int px=0;px<32;++px) {
      unsigned actual=covers(ga,gb,px,py,false);
      if(actual!=unsigned(covers(a,b,px,py,inclusive)))std::fprintf(stderr,"coverage pixel=%d,%d input=%g,%g -> %g,%g output=%.12g,%.12g -> %.12g,%.12g expected=%u actual=%u\n",px,py,a[0],a[1],b[0],b[1],ga[0],ga[1],gb[0],gb[1],unsigned(covers(a,b,px,py,inclusive)),actual);
      require(actual==unsigned(covers(a,b,px,py,inclusive)),"inclusive coverage matches without duplicate fragments");
   }
   ++numericalOracles;
}
void pixel_oracle(const std::shared_ptr<const ShaderSource> &source,FixedInputs input,
                  float center,float centroid,const Color &expected) {
   auto module=source->convert();require(bool(module),"line pixel conversion");
   std::vector<ir::SsaDef> loads;
   for(const auto &op:*module)if(op.getOpCode()==ir::OpCode::eInputLoad)loads.push_back(op.getDef());
   for(auto use:loads) {
      const auto op=module->getOp(use),decl=module->getOpForOperand(op,0);
      if(decl.getOpCode()!=ir::OpCode::eDclInput)continue;
      const uint32_t location=uint32_t(decl.getOperand(1));if(location<line_reciprocal_location)continue;
      require(location<line_reciprocal_location+line_reciprocal_count,"line reciprocal location range");
      module->rewriteDef(use,module->makeConstant(location==line_reciprocal_location?center:centroid));
   }
   bind_reference_inputs(*module,input);ir::legalizeIr(*module,{});const auto trace=trace_function(*module,{}, {},0);
   unsigned mask=0;require(!trace.demoted,"line default fragment state");
   for(const auto &[def,actual]:trace.outputs) {
      const auto &op=module->getOp(def),&decl=module->getOpForOperand(op,0);if(decl.getOpCode()!=ir::OpCode::eDclOutput)continue;
      const uint32_t first=ir::SsaDef(op.getOperand(1))?uint32_t(module->getOpForOperand(op,1).getOperand(0)):0;
      for(uint32_t i=0;i<actual.size();++i) {
         const float value=number(actual[i]),want=expected[first+i];
         const bool equal=std::isnan(want)?std::isnan(value):std::isinf(want)?value==want:std::abs(value-want)<2e-5f;
         if(!equal)std::fprintf(stderr,"line pixel component %u expected=%g actual=%g\n",first+i,want,value);
         require(equal,"line perspective pixel output");mask|=1u<<(first+i);
      }
   }
   require(mask==15,"line pixel output components");++numericalOracles;
}
}

int main(int argc,char **argv) {
   namespace pt=legacy9_point_test;require(argc==2,"line output directory");std::setvbuf(stdout,nullptr,_IONBF,0);
   std::vector<uint32_t> preceding;
   for(pt::VertexMode mode:{pt::VertexMode::Shader1,pt::VertexMode::Shader2,pt::VertexMode::Shader3}) {
      const auto code=pt::vertex_shader(mode,false);ShaderError error;auto source=ShaderSource::snapshot(code.data(),code.size()*4,ShaderStage::Vertex,error);require(bool(source),"line source VS");
      auto vertex=source->convert();auto geometry=LineGeometry::create(*vertex);require(bool(geometry),"line geometry interface");
      auto linked=ShaderSource::line_geometry(source);require(linked && linked->stage()==ShaderStage::Geometry,"native line source factory");
      require(linked->reflection()->bufferBytes[0]==32,"geometry viewport/primitive reflection");
      {auto raw=geometry->convert();std::ofstream text(std::string(argv[1])+"/line-gs-vs"+std::to_string(unsigned(mode))+".raw.ir");ir::Disassembler(*raw,{}).disassemble(text);}
      if(mode==pt::VertexMode::Shader2)require(geometry->identity()==preceding,"same interface shares geometry identity");preceding=geometry->identity();
      for(const auto xy:std::array<std::array<float,2>,7>{{{28,16},{4,4},{16,28},{28.2f,16.2f},{28.4f,16.4f},{28.5f,16},{28,16.5f}}}) {
         LineInputs in;in.position={screen(16,16,.25f,.5f),screen(xy[0],xy[1],.75f,2)};
         oracle(*geometry,in,true,std::floor(xy[0]),std::floor(xy[1]),true);
      }
      LineInputs degenerate;degenerate.position={screen(16,16),screen(16,16)};oracle(*geometry,degenerate,true,16,16,true);
      LineInputs near;near.position={screen(4,16,.5f),screen(28,16,-.5f)};oracle(*geometry,near,true,16,16);
      LineInputs outside;outside.position={screen(4,16,-.5f),screen(28,16,-.5f)};oracle(*geometry,outside,false);
      LineInputs plane;plane.position={screen(4,16),screen(28,16)};plane.clip[1][0]=-1;oracle(*geometry,plane,true,16,16);
      LineInputs pole;pole.position={screen(15.75f,16,.5f,.5f),screen(16,16,.5f,2)};oracle(*geometry,pole,true,16,16,true);
      pole.position={screen(15,16,.25f,1),screen(16,16,.75f,8)};oracle(*geometry,pole,true,16,16,true);
      // A connected strip owns a shared vertex once; only its last segment
      // gains a terminal pixel. Explicit IDs also cover large integer values.
      LineInputs strip;strip.position={screen(4,16),screen(16,16)};strip.lastPrimitive=1;
      oracle(*geometry,strip,true,16,16,true);
      strip.primitive=1;strip.position={screen(16,16),screen(16,28)};oracle(*geometry,strip,true,16,28,true);
      strip.primitive=0x10000001;strip.lastPrimitive=0x10000002;oracle(*geometry,strip,true,16,28,true);
      strip.primitive=strip.lastPrimitive;oracle(*geometry,strip,true,16,28,true);
      const auto name="line-gs-vs"+std::to_string(unsigned(mode));auto module=linked->convert();ir::CompileOptions options{};ir::legalizeIr(*module,options);
      unsigned emits=0;for(const auto &op:*module)emits+=op.getOpCode()==ir::OpCode::eEmitVertex;require(emits==2,"one line emission retained");
      Mapping mapping;spirv::SpirvBuilder::Options opts{};spirv::SpirvBuilder builder(*module,mapping,opts);builder.buildSpirvBinary();const auto binary=builder.getSpirvBinary();require(!binary.empty(),"line SPIR-V");
      std::ofstream file(std::string(argv[1])+"/"+name+".spv",std::ios::binary);file.write(reinterpret_cast<const char *>(binary.data()),binary.size()*4);file.close();
      std::ofstream text(std::string(argv[1])+"/"+name+".ir");ir::Disassembler(*module,{}).disassemble(text);text.close();
      std::printf("compiled %s %zu words\n",name.c_str(),binary.size());
   }
   const auto vsCode=pt::vertex_shader(pt::VertexMode::Shader2,false);ShaderError error;
   const auto vs=ShaderSource::snapshot(vsCode.data(),vsCode.size()*4,ShaderStage::Vertex,error);
   std::vector<std::vector<uint32_t>> programs{
      {0xffff0101,1,0x800f0000,0x90e40000,0xffff},
      {0xffff0104,1,0x800f0000,0xb0e40000,0xffff},
      pt::pixel_shader(pt::PixelMode::Coordinates2),pt::pixel_shader(pt::PixelMode::Coordinates3)};
   auto centroidCode=programs.back();centroidCode[3]|=0x00400000;programs.push_back(centroidCode);
   programs.push_back({0xffff0300,0x0200001f,0x80000000,0x900f1000,0x02000001,0x800f0800,0x90e41000,0xffff});
   for(unsigned index=0;index<programs.size();++index) {
      const auto name="line-ps-"+std::to_string(index);Fixture fixture{name.c_str(),ShaderStage::Pixel,programs[index]};
      auto plain=ShaderSource::link_pixel(snapshot(fixture),vs->reflection()->outputs);
      auto linked=ShaderSource::link_pixel(snapshot(fixture),vs->reflection()->outputs,true);
      require(plain && linked && plain->identity()!=linked->identity(),"line pixel cache identity isolates decoding");
      compile_fixture(fixture,argv[1],linked);
      for(float rc:{.125f,2.f,-2.f}) {
         FixedInputs input;const Color want{.25f,.5f,.75f,1};
         for(unsigned c=0;c<4;++c){input.diffuse[c]=want[c]*rc*2;input.coordinates[0][c]=want[c]*rc*(index==4?2:1);}
         input.position={8.5f,10.5f,.25f,1};
         pixel_oracle(linked,input,rc,rc*2,index==5?Color{8,10,.25f,rc}:want);
      }
      if(index==3) {
         FixedInputs input;input.coordinates[0]={1,-1,0,0};const float inf=std::numeric_limits<float>::infinity();
         pixel_oracle(linked,input,0,0,{inf,-inf,std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::quiet_NaN()});
      }
   }
   std::printf("line host: %zu checks;%u numeric/coverage oracles;not Windows/GPU\n",checks,numericalOracles);
}
