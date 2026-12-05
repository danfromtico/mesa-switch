/* SPDX-License-Identifier: MIT
 * Separate host executable: reuse the compiler/descriptor fixture utilities,
 * but do not execute the old shader suite. Numeric oracles bind known inputs
 * and sample results into real compiler IR; no Windows or GPU is emulated.
 */
#undef TGD3D_LEGACY9_SHADER_STANDALONE
#include "legacy9_shader_contracts.cpp"
#include "tgd3d_legacy9_fixed.h"
#include <cmath>

namespace {
using Color = std::array<float,4>;
using Bits = std::vector<uint32_t>;
using Arguments = std::vector<std::pair<ir::SsaDef,Bits>>;
uint32_t numericalOracles = 0;
uint32_t bits(float v) { uint32_t b;std::memcpy(&b,&v,4);return b; }
float number(uint32_t b) { float v;std::memcpy(&v,&b,4);return v; }
struct Trace { Bits returned;std::vector<std::pair<ir::SsaDef,Bits>> outputs,temporaries;bool demoted=false; };
Trace trace_function(const ir::Builder &module,ir::SsaDef entry,Arguments values,uint32_t depth);

Bits evaluate_value(const ir::Builder &module,ir::SsaDef def,const Arguments &args={},uint32_t depth=0) {
   require(depth<256,"bounded fixed-function value expression");
   for(const auto &value:args)if(value.first==def)return value.second;
   const auto &op=module.getOp(def);
   const auto eval=[&](uint32_t i) {return evaluate_value(module,ir::SsaDef(op.getOperand(i)),args,depth+1);};
   if(op.getOpCode()==ir::OpCode::eConstant) {
      Bits result;for(uint32_t i=0;i<op.getOperandCount();++i) result.push_back(uint32_t(op.getOperand(i)));return result;
   }
   if(op.getOpCode()==ir::OpCode::eParamLoad) {
      for(const auto &a:args) if(a.first==ir::SsaDef(op.getOperand(1))) return a.second;
      require(false,"reference function parameter exists");
   }
   if(op.getOpCode()==ir::OpCode::eCompositeConstruct) {
      Bits result;for(uint32_t i=0;i<op.getOperandCount();++i) {const auto part=eval(i);result.insert(result.end(),part.begin(),part.end());}return result;
   }
   if(op.getOpCode()==ir::OpCode::eCompositeExtract) {
      const auto source=eval(0),index=eval(1);require(index.size()==1 && index[0]<source.size(),"reference component bounds");return {source[index[0]]};
   }
   if(op.getOpCode()==ir::OpCode::eFunctionCall) {
      const auto &function=module.getOpForOperand(op,0);Arguments parameters;
      require(function.getOpCode()==ir::OpCode::eFunction && function.getOperandCount()+1==op.getOperandCount(),"reference call arguments");
      for(uint32_t i=0;i<function.getOperandCount();++i) parameters.emplace_back(ir::SsaDef(function.getOperand(i)),eval(i+1));
      return trace_function(module,function.getDef(),std::move(parameters),depth+1).returned;
   }
   const auto a=eval(0);
   const auto b=op.getOperandCount()>1 && op.getOpCode()!=ir::OpCode::eFRound?eval(1):Bits{};
   const auto c=op.getOperandCount()>2?eval(2):Bits{};
   Bits result;
   for(size_t i=0;i<a.size();++i) {
      const uint32_t x=a[i],y=b.empty()?0:b[b.size()==1?0:i],z=c.empty()?0:c[c.size()==1?0:i];
      const float f=number(x),g=number(y),h=number(z);uint32_t value=0;
      switch(op.getOpCode()) {
      case ir::OpCode::eCast:case ir::OpCode::eConsumeAs:value=x;break;
      case ir::OpCode::eFAdd:value=bits(f+g);break;
      case ir::OpCode::eFSub:value=bits(f-g);break;
      case ir::OpCode::eFMul:value=bits(f*g);break;
      case ir::OpCode::eFMad:value=bits(std::fma(f,g,h));break;
      case ir::OpCode::eFDiv:value=bits(f/g);break;
      case ir::OpCode::eFRcp:value=bits(1.f/f);break;
      case ir::OpCode::eFNeg:value=bits(-f);break;
      case ir::OpCode::eFAbs:value=bits(std::fabs(f));break;
      case ir::OpCode::eFMin:value=bits(std::fmin(f,g));break;
      case ir::OpCode::eFMax:value=bits(std::fmax(f,g));break;
      case ir::OpCode::eFClamp:value=bits(std::fmin(std::fmax(f,g),h));break;
      case ir::OpCode::eFEq:value=f==g;break;
      case ir::OpCode::eFNe:value=f!=g;break;
      case ir::OpCode::eFLt:value=f<g;break;
      case ir::OpCode::eFLe:value=f<=g;break;
      case ir::OpCode::eFGt:value=f>g;break;
      case ir::OpCode::eFGe:value=f>=g;break;
      case ir::OpCode::eIEq:value=x==y;break;
      case ir::OpCode::eINe:value=x!=y;break;
      case ir::OpCode::eBNot:value=!x;break;
      case ir::OpCode::eBAnd:value=bool(x)&&bool(y);break;
      case ir::OpCode::eBOr:value=bool(x)||bool(y);break;
      case ir::OpCode::eULt:value=x<y;break;
      case ir::OpCode::eULe:value=x<=y;break;
      case ir::OpCode::eIOr:value=x|y;break;
      case ir::OpCode::eIAdd:value=x+y;break;
      case ir::OpCode::eIMul:value=x*y;break;
      case ir::OpCode::eISub:value=x-y;break;
      case ir::OpCode::eIShl:require(y<32,"reference left shift range");value=x<<y;break;
      case ir::OpCode::eUShr:require(y<32,"reference right shift range");value=x>>y;break;
      case ir::OpCode::eConvertItoF:value=bits(float(x));break;
      case ir::OpCode::eFRound:
         require(ir::RoundMode(op.getOperand(1))==ir::RoundMode::eNearestEven ||
            ir::RoundMode(op.getOperand(1))==ir::RoundMode::eNegativeInf,"reference rounding mode");
         value=bits(ir::RoundMode(op.getOperand(1))==ir::RoundMode::eNegativeInf?std::floor(f):std::nearbyint(f));break;
      case ir::OpCode::eFExp2:value=bits(std::exp2(f));break;
      case ir::OpCode::eSelect:value=x?y:z;break;
      default:std::fprintf(stderr,"reference opcode=%u\n",uint32_t(op.getOpCode()));require(false,"supported numerical fixed-function IR operation");
      }
      result.push_back(value);
   }
   return result;
}

Trace trace_function(const ir::Builder &module,ir::SsaDef entry,Arguments values,uint32_t depth) {
   require(depth<256,"bounded reference function calls");
   if(!entry)
      for(auto [it,end]=module.getDeclarations();it!=end;++it)
         if(it->getOpCode()==ir::OpCode::eEntryPoint)entry=ir::SsaDef(it->getOperand(0));
   require(bool(entry),"reference entry point");
   Trace result;ir::SsaDef label,previous;uint32_t steps=0;
   for(auto it=module.iter(entry);it!=module.end();++it) {
      require(++steps<4096,"bounded reference control-flow trace");
      const auto eval=[&](uint32_t operand){return evaluate_value(module,ir::SsaDef(it->getOperand(operand)),values,depth+1);};
      if(it->getOpCode()==ir::OpCode::eLabel) {
         label=it->getDef();Arguments updates;auto next=it;
         for(++next;next!=module.end() && next->getOpCode()==ir::OpCode::ePhi;++next) {
            bool found=false;
            for(uint32_t i=0;i<next->getOperandCount();i+=2)if(ir::SsaDef(next->getOperand(i))==previous) {
               updates.emplace_back(next->getDef(),evaluate_value(module,ir::SsaDef(next->getOperand(i+1)),values,depth+1));found=true;
            }
            require(found,"reference phi follows executed predecessor");
         }
         for(const auto &update:updates) {
            const auto old=std::find_if(values.begin(),values.end(),[&](const auto &v){return v.first==update.first;});
            if(old==values.end())values.push_back(update);else *old=update;
         }
      } else if(it->getOpCode()==ir::OpCode::eBranch || it->getOpCode()==ir::OpCode::eBranchConditional || it->getOpCode()==ir::OpCode::eSwitch) {
         uint32_t target=0;
         if(it->getOpCode()==ir::OpCode::eBranchConditional)target=eval(0)[0]?1:2;
         else if(it->getOpCode()==ir::OpCode::eSwitch) {
            target=1;const auto value=eval(0)[0];
            for(uint32_t i=2;i<it->getOperandCount();i+=2)if(eval(i)[0]==value){target=i+1;break;}
         }
         previous=label;it=module.iter(ir::SsaDef(it->getOperand(target)));--it;
      } else if(it->getOpCode()==ir::OpCode::eOutputStore) {
         const auto &decl=module.getOpForOperand(*it,0);
         // Focused point-size and clip-plane suites evaluate those outputs.
         // Evaluate every generated position/color/fog/texture-coordinate output.
         if(decl.getOpCode()!=ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1))==ir::BuiltIn::ePosition)
            result.outputs.emplace_back(it->getDef(),eval(2));
      }
      else if(it->getOpCode()==ir::OpCode::eTmpStore)result.temporaries.emplace_back(ir::SsaDef(it->getOperand(0)),eval(1));
      else if(it->getOpCode()==ir::OpCode::eReturn) {if(it->getOperandCount())result.returned=eval(0);return result;}
      else if(it->getOpCode()==ir::OpCode::eDemote)result.demoted=true;
      else if(it->getOpCode()==ir::OpCode::eFunctionEnd)break;
   }
   require(false,"reference control flow returns");return result;
}

