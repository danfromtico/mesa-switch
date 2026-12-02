/* SPDX-License-Identifier: MIT
 * Targeted state suite; reuse the bounded IR evaluator without rerunning the
 * previously qualified texture-combiner suite.
 */
#define TGD3D_LEGACY9_FRAGMENT_ONLY
#include "legacy9_fixed_host.cpp"
#include "tgd3d_legacy9_fragment.h"

namespace {
void fragment_oracle(const Fixture &fixture,const FixedInputs &input,const Color &expected,bool rejected) {
   auto module=snapshot(fixture)->convert();require(bool(module),"fragment state conversion");
   bind_reference_inputs(*module,input);ir::legalizeIr(*module,{});
   const auto trace=trace_function(*module,{}, {},0);
   require(trace.demoted==rejected,"alpha test follows independent 8-bit comparison");
   uint32_t seen=0;
   for(const auto &[def,value]:trace.outputs) {
      const auto &op=module->getOp(def),&decl=module->getOpForOperand(op,0);
      require(decl.getOpCode()==ir::OpCode::eDclOutput && uint32_t(decl.getOperand(1))==0,"fragment color zero");
      uint32_t first=0;if(ir::SsaDef(op.getOperand(1)))first=uint32_t(module->getOpForOperand(op,1).getOperand(0));
      for(uint32_t i=0;i<value.size();++i) {
         require(first+i<4 && !(seen&(1u<<(first+i))),"each fragment color component once");
         if(std::fabs(number(value[i])-expected[first+i])>2e-5f)
            std::fprintf(stderr,"%s component%u actual=%g expected=%g\n",fixture.name,first+i,number(value[i]),expected[first+i]);
         require(std::fabs(number(value[i])-expected[first+i])<=2e-5f,"fog matches independent scalar reference and preserves alpha");
         seen|=1u<<(first+i);
      }
   }
   require(seen==15,"fragment color complete");++numericalOracles;
}

void state_controls() {
   FragmentParameters p;
   require(p.alpha_words()==std::array<uint32_t,3>{7,0,0} && p.fog_words()==std::array<uint32_t,9>{},"fragment defaults disabled");
   require(p.update(24,0x100)==FragmentUpdate::Unchanged,"alpha ref lower eight bits only");
   require(p.update(25,0)==FragmentUpdate::Invalid && p.update(25,9)==FragmentUpdate::Invalid,"alpha function range");
   require(p.update(35,4)==FragmentUpdate::Invalid && p.update(38,0x7f800000)==FragmentUpdate::Invalid,"fog mode and finite density");
   require(p.alphaVersion==1 && p.fogVersion==1,"invalid updates do not change versions");
   require(p.update(24,0x180)==FragmentUpdate::Changed && p.update(25,2)==FragmentUpdate::Changed,"disabled alpha state retained");
   require(p.alpha_words()==std::array<uint32_t,3>{7,0,0},"disabled alpha parameters do not cause effective changes");
   require(p.update(15,7)==FragmentUpdate::Changed && p.alpha_words()==std::array<uint32_t,3>{1,0,128},"enabled alpha restores stored function/reference");
   const auto alphaVersion=p.alphaVersion;
   require(p.update(15,1)==FragmentUpdate::Unchanged && p.alphaVersion==alphaVersion,"boolean normalization preserves version");
   require(p.update(34,0xff123456)==FragmentUpdate::Changed && p.fogColor==0x123456,"fog color ignores alpha");
   const auto fogVersion=p.fogVersion;
   require(p.update(34,0x80123456)==FragmentUpdate::Unchanged && p.fogVersion==fogVersion,"fog alpha-only duplicate");
   require(p.update(36,bits(.25f))==FragmentUpdate::Changed && p.update(37,bits(1.25f))==FragmentUpdate::Changed,"fog distances stored");
   require(p.fog_words()==std::array<uint32_t,9>{},"disabled fog parameters retain effective zero");
   require(p.update(28,1)==FragmentUpdate::Changed,"enable fog");
   const auto words=p.fog_words();
   require(words[0]==1 && words[1]==1 && words[6]==bits(1) && words[7]==bits(1.25f),"fog scalar CBV layout uses Z");
   require(words[3]==bits(18.f/255) && words[4]==bits(52.f/255) && words[5]==bits(86.f/255),"fog ARGB to RGB");
   const auto before=p.fog_words();const auto version=p.fogVersion;
   require(p.update(36,0x7fc00000)==FragmentUpdate::Invalid && p.fog_words()==before && p.fogVersion==version,"invalid fog input does not mutate effective data");
   require(p.update(99,1)==FragmentUpdate::Unhandled,"unrelated render state preserved");
}
}

