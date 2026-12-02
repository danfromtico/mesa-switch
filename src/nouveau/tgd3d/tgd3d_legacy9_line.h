/* SPDX-License-Identifier: MIT
 * Clip and extend one native line through its terminal diamond. Collinearity
 * and perspective interpolation preserve implicit texture derivatives. The
 * caller expands the viewport by one pixel and enables depth clamp; the GS
 * performs the original viewport/depth/user clipping before extension.
 */
#pragma once
#include "ir/ir_builder.h"
#include <algorithm>
#include <memory>
#include <vector>

namespace tgd3d::legacy9 {
inline constexpr uint32_t line_reciprocal_location=16,line_reciprocal_count=2;
class LineGeometry {
   using Builder=dxbc_spv::ir::Builder;
   using Type=dxbc_spv::ir::Type;
   using BuiltIn=dxbc_spv::ir::BuiltIn;
   using Op=dxbc_spv::ir::Op;
   using Code=dxbc_spv::ir::OpCode;
   using Scalar=dxbc_spv::ir::ScalarType;
   using Value=dxbc_spv::ir::SsaDef;
   struct Output {
      uint32_t builtin=~0u,location=0,component=0,count=0;
      Type type() const {
         return builtin==uint32_t(BuiltIn::eClipDistance)?Type(Scalar::eF32).addArrayDimension(count):Type(Scalar::eF32,count);
      }
   };
   std::vector<Output> outputs;
   uint32_t position=~0u;
public:
   static std::shared_ptr<const LineGeometry> create(const Builder &vertex) {
      auto result=std::make_shared<LineGeometry>();
      for(auto [it,end]=vertex.getDeclarations();it!=end;++it) {
         if(it->getOpCode()!=Code::eDclOutput && it->getOpCode()!=Code::eDclOutputBuiltIn)continue;
         Output o;
         if(it->getOpCode()==Code::eDclOutputBuiltIn) {
            o.builtin=uint32_t(it->getOperand(1));
            if(o.builtin==uint32_t(BuiltIn::ePointSize))continue;
            if(o.builtin!=uint32_t(BuiltIn::ePosition) && o.builtin!=uint32_t(BuiltIn::eClipDistance))return {};
         } else {o.location=uint32_t(it->getOperand(1));o.component=uint32_t(it->getOperand(2));}
         o.count=it->getType().computeFlattenedScalarCount();
         if(!o.count || o.count>8 || it->getType()!=o.type())return {};
         for(uint32_t i=0;i<o.count;++i)if(it->getType().resolveFlattenedType(i)!=Scalar::eF32)return {};
         if(o.builtin==~0u && (o.location>=16 || o.component+o.count>4))return {};
         result->outputs.push_back(o);
      }
      std::sort(result->outputs.begin(),result->outputs.end(),[](const auto &a,const auto &b) {
         if(a.builtin!=b.builtin)return a.builtin<b.builtin;
         return a.location!=b.location?a.location<b.location:a.component<b.component;
      });
      for(uint32_t i=0;i<result->outputs.size();++i)if(result->outputs[i].builtin==uint32_t(BuiltIn::ePosition)) {
         if(result->position!=~0u || result->outputs[i].count!=4)return {};
         result->position=i;
      }
      if(result->position==~0u)return {};
      return result;
   }
   uint32_t components() const {uint32_t n=line_reciprocal_count;for(const auto &o:outputs)n+=o.count;return n;}
   std::vector<uint32_t> identity() const {
      std::vector<uint32_t> words{0x4e4c4754,4,uint32_t(outputs.size())}; // TGLN, algorithm ABI
      for(const auto &o:outputs)words.insert(words.end(),{o.builtin,o.location,o.component,o.count});
      return words;
   }
   std::unique_ptr<Builder> convert() const {
      namespace ir=dxbc_spv::ir;
      auto result=std::make_unique<Builder>();auto &b=*result;
      const auto function=b.add(Op::Function(Scalar::eVoid));b.add(Op::FunctionEnd());
      const auto entry=b.addAfter({},Op::EntryPoint(function,ir::ShaderStage::eGeometry));
      b.add(Op::DebugName(function,"main"));b.add(Op::DebugName(entry,"main"));
      b.add(Op::SetGsInstances(entry,1));b.add(Op::SetGsInputPrimitive(entry,ir::PrimitiveType::eLines));
      b.add(Op::SetGsOutputPrimitive(entry,ir::PrimitiveType::eLines,1));b.add(Op::SetGsOutputVertices(entry,2));
      b.setCursor(function);
      const auto f=[&](float v){return b.makeConstant(v);};
      const auto zero=f(0),one=f(1),half=f(.5f);
      const auto unary=[&](Code c,Value a){return b.add(Op(c,Scalar::eF32).addOperand(a));};
      const auto binary=[&](Code c,Value a,Value v){return b.add(Op(c,Scalar::eF32).addOperand(a).addOperand(v));};
      const auto test=[&](Code c,Value a,Value v){return b.add(Op(c,Scalar::eBool).addOperand(a).addOperand(v));};
      const auto choose=[&](Value c,Value a,Value v){return b.add(Op(Code::eSelect,Scalar::eF32).addOperand(c).addOperand(a).addOperand(v));};
      const auto add=[&](Value a,Value v){return binary(Code::eFAdd,a,v);};
      const auto sub=[&](Value a,Value v){return binary(Code::eFSub,a,v);};
      const auto mul=[&](Value a,Value v){return binary(Code::eFMul,a,v);};
      const auto div=[&](Value a,Value v){return binary(Code::eFDiv,a,choose(test(Code::eFEq,v,zero),one,v));};
      const auto lerp=[&](Value a,Value v,Value t){return add(a,mul(sub(v,a),t));};
      const auto land=[&](Value a,Value v){return test(Code::eBAnd,a,v);};
      const auto lor=[&](Value a,Value v){return test(Code::eBOr,a,v);};
      using Values=std::vector<std::vector<Value>>;
      Values values[2];std::vector<Value> declarations;
      for(const auto &o:outputs) {
         Type in=o.type();in.addArrayDimension(2);
         const bool builtin=o.builtin!=~0u;
         const auto input=b.add(builtin?Op::DclInputBuiltIn(in,entry,BuiltIn(o.builtin)):Op::DclInput(in,entry,o.location,o.component));
         declarations.push_back(b.add(builtin?Op::DclOutputBuiltIn(o.type(),entry,BuiltIn(o.builtin)):Op::DclOutput(o.type(),entry,o.location,o.component)));
         for(uint32_t v=0;v<2;++v) {
            std::vector<Value> data;
            for(uint32_t c=0;c<o.count;++c) {
               const auto address=o.type().isScalarType()?b.makeConstant(v):b.makeConstant(v,c);
               data.push_back(b.add(Op::InputLoad(Scalar::eF32,input,address)));
            }
            values[v].push_back(std::move(data));
         }
      }
      Value reciprocals[line_reciprocal_count];
      for(uint32_t i=0;i<line_reciprocal_count;++i)
         reciprocals[i]=b.add(Op::DclOutput(Scalar::eF32,entry,line_reciprocal_location+i,0));
      // CB0: viewport half-width, negative half-height, X/Y biases, then
      // the final strip primitive as raw uint32 (all ones means a line list).
      const auto cb=b.add(Op::DclCbv(Type(Scalar::eF32).addArrayDimension(8),entry,0,0,1));
      const auto descriptor=b.add(Op::DescriptorLoad(Scalar::eCbv,cb,b.makeConstant(0u)));
      Value viewport[4];for(uint32_t i=0;i<4;++i)viewport[i]=b.add(Op::BufferLoad(Scalar::eF32,descriptor,b.makeConstant(i),4));
      const auto last=b.add(Op::Cast(Scalar::eU32,b.add(Op::BufferLoad(Scalar::eF32,descriptor,b.makeConstant(4u),4))));
      const auto id=b.add(Op::DclInputBuiltIn(Scalar::eU32,entry,BuiltIn::ePrimitiveId));
      const auto primitive=b.add(Op::InputLoad(Scalar::eU32,id,{}));
      const auto include=lor(test(Code::eIEq,last,b.makeConstant(~0u)),test(Code::eIEq,last,primitive));
      Value low=zero,high=one,valid=b.makeConstant(true);
      const auto clip=[&](Value a,Value v) {
         const auto ia=test(Code::eFGe,a,zero),ib=test(Code::eFGe,v,zero);
         valid=land(valid,lor(ia,ib));const auto t=div(a,sub(a,v));
         low=choose(ia,low,binary(Code::eFMax,low,t));
         high=choose(ib,high,binary(Code::eFMin,high,t));
      };
      const auto &a=values[0][position],&v=values[1][position];
      for(uint32_t xy=0;xy<2;++xy){clip(add(a[3],a[xy]),add(v[3],v[xy]));clip(sub(a[3],a[xy]),sub(v[3],v[xy]));}
      clip(a[2],v[2]);clip(sub(a[3],a[2]),sub(v[3],v[2]));
      for(uint32_t i=0;i<outputs.size();++i)if(outputs[i].builtin==uint32_t(BuiltIn::eClipDistance))
         for(uint32_t c=0;c<outputs[i].count;++c)clip(values[0][i][c],values[1][i][c]);
      valid=land(valid,test(Code::eFLe,low,high));
      Value clipped[2][4];
      for(uint32_t c=0;c<4;++c) {
         clipped[0][c]=choose(test(Code::eFEq,low,zero),a[c],lerp(a[c],v[c],low));
         clipped[1][c]=choose(test(Code::eFEq,high,one),v[c],lerp(a[c],v[c],high));
      }
      valid=land(valid,land(test(Code::eFGt,clipped[0][3],zero),test(Code::eFGt,clipped[1][3],zero)));
      Value window[2][2];
      for(uint32_t p=0;p<2;++p)for(uint32_t c=0;c<2;++c)window[p][c]=add(mul(div(clipped[p][c],clipped[p][3]),viewport[c]),viewport[c+2]);
      const auto floor=[&](Value x){return b.add(Op(Code::eFRound,Scalar::eF32).addOperand(x).addOperand(ir::RoundMode::eNegativeInf));};
      const auto fx=floor(window[1][0]),fy=floor(window[1][1]);
      // The diamond rule perturbs X negatively before Y. At an integer X,
      // choose its left-hand diamond; at sloping boundaries positive dx wins.
      const Value center[]{choose(test(Code::eFEq,fx,window[1][0]),sub(fx,half),add(fx,half)),add(fy,half)};
      const auto dx=sub(window[1][0],center[0]),dy=sub(window[1][1],center[1]);
      const auto distance=add(unary(Code::eFAbs,dx),unary(Code::eFAbs,dy));
      const auto terminal=land(include,lor(test(Code::eFLt,distance,half),land(test(Code::eFEq,distance,half),test(Code::eFGt,dx,zero))));
      const auto lx=sub(window[1][0],window[0][0]),ly=sub(window[1][1],window[0][1]);
      const auto major=binary(Code::eFMax,unary(Code::eFAbs,lx),unary(Code::eFAbs,ly));
      const auto point=test(Code::eFEq,major,zero);
      const Value direction[]{choose(point,one,lx),choose(point,zero,ly)};
      Value exit=f(1.0e30f);
      for(int sx:{-1,1})for(int sy:{-1,1}) {
         const auto speed=add(mul(f(float(sx)),direction[0]),mul(f(float(sy)),direction[1]));
         const auto edge=sub(half,add(mul(f(float(sx)),dx),mul(f(float(sy)),dy)));
         exit=choose(test(Code::eFGt,speed,zero),binary(Code::eFMin,exit,div(edge,speed)),exit);
      }
      // Continue a quarter pixel past this diamond's exit. This cannot exit
      // the next diamond, so the hardware's half-open rule adds just one pixel.
      const auto extension=choose(terminal,add(exit,div(f(.25f),choose(point,one,major))),zero);
      const auto t=add(one,extension);
      const auto wa=div(sub(one,t),clipped[0][3]),wb=div(t,clipped[1][3]),weight=add(wa,wb);
      // Keep geometry homogeneous W positive and constant. Numerators f/W
      // and reciprocal W remain affine even across an extrapolated pole;
      // the matching pixel variant reconstructs the projective values.
      const auto startReciprocal=div(one,choose(point,clipped[1][3],clipped[0][3]));
      const auto endReciprocal=choose(point,div(one,clipped[1][3]),weight);
      Values start=values[0],endpoint=values[1];
      for(uint32_t i=0;i<outputs.size();++i)for(uint32_t c=0;c<outputs[i].count;++c) {
         if(outputs[i].builtin==uint32_t(BuiltIn::eClipDistance))start[i][c]=endpoint[i][c]=one;
         else if(i!=position) {
            const auto va=lerp(values[0][i][c],values[1][i][c],low),vb=lerp(values[0][i][c],values[1][i][c],high);
            start[i][c]=mul(choose(point,vb,va),startReciprocal);
            endpoint[i][c]=choose(point,mul(vb,endReciprocal),add(mul(va,wa),mul(vb,wb)));
         }
      }
      const auto depth=lerp(div(clipped[0][2],clipped[0][3]),div(clipped[1][2],clipped[1][3]),t);
      const Value scale[]{add(viewport[0],one),sub(viewport[1],one)};
      for(uint32_t c=0;c<2;++c) {
         start[position][c]=div(sub(choose(point,window[1][c],window[0][c]),viewport[c+2]),scale[c]);
         endpoint[position][c]=div(sub(add(window[1][c],mul(direction[c],extension)),viewport[c+2]),scale[c]);
      }
      start[position][2]=choose(point,div(clipped[1][2],clipped[1][3]),div(clipped[0][2],clipped[0][3]));
      start[position][3]=endpoint[position][3]=one;
      endpoint[position][2]=choose(point,div(clipped[1][2],clipped[1][3]),depth);
      const auto emit=[&](const Values &data,Value reciprocal) {
         for(uint32_t i=0;i<outputs.size();++i)for(uint32_t c=0;c<outputs[i].count;++c)
            b.add(Op::OutputStore(declarations[i],outputs[i].type().isScalarType()?Value():b.makeConstant(c),data[i][c]));
         for(auto output:reciprocals)b.add(Op::OutputStore(output,Value(),reciprocal));
         b.add(Op::EmitVertex(0));
      };
      const auto extra=b.add(Op::ScopedIf({},valid));
      emit(start,startReciprocal);emit(endpoint,endReciprocal);
      b.add(Op::EmitPrimitive(0));const auto end=b.add(Op::ScopedEndIf(extra));
      b.rewriteOp(extra,Op::ScopedIf(end,valid));b.add(Op::Return());
      return result;
   }
};
} // namespace tgd3d::legacy9