struct FixedInputs {
   Color diffuse{.25f,.5f,.75f,.375f},specular{.125f,.25f,.375f,.625f};
   Color position{24,16,.25f,.5f};
   std::array<Color,8> coordinates{},samples{};
   std::array<Color,256> constants{};
   uint32_t coordinateSamples=0;
   uint32_t projectedSamplers=0;
   std::array<uint32_t,3> alphaWords{7,0,0};
   std::array<uint32_t,9> fogWords{};
   std::array<uint32_t,4> pointWords{0,0x3f800000,0x3f800000,0x3f800000};
   std::array<uint32_t,25> clipWords{};
   Color pointCoordinate{.125f,.875f,0,0};
   float pointSize=4;
   bool separateFog=false;
   float fogValue=0;
   FixedInputs() {
      constants[0]={.5f,.25f,.875f,.625f};
      for(uint32_t i=0;i<8;++i) {
         constants[1+i]={.375f,.875f,.25f,.75f};
         samples[i]={.75f,.125f,.5f,.25f};coordinates[i]={.25f,.75f,.5f,1};
      }
   }
};

void bind_reference_inputs(ir::Builder &module,const FixedInputs &values) {
   std::vector<ir::SsaDef> defs;
   for(auto [it,end]=module.getCode();it!=end;++it)
      if(it->getOpCode()==ir::OpCode::eInputLoad || it->getOpCode()==ir::OpCode::eBufferLoad || it->getOpCode()==ir::OpCode::eImageSample) defs.push_back(it->getDef());
   const auto inputMap=ir::IoMap::forInputs(module);
   for(auto def:defs) {
      const auto op=module.getOp(def);Color value{};uint32_t integer=0,first=0;
      if(op.getOpCode()==ir::OpCode::eInputLoad) {
         const auto &decl=module.getOpForOperand(op,0);
         if(ir::SsaDef(op.getOperand(1))) {const auto &at=module.getOpForOperand(op,1);require(at.isConstant(),"constant reference input address");first=uint32_t(at.getOperand(0));}
         if(decl.getOpCode()==ir::OpCode::eDclInput) {
            bool found=false;
            for(const auto &entry:inputMap) {
               if(entry.getType()==ir::IoEntryType::eBuiltIn || entry.getLocationIndex()!=uint32_t(decl.getOperand(1))) continue;
               const auto semantic=inputMap.getSemanticForEntry(entry);found=true;
               if(semantic.name=="color") value=semantic.index?values.specular:values.diffuse;
               else if(semantic.name=="texcoord") {require(semantic.index<8,"reference texture coordinate index");value=values.coordinates[semantic.index];}
               else if(semantic.name=="position_t" || semantic.name=="position") value=values.position;
               else if(semantic.name=="fog") value[0]=values.separateFog?values.fogValue:values.specular[3];
               else if(semantic.name=="psize") value[0]=values.pointSize;
               else {std::fprintf(stderr,"reference semantic=%s index=%u\n",semantic.name.c_str(),semantic.index);require(false,"known generated shader input semantic");}
            }
            require(found,"generated shader input has semantics");
         } else if(ir::BuiltIn(decl.getOperand(1))==ir::BuiltIn::ePosition)value=values.position;
         else if(ir::BuiltIn(decl.getOperand(1))==ir::BuiltIn::ePointCoord)value=values.pointCoordinate;
      } else if(op.getOpCode()==ir::OpCode::eBufferLoad) {
         const auto &descriptor=module.getOpForOperand(op,0),&decl=module.getOpForOperand(descriptor,0),&address=module.getOpForOperand(op,1);
         require(decl.getOpCode()==ir::OpCode::eDclCbv && address.isConstant(),"bound reference uniform address");
         const uint32_t bank=uint32_t(decl.getOperand(2)),index=uint32_t(address.getOperand(0));
         if(bank==uint32_t(ShaderBuffer::Float)) {require(index<256,"reference float bank");value=values.constants[index];}
         else if(bank==uint32_t(ShaderBuffer::AlphaTest)) {require(index<3,"reference alpha word");integer=values.alphaWords[index];}
         else if(bank==uint32_t(ShaderBuffer::Fog)) {
            const uint32_t offset=index<4?index:index+2;require(offset<9,"reference fog word");integer=values.fogWords[offset];
            for(uint32_t i=0;i<(index==3?3u:1u);++i)value[i]=number(values.fogWords[offset+i]);
         }
         else if(bank==uint32_t(ShaderBuffer::Point)) {require(index<4,"reference point word");integer=values.pointWords[index];value[0]=number(integer);}
         else if(bank==uint32_t(ShaderBuffer::ClipPlanes)) {
            require(index<7,"reference clip plane member");
            if(!index)integer=values.clipWords[0];
            else for(unsigned c=0;c<4;++c)value[c]=number(values.clipWords[1+4*(index-1)+c]);
         }
         else if(bank==uint32_t(ShaderBuffer::Sampler)) {
            const auto member=uint32_t(address.getOperand(address.getOperandCount()-1));
            if(member==6)value.fill(1);
            else if(member==2)integer=(values.projectedSamplers>>index)&1u;
         }
      } else {
         const auto &descriptor=module.getOpForOperand(op,0),&decl=module.getOpForOperand(descriptor,0);
         const uint32_t slot=uint32_t(decl.getOperand(2))/3;
         require(slot<8,"reference sampled stage");value=values.samples[slot];
         if((values.coordinateSamples&(1u<<slot)) && op.getType().getBaseType(0).getVectorSize()==4) {
            const auto coordinate=ir::SsaDef(op.getOperand(3));
            const auto count=module.getOp(coordinate).getType().getBaseType(0).getVectorSize();
            auto result=ir::Op(ir::OpCode::eCompositeConstruct,op.getType());
            for(uint32_t i=0;i<4;++i) {
               const auto part=i<count?module.addBefore(def,ir::Op::CompositeExtract(ir::ScalarType::eF32,coordinate,module.makeConstant(i))):module.makeConstant(i==3?1.0f:0.0f);
               result.addOperand(part);
            }
            module.rewriteOp(def,std::move(result));continue;
         }
      }
      const auto base=op.getType().getBaseType(0);const uint32_t count=base.getVectorSize();
      require(first+count<=4,"reference binding component bounds");
      auto constant=ir::Op(ir::OpCode::eConstant,op.getType());
      for(uint32_t i=0;i<count;++i) {
         if(base.getBaseType()==ir::ScalarType::eF32) constant.addOperand(value[first+i]);
         else constant.addOperand(integer);
      }
      module.rewriteDef(def,module.add(std::move(constant)));
   }
}

