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
   LineInputs(){for(auto &v:clip)v.fill(1);}
};
using Vertex=std::map<uint32_t,Bits>;
std::vector<Vertex> trace_line(const ir::Builder &module,const LineInputs &input) {
   Arguments values;
   for(const auto &op:module) {
      if(op.getOpCode()==ir::OpCode::eInputLoad) {
         const auto address=evaluate_value(module,ir::SsaDef(op.getOperand(1)));
         const auto &decl=module.getOpForOperand(op,0);require(!address.empty() && address[0]<2,"line vertex input address");
         const uint32_t vertex=address[0],component=address.size()>1?address[1]:0;float value;
         if(decl.getOpCode()==ir::OpCode::eDclInputBuiltIn) {
            const auto builtin=ir::BuiltIn(decl.getOperand(1));
            value=builtin==ir::BuiltIn::ePosition?input.position[vertex][component]:input.clip[vertex][component];
         } else value=float(vertex); // independent 0 -> 1 interpolation marker
         values.emplace_back(op.getDef(),Bits{bits(value)});
      } else if(op.getOpCode()==ir::OpCode::eBufferLoad) {
         const auto address=evaluate_value(module,ir::SsaDef(op.getOperand(1)));require(address.size()==1 && address[0]<4,"line viewport CB address");
         const float viewport[]{16,-16,16.5f,16.5f};values.emplace_back(op.getDef(),Bits{bits(viewport[address[0]])});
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
      for(auto [it,last]=module->getDeclarations();it!=last;++it)if(it->getOpCode()==ir::OpCode::eDclOutput) {
         const auto &av=vertices[0].at(it->getDef().getId()),&bv=vertices[1].at(it->getDef().getId());
         for(size_t c=0;c<av.size();++c) {
            const double actual=(number(av[c])*gwa+number(bv[c])*gwb)/(gwa+gwb);
            require(std::abs(actual-expected)<4e-4,"endpoint and helper perspective interpolation");
         }
      }
      const auto clamp=[](double z){return std::clamp(z,0.,1.);};
      const double expectedZ=(1-t)*input.position[0][2]/input.position[0][3]+t*input.position[1][2]/input.position[1][3];
      const double actualZ=(1-gt)*pa[2]/pa[3]+gt*pb[2]/pb[3];
      require(std::abs(clamp(expectedZ)-clamp(actualZ))<1e-4,"endpoint depth interpolation and clamp");
   }
   if(coverage)for(int py=0;py<32;++py)for(int px=0;px<32;++px) {
      unsigned actual=covers(ga,gb,px,py,false);
      if(actual!=unsigned(covers(a,b,px,py,true)))std::fprintf(stderr,"coverage pixel=%d,%d input=%g,%g -> %g,%g output=%.12g,%.12g -> %.12g,%.12g expected=%u actual=%u\n",px,py,a[0],a[1],b[0],b[1],ga[0],ga[1],gb[0],gb[1],unsigned(covers(a,b,px,py,true)),actual);
      require(actual==unsigned(covers(a,b,px,py,true)),"inclusive coverage matches without duplicate fragments");
   }
   ++numericalOracles;
}
}

int main(int argc,char **argv) {
   namespace pt=legacy9_point_test;require(argc==2,"line output directory");std::setvbuf(stdout,nullptr,_IONBF,0);
   std::vector<uint32_t> preceding;
   for(pt::VertexMode mode:{pt::VertexMode::Shader1,pt::VertexMode::Shader2,pt::VertexMode::Shader3}) {
      const auto code=pt::vertex_shader(mode,false);ShaderError error;auto source=ShaderSource::snapshot(code.data(),code.size()*4,ShaderStage::Vertex,error);require(bool(source),"line source VS");
      auto vertex=source->convert();auto geometry=LineGeometry::create(*vertex);require(bool(geometry),"line geometry interface");
      auto linked=ShaderSource::line_geometry(source);require(linked && linked->stage()==ShaderStage::Geometry,"native line source factory");
      require(linked->reflection()->bufferBytes[0]==16,"geometry viewport reflection");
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
      const auto name="line-gs-vs"+std::to_string(unsigned(mode));auto module=linked->convert();ir::CompileOptions options{};ir::legalizeIr(*module,options);
      unsigned emits=0;for(const auto &op:*module)emits+=op.getOpCode()==ir::OpCode::eEmitVertex;require(emits==2,"one line emission retained");
      Mapping mapping;spirv::SpirvBuilder::Options opts{};spirv::SpirvBuilder builder(*module,mapping,opts);builder.buildSpirvBinary();const auto binary=builder.getSpirvBinary();require(!binary.empty(),"line SPIR-V");
      std::ofstream file(std::string(argv[1])+"/"+name+".spv",std::ios::binary);file.write(reinterpret_cast<const char *>(binary.data()),binary.size()*4);file.close();
      std::ofstream text(std::string(argv[1])+"/"+name+".ir");ir::Disassembler(*module,{}).disassemble(text);text.close();
      std::printf("compiled %s %zu words\n",name.c_str(),binary.size());
   }
   std::printf("line host: %zu checks;%u numeric/coverage oracles;not Windows/GPU\n",checks,numericalOracles);
}
