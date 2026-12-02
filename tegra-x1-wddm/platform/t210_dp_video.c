/* SPDX-License-Identifier: GPL-2.0-only
 * Register/timing/attach protocol: NVIDIA 76e6d489 dc/{sor,mode,dp}.c.
 * Linear Window A fetch: Hekate 8e1392df bdk/display/di.inl.
 * TU uses the source-described count + 1/fraction form, selecting an exact
 * representation for the small CEA mode set (no lossy training approximation).
 */
#include "t210_dp_video.h"
#include "t214_dc.h"
#include <string.h>
#define B(n) (1u<<(n))
#define PACK(h,v) ((uint32_t)(h)|((uint32_t)(v)<<16))
/* Word offsets, NVIDIA sor_regs.h at 76e6d489. SUPER_STATE and normal
 * STATE have separate assembly registers and update strobes. */
enum { SOR_SUPER_STATE0=1, SOR_SUPER_STATE1=2, SOR_STATE0=3, SOR_STATE1=4 };
static const struct tg_dp_mode modes[]={
    {TG_DP_720P60,4,1280,720,74250,40,220,110,5,20,5},
    {TG_DP_1080P60,16,1920,1080,148500,44,148,88,5,36,4}
};
const struct tg_dp_mode *tg_dp_mode(unsigned id)
{for(unsigned i=0;i<2;++i)if(modes[i].id==id)return &modes[i];return 0;}
static unsigned dtd_mode(const uint8_t *d)
{
    unsigned khz=(d[0]|(d[1]<<8))*10u;if(!khz||(d[17]&0x80)||(d[17]&0x1e)!=0x1e)return 0;
    unsigned w=d[2]|((d[4]&0xf0)<<4),hb=d[3]|((d[4]&15)<<8);
    unsigned h=d[5]|((d[7]&0xf0)<<4),vb=d[6]|((d[7]&15)<<8);
    unsigned hf=d[8]|((d[11]&0xc0)<<2),hs=d[9]|((d[11]&0x30)<<4);
    unsigned vf=(d[10]>>4)|((d[11]&12)<<2),vs=(d[10]&15)|((d[11]&3)<<4);
    for(unsigned i=0;i<2;++i){const struct tg_dp_mode *m=&modes[i];
        if(khz==m->pixel_khz&&w==m->width&&h==m->height&&hb==m->h_sync+m->h_back+m->h_front&&
           vb==m->v_sync+m->v_back+m->v_front&&hf==m->h_front&&hs==m->h_sync&&vf==m->v_front&&vs==m->v_sync)return m->id;}
    return 0;
}
unsigned tg_dp_edid_modes(const uint8_t *e,size_t size)
{
    static const uint8_t header[]={0,255,255,255,255,255,255,0};
    if(!e||size<128||size%128||memcmp(e,header,8)||e[18]!=1||size/128!=(size_t)e[126]+1)return 0;
    for(size_t block=0;block<size;block+=128){unsigned sum=0;for(unsigned i=0;i<128;++i)sum+=e[block+i];if(sum&255)return 0;}
    unsigned mask=0;for(unsigned p=54;p+18<=126;p+=18)mask|=dtd_mode(e+p);
    for(size_t block=128;block<size;block+=128){const uint8_t *x=e+block;if(x[0]!=2)continue;
        unsigned end=x[2];if(!end)continue;if(end<4||end>127)return 0;
        for(unsigned p=4;p<end;){unsigned tag=x[p]>>5,len=x[p]&31;++p;if(len>end-p)return 0;
            if(tag==2)for(unsigned j=0;j<len;++j){unsigned vic=x[p+j]&127;if(vic==4)mask|=TG_DP_720P60;if(vic==16)mask|=TG_DP_1080P60;}p+=len;}
        for(unsigned p=end;p+18<=127;p+=18)mask|=dtd_mode(x+p);
    }return mask;
}
bool tg_dp_tu_config(const struct tg_dp_mode *m,unsigned rate,unsigned lanes,bool enhanced,struct tg_dp_tu *out)
{
    if(!m||!out||(m!=&modes[0]&&m!=&modes[1])||(rate!=6&&rate!=10&&rate!=20)||(lanes!=1&&lanes!=2&&lanes!=4))return false;
    uint64_t link=(uint64_t)rate*27000,den=link*lanes,num=(uint64_t)m->pixel_khz*3;
    if(num>=den)return false;
    struct tg_dp_tu cfg={0};
    for(unsigned tu=64;tu>=32;--tu){uint64_t total=num*tu,rem=total%den;unsigned count=(unsigned)(total/den),frac;
        if(!rem){if(!count)continue;--count;frac=1;}
        else {if(den%rem)continue;frac=(unsigned)(den/rem);if(frac>15)continue;}
        /* Exact chosen TU has zero accumulated-error contribution. */
        unsigned watermark=(unsigned)((num*tu*(den-num))/(den*den))+5;
        if(watermark>30||watermark>m->width*3/lanes)continue;
        cfg.size=tu;cfg.count=count;cfg.fraction=frac;cfg.watermark=watermark;break;
    }
    if(!cfg.size)return false;
    int h=(int)(((uint64_t)(m->h_sync+m->h_back+m->h_front-7)*link)/m->pixel_khz)-3*(int)enhanced-12/(int)lanes;
    int v=(int)(((uint64_t)(m->width-25)*link)/m->pixel_khz)-36/(int)lanes-4;
    cfg.hblank=h>0?(unsigned)h:0;cfg.vblank=v>0?(unsigned)v:0;*out=cfg;return true;
}
static bool rd(struct tg_dp_video *v,bool sor,uint32_t r,uint32_t *x)
{if(v->io.read32(v->io.context,sor,r,x))return true;v->error=TG_DP_VIDEO_IO;return false;}
static bool wr(struct tg_dp_video *v,bool sor,uint32_t r,uint32_t x)
{if(v->io.write32(v->io.context,sor,r,x))return true;v->error=TG_DP_VIDEO_IO;return false;}
static bool update(struct tg_dp_video *v,bool sor,uint32_t r,uint32_t mask,uint32_t value)
{uint32_t x;return rd(v,sor,r,&x)&&wr(v,sor,r,(x&~mask)|(value&mask));}
static bool poll(struct tg_dp_video *v,bool sor,uint32_t r,uint32_t mask,uint32_t value,bool stop)
{
    uint64_t start=v->io.now_us(v->io.context);
    do{uint32_t x;if(!rd(v,sor,r,&x))return false;if((x&mask)==value)return true;
        if(!stop&&v->io.cancelled&&v->io.cancelled(v->io.context)){v->error=TG_DP_VIDEO_CANCELLED;return false;}
        v->io.delay_us(v->io.context,100);
    }while(v->io.now_us(v->io.context)-start<50000);
    v->error=TG_DP_VIDEO_TIMEOUT;return false;
}
static bool super(struct tg_dp_video *v,unsigned state)
{return wr(v,true,SOR_SUPER_STATE1,state)&&wr(v,true,SOR_SUPER_STATE0,0)&&
    wr(v,true,SOR_SUPER_STATE0,1)&&wr(v,true,SOR_SUPER_STATE0,0);}