Color reference_stage(uint32_t operation,const Color &a,const Color &b,const Color &c,
                      const Color &current,const FixedInputs &in,const Color &sample) {
   Color result=current;
   float dot=0;for(uint32_t i=0;i<3;++i) dot+=(a[i]-.5f)*(b[i]-.5f)*4;
   for(uint32_t i=0;i<4;++i) {
      float x=current[i];bool saturate=true;
      switch(operation) {
      case 1:case 22:case 23:saturate=false;break;
      case 2:case 17:x=a[i];saturate=false;break;
      case 3:x=b[i];saturate=false;break;
      case 4:x=a[i]*b[i];break;
      case 5:x=2*a[i]*b[i];break;
      case 6:x=4*a[i]*b[i];break;
      case 7:x=a[i]+b[i];break;
      case 8:x=a[i]+b[i]-.5f;break;
      case 9:x=2*(a[i]+b[i]-.5f);break;
      case 10:x=a[i]-b[i];break;
      case 11:x=a[i]+b[i]-a[i]*b[i];break;
      case 12:case 13:case 14:case 16: {
         const float weight=operation==12?in.diffuse[3]:operation==13?sample[3]:operation==14?in.constants[0][3]:current[3];
         x=weight*a[i]+(1-weight)*b[i];saturate=false;break;
      }
      case 15:x=a[i]+b[i]*(1-sample[3]);break;
      case 18:x=a[i]+a[3]*b[i];break;
      case 19:x=a[i]*b[i]+a[3];break;
      case 20:x=a[i]+(1-a[3])*b[i];break;
      case 21:x=(1-a[i])*b[i]+a[3];break;
      case 24:x=dot;break;
      case 25:x=c[i]+a[i]*b[i];break;
      case 26:x=c[i]*a[i]+(1-c[i])*b[i];saturate=false;break;
      default:require(false,"reference stage operation");
      }
      result[i]=saturate?std::clamp(x,0.0f,1.0f):x;
   }
   return result;
}

