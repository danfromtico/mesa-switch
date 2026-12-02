/* Actual link core + actual AUX transport with a DPCD/MMIO peer model. */
#define TEST_DPAUX_MODEL_ONLY 1
#include "test_dpaux.c"
#include "../platform/t210_dp_link.h"
static struct tg_dp_link link;
static unsigned sor_calls,fail_sor,source_rate,source_lanes,source_pattern,drive_calls,configs;
static struct tg_dp_drive last_drive[4];
static bool configure(void *ctx,unsigned rate,unsigned lanes,bool enhanced,bool spread)
{assert(ctx==&m&&(rate==6||rate==10||rate==20)&&(lanes==1||lanes==2||lanes==4));assert(enhanced&&!spread);source_rate=rate;source_lanes=lanes;++configs;return ++sor_calls!=fail_sor;}
static bool set_pattern(void *ctx,unsigned p,unsigned lanes)
{assert(ctx==&m&&p<=3&&lanes==source_lanes);source_pattern=p;return ++sor_calls!=fail_sor;}
static bool set_drive(void *ctx,const struct tg_dp_drive *d,unsigned lanes)
{assert(ctx==&m&&lanes==source_lanes);memcpy(last_drive,d,lanes*sizeof(*d));++drive_calls;return ++sor_calls!=fail_sor;}
static const struct tg_dp_link_io source_io={&m,configure,set_pattern,set_drive,now,delay,cancelled};
static void init_link(unsigned board,unsigned max_lanes,unsigned rate)
{
 reset();if(board==TG_DP_ICOSA)open_aux();else assert(tg_dpaux_open(&a,&io,true)==TG_AUX_OK);memset(&link,0,sizeof(link));
 memset(m.dpcd,0,16);memset(m.dpcd+0x202,0,16);m.dpcd[0]=0x12;m.dpcd[1]=(uint8_t)rate;m.dpcd[2]=(uint8_t)(0xc0|max_lanes);m.dpcd[0x600]=0xa2;
 sor_calls=fail_sor=source_rate=source_lanes=source_pattern=drive_calls=configs=0;
}
static enum tg_dp_link_result step(void){m.time=link.due;return tg_dp_link_step(&link);}
static void lane_status(unsigned lanes,unsigned bits,bool align)
{
 m.dpcd[0x202]=m.dpcd[0x203]=0;
 for(unsigned i=0;i<lanes;++i)m.dpcd[0x202+i/2]|=(uint8_t)(bits<<(4*(i%2)));
 m.dpcd[0x204]=(uint8_t)align;
}
static void stop_link(void)
{assert(tg_dp_link_stop(&link)==TG_DP_OK&&!link.owned&&!link.trained);assert(source_pattern==0&&m.dpcd[0x102]==0&&m.dpcd[0x600]==0xa2);close_aux();}
int main(void)
{
 struct tg_dp_drive cfg;unsigned controls=0;
 for(unsigned b=0;b<4;++b)if(b!=1)for(unsigned pc=0;pc<4;++pc)for(unsigned vs=0;vs<4;++vs)for(unsigned pe=0;pe<4;++pe){
  assert(tg_dp_drive_config(b,vs,pe,pc,&cfg)==(vs+pe<=3));++controls;
 }
 assert(!tg_dp_drive_config(1,0,0,0,&cfg));assert(!tg_dp_drive_config(3,4,0,0,&cfg));
 assert(tg_dp_drive_config(0,3,0,0,&cfg)&&cfg.current==0x3c);
 assert(tg_dp_drive_config(2,3,0,0,&cfg)&&cfg.current==0x3c);
 assert(tg_dp_drive_config(3,3,0,0,&cfg)&&cfg.current==0x39);
 assert(tg_dp_drive_config(3,3,0,2,&cfg)&&cfg.current==0x35);
 for(unsigned b=0;b<4;++b)if(b!=1){
  unsigned lanes=b==3?4:2;init_link(b,4,20);assert(tg_dp_link_begin(&link,&a,&source_io,b,lanes,74250)==TG_DP_WAIT);
  assert(source_lanes==lanes&&source_rate==20&&source_pattern==1&&m.dpcd[0x600]==0xa1);
  unsigned old=m.ops;assert(tg_dp_link_step(&link)==TG_DP_WAIT&&m.ops==old);
  lane_status(lanes,1,false);assert(step()==TG_DP_WAIT&&source_pattern==3&&link.phase==TG_DP_EQUALIZATION);
  lane_status(lanes,7,true);assert(step()==TG_DP_OK&&link.trained&&source_pattern==0&&m.dpcd[0x102]==0);
  lane_status(lanes,0,false);assert(tg_dp_link_step(&link)==TG_DP_TRAINING_FAILED&&!link.trained&&link.owned);stop_link();
 }
 init_link(3,4,20);assert(tg_dp_link_begin(&link,&a,&source_io,3,4,74250)==TG_DP_WAIT);
 m.dpcd[0x206]=0x21;m.dpcd[0x207]=0x84;m.dpcd[0x20c]=0xe4;assert(step()==TG_DP_WAIT);
 assert(m.dpcd[0x10f]==0x10&&m.dpcd[0x110]==0x72&&drive_calls==2);
 assert(last_drive[0].current==0x1e&&last_drive[1].current==0x25);stop_link();
 init_link(2,2,20);assert(tg_dp_link_begin(&link,&a,&source_io,2,2,74250)==TG_DP_WAIT);
 m.dpcd[0x206]=0xff;assert(step()==TG_DP_BAD_PEER&&drive_calls==1&&link.owned);stop_link();
 init_link(2,2,20);assert(tg_dp_link_begin(&link,&a,&source_io,2,2,74250)==TG_DP_WAIT);
 enum tg_dp_link_result r=TG_DP_WAIT;unsigned tries=0;while(r==TG_DP_WAIT&&tries++<20)r=step();
 assert(r==TG_DP_TRAINING_FAILED&&configs==3&&tries==15&&!link.trained);stop_link();
 init_link(3,4,6);assert(tg_dp_link_begin(&link,&a,&source_io,3,4,74250)==TG_DP_WAIT);lane_status(2,1,false);
 for(unsigned n=0;n<5;++n)assert(step()==TG_DP_WAIT);assert(link.lanes==2&&configs==2);
 lane_status(2,1,false);assert(step()==TG_DP_WAIT);lane_status(2,7,true);assert(step()==TG_DP_OK);stop_link();
 init_link(2,2,20);m.dpcd[2]=0x82;assert(tg_dp_link_begin(&link,&a,&source_io,2,2,74250)==TG_DP_WAIT);
 lane_status(2,1,false);assert(step()==TG_DP_WAIT&&source_pattern==2);lane_status(2,7,true);assert(step()==TG_DP_OK);stop_link();
 init_link(2,2,20);unsigned old=m.ops;assert(tg_dp_link_begin(&link,&a,&source_io,1,2,74250)==TG_DP_INVALID&&m.ops==old);
 m.dpcd[2]=3;assert(tg_dp_link_begin(&link,&a,&source_io,2,2,74250)==TG_DP_BAD_PEER&&!link.owned&&!sor_calls);assert(tg_dpaux_close(&a)==TG_AUX_OK);
 init_link(2,1,6);assert(tg_dp_link_begin(&link,&a,&source_io,2,1,148500)==TG_DP_BANDWIDTH&&!link.owned&&!sor_calls);assert(tg_dpaux_close(&a)==TG_AUX_OK);
 init_link(2,2,20);assert(tg_dp_link_begin(&link,&a,&source_io,2,2,74250)==TG_DP_WAIT);m.cancel=1;
 assert(step()==TG_DP_CANCELLED&&link.owned);stop_link();assert(m.cancel==1);
 init_link(2,2,20);assert(tg_dp_link_begin(&link,&a,&source_io,2,2,74250)==TG_DP_WAIT);m.busy=1;
 assert(step()==TG_DP_AUX_ERROR&&link.owned&&a.pending);assert(tg_dp_link_stop(&link)==TG_DP_AUX_ERROR&&link.owned);
 m.busy=0;stop_link();
 init_link(2,2,20);assert(tg_dp_link_begin(&link,&a,&source_io,2,2,74250)==TG_DP_WAIT);m.time=link.deadline;
 assert(tg_dp_link_step(&link)==TG_DP_TIMEOUT&&link.owned);stop_link();
 for(unsigned f=1;f<=5;++f){
  init_link(2,2,20);fail_sor=f;r=tg_dp_link_begin(&link,&a,&source_io,2,2,74250);
  if(r==TG_DP_WAIT){lane_status(2,1,false);r=step();}
  if(r==TG_DP_WAIT){lane_status(2,7,true);r=step();}
  assert(r==TG_DP_IO_ERROR&&link.owned&&!link.trained);fail_sor=0;stop_link();
 }
 printf("DP link: %u board drive controls, actual AUX/DPCD handshake, CR/EQ/full status, rate/lane fallback, per-lane PC2, malformed sink, bounded retries and cancel/retirement PASS (model)\n",controls);
 return 0;
}
