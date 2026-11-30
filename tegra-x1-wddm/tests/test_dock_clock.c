/* Production clock/power sequencing with simulated register completion. */
#include "../platform/t210_dock_clock.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define B(n) (1u<<(n))
struct model {uint32_t r[3][512],old[3][512];uint64_t time;unsigned ops,fail,effect,writes;bool pll_stuck,pg_stuck,flush_stuck,dpd_stuck,cancel;};
static struct model m;static struct tg_dock_clock s;
#define R(block,offset) m.r[block][(offset)/4]
static bool rd(void *c,enum tg_dock_block b,uint32_t r,uint32_t *v){assert(c==&m&&b<3&&r<0x800&&!(r&3));if(++m.ops==m.fail)return false;*v=R(b,r);return true;}
static bool wr(void *c,enum tg_dock_block b,uint32_t r,uint32_t v){
 assert(c==&m&&b<3&&r<0x800&&!(r&3));bool fail=++m.ops==m.fail;++m.writes;
 if(fail&&!m.effect)return false;
 if(b==TG_DOCK_CAR){
  static const unsigned set[]={0x320,0x330,0x284,0x29c,0x300,0x290,0x2a8};
  static const unsigned clr[]={0x324,0x334,0x288,0x2a0,0x304,0x294,0x2ac};
  static const unsigned reg[]={0x10,0x18,0x280,0x298,4,0x28c,0x2a4};
  for(unsigned i=0;i<7;++i){if(r==set[i]){R(b,reg[i])|=v;return !fail;}if(r==clr[i]){R(b,reg[i])&=~v;return !fail;}}
  if(r==0x4b8||r==0x590){v&=~B(27);if((v&B(30))&&!m.pll_stuck)v|=B(27);}
  if(r==0x410)assert(!(R(TG_DOCK_CAR,0x280)&B(23)));
 }
 if(b==TG_DOCK_PMC&&r==0x30){
  assert(v==(B(8)|19));if(!m.pg_stuck){R(b,0x38)^=B(19);if(!(R(b,0x38)&B(19)))R(b,0x2c)|=B(19);v&=~B(8);}
 }
 if(b==TG_DOCK_PMC&&r==0x34){assert(v==B(19));R(b,0x2c)&=~v;return !fail;}
 if(b==TG_DOCK_PMC&&r==0x1b8){assert((v&0x3fffffff)==B(28)&&R(b,0x20)&1);if(!m.dpd_stuck){if(v&B(31))R(b,0x1bc)|=B(28);else R(b,0x1bc)&=~B(28);}}
 if(b==TG_DOCK_MC&&r==0x200&&!m.flush_stuck)R(b,0x204)=(R(b,0x204)&~B(3))|(v&B(3));
 R(b,r)=v;return !fail;
}
static uint64_t now(void *c){assert(c==&m);return m.time;}
static void wait_us(void *c,uint32_t n){assert(c==&m&&n);m.time+=n;}
static bool cancel(void *c){assert(c==&m);return m.cancel;}
static const struct tg_dock_clock_io io={&m,rd,wr,now,wait_us,cancel};
static void init(bool power){
 memset(&m,0,sizeof(m));memset(&s,0,sizeof(s));
 R(0,0x50)=0x50000071;R(0,0xa0)=B(30)|B(27)|(85<<10)|8;
 R(0,0x28)=0x20003330;R(0,0x30)=2;R(0,0x55c)=4;R(0,0x400)=0;
 R(0,4)=B(26)|B(15);R(0,0x28c)=B(23)|B(22)|B(1);R(0,0x2a4)=B(15)|B(12);
 R(1,0x38)=B(17)|B(18)|(power?B(19):0);R(1,0x2c)=power?0:B(19);
 R(1,0x1bc)=B(28)|B(1);R(1,0x1c8)=9;
 R(0,0x4b8)=B(18)|3;R(0,0x590)=B(18)|7;
 R(0,0x410)=0xc0010000;R(0,0x13c)=0x40000000;
 R(0,0x10)=B(27)|B(28)|B(15);R(0,0x18)=B(3);R(0,0x280)=B(20);R(0,0x298)=B(31);R(0,0xf8)=B(15);
 R(2,0x200)=B(4);R(2,0x204)=B(4);memcpy(m.old,m.r,sizeof(m.r));
}
static void restored(void){
 const unsigned car[]={4,0x28c,0x2a4,0x10,0x18,0x280,0x298,0x410,0x13c,0xf8,0x4b8,0x4bc,0x570,0x574,0x578,0x76c,0x590,0x594,0x598,0x59c,0x5a0,0x770};
 for(unsigned i=0;i<sizeof(car)/sizeof(car[0]);++i)assert(R(0,car[i])==m.old[0][car[i]/4]);
 assert(R(1,0x38)==m.old[1][0x38/4]&&R(1,0x1bc)==m.old[1][0x1bc/4]);
 assert(R(1,0x20)==m.old[1][0x20/4]&&R(1,0x1c8)==m.old[1][0x1c8/4]);
 assert(R(2,0x200)==m.old[2][0x200/4]&&!s.owned&&!s.ready);
}
static bool exercise(unsigned board){
 if(tg_dock_clock_start(&s,&io,board)!=TG_DOCK_CLOCK_OK)return false;
 assert(R(1,0x38)&B(19));assert(!(R(0,4)&B(26))&&!(R(0,0x28c)&B(23))&&!(R(0,0x2a4)&B(15)));
 assert((R(0,0x4b8)&0x00f8ffff)==((1u<<19)|(30<<8)|1));
 assert((R(0,0x590)&0x00f8ffff)==((board==0?3u:5u)<<19|(board==0?28:42)<<8|1));
 if(!tg_dock_clock_pad(&s,true)||!tg_dock_clock_spread(&s,true)||!tg_dock_clock_macro(&s,true))return false;
 assert(!(R(1,0x1bc)&B(28))&&R(0,0x598)&B(30));
 if(!tg_dock_clock_macro(&s,false)||!tg_dock_clock_pad(&s,false))return false;
 return tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_OK;
}
int main(void){
 unsigned cases=0;
 for(unsigned board=0;board<4;++board)if(board!=1)for(unsigned power=0;power<2;++power){init(power);assert(exercise(board));restored();}
 init(false);R(0,0x28)=0x20003310;R(0,0x80)=B(30)|B(27)|(85<<10)|6;R(0,0x84)=3;R(0,0x30)=3;assert(exercise(2));restored();
 /* No write/ownership when a shared or live resource cannot be acquired. */
 for(unsigned f=0;f<8;++f){init(false);switch(f){case 0:R(1,0x38)&=~B(17);break;case 1:R(0,4)&=~B(26);break;case 2:R(0,0x28c)&=~B(23);break;case 3:R(0,0x2a4)&=~B(15);break;case 4:R(0,0x590)|=B(30);break;case 5:R(1,0x20)=1;break;case 6:R(0,0x50)=0;break;case 7:R(0,0x28)=0x20005555;break;}assert(tg_dock_clock_start(&s,&io,0)!=TG_DOCK_CLOCK_OK&&!m.writes&&!s.owned);}
 init(false);m.pll_stuck=true;assert(tg_dock_clock_start(&s,&io,2)==TG_DOCK_CLOCK_TIMEOUT&&s.owned);m.pll_stuck=false;assert(tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_OK);restored();
 init(false);m.pg_stuck=true;assert(tg_dock_clock_start(&s,&io,2)==TG_DOCK_CLOCK_TIMEOUT&&s.owned);assert(tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_TIMEOUT&&s.owned);m.pg_stuck=false;R(1,0x30)&=~B(8);R(1,0x38)|=B(19);assert(tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_OK);restored();
 init(false);assert(tg_dock_clock_start(&s,&io,3)==TG_DOCK_CLOCK_OK);m.dpd_stuck=true;assert(!tg_dock_clock_pad(&s,true)&&s.owned);m.dpd_stuck=false;assert(tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_OK);restored();
 init(false);assert(tg_dock_clock_start(&s,&io,0)==TG_DOCK_CLOCK_OK);m.flush_stuck=true;m.cancel=true;assert(tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_TIMEOUT&&s.owned);m.flush_stuck=false;assert(tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_OK);restored();
 /* Once the short SLCG workaround retired, other engine votes are preserved. */
 init(false);assert(tg_dock_clock_start(&s,&io,0)==TG_DOCK_CLOCK_OK);R(0,0x18)|=B(12);R(0,0x280)|=B(7);m.old[0][0x18/4]|=B(12);m.old[0][0x280/4]|=B(7);assert(tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_OK);restored();
 for(unsigned board=0;board<4;++board)if(board!=1){
  init(false);assert(exercise(board));unsigned count=m.ops;
  for(unsigned effect=0;effect<2;++effect)for(unsigned fail=1;fail<=count;++fail){
   init(false);m.fail=fail;m.effect=effect;assert(!exercise(board));m.fail=0;
   if(s.owned){assert(tg_dock_clock_stop(&s)==TG_DOCK_CLOCK_OK);restored();}else assert(!m.writes);++cases;
  }
 }
 printf("DP clocks: source T210/B01 PLLs, DISB-only power, shared DSI intact, DPD timing/readback, stop/timeout/retry, SLCG vote preservation and %u before/after I/O fault controls PASS (model)\n",cases);
 return 0;
}