Color reference_pixel(const FixedPixelKey &key,const FixedInputs &in) {
   Color current=in.diffuse,temp{},previous{};bool premColor=false,premAlpha=false;
   for(uint32_t stage=0;stage<8;++stage) {
      const auto &s=key.stages[stage];if(s.color[0]==1 || (!s.dimension && (s.color[1]&15)==2)) break;
      Color sample=s.dimension?in.samples[stage]:Color{};
      if(s.dimension && (in.coordinateSamples&(1u<<stage))) {
         sample=in.coordinates[stage];
         if(s.projected) {const float q=sample[s.projected-1];for(auto &v:sample) v/=q;}
         if(stage && (key.stages[stage-1].color[0]==22 || key.stages[stage-1].color[0]==23)) {
            const auto &m=in.constants[9+stage-1];sample[0]+=m[0]*previous[0]+m[1]*previous[1];sample[1]+=m[2]*previous[0]+m[3]*previous[1];
         }
         if(s.dimension==2) sample[2]=0;sample[3]=1;
      }
      if(stage && key.stages[stage-1].color[0]==23) {
         const auto &l=in.constants[17+stage-1];const float luminance=std::clamp(previous[2]*l[0]+l[1],0.f,1.f);
         for(auto &v:sample) v*=luminance;
      }
      const auto arg=[&](uint32_t token,bool premodulate) {
         Color value{};
         switch(token&15) {
         case 0:value=in.diffuse;break;case 1:value=current;if(premodulate) for(uint32_t i=0;i<4;++i)value[i]*=sample[i];break;
         case 2:value=sample;break;case 3:value=in.constants[0];break;case 4:value=in.specular;break;case 5:value=temp;break;case 6:value=in.constants[stage+1];break;
         }
         if(token&16)for(auto &v:value)v=1-v;if(token&32)value.fill(value[3]);return value;
      };
      Color result=s.result==5?temp:current;
      const auto color=reference_stage(s.color[0],arg(s.color[1],premColor),arg(s.color[2],premColor),arg(s.color[3],premColor),current,in,sample);
      if(s.color[0]!=22 && s.color[0]!=23)for(uint32_t i=0;i<3;++i)result[i]=color[i];
      if(s.color[0]==24) result[3]=color[3];
      else if(s.alpha[0]!=1) result[3]=reference_stage(s.alpha[0],arg(s.alpha[1],premAlpha),arg(s.alpha[2],premAlpha),arg(s.alpha[3],premAlpha),current,in,sample)[3];
      if(s.result==5)temp=result;else current=result;
      previous=sample;premColor=s.color[0]==17;premAlpha=s.alpha[0]==17;
   }
   if(key.specular)for(uint32_t i=0;i<3;++i)current[i]+=in.specular[i];return current;
}

