/* SPDX-License-Identifier: MIT */
#pragma once
#include "legacy9_point_cases.h"
#include <cassert>

namespace legacy9_line_test {
using Point = legacy9_point_test::Point;
using Grid = legacy9_point_test::Grid;
enum class Indices { None, Resident16High, Resident32, Borrowed32 };
struct Case {
   std::string name;
   bool shader=false,strip=false;
   bool inclusive=false,pole=false;
   Indices indices=Indices::None;
   std::vector<Point> points;
   std::vector<uint32_t> order;
};
inline std::vector<Case> cases() {
   std::vector<Case> result;
   for(bool shader:{false,true}) {
      const size_t first=result.size();
      const std::string prefix=shader?"line-vs2-":"line-tl-";
      Case c;c.shader=shader;c.name=prefix+"octants";
      for(const auto end:std::array<std::array<int,2>,8>{{{4,16},{28,16},{16,4},{16,28},{4,4},{28,4},{4,28},{28,28}}}) {
         c.points.push_back(Point{16,16});c.points.push_back(Point{float(end[0]),float(end[1])});
      }
      result.push_back(c);
      c.points={{4,4},{28,4},{28,28},{4,28},{4,4}};c.strip=true;c.name=prefix+"strip-square";result.push_back(c);
      c.points={{-4,8},{36,8},{16,-4},{16,36},{8,24},{8,24}};c.strip=false;c.name=prefix+"clip-degenerate";result.push_back(c);
      c.points={{4,4},{28,4},{28,28},{4,28}};c.strip=true;c.order={0,1,2,3,0};
      c.indices=Indices::Resident16High;c.name=prefix+"index65535";result.push_back(c);
      c.indices=Indices::Resident32;c.order={0,3,2,1,0};c.name=prefix+"index32";result.push_back(c);
      c.indices=Indices::Borrowed32;c.order={2,0,1};c.name=prefix+"borrowed32";result.push_back(c);
      for(size_t source:{first,first+2}) {
         auto inclusive=result[source];inclusive.inclusive=true;inclusive.name+="-inclusive";result.push_back(inclusive);
      }
      c=Case{};c.shader=shader;c.inclusive=c.pole=true;c.name=prefix+"projective-pole";
      c.points={{15.75f,16,.5f,.5f,8,{0,0,0,1}},{16,16,.5f,2,8,{1,1,1,1}}};result.push_back(c);
   }
   return result;
}
inline Grid reference(const Case &c) {
   Grid grid(32*32,legacy9_point_test::Pixel{});
   if(c.pole){grid[16*32+16]={255,255,255,255};return grid;}
   std::vector<uint32_t> order=c.order;
   if(order.empty())for(uint32_t i=0;i<c.points.size();++i)order.push_back(i);
   // Integer horizontal/vertical/diagonal segments avoid implementation-
   // dependent subpixel tie cases. The inclusive cases are line lists;
   // the final-endpoint rule for line strips is qualified separately.
   for(size_t j=0;j+1<order.size();j+=c.strip?1:2) {
      const auto &a=c.points[order[j]],&b=c.points[order[j+1]];
      const int x=int(a.x),y=int(a.y),dx=int(b.x)-x,dy=int(b.y)-y;
      const int steps=std::max(std::abs(dx),std::abs(dy));
      assert(!dx || !dy || std::abs(dx)==std::abs(dy));
      const int sx=(dx>0)-(dx<0),sy=(dy>0)-(dy<0);
      for(int i=0;i<steps+int(c.inclusive);++i) {
         const int px=x+sx*i,py=y+sy*i;
         if(px>=0 && px<32 && py>=0 && py<32)grid[py*32+px]={255,255,255,255};
      }
   }
   return grid;
}
inline constexpr uint32_t images=19;
} // namespace legacy9_line_test
