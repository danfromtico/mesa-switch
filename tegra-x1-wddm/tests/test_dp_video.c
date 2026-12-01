/* Real video core against banked DCB/SOR models; no physical output claim. */
#include "../platform/t210_dp_video.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define B(n) (1u<<(n))
struct model {uint32_t a[0xe00],b[0xe00],armed[0xe00],s[256],access,pending,status,sor_state;unsigned ops,fail,effect,writes,normal_updates;uint64_t time;bool freeze,detach_stuck,cancel;};
static struct model m;static struct tg_dp_video v;
static bool banked(uint32_t r){return r==0x32||r==0x36||r==0x43||r>=0x400;}
static void latch(void){
 if(!m.freeze&&(m.pending&2)&&m.a[0x32]==0x20){for(unsigned r=0xb80;r<0xbe0;++r)m.a[r]=m.armed[r];m.pending&=~2u;m.status|=B(2);}
}
static bool rd(void *c,bool sor,uint32_t r,uint32_t *out){
 assert(c==&m&&r<(sor?256:0xe00));if(++m.ops==m.fail)return false;
 if(sor){*out=m.s[r];return true;}if(r==0x40)*out=m.access;else if(r==0x41)*out=m.pending;
 else if(r==0x37)*out=m.status;else *out=banked(r)&&!(m.access&1)?m.b[r]:m.a[r];return true;
}
static bool wr(void *c,bool sor,uint32_t r,uint32_t value){
 assert(c==&m&&r<(sor?256:0xe00));bool fail=++m.ops==m.fail;++m.writes;if(fail&&!m.effect)return false;
 /* Independent register map: fixed NVIDIA sor_regs.h word 1/2 is the
  * super-state strobe/payload, word 3/4 the normal-state strobe/payload.
  * Attach only sees latched STATE1, never its assembly value. */
 if(sor){assert(r!=0);m.s[r]=value;
  if(r==3&&value==1){m.sor_state=m.s[4];++m.normal_updates;}
  if(r==1&&value==1){unsigned state=m.s[2];
   if((state&8)&&m.sor_state!=((5u<<17)|(8u<<8)|B(6)|2))return !fail;
   if(!m.detach_stuck||state&8)m.s[0x16]=(m.s[0x16]&~(B(10)|(3u<<8)))|((state&8)?B(10):0)|((state&3)<<8);
   m.s[0x15]=(state&4)?0:B(28);
  }return !fail;}
 if(r==0x40)m.access=value;
 else if(r==0x41){if(value&0x200)memcpy(m.armed,m.b,sizeof(m.armed));if(value&2)m.pending|=2;}
 else if(r==0x37)m.status&=~value;
 else if(!banked(r)||m.access&4)m.a[r]=value;else m.b[r]=value;
 return !fail;
}
static uint64_t now(void*c){assert(c==&m);return m.time;}
static void delay(void*c,uint32_t us){assert(c==&m);m.time+=us;latch();}
static bool cancel(void*c){assert(c==&m);return m.cancel;}
static const struct tg_dp_video_io io={&m,rd,wr,now,delay,cancel};
static void init(void){memset(&m,0,sizeof(m));memset(&v,0,sizeof(v));}
static void checksum(uint8_t *b){unsigned sum=0;b[127]=0;for(unsigned i=0;i<127;++i)sum+=b[i];b[127]=(uint8_t)-sum;}
static void make_edid(uint8_t *e){
 memset(e,0,256);memset(e+1,255,6);e[18]=1;e[19]=4;e[20]=128;e[126]=1;
 e[128]=2;e[129]=3;e[130]=7;e[132]=(2<<5)|2;e[133]=0x84;e[134]=16;checksum(e);checksum(e+128);
}
static bool exercise(unsigned mode){
 const struct tg_dp_mode *spec=tg_dp_mode(mode);uint64_t addr=0;unsigned pitch=0;bool visible=false;
 if(tg_dp_video_start(&v,&io,mode,20,2,true)!=TG_DP_VIDEO_OK)return false;
 assert(m.a[0x42e]==(mode==1?14:6));assert(m.a[0x409]==(spec->width|(spec->height<<16)));
 assert(m.a[0x402]==B(26)&&m.a[0x32]==0x20&&m.sor_state==((5u<<17)|(8u<<8)|B(6)|2));
 assert(m.s[4]==m.sor_state&&m.s[3]==0&&m.normal_updates==1&&m.s[2]==14&&m.s[1]==0);
 if(!tg_dp_video_vblank(&v,true)||tg_dp_video_queue(&v,0x90000000,spec->width*4,true)!=TG_DP_VIDEO_OK)return false;
 assert(m.pending&2);latch();
 if(!tg_dp_video_latched(&v,&addr,&pitch,&visible))return false;
 assert(addr==0x90000000&&pitch==spec->width*4&&visible);
 if(!tg_dp_video_ack_vblank(&v))return false;
 return tg_dp_video_stop(&v)==TG_DP_VIDEO_OK;
}
static void retired(void){assert(!v.owned&&!v.ready&&!v.irq&&!m.access&&!(m.s[0x16]&B(10))&&!m.a[0x32]&&!m.a[0x402]&&!m.a[0xb80]&&!m.a[0x38]&&!m.a[0x39]);}
int main(void){
 uint8_t edid[256];make_edid(edid);assert(tg_dp_edid_modes(edid,256)==3);
 edid[133]=5;checksum(edid+128);assert(tg_dp_edid_modes(edid,256)==2);
 edid[134]=4;checksum(edid+128);assert(tg_dp_edid_modes(edid,256)==1);
 edid[200]^=1;assert(!tg_dp_edid_modes(edid,256));make_edid(edid);edid[132]=0x5f;checksum(edid+128);assert(!tg_dp_edid_modes(edid,256));
 make_edid(edid);assert(!tg_dp_edid_modes(edid,128));edid[126]=0;uint8_t *d=edid+54;
 d[0]=2;d[1]=0x3a;d[2]=0x80;d[3]=0x18;d[4]=0x71;d[5]=0x38;d[6]=45;d[7]=0x40;d[8]=88;d[9]=44;d[10]=0x45;d[17]=0x1e;checksum(edid);assert(tg_dp_edid_modes(edid,128)==2);d[17]|=0x80;checksum(edid);assert(!tg_dp_edid_modes(edid,128));
 unsigned rates[]={6,10,20},tu_cases=0,faults=0;
 for(unsigned mode=1;mode<=2;++mode)for(unsigned r=0;r<3;++r)for(unsigned n=1;n<=4;n*=2){struct tg_dp_tu tu;const struct tg_dp_mode *spec=tg_dp_mode(mode);
  uint64_t num=(uint64_t)spec->pixel_khz*3,den=(uint64_t)rates[r]*27000*n;
  bool ok=tg_dp_tu_config(spec,rates[r],n,true,&tu);assert(ok==(num<den));
  if(ok){assert(((uint64_t)tu.count*tu.fraction+1)*den==num*tu.size*tu.fraction);assert(tu.size>=32&&tu.size<=64&&tu.watermark<=30&&tu.fraction&&tu.fraction<=15);++tu_cases;}
 }
 init();m.s[0x16]=B(10);assert(tg_dp_video_start(&v,&io,1,20,2,true)==TG_DP_VIDEO_BUSY&&!v.owned&&!m.writes);
 for(unsigned mode=1;mode<=2;++mode){init();assert(exercise(mode));retired();}
 for(unsigned mode=1;mode<=2;++mode){
  init();assert(tg_dp_video_start(&v,&io,mode,20,2,true)==TG_DP_VIDEO_OK);
  unsigned p=tg_dp_mode(mode)->width*4;uint64_t a;unsigned row;bool shown;
  assert(tg_dp_video_queue(&v,0x90000000,p,true)==TG_DP_VIDEO_OK);latch();
  assert(tg_dp_video_queue(&v,0x92000000,p,true)==TG_DP_VIDEO_OK);
  assert(tg_dp_video_queue(&v,0x90000000,p,true)==TG_DP_VIDEO_BUSY);
  assert(tg_dp_video_restore(&v,0x90000000,p,true)==TG_DP_VIDEO_OK);
  assert(!tg_dp_video_latched(&v,&a,&row,&shown));latch();
  assert(tg_dp_video_latched(&v,&a,&row,&shown)&&a==0x90000000&&shown);
  assert(tg_dp_video_restore(&v,0x92000000,p,false)==TG_DP_VIDEO_OK);latch();
  assert(tg_dp_video_latched(&v,&a,&row,&shown)&&!shown);
  assert(tg_dp_video_stop(&v)==TG_DP_VIDEO_OK);retired();
 }
 init();assert(tg_dp_video_start(&v,&io,1,20,2,true)==TG_DP_VIDEO_OK);
 assert(tg_dp_video_queue(&v,0x90000000,5120,true)==TG_DP_VIDEO_OK);
 uint64_t addr;unsigned pitch;bool visible;assert(!tg_dp_video_latched(&v,&addr,&pitch,&visible));
 m.freeze=true;assert(tg_dp_video_stop(&v)==TG_DP_VIDEO_TIMEOUT&&v.owned&&!v.ready);m.freeze=false;latch();assert(tg_dp_video_stop(&v)==TG_DP_VIDEO_OK);retired();
 init();assert(tg_dp_video_start(&v,&io,2,20,2,true)==TG_DP_VIDEO_OK);m.detach_stuck=true;m.cancel=true;assert(tg_dp_video_stop(&v)==TG_DP_VIDEO_TIMEOUT&&v.owned);m.detach_stuck=false;assert(tg_dp_video_stop(&v)==TG_DP_VIDEO_OK);retired();
 init();assert(exercise(2));unsigned count=m.ops;
 for(unsigned off=0;off<2;++off)for(unsigned effect=0;effect<2;++effect)for(unsigned fail=1;fail<=3;++fail) {
  init();assert(tg_dp_video_start(&v,&io,1,20,2,true)==TG_DP_VIDEO_OK);
  if(off)assert(tg_dp_video_vblank(&v,true));
  m.ops=0;m.fail=fail;m.effect=effect;
  assert(!tg_dp_video_vblank(&v,!off)&&v.irq&&v.owned);
  m.fail=0;m.status|=B(2);assert(tg_dp_video_ack_vblank(&v));
  assert(tg_dp_video_vblank(&v,false)&&!v.irq);
  assert(tg_dp_video_stop(&v)==TG_DP_VIDEO_OK);retired();
 }
 for(unsigned effect=0;effect<2;++effect)for(unsigned fail=1;fail<=count;++fail){
  init();m.fail=fail;m.effect=effect;assert(!exercise(2));m.fail=0;
  if(v.owned){assert(tg_dp_video_stop(&v)==TG_DP_VIDEO_OK);retired();}else assert(!m.writes);++faults;
 }
 printf("DP video: EDID/CTA/DTD validation, %u exact TU combinations, real active/assembly banks, flip/IRQ, 12 partial IRQ controls, detach/timeout retirement and %u before/after I/O faults PASS (model)\n",tu_cases,faults);
 return 0;
}
