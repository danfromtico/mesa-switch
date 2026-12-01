/* SPDX-License-Identifier: GPL-2.0-only
 * SOR pad sequencing/calibration from NVIDIA/CTCaer sor.c, companion
 * 76e6d48970b451c242c20f298b8d63027836bb0b. SoC PROD tuples from
 * l4t-hardware-soc-t210 3125ad611fe2bb8ad635db9e6b239d96d32652cb.
 * Table offsets below are word indices. Runtime TERM_COMPOUT is sampled;
 * a measured calibration value is not replaced by a guessed board constant.
 */
#include "t210_sor.h"
#include <string.h>

#define S_CLK 0x13u
#define S_TEST 0x16u
#define S_PLL0 0x17u
#define S_PLL1 0x18u
#define S_PLL2 0x19u
#define S_PLL3 0x1au
#define S_LVDS 0x1cu
#define S_SEQUENCE 0x21u
#define S_XBAR 0x4au
#define S_POLARITY 0x4bu
#define S_LINK 0x4cu
#define S_CURRENT 0x4eu
#define S_PRE 0x52u
#define S_POST 0x56u
#define S_PAD 0x5cu
#define S_SPARE 0x60u
#define S_PATTERN 0x6du
#define S_PLL4_B01 0x72u
#define S_PAD2_B01 0x73u

static const uint32_t regs[]={S_CLK,S_PLL0,S_PLL1,S_PLL2,S_PLL3,S_LVDS,S_XBAR,S_POLARITY,
    S_LINK,S_CURRENT,S_PRE,S_POST,S_PAD,S_SPARE,S_PATTERN,0x58,S_PLL4_B01,S_PAD2_B01};