static bool sor_update(struct tg_dp_video *v)
{return wr(v,true,SOR_STATE0,0)&&wr(v,true,SOR_STATE0,1)&&wr(v,true,SOR_STATE0,0);}
static bool activate(struct tg_dp_video *v,unsigned group)
{return wr(v,false,0x41,group<<8)&&wr(v,false,0x41,group);}
enum tg_dp_video_result tg_dp_video_start(struct tg_dp_video *v,const struct tg_dp_video_io *io,
    unsigned mode,unsigned rate,unsigned lanes,bool enhanced)
{
    const struct tg_dp_mode *m=tg_dp_mode(mode);struct tg_dp_tu tu;
    if(!v||!io||!io->read32||!io->write32||!io->now_us||!io->delay_us||!tg_dp_tu_config(m,rate,lanes,enhanced,&tu))return TG_DP_VIDEO_INVALID;
    if(v->owned)return TG_DP_VIDEO_BUSY;v->io=*io;v->mode=m;v->error=TG_DP_VIDEO_OK;
    uint32_t test,cmd,mask,enable;
    if(!rd(v,true,0x16,&test)||!rd(v,false,0x32,&cmd)||!rd(v,false,0x38,&mask)||!rd(v,false,0x39,&enable))return v->error;
    if((test&B(10))||(cmd&0x60)||(mask&enable))return TG_DP_VIDEO_BUSY;
    v->owned=true;
    /* Direct active writes while DCB is stopped. The first flip populates
     * the complete Window A assembly bank; general mode stays untouched. */
    if(!wr(v,false,0x40,5)||!wr(v,false,0x38,0)||!wr(v,false,0x39,0)||
       !wr(v,false,0xb80,0)||!wr(v,false,0xc80,0)||!wr(v,false,0xd80,0)||
       !wr(v,false,0x43,0)||!wr(v,false,0x36,0x50155)||!wr(v,false,0x480,0)||
       !wr(v,false,0x403,0)||!wr(v,false,0x404,0)||!wr(v,false,0x430,8)||
       !wr(v,false,0x42f,0)||!wr(v,false,0x432,1)||!wr(v,false,0x4e5,0)||
       !wr(v,false,0x4e4,0)||!wr(v,false,0x405,1)||!wr(v,false,0x406,PACK(0,1))||
       !wr(v,false,0x407,PACK(m->h_sync,m->v_sync))||!wr(v,false,0x408,PACK(m->h_back,m->v_back-1))||
       !wr(v,false,0x40a,PACK(m->h_front,m->v_front+1))||!wr(v,false,0x409,PACK(m->width,m->height))||
       !wr(v,false,0x42e,1188000/m->pixel_khz-2))return v->error;
    if(!update(v,true,0x4c,127u<<2,tu.size<<2)||
       !wr(v,true,0x58,B(31)|B(28)|B(26)|(tu.fraction<<16)|(tu.count<<8)|tu.watermark)||
       !wr(v,true,0x63,tu.hblank)||!wr(v,true,0x64,tu.vblank)||
       !wr(v,true,SOR_STATE1,(5u<<17)|(8u<<8)|B(6)|2)||!wr(v,true,6,0)||
       !wr(v,true,8,PACK(m->width+m->h_sync+m->h_back+m->h_front,m->height+m->v_sync+m->v_back+m->v_front))||
       !wr(v,true,10,PACK(m->h_sync-1,m->v_sync-1))||
       !wr(v,true,12,PACK(m->h_sync-1+m->h_back,m->v_sync-1+m->v_back))||
       !wr(v,true,14,PACK(m->h_sync-1+m->h_back+m->width,m->v_sync-1+m->v_back+m->height))||
       !wr(v,true,16,1)||!update(v,true,0x1b,0x0f010000,2u<<24)||
       !sor_update(v))return v->error;
    if(!super(v,8)||!poll(v,true,0x16,B(10),B(10),false)||!super(v,12)||
       !wr(v,false,0x32,0x20)||!wr(v,false,0x402,B(26))||!super(v,14)||
       !poll(v,true,0x16,3u<<8,2u<<8,false)||!wr(v,false,0x40,0))return v->error;
    v->ready=true;return TG_DP_VIDEO_OK;
}
static enum tg_dp_video_result queue(struct tg_dp_video *v,uint64_t address,unsigned pitch,bool visible,bool restore)
{
    if(!v||!v->ready||!v->mode||pitch<v->mode->width*4||pitch>65535||pitch%4||
       (address&4095)||address<0x80000000ull||address>0x100000000ull-(uint64_t)pitch*v->mode->height)return TG_DP_VIDEO_INVALID;
    uint32_t pending;if(!rd(v,false,0x41,&pending))return v->error;
    if(!restore&&(pending&2))return TG_DP_VIDEO_BUSY;
    const struct tg_dp_mode *m=v->mode;
    if(!wr(v,false,0x40,0)||!wr(v,false,0xb80,visible?B(30):0)||!wr(v,false,0xb81,0)||
       !wr(v,false,0xb82,0)||!wr(v,false,0xb83,12)||!wr(v,false,0xb84,0)||
       !wr(v,false,0xb85,PACK(m->width,m->height))||!wr(v,false,0xb86,PACK(m->width*4,m->height))||
       !wr(v,false,0xb87,0)||!wr(v,false,0xb88,0)||!wr(v,false,0xb89,0x10001000)||
       !wr(v,false,0xb8a,pitch)||!wr(v,false,0xb8b,0)||!wr(v,false,0xb96,0x010000ff)||
       !wr(v,false,0xbc0,(uint32_t)address)||!wr(v,false,0xbcd,0)||!wr(v,false,0xbc6,0)||
       !wr(v,false,0xbc8,0)||!wr(v,false,0xbcb,0)||!activate(v,2))return v->error;
    return TG_DP_VIDEO_OK;
}
enum tg_dp_video_result tg_dp_video_queue(struct tg_dp_video *v,uint64_t address,unsigned pitch,bool visible)
{return queue(v,address,pitch,visible,false);}
enum tg_dp_video_result tg_dp_video_restore(struct tg_dp_video *v,uint64_t address,unsigned pitch,bool visible)
{return queue(v,address,pitch,visible,true);}
bool tg_dp_video_latched(struct tg_dp_video *v,uint64_t *address,unsigned *pitch,bool *visible)
{
    if(!v||!v->ready||!address||!pitch||!visible)return false;
    uint32_t pending,lo,hi,opt,stride,size,color,hoff,voff,kind,dda;
    if(!rd(v,false,0x41,&pending)||pending&2||!wr(v,false,0x40,1))return false;
    bool ok=rd(v,false,0xbc0,&lo)&&rd(v,false,0xbcd,&hi)&&rd(v,false,0xb80,&opt)&&rd(v,false,0xb8a,&stride)&&
        rd(v,false,0xb85,&size)&&rd(v,false,0xb83,&color)&&rd(v,false,0xbc6,&hoff)&&rd(v,false,0xbc8,&voff)&&
        rd(v,false,0xbcb,&kind)&&rd(v,false,0xb89,&dda);
    bool restored=wr(v,false,0x40,0);if(!ok||!restored)return false;
    if((opt&~B(30))||color!=12||hoff||voff||kind||dda!=0x10001000||
       size!=PACK(v->mode->width,v->mode->height))return false;
    *address=((uint64_t)hi<<32)|lo;*pitch=stride&65535;*visible=!!(opt&B(30));return true;
}
bool tg_dp_video_vblank(struct tg_dp_video *v,bool on)
{
    if(!v||!v->owned||(on&&!v->ready))return false;
    /* An interrupted enable may already have armed the level IRQ. Keep the
     * handler admissible until a complete disable/ack proves it is retired. */
    if(on)v->irq=true;
    if(on&&!wr(v,false,0x37,B(2)))return false;
    if(!wr(v,false,0x38,on?B(2):0)||!wr(v,false,0x39,on?B(2):0))return false;
    if(!on&&!wr(v,false,0x37,B(2)))return false;v->irq=on;return true;
}
bool tg_dp_video_ack_vblank(struct tg_dp_video *v)
{uint32_t status;return v&&v->owned&&v->irq&&rd(v,false,0x37,&status)&&(status&B(2))&&wr(v,false,0x37,B(2));}
enum tg_dp_video_result tg_dp_video_stop(struct tg_dp_video *v)
{
    if(!v)return TG_DP_VIDEO_INVALID;if(!v->owned)return TG_DP_VIDEO_OK;
    v->ready=false;
    if(!tg_dp_video_vblank(v,false)||!poll(v,false,0x41,2,0,true)||
       !wr(v,false,0x40,5)||!wr(v,false,0xb80,0))return v->error;
    uint32_t test;if(!rd(v,true,0x16,&test))return v->error;
    if(test&B(10)) {
        /* A partially completed attach may precede DC enable. Supply its
         * already configured blank raster so retirement can complete. */
        if(!wr(v,false,0x32,0x20)||!wr(v,false,0x402,B(26))||
           !super(v,10)||!poll(v,true,0x15,B(28),B(28),true)||!super(v,8)||
           !poll(v,true,0x16,3u<<8,0,true))return v->error;
    }
    /* Fixed 60Hz raster remains running during detach; two frames fit the
     * source's 50ms detach timeout. Fetch is off before requesting detach. */
    if(!super(v,0)||!poll(v,true,0x16,B(10),0,true)||!wr(v,true,SOR_STATE1,0)||
       !sor_update(v)||
       !wr(v,false,0x402,0)||!wr(v,false,0x32,0)||!poll(v,false,0x32,0x60,0,true)||
       !wr(v,false,0x40,0))return v->error;
    v->ready=v->owned=false;v->error=TG_DP_VIDEO_OK;return TG_DP_VIDEO_OK;
}
