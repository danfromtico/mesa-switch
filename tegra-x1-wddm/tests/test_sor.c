/* SOR1 production register backend, not a physical display test. */
#include "../platform/t210_sor.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
struct model {uint32_t regs[128],before[128];uint64_t time;unsigned ops,fail_at,effect,writes,threshold,sequence_stuck;bool pad,spread,cancel,macro;};
static struct model m;static struct tg_sor sor;
static bool rd(void *c,uint32_t r,uint32_t *v){
 assert(c==&m&&r<128);if(++m.ops==m.fail_at)return false;
 if(r==0x21&&!m.sequence_stuck)m.regs[r]&=~((1u<<31)|(1u<<28));
 *v=m.regs[r];
 if(r==0x18){
  *v&=~(1u<<15);
  if(!(m.regs[0x5c]&(1u<<23))){
   assert(m.pad&&!(m.regs[0x19]&(1u<<22))&&(m.regs[0x18]&(1u<<8))&&((m.regs[0x13]>>2)&31));
   if(((m.regs[r]>>9)&15)>=m.threshold)*v|=1u<<15;
  }
 }return true;
}
static bool wr(void *c,uint32_t r,uint32_t v){
 assert(c==&m&&r<128);bool fail=++m.ops==m.fail_at;++m.writes;
 if(!fail||m.effect){if(r==0x18)v&=~(1u<<15);m.regs[r]=v;}return !fail;
}
static bool pad(void *c,bool on){assert(c==&m);bool fail=++m.ops==m.fail_at;if(!fail||m.effect)m.pad=on;return !fail;}
static bool spread(void *c,bool on){assert(c==&m&&!(m.regs[0x4c]&1));bool fail=++m.ops==m.fail_at;if(!fail||m.effect)m.spread=on;return !fail;}
static bool clock_mux(void *c,bool on){assert(c==&m&&!(m.regs[0x4c]&1));if(on)assert(m.pad&&!(m.regs[0x17]&5));bool fail=++m.ops==m.fail_at;if(!fail||m.effect)m.macro=on;return !fail;}
static uint64_t now(void*c){assert(c==&m);return m.time;}
static void delay(void*c,uint32_t us){assert(c==&m&&us);m.time+=us;}
static bool cancelled(void*c){assert(c==&m);return m.cancel;}
static const struct tg_sor_io io={&m,rd,wr,pad,spread,clock_mux,now,delay,cancelled};
static void init(unsigned threshold){
 memset(&m,0,sizeof(m));memset(&sor,0,sizeof(sor));m.threshold=threshold;
 for(unsigned i=0;i<128;++i)m.regs[i]=0xa0000000|(i<<16);
 m.regs[0x13]=0;m.regs[0x16]=m.regs[0x21]=0;m.regs[0x17]|=5;m.regs[0x18]&=~(1u<<15);
 m.regs[0x4c]=0;m.regs[0x5c]=(1u<<23);memcpy(m.before,m.regs,sizeof(m.regs));
}
static void restored(unsigned b){
 const unsigned list[]={0x13,0x17,0x18,0x19,0x1a,0x1c,0x4a,0x4b,0x4c,0x4e,0x52,0x56,0x5c,0x60,0x6d,0x58,0x72,0x73};
 for(unsigned i=0;i<(b==0?16:18);++i)assert(m.regs[list[i]]==m.before[list[i]]);
 assert(!sor.owned&&!sor.ready&&!m.pad&&!m.macro);
}
int main(void){
 struct tg_dp_drive levels[4];unsigned controls=0;
 for(unsigned b=0;b<4;++b)if(b!=1)for(unsigned threshold=0;threshold<=16;++threshold){
  init(threshold);unsigned n=b==3?4:2;assert(tg_sor_open(&sor,&io,b)==TG_SOR_OK&&!m.writes);
  assert(tg_sor_configure(&sor,20,n,true,true));assert(sor.powered&&m.pad&&m.spread&&sor.lanes==n);
  assert((m.regs[0x60]&7)==5&&(m.regs[0x58]&(1u<<28)));
  assert(((m.regs[0x18]>>9)&15)==(threshold?threshold-1:0));
  assert((m.regs[0x4a]&0x1ffff)==((2u<<2)|(1u<<5)|(3u<<11)|(4u<<14)));
  assert((m.regs[0x5c]&15)==(n==4?15:3));assert((m.regs[0x4c]&0x1f0000)==((1u<<n)-1)<<16);
  assert(tg_sor_pattern(&sor,1,n)&&m.regs[0x6d]==(n==4?0x41414141:0x4141));
  for(unsigned i=0;i<n;++i)assert(tg_dp_drive_config(b,i%4,0,0,&levels[i]));
  assert(tg_sor_drive(&sor,levels,n));assert((m.regs[0x4e]&255)==levels[0].current&&((m.regs[0x4e]>>8)&255)==levels[1].current);
  if(n==4)assert(((m.regs[0x4e]>>16)&255)==levels[2].current&&(m.regs[0x4e]>>24)==levels[3].current);
  assert(tg_sor_configure(&sor,6,2,true,true)&&sor.lanes==2); /* stop lanes before rate fallback */
  m.regs[0x16]=1u<<10;unsigned old=m.writes;assert(tg_sor_close(&sor)==TG_SOR_BUSY&&sor.owned&&m.writes==old);
  m.regs[0x16]=0;m.cancel=true;assert(tg_sor_close(&sor)==TG_SOR_OK);restored(b);
 }
 init(7);assert(tg_sor_open(&sor,&io,1)==TG_SOR_INVALID&&!m.ops);
 for(unsigned which=0;which<4;++which){init(7);if(which==0)m.regs[0x16]=1u<<10;if(which==1)m.regs[0x4c]=1;if(which==2)m.regs[0x5c]|=1;if(which==3)m.regs[0x17]&=~1u;assert(tg_sor_open(&sor,&io,2)==TG_SOR_BUSY&&!sor.owned&&!m.writes);}
 init(7);assert(tg_sor_open(&sor,&io,2)==TG_SOR_OK);assert(!tg_sor_configure(&sor,20,4,true,false)&&!m.writes);assert(tg_sor_close(&sor)==TG_SOR_OK&&!m.writes);
 init(7);assert(tg_sor_open(&sor,&io,2)==TG_SOR_OK);m.sequence_stuck=1;
 assert(!tg_sor_configure(&sor,20,2,true,false)&&sor.error==TG_SOR_TIMEOUT&&sor.owned&&sor.lanes_dirty);
 assert(tg_sor_close(&sor)==TG_SOR_TIMEOUT&&sor.owned);m.sequence_stuck=0;assert(tg_sor_close(&sor)==TG_SOR_OK);restored(2);
 init(7);assert(tg_sor_open(&sor,&io,3)==TG_SOR_OK);assert(tg_sor_configure(&sor,20,4,true,false));assert(tg_sor_close(&sor)==TG_SOR_OK);unsigned total=m.ops;
 for(unsigned e=0;e<2;++e)for(unsigned f=1;f<=total;++f){
  init(7);m.fail_at=f;m.effect=e;enum tg_sor_result r=tg_sor_open(&sor,&io,3);
  if(r==TG_SOR_OK&&!tg_sor_configure(&sor,20,4,true,false))r=sor.error;
  if(r==TG_SOR_OK)r=tg_sor_close(&sor);
  assert(r!=TG_SOR_OK);m.fail_at=0;
  if(sor.owned){assert(tg_sor_close(&sor)==TG_SOR_OK);restored(3);}else assert(!m.writes);
  ++controls;
 }
 printf("SOR1: real PROD values/term comparator, 51 board/calibration cases, physical lane mapping, pattern/drive, fallback, live-owner rejection, sequencer timeout and %u partial I/O faults PASS (model)\n",controls);
 return 0;
}