void output_oracle(const Fixture &fixture,const FixedInputs &values,const Color &expected) {
   auto module=snapshot(fixture)->convert();require(bool(module),"fixed reference conversion");
   bind_reference_inputs(*module,values);ir::legalizeIr(*module,{});uint32_t seen=0;
   const auto trace=trace_function(*module,{}, {},0);require(!trace.demoted,"default alpha test never discards");
   for(const auto &[def,actual]:trace.outputs) {
      const auto it=module->iter(def);
      const auto &decl=module->getOpForOperand(*it,0);
      if(fixture.stage==ShaderStage::Pixel ? decl.getOpCode()!=ir::OpCode::eDclOutput :
         (decl.getOpCode()!=ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1))!=ir::BuiltIn::ePosition))continue;
      uint32_t first=0;if(ir::SsaDef(it->getOperand(1)))first=uint32_t(module->getOpForOperand(*it,1).getOperand(0));
      for(uint32_t c=0;c<actual.size();++c) {
         require(first+c<4 && !(seen&(1u<<(first+c))),"each reference output component once");
         if(std::fabs(number(actual[c])-expected[first+c])>2e-5f)std::fprintf(stderr,"%s component%u actual=%g expected=%g\n",fixture.name,first+c,number(actual[c]),expected[first+c]);
         require(std::fabs(number(actual[c])-expected[first+c])<=2e-5f,"fixed operation matches independent scalar reference");seen|=1u<<(first+c);
      }
   }
   require(seen==15,"all four fixed reference outputs observed");
   ++numericalOracles;
}

