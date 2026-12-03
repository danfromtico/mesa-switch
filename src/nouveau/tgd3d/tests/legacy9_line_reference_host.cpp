/* SPDX-License-Identifier: MIT
 * Positive/negative controls for the hardware image validator, no GPU work.
 */
#include "native/legacy9_line_cases.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace legacy9_line_test;
unsigned checks;
void expect(bool value,const char *name) {
   ++checks;
   if(!value)throw std::runtime_error(name);
}
Grid profile(unsigned a,unsigned b,bool vertical) {
   Grid grid(32*32);
   for(unsigned x=4;x<=28;++x)for(unsigned row=0;row<2;++row) {
      const unsigned green=row?b:a,y=12+row;
      grid[vertical?x*32+y:y*32+x]={uint8_t((green+1)/2),uint8_t(green),uint8_t((green+2)/4),uint8_t(green)};
   }
   return grid;
}
}

int main(int argc,char **argv) {
   try {
      for(bool vertical:{false,true}) {
         for(const auto &pair:std::array<std::array<unsigned,2>,7>{{{64,64},{48,80},{80,48},{57,70},{70,57},{48,48},{80,80}}})
            expect(!smooth_mismatches(profile(pair[0],pair[1],vertical),vertical),"valid native coverage profile");
         for(const auto &pair:std::array<std::array<unsigned,2>,5>{{{0,0},{0,128},{16,16},{112,112},{128,128}}})
            expect(smooth_mismatches(profile(pair[0],pair[1],vertical),vertical)>0,"blank/aliased/dim/excess/opaque rejection");
         const auto good=profile(64,64,vertical);
         const unsigned i=vertical?16*32+12:12*32+16,j=vertical?16*32+13:13*32+16;
         auto halo=profile(48,48,vertical);
         for(unsigned x=4;x<=28;++x)halo[vertical?x*32+11:11*32+x]={8,16,4,16};
         expect(!smooth_mismatches(halo,vertical),"bounded native filter halo");
         auto bad=good;bad[i][0]=100;expect(smooth_mismatches(bad,vertical)>0,"wrong red modulation");
         bad=good;bad[i][2]=80;expect(smooth_mismatches(bad,vertical)>0,"wrong blue modulation");
         bad=good;bad[i][3]=128;expect(smooth_mismatches(bad,vertical)>0,"unmodulated alpha");
         bad=good;bad[j]={};expect(smooth_mismatches(bad,vertical)>0,"missing neighboring coverage");
         bad=good;bad[i]=bad[j]={};expect(smooth_mismatches(bad,vertical)>0,"line gap");
         bad=good;bad[0]={1,1,1,1};expect(smooth_mismatches(bad,vertical)>0,"out-of-footprint write");
         bad=good;bad[vertical?16*32+11:11*32+16]={32,64,16,64};
         expect(smooth_mismatches(bad,vertical)>0,"excess integrated coverage in extra row");
         bad=good;bad.pop_back();expect(smooth_mismatches(bad,vertical)>0,"wrong image extent");
      }
      expect(argc==2,"one captured BGRA image argument");
      std::ifstream input(argv[1],std::ios::binary);
      std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(input)),{});
      expect(bytes.size()==4096,"captured32x32 BGRA extent");
      Grid actual(32*32);
      for(size_t i=0;i<actual.size();++i)actual[i]={bytes[4*i+2],bytes[4*i+1],bytes[4*i],bytes[4*i+3]};
      expect(!smooth_mismatches(actual,false),"captured native horizontal image meets semantic bounds");
      std::printf("line reference: %u positive/negative and captured-image checks passed; no GPU execution\n",checks);
      return 0;
   } catch(const std::exception &error) {
      std::fprintf(stderr,"line reference failed: %s\n",error.what());return 1;
   }
}