static bool rd(struct tg_sor *s,uint32_t r,uint32_t *v)
{if(s->io.read32(s->io.context,r,v))return true;s->error=TG_SOR_IO_ERROR;return false;}
static bool wr(struct tg_sor *s,uint32_t r,uint32_t v)
{if(s->io.write32(s->io.context,r,v))return true;s->error=TG_SOR_IO_ERROR;return false;}
static bool update(struct tg_sor *s,uint32_t r,uint32_t mask,uint32_t value)
{
    uint32_t before,after;
    if(!rd(s,r,&before)||!wr(s,r,(before&~mask)|(value&mask))||!rd(s,r,&after))return false;
    if((after&mask)!=(value&mask)){s->error=TG_SOR_IO_ERROR;return false;}return true;
}
static void delay(struct tg_sor *s,uint32_t us){s->io.delay_us(s->io.context,us);}
static bool pad(struct tg_sor *s,bool on)
{
    s->pad_dirty=true;
    if(s->io.pad_power(s->io.context,on))return true;s->error=TG_SOR_IO_ERROR;return false;
}
static bool poll(struct tg_sor *s,uint32_t r,uint32_t mask,uint32_t value,bool stopping)
{
    uint64_t start=s->io.now_us(s->io.context);
    do {
        uint32_t v;if(!rd(s,r,&v))return false;
        if((v&mask)==value)return true;
        if(!stopping&&s->io.cancelled&&s->io.cancelled(s->io.context)){s->error=TG_SOR_CANCELLED;return false;}
        delay(s,100);
    }while(s->io.now_us(s->io.context)-start<1000000);
    s->error=TG_SOR_TIMEOUT;return false;
}
static bool lanes(struct tg_sor *s,unsigned n,bool up)
{
    /* tegra210-soc-base.dtsi SOR1 xbar = {2,1,0,3,4}; NX retains it.
     * PADCTL's TXD labels themselves map 0,1,2,3 to bits 2,1,0,3. */
    static const unsigned bit[]={1,2,4,8};unsigned value=0;
    if(up)for(unsigned i=0;i<n;++i)value|=bit[i];
    if(!poll(s,S_SEQUENCE,1u<<28,0,!up))return false;
    s->lanes_dirty=true;
    if(!update(s,S_PAD,15,value))return false;
    if(up&&!update(s,S_LINK,0x1fu<<16,((1u<<n)-1)<<16))return false;
    if(!wr(s,S_SEQUENCE,(1u<<31)|(1u<<20)|(15u<<12)|(up?0:1u<<16)))return false;
    if(!poll(s,S_SEQUENCE,1u<<31,0,!up))return false;
    s->lanes=up?n:0;if(!up)s->lanes_dirty=false;return true;
}
static bool prods(struct tg_sor *s)
{
    if(s->board==TG_DP_ICOSA) {
        if(!update(s,S_PLL0,0x0f000f10,0x01000310)||
           !update(s,S_PLL1,0x03f00100,0x00400100)||!update(s,S_PLL3,0x2000,0x2000))return false;
    }else {
        if(!update(s,S_PLL0,0x000f0000,0x00050000)||
           !update(s,S_PLL1,0x00f00100,0x00400100)||!update(s,S_PAD,0x2000,0x2000)||
           !update(s,S_PLL4_B01,0x00400000,0)||!update(s,S_PAD2_B01,0xff000000,0x34000000))return false;
    }
    return update(s,S_CLK,3,3)&&wr(s,S_LVDS,0)&&update(s,S_SPARE,7,5)&&
        update(s,0x58,1u<<28,1u<<28); /* external panel, macro clock, idle until attach */
}
static bool calibrate(struct tg_sor *s)
{
    if(!pad(s,true))return false;delay(s,5);
    if(!update(s,S_PLL2,1u<<22,0)||!update(s,S_PLL1,1u<<8,1u<<8))return false;
    delay(s,20);if(!update(s,S_PAD,1u<<23,0))return false;delay(s,10);
    unsigned adj=8,step=8;
    if(!update(s,S_PLL1,15u<<9,adj<<9))return false;
    while(step) {
        uint32_t value;delay(s,100);if(!rd(s,S_PLL1,&value))return false;
        if(value&(1u<<15))adj-=step;step>>=1;adj+=step;
        if(!update(s,S_PLL1,15u<<9,adj<<9))return false;
    }
    if(!update(s,S_PAD,1u<<23,1u<<23))return false;delay(s,10);
    if(!update(s,S_PLL2,1u<<22,1u<<22)||!update(s,S_PLL1,1u<<8,0))return false;
    delay(s,20);if(!pad(s,false))return false;delay(s,5);return true;
}
static bool power_up(struct tg_sor *s)
{
    if(!update(s,S_PLL2,1u<<18,0)||!update(s,S_PLL2,1u<<17,1u<<17)||
       !update(s,S_PLL2,(1u<<22)|(1u<<23)|(1u<<24),(1u<<22)|(1u<<23)|(1u<<24))||
       !update(s,S_PLL0,5,5)||!update(s,S_PAD,1u<<23,1u<<23))return false;
    if(!pad(s,true))return false;delay(s,5);
    if(!update(s,S_PLL2,1u<<22,0))return false;delay(s,100);
    if(!update(s,S_PLL0,5,0)||!update(s,S_PLL2,1u<<24,0))return false;delay(s,200);
    if(!update(s,S_PLL2,1u<<23,0)||!update(s,S_PLL1,1u<<8,1u<<8))return false;
    delay(s,10);return true;
}
enum tg_sor_result tg_sor_open(struct tg_sor *s,const struct tg_sor_io *io,unsigned board)
{
    if(!s||!io||!io->read32||!io->write32||!io->pad_power||!io->link_spread||!io->link_clock||!io->now_us||!io->delay_us||
       (board!=TG_DP_ICOSA&&board!=TG_DP_IOWA&&board!=TG_DP_AULA))return TG_SOR_INVALID;
    if(s->owned)return TG_SOR_BUSY;s->io=*io;s->board=board;s->error=TG_SOR_OK;
    uint32_t test,link,pll,padctl;
    if(!rd(s,S_TEST,&test)||!rd(s,S_LINK,&link)||!rd(s,S_PLL0,&pll)||!rd(s,S_PAD,&padctl))return s->error;
    if((test&(1u<<10))||(link&1)||(padctl&15)||(pll&5)!=5)return TG_SOR_BUSY;
    unsigned count=board==TG_DP_ICOSA?16:18;
    for(unsigned i=0;i<count;++i)if(!rd(s,regs[i],&s->saved[i]))return s->error;
    /* Calibration/pad power waits for configure's negotiated link clock.
     * This follows prepare_pad: rate, common PROD, calibration, power-up. */
    s->owned=s->ready=true;return TG_SOR_OK;
}
bool tg_sor_configure(void *context,unsigned rate,unsigned n,bool enhanced,bool spread)
{
    struct tg_sor *s=context;uint32_t test;
    if(!s||!s->ready||(rate!=6&&rate!=10&&rate!=20)||(n!=1&&n!=2&&n!=4)||
       (s->board!=TG_DP_AULA&&n>2)){if(s)s->error=TG_SOR_INVALID;return false;}
    if(!rd(s,S_TEST,&test))return false;
    if(test&(1u<<10)){s->error=TG_SOR_BUSY;return false;}
    s->dirty=true;
    if(!update(s,S_LINK,1,0))return false;
    if((s->powered||s->lanes_dirty)&&!lanes(s,0,false))return false;
    if(!s->io.link_clock(s->io.context,false)){s->error=TG_SOR_IO_ERROR;return false;}
    if(!s->io.link_spread(s->io.context,spread)){s->error=TG_SOR_IO_ERROR;return false;}
    if(!update(s,S_CLK,0x7c,rate<<2))return false;
    delay(s,300); /* source analog PLL settling bound */
    if(!s->powered) {
        if(!prods(s)||!calibrate(s)||!power_up(s))return false;
        /* Inherited SOR1 DT xbar = {2,1,0,3,4}. BM92 owns Type-C polarity. */
        if(!update(s,S_XBAR,0x1ffffu,(2u<<2)|(1u<<5)|(3u<<11)|(4u<<14))||!wr(s,S_POLARITY,0))return false;
        s->powered=true;
    }
    if(s->board!=TG_DP_ICOSA&&!update(s,S_PAD,rate==20?0x2000:0x1000,rate==20?0x2000:0x1000))return false;
    if(!lanes(s,n,true)||!update(s,S_LINK,1u<<14,enhanced?1u<<14:0))return false;
    if(!s->io.link_clock(s->io.context,true)){s->error=TG_SOR_IO_ERROR;return false;}
    uint32_t bits;if(!rd(s,S_PAD,&bits)||!update(s,S_PAD,15u<<4,(bits&15)<<4))return false;
    delay(s,20);if(!update(s,S_PAD,15u<<4,0)||!update(s,S_LINK,1,1))return false;
    s->rate=rate;return true;
}
bool tg_sor_pattern(void *context,unsigned p,unsigned n)
{
    struct tg_sor *s=context;
    if(!s||!s->owned||p>3||(n!=1&&n!=2&&n!=4)||(s->board!=TG_DP_AULA&&n>2)){if(s)s->error=TG_SOR_INVALID;return false;}
    uint32_t value=0;for(unsigned i=0;i<n;++i)value|=(0x40u|(p?0:0x10u)|p)<<(i*8);
    return wr(s,S_PATTERN,value);
}
bool tg_sor_drive(void *context,const struct tg_dp_drive *cfg,unsigned n)
{
    struct tg_sor *s=context;static const unsigned shift[]={0,8,16,24};
    if(!s||!s->ready||!s->powered||!cfg||n!=s->lanes||(n!=1&&n!=2&&n!=4)){if(s)s->error=TG_SOR_INVALID;return false;}
    unsigned pu=0;
    for(unsigned i=0;i<n;++i) {
        uint32_t mask=255u<<shift[i];
        if(!update(s,S_CURRENT,mask,(uint32_t)cfg[i].current<<shift[i])||
           !update(s,S_PRE,mask,(uint32_t)cfg[i].pre<<shift[i])||
           !update(s,S_POST,mask,(uint32_t)cfg[i].post<<shift[i]))return false;
        if(cfg[i].tx_pu>pu)pu=cfg[i].tx_pu;
    }
    return update(s,S_PAD,(1u<<22)|(255u<<8),(1u<<22)|(pu<<8));
}
enum tg_sor_result tg_sor_close(struct tg_sor *s)
{
    if(!s)return TG_SOR_INVALID;if(!s->owned)return TG_SOR_OK;
    if(!s->dirty){s->owned=s->ready=false;return TG_SOR_OK;}
    uint32_t test;if(!rd(s,S_TEST,&test))return s->error;
    if(test&(1u<<10))return TG_SOR_BUSY; /* parent detaches its head first */
    if(!update(s,S_LINK,1,0)||!wr(s,S_PATTERN,0)||!lanes(s,0,false))return s->error;
    if(!s->io.link_clock(s->io.context,false)){s->error=TG_SOR_IO_ERROR;return s->error;}
    if(!update(s,S_PLL2,1u<<23,1u<<23))return s->error;delay(s,25);
    if(!update(s,S_PLL0,5,5)||!update(s,S_PLL2,(1u<<17)|(1u<<24),(1u<<17)|(1u<<24)))return s->error;
    delay(s,25);if(!update(s,S_PLL2,1u<<22,1u<<22)||!update(s,S_PAD,1u<<23,1u<<23))return s->error;
    delay(s,70);if(!pad(s,false))return s->error;delay(s,70);
    unsigned count=s->board==TG_DP_ICOSA?16:18;
    for(unsigned i=0;i<count;++i) {
        uint32_t mask=regs[i]==S_PLL1?~(1u<<15):UINT32_MAX;
        if(!update(s,regs[i],mask,s->saved[i]))return s->error;
    }
    s->owned=s->ready=s->dirty=s->powered=s->pad_dirty=false;s->error=TG_SOR_OK;return TG_SOR_OK;
}