void vertex_oracle(const Fixture &fixture,const FixedTransformedKey &key,const FixedInputs &values) {
   auto module=snapshot(fixture)->convert();require(bool(module),"fixed vertex reference conversion");
   bind_reference_inputs(*module,values);ir::legalizeIr(*module,{});
   const auto outputs=ir::IoMap::forOutputs(*module,0);
   std::array<uint32_t,13> seen{};
   for(const auto &[def,actual]:trace_function(*module,{}, {},0).outputs) {
      const auto it=module->iter(def);
      const auto &decl=module->getOpForOperand(*it,0);Color expected{};uint32_t slot=0;
      if(decl.getOpCode()==ir::OpCode::eDclOutputBuiltIn) {
         require(ir::BuiltIn(decl.getOperand(1))==ir::BuiltIn::ePosition,"fixed vertex position builtin");
         expected[3]=values.position[3]?1.f/values.position[3]:1.f;
         for(uint32_t c=0;c<3;++c)expected[c]=(values.position[c]*values.constants[0][c]+values.constants[1][c])*expected[3];
      } else {
         bool found=false;
         for(const auto &entry:outputs) {
            if(entry.getType()==ir::IoEntryType::eBuiltIn || entry.getLocationIndex()!=uint32_t(decl.getOperand(1)))continue;
            const auto semantic=outputs.getSemanticForEntry(entry);found=true;
            if(semantic.name=="color") {
               require(semantic.index<2,"fixed vertex color output");slot=1+semantic.index;
               if(key.colors&(1u<<semantic.index))expected=semantic.index?values.specular:values.diffuse;
               else if(!semantic.index)expected.fill(1);
            } else if(semantic.name=="texcoord") {
               require(semantic.index<8,"fixed vertex coordinate output");slot=3+semantic.index;
               const auto source=key.coordinateIndex[semantic.index];
               if(key.coordinates&(1u<<source))expected=values.coordinates[source];
               if(key.projected[semantic.index])expected[3]=expected[key.projected[semantic.index]-1];
            } else if(semantic.name=="fog") {slot=11;expected[0]=key.fog?values.fogValue:key.colors&2?values.specular[3]:1;}
            else if(semantic.name=="normal") slot=12; // Legacy producer's unused normal defaults to zero.
            else require(false,"known fixed vertex output semantic");
         }
         require(found,"fixed vertex output has semantic");
      }
      uint32_t first=0;if(ir::SsaDef(it->getOperand(1)))first=uint32_t(module->getOpForOperand(*it,1).getOperand(0));
      for(uint32_t c=0;c<actual.size();++c) {
         require(first+c<4 && !(seen[slot]&(1u<<(first+c))),"each fixed vertex output component once");
         if(std::fabs(number(actual[c])-expected[first+c])>2e-5f)std::fprintf(stderr,"%s slot%u component%u actual=%g expected=%g\n",fixture.name,slot,first+c,number(actual[c]),expected[first+c]);
         require(std::fabs(number(actual[c])-expected[first+c])<=2e-5f,"fixed vertex matches viewport and semantic reference");
         seen[slot]|=1u<<(first+c);
      }
   }
   for(uint32_t i=0;i<seen.size();++i)require(seen[i]==(i==11?1u:15u),"fixed vertex outputs all declared semantics");
   ++numericalOracles;
}
} // namespace