int main(int argc,char **argv) {
   std::setvbuf(stdout,nullptr,_IONBF,0);const char *out=argc==2?argv[1]:nullptr;state_controls();
   for(uint32_t major=1;major<=3;++major) {
      const std::string name="fragment_state_ps_"+std::to_string(major);
      Fixture f{name.c_str(),ShaderStage::Pixel,major==1?std::vector<uint32_t>{0xffff0101,1,0x800f0000,0xa0e40000,0xffff}:
         std::vector<uint32_t>{0xffff0000u|(major<<8),0x02000001,0x800f0800,0xa0e40000,0xffff}};
      compile_fixture(f,out);
      for(uint32_t function=1;function<=8;++function)for(uint32_t reference:{0u,1u,127u,128u,254u,255u}) {
         FragmentParameters state;state.update(15,1);state.update(24,reference);state.update(25,function);
         const float boundary=float(reference)/255.f;
         for(float alpha:{0.f,.5f,1.f,std::max(0.f,boundary-.51f/255),std::min(1.f,boundary+.51f/255)}) {
            FixedInputs values;values.constants[0]={.25f,.5f,.75f,alpha};values.alphaWords=state.alpha_words();
            const auto quantized=uint32_t(std::nearbyint(alpha*255));bool accepted=false;
            switch(function) {
            case 1:break;case 2:accepted=quantized<reference;break;case 3:accepted=quantized==reference;break;
            case 4:accepted=quantized<=reference;break;case 5:accepted=quantized>reference;break;
            case 6:accepted=quantized!=reference;break;case 7:accepted=quantized>=reference;break;case 8:accepted=true;break;
            }
            fragment_oracle(f,values,values.constants[0],!accepted);
         }
      }
      for(uint32_t mode=0;mode<=3;++mode)for(float z:{-1.f,0.f,.25f,.5f,1.f,2.f}) {
         FragmentParameters state;state.update(28,1);state.update(34,0xff1040c0);state.update(35,mode);
         state.update(36,bits(.25f));state.update(37,bits(1.25f));state.update(38,bits(.75f));
         FixedInputs values;values.constants[0]={.25f,.5f,.75f,.625f};values.position[2]=z;values.specular[3]=.375f;values.fogWords=state.fog_words();
         Color expected=values.constants[0];
         if(major<3) {
            float factor=mode==0?values.specular[3]:mode==1?std::exp(-z*.75f):mode==2?std::exp(-z*z*.75f*.75f):(1.25f-z);
            factor=std::clamp(factor,0.f,1.f);const float fog[]{16.f/255,64.f/255,192.f/255};
            for(uint32_t c=0;c<3;++c)expected[c]=fog[c]+factor*(expected[c]-fog[c]);
         }
         fragment_oracle(f,values,expected,false);
         // Alpha testing still uses the shader's original alpha while fog alters only RGB.
         state.update(15,1);state.update(25,5);state.update(24,255);values.alphaWords=state.alpha_words();
         fragment_oracle(f,values,expected,true);
      }
   }
   std::printf("fragment-state host: %zu checks;%u production IR numerical oracles;not Windows/GPU\n",checks,numericalOracles);
}