#ifndef TGD3D_LEGACY9_FRAGMENT_ONLY
int main(int argc,char **argv) {
   FixedPixelKey referencePixel;
   auto changedPixel = referencePixel;
   require(changedPixel == referencePixel, "identical pixel key");
   changedPixel.stages[7].projected = 4;
   require(!(changedPixel == referencePixel), "last stage projection selects pixel source");
   changedPixel = referencePixel; changedPixel.stages[6].dimension = 3;
   require(!(changedPixel == referencePixel), "cube selects pixel source");
   changedPixel = referencePixel; changedPixel.specular = true;
   require(!(changedPixel == referencePixel), "specular selects pixel source");
   FixedTransformedKey vertex;
   auto changedVertex = vertex;
   require(changedVertex == vertex, "identical transformed key");
   changedVertex.coordinateIndex[7] = 0;
   require(!(changedVertex == vertex), "coordinate routing selects vertex source");
   changedVertex = vertex; changedVertex.projected[0] = 2;
   require(!(changedVertex == vertex), "projection selects vertex source");

   std::setvbuf(stdout,nullptr,_IONBF,0);const char *out=argc==2?argv[1]:nullptr;
   const auto pixel=[&](const std::string &name,const FixedPixelKey &key,const FixedInputs &in=FixedInputs{}) {
      Fixture f{name.c_str(),ShaderStage::Pixel,fixed_pixel_code(key)};compile_fixture(f,out);
      output_oracle(f,in,reference_pixel(key,in));
      FixedInputs edge=in;edge.diffuse={1,0,.875f,1};edge.specular={.75f,.125f,0,.375f};edge.constants[0]={0,1,.25f,0};
      for(uint32_t i=0;i<8;++i){edge.samples[i]={float(i+1)/8,.875f,.125f,1};edge.constants[i+1]={.875f,0,1,.125f};}
      output_oracle(f,edge,reference_pixel(key,edge));
   };
   for(uint32_t operation=1;operation<=26;++operation) {
      FixedPixelKey key;key.stages[0].color={operation,2,3,0};key.stages[0].alpha={2,2,1,1};key.stages[0].dimension=2;
      pixel("fixed_color_op_"+std::to_string(operation),key);
      if(fixed_operation_valid(operation,true)) {
         key.stages[0].color={2,0,1,1};key.stages[0].alpha={operation,2,3,0};
         pixel("fixed_alpha_op_"+std::to_string(operation),key);
      }
   }
   for(uint32_t selector=0;selector<=6;++selector)for(uint32_t flags=0;flags<4;++flags) {
      FixedPixelKey key;key.stages[0].color={25,3,0,6};key.stages[0].alpha={2,6,1,1};key.stages[0].result=5;
      key.stages[1].color={26,selector|(flags<<4),3,6};key.stages[1].alpha={2,selector|(flags<<4),1,1};key.stages[1].dimension=2;
      pixel("fixed_argument_"+std::to_string(selector)+"_"+std::to_string(flags),key);
   }
   for(uint32_t flags=1;flags<=3;++flags)for(uint32_t next:{4u,16u}) {
      FixedPixelKey key;key.stages[0].color={flags&1?17u:2u,0,1,1};key.stages[0].alpha={flags&2?17u:2u,0,1,1};
      key.stages[1].color={next,1,3,0};key.stages[1].alpha={next,1,6,0};key.stages[1].dimension=2;
      pixel("fixed_premodulate_"+std::to_string(flags)+"_"+std::to_string(next),key);
   }
   {
      FixedPixelKey key;
      for(uint32_t i=0;i<8;++i) {
         key.stages[i].color={i%2?26u:4u,2,i?5u:0u,6};key.stages[i].alpha={i%2?25u:4u,2,i?5u:0u,3};
         key.stages[i].dimension=2;key.stages[i].result=i%2?1:5;
      }
      pixel("fixed_eight_stages_temp",key);
      key.specular=true;pixel("fixed_eight_stages_specular",key);
      key.stages[3].color[0]=1;pixel("fixed_disabled_tail",key);
      key.stages[3].color[0]=4;key.stages[3].dimension=0;pixel("fixed_null_tail",key);
   }
   for(uint32_t dimension=2;dimension<=4;++dimension)for(uint32_t projected:{0u,2u,3u,4u}) {
      FixedPixelKey key;key.stages[0].color={2,2,1,1};key.stages[0].alpha={2,2,1,1};
      key.stages[0].dimension=dimension;key.stages[0].projected=projected;
      FixedInputs in;in.coordinateSamples=1;in.coordinates[0]={.25f,.5f,.75f,2};
      pixel("fixed_sample_"+std::to_string(dimension)+"_"+std::to_string(projected),key,in);
   }
   for(uint32_t operation:{22u,23u})for(uint32_t projected:{0u,2u,3u,4u}) {
      FixedPixelKey key;key.stages[0].color={operation,0,1,1};key.stages[0].alpha={2,0,1,1};key.stages[0].dimension=2;
      key.stages[1].color={2,2,1,1};key.stages[1].alpha={2,2,1,1};key.stages[1].dimension=2;key.stages[1].projected=projected;
      FixedInputs in;in.coordinateSamples=2;in.constants[9]={.125f,-.25f,.5f,.125f};in.constants[17]={.75f,.125f,0,0};
      in.coordinates[1]={.375f,.5f,.75f,2};
      pixel("fixed_bump_"+std::to_string(operation)+"_"+std::to_string(projected),key,in);
   }
   {
      FixedPixelKey key;key.stages[0].color={13,0,3,1};key.stages[0].alpha={2,2,1,1};
      pixel("fixed_null_implicit_alpha",key);
      key.stages[0].color={2,0,1,1};key.stages[0].alpha[0]=24;pixel("fixed_alpha_dot3",key);
      key.stages[0].color[0]=24;key.stages[0].alpha[0]=2;pixel("fixed_color_dot3_overrides_alpha",key);
   }
   for(uint32_t minor=1;minor<=4;++minor) {
      const std::string name="fixed_mixed_ps1_"+std::to_string(minor);
      std::vector<uint32_t> code{0xffff0100u|minor,0x42};
      if(minor<4)code.insert(code.end(),{0xb00f0000,1,0x800f0000,0xb0e40000,0xffff});
      else code.insert(code.end(),{0x800f0000,0xb0e40000,0xffff});
      Fixture f{name.c_str(),ShaderStage::Pixel,code};compile_fixture(f,out);
      FixedInputs in;in.coordinateSamples=1;in.coordinates[0]={.25f,.75f,.5f,2};
      output_oracle(f,in,{.25f,.75f,0,1});in.projectedSamplers=1;
      output_oracle(f,in,minor<4?Color{.125f,.375f,0,1}:Color{.25f,.75f,0,1});
   }
   for(uint32_t colors=0;colors<4;++colors)for(uint32_t coordinates:{0u,255u})for(uint32_t projected=0;projected<2;++projected) {
      FixedTransformedKey key;key.colors=colors;key.coordinates=coordinates;
      for(uint32_t i=0;i<8;++i){key.coordinateIndex[i]=7-i;key.projected[i]=projected?2+i%3:0;}
      const std::string name="fixed_transformed_"+std::to_string(colors)+"_"+std::to_string(coordinates)+"_"+std::to_string(projected);
      Fixture f{name.c_str(),ShaderStage::Vertex,fixed_transformed_vertex_code(key)};compile_fixture(f,out);
      FixedInputs in;in.constants[0]={.125f,-.0625f,2,0};in.constants[1]={-2,1.5f,-.5f,0};
      for(uint32_t i=0;i<8;++i)in.coordinates[i]={float(i),float(i+1),float(i+2),float(i+3)};
      vertex_oracle(f,key,in);in.position={12,25,.75f,0};vertex_oracle(f,key,in);
      in.constants[0][2]=in.constants[1][2]=0;in.position[3]=-2;vertex_oracle(f,key,in);
   }
   {
      FixedPixelKey key;key.stages[0].color={27,0,1,1};require(fixed_pixel_code(key).empty(),"invalid active color operation rejected");
      key.stages[0].color[0]=2;key.stages[0].alpha[0]=22;require(fixed_pixel_code(key).empty(),"color-only alpha operation rejected");
      key.stages[0].alpha[0]=1;key.stages[0].color[1]=7;require(fixed_pixel_code(key).empty(),"invalid argument rejected");
      key.stages[0].color[1]=0;key.stages[0].result=3;require(fixed_pixel_code(key).empty(),"invalid destination rejected");
      FixedTransformedKey vertex;vertex.coordinateIndex[4]=8;require(fixed_transformed_vertex_code(vertex).empty(),"invalid coordinate source rejected");
   }
   std::printf("fixed-function host: %zu checks;%u production IR numerical oracles;not Windows/GPU\n",checks,numericalOracles);
}
#endif
