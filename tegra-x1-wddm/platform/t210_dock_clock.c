/* SPDX-License-Identifier: GPL-2.0-only
 * Fixed Switchroot kernel 2d0059fd: clk-tegra210{,b01}.c, clk-pll.c,
 * powergate-t21x.c and pmc.c. No CPU/EMC PLL, voltage or memory timing writes.
 * PLLD2=594MHz for exact 74.25/148.5MHz display divisors; PLLDP=270MHz.
 * B01's 42/1/6 SDM f600 is distinct from T210's 28/1/4 SDM f400.
 */
#include "t210_dock_clock.h"
#define BIT(n) (1u<<(n))
#define DCB BIT(26)
#define SOR BIT(23)
#define AUX BIT(15)
#define SAFE BIT(30)
#define ENABLE BIT(30)
#define LOCK BIT(27)
#define IDDQ BIT(18)
#define DPDPAD BIT(28)
static const uint32_t pll_regs[]={0x4b8,0x4bc,0x570,0x574,0x578,0x76c,
                                 0x590,0x594,0x598,0x59c,0x5a0,0x770};
static const uint32_t gate_regs[]={0x10,0x18,0x280,0x298};
static const uint32_t gate_set[]={0x320,0x330,0x284,0x29c};
static const uint32_t gate_clr[]={0x324,0x334,0x288,0x2a0};
static const uint32_t gate_masks[]={DCB,0,SOR,AUX|SAFE};
static bool readr(struct tg_dock_clock *s,enum tg_dock_block b,uint32_t r,uint32_t *v)
{if(s->io.read32(s->io.context,b,r,v))return true;s->error=TG_DOCK_CLOCK_IO;return false;}
static bool writer(struct tg_dock_clock *s,enum tg_dock_block b,uint32_t r,uint32_t v)
{if(s->io.write32(s->io.context,b,r,v))return true;s->error=TG_DOCK_CLOCK_IO;return false;}
static bool change(struct tg_dock_clock *s,enum tg_dock_block b,uint32_t r,uint32_t mask,uint32_t v)
{
    uint32_t old,after;
    if(!readr(s,b,r,&old)||!writer(s,b,r,(old&~mask)|(v&mask))||!readr(s,b,r,&after))return false;
    if((after&mask)==(v&mask))return true;s->error=TG_DOCK_CLOCK_IO;return false;
}
static void delay(struct tg_dock_clock *s,unsigned us){s->io.delay_us(s->io.context,us);}
static bool poll(struct tg_dock_clock *s,enum tg_dock_block b,uint32_t r,uint32_t mask,uint32_t val,unsigned timeout,bool stop)
{
    uint64_t start=s->io.now_us(s->io.context);
    do {
        uint32_t v;if(!readr(s,b,r,&v))return false;if((v&mask)==val)return true;
        if(!stop&&s->io.cancelled&&s->io.cancelled(s->io.context)){s->error=TG_DOCK_CLOCK_CANCELLED;return false;}
        delay(s,2);
    }while(s->io.now_us(s->io.context)-start<timeout);
    s->error=TG_DOCK_CLOCK_TIMEOUT;return false;
}
static bool gate(struct tg_dock_clock *s,unsigned bank,uint32_t mask,bool on)
{
    return writer(s,TG_DOCK_CAR,on?gate_set[bank]:gate_clr[bank],mask)&&
        poll(s,TG_DOCK_CAR,gate_regs[bank],mask,on?mask:0,1000,true);
}
static bool resets(struct tg_dock_clock *s,bool assert)
{
    return writer(s,TG_DOCK_CAR,assert?0x300:0x304,DCB)&&
        writer(s,TG_DOCK_CAR,assert?0x290:0x294,SOR)&&
        writer(s,TG_DOCK_CAR,assert?0x2a8:0x2ac,AUX)&&
        poll(s,TG_DOCK_CAR,4,DCB,assert?DCB:0,1000,true)&&
        poll(s,TG_DOCK_CAR,0x28c,SOR,assert?SOR:0,1000,true)&&
        poll(s,TG_DOCK_CAR,0x2a4,AUX,assert?AUX:0,1000,true);
}
static bool partition(struct tg_dock_clock *s,bool on)
{
    uint32_t status;
    /* A timed out earlier toggle is reconciled before any opposite command. */
    if(!poll(s,TG_DOCK_PMC,0x30,BIT(8),0,1000,true)||!readr(s,TG_DOCK_PMC,0x38,&status))return false;
    if(!!(status&BIT(19))==on)return true;
    return writer(s,TG_DOCK_PMC,0x30,BIT(8)|19)&&
        poll(s,TG_DOCK_PMC,0x30,BIT(8),0,1000,true)&&
        poll(s,TG_DOCK_PMC,0x38,BIT(19),on?BIT(19):0,1000,true);
}
static bool pll_on(struct tg_dock_clock *s,unsigned n)
{
    unsigned i=n*6;bool b01=s->board!=0;uint32_t base=pll_regs[i];
    uint32_t cfg=n?0x80000000u:0x90000000u;
    uint32_t ctrl1=n?(b01?0xf600f200:0xf400f0da):0xf6e0f620;
    uint32_t ctrl2=n?(b01?0x2005f600:0x2004f400):0x00010e00;
    unsigned divn=n?(b01?42:28):30,divp=n?(b01?5:3):1;
    /* Disabled, IDDQ, ref=pll_ref, lock override off, N/M/P and defaults. */
    if(!change(s,TG_DOCK_CAR,base,0xc7fcffffu,IDDQ|(divp<<19)|(divn<<8)|1)||
       !writer(s,TG_DOCK_CAR,pll_regs[i+1],b01?0x40000000:0x40000020)||
       !writer(s,TG_DOCK_CAR,pll_regs[i+2],cfg)||
       !writer(s,TG_DOCK_CAR,pll_regs[i+3],ctrl1)||!writer(s,TG_DOCK_CAR,pll_regs[i+4],ctrl2))return false;
    if(b01&&!writer(s,TG_DOCK_CAR,pll_regs[i+5],0))return false;
    if(!change(s,TG_DOCK_CAR,base,IDDQ,0))return false;delay(s,5);
    if(!b01&&!change(s,TG_DOCK_CAR,pll_regs[i+2],BIT(27),BIT(27)))return false;
    if(!change(s,TG_DOCK_CAR,base,ENABLE,ENABLE))return false;delay(s,1);
    if(!b01&&!change(s,TG_DOCK_CAR,pll_regs[i+2],BIT(27),0))return false;
    if(!poll(s,TG_DOCK_CAR,base,LOCK,LOCK,600,false))return false;
    delay(s,2);return true;
}
static bool pll_off(struct tg_dock_clock *s,unsigned n)
{
    unsigned i=n*6;
    if(n&&!change(s,TG_DOCK_CAR,pll_regs[i+2],BIT(30),0))return false;
    if(!change(s,TG_DOCK_CAR,pll_regs[i],ENABLE,0))return false;delay(s,1);
    if(!change(s,TG_DOCK_CAR,pll_regs[i],IDDQ,IDDQ))return false;delay(s,2);
    for(unsigned j=1;j<6;++j) {
        if(j==5&&s->board==0)continue;
        if(!change(s,TG_DOCK_CAR,pll_regs[i+j],UINT32_MAX,s->pll[i+j]))return false;
    }
    return change(s,TG_DOCK_CAR,pll_regs[i],~LOCK,s->pll[i]);
}
static bool pclk_ceiling(struct tg_dock_clock *s,uint32_t *hz)
{
    uint32_t policy,rate,divider,spare,pllp;
    if(!readr(s,TG_DOCK_CAR,0x28,&policy)||!readr(s,TG_DOCK_CAR,0x30,&rate)||
       !readr(s,TG_DOCK_CAR,0x400,&divider)||!readr(s,TG_DOCK_CAR,0x55c,&spare)||
       !readr(s,TG_DOCK_CAR,0xa0,&pllp))return false;
    /* Hekate/WinX clk_m, PLLC_OUT1, PLLP and its fixed /2 output; read both idle/run
     * choices. The skipper can only lower this bound. No SCLK writes. */
    if((rate&0x88)||(pllp&(BIT(31)|ENABLE|LOCK))!=(ENABLE|LOCK)||
       (pllp&255)!=8||((pllp>>10)&255)!=85)goto configuration;
    uint64_t highest=0;
    for(unsigned state=0;state<2;++state) {
        uint64_t parent;unsigned mux=(policy>>(state*4))&15;
        switch(mux){case 0:parent=38400000/(((spare>>2)&3)+1);break;
        case 1:{
            static const unsigned pdiv[]={1,2,3,4,5,6,8,9,10,12,15,16,18,20,24,30,32};
            uint32_t pllc,out;
            if(!readr(s,TG_DOCK_CAR,0x80,&pllc)||!readr(s,TG_DOCK_CAR,0x84,&out))return false;
            unsigned m=pllc&255,n=(pllc>>10)&255,p=(pllc>>20)&31;
            if(!m||!n||p>=sizeof(pdiv)/sizeof(pdiv[0])||
               (pllc&(BIT(31)|ENABLE|LOCK))!=(ENABLE|LOCK)||(out&3)!=3)goto configuration;
            uint64_t numerator=38400000ull*n*2,denominator=(uint64_t)m*pdiv[p]*(((out>>8)&255)+2);
            parent=(numerator+denominator-1)/denominator;break;}
        case 3:parent=408000000;break;case 4:parent=204000000;break;
        case 6:parent=32768;break;default:goto configuration;}
        if(parent>highest)highest=parent;
    }
    highest=(highest*2+(divider&255)+1)/((divider&255)+2);
    highest=(highest+((rate>>4)&3))/(((rate>>4)&3)+1);
    highest=(highest+(rate&3))/((rate&3)+1);
    if(!highest||highest>UINT32_MAX)goto configuration;*hz=(uint32_t)highest;return true;
configuration:s->error=TG_DOCK_CLOCK_CONFIGURATION;return false;
}
bool tg_dock_clock_pad(void *context,bool up)
{
    struct tg_dock_clock *s=context;uint32_t ceiling;
    if(!s||!s->owned)return false;
    if(!pclk_ceiling(s,&ceiling))return false;
    /* >=200ns APB cycles, using an unskipped clock ceiling. */
    uint32_t count=(uint32_t)(((uint64_t)ceiling*200+999999999)/1000000000);
    s->pad_dirty=true;
    if(!change(s,TG_DOCK_PMC,0x20,1,1)||!change(s,TG_DOCK_PMC,0x1c8,UINT32_MAX,count)||
       !writer(s,TG_DOCK_PMC,0x1b8,(up?BIT(30):BIT(31))|DPDPAD))return false;
    delay(s,10);
    if(!poll(s,TG_DOCK_PMC,0x1bc,DPDPAD,up?0:DPDPAD,250000,true)||
       !change(s,TG_DOCK_PMC,0x20,1,s->sample)||
       !change(s,TG_DOCK_PMC,0x1c8,UINT32_MAX,s->timer))return false;
    return true;
}
bool tg_dock_clock_spread(void *context,bool on)
{
    struct tg_dock_clock *s=context;
    if(!s||!s->ready)return false;
    if(!change(s,TG_DOCK_CAR,0x598,BIT(30),on?BIT(30):0))return false;
    delay(s,1);return true;
}
bool tg_dock_clock_macro(struct tg_dock_clock *s,bool macro)
{
    if(!s||!s->owned)return false;
    /* NVIDIA hw bug1425607: gate SOR before changing safe/macro mux. */
    return gate(s,2,SOR,false)&&change(s,TG_DOCK_CAR,0x410,3u<<14,macro?1u<<14:0)&&gate(s,2,SOR,true);
}
static bool restore_slcg(struct tg_dock_clock *s)
{
    if(!s->slcg_dirty)return true;
    const uint32_t masks[]={BIT(28),BIT(12),BIT(7)|BIT(8),BIT(8)|BIT(9)};
    if(!change(s,TG_DOCK_CAR,0xf8,BIT(2),s->level2))return false;
    for(unsigned i=0;i<4;++i)if(!gate(s,i,masks[i]&~s->gates[i],false))return false;
    s->slcg_dirty=false;return true;
}
enum tg_dock_clock_result tg_dock_clock_start(struct tg_dock_clock *s,const struct tg_dock_clock_io *io,unsigned board)
{
    if(!s||!io||!io->read32||!io->write32||!io->now_us||!io->delay_us||(board!=0&&board!=2&&board!=3))return TG_DOCK_CLOCK_INVALID;
    if(s->owned)return TG_DOCK_CLOCK_BUSY;s->io=*io;s->board=board;s->error=TG_DOCK_CLOCK_OK;
    uint32_t osc,power,clamp,r0,rx,ry;
    if(!readr(s,TG_DOCK_CAR,0x50,&osc)||!readr(s,TG_DOCK_PMC,0x38,&power)||!readr(s,TG_DOCK_PMC,0x2c,&clamp)||
       !readr(s,TG_DOCK_CAR,4,&r0)||!readr(s,TG_DOCK_CAR,0x28c,&rx)||!readr(s,TG_DOCK_CAR,0x2a4,&ry))return s->error;
    if((osc&0xfc000000u)!=0x50000000u)return TG_DOCK_CLOCK_CONFIGURATION;
    if((power&(BIT(17)|BIT(18)))!=(BIT(17)|BIT(18))||(clamp&BIT(17))||
       !(r0&DCB)||!(rx&SOR)||!(ry&AUX)||(board==0&&!(rx&BIT(22)))||
       ((power&BIT(19))&&(clamp&BIT(19))))return TG_DOCK_CLOCK_BUSY;
    for(unsigned i=0;i<12;++i){if(board==0&&(i==5||i==11))continue;if(!readr(s,TG_DOCK_CAR,pll_regs[i],&s->pll[i]))return s->error;}
    if((s->pll[0]|s->pll[6])&ENABLE)return TG_DOCK_CLOCK_BUSY;
    for(unsigned i=0;i<4;++i)if(!readr(s,TG_DOCK_CAR,gate_regs[i],&s->gates[i]))return s->error;
    if(!readr(s,TG_DOCK_CAR,0x410,&s->source[0])||!readr(s,TG_DOCK_CAR,0x13c,&s->source[1])||
       !readr(s,TG_DOCK_MC,0x200,&s->flush)||!readr(s,TG_DOCK_PMC,0x1bc,&s->dpd)||
       !readr(s,TG_DOCK_PMC,0x20,&s->sample)||!readr(s,TG_DOCK_PMC,0x1c8,&s->timer)||
       !readr(s,TG_DOCK_CAR,0xf8,&s->level2))return s->error;
    if(s->sample&1)return TG_DOCK_CLOCK_BUSY;
    uint32_t pclk;if(!pclk_ceiling(s,&pclk))return s->error;
    s->disb_on=!!(power&BIT(19));s->owned=true;
    if(!gate(s,2,SOR,false)||!change(s,TG_DOCK_CAR,0x410,3u<<14,0)||
       !gate(s,3,SAFE,true)||!pll_on(s,0)||!pll_on(s,1)||
       !change(s,TG_DOCK_CAR,0x13c,7u<<29,5u<<29)||!partition(s,true))return s->error;
    delay(s,10);
    if(!gate(s,0,DCB,true)||!gate(s,2,SOR,true)||!gate(s,3,AUX,true)||!resets(s,true))return s->error;
    delay(s,10);
    if(!writer(s,TG_DOCK_PMC,0x34,BIT(19))||!poll(s,TG_DOCK_PMC,0x2c,BIT(19),0,1000,false))return s->error;
    delay(s,10);if(!resets(s,false))return s->error;delay(s,10);
    if(!change(s,TG_DOCK_MC,0x200,BIT(3),0))return s->error;delay(s,10);
    if(board==0&&!s->disb_on) {
        s->slcg_dirty=true;
        if(!gate(s,0,BIT(28),true)||!gate(s,1,BIT(12),true)||!gate(s,2,BIT(7)|BIT(8),true)||
           !gate(s,3,BIT(8)|BIT(9),true)||!change(s,TG_DOCK_CAR,0xf8,BIT(2),BIT(2))||!restore_slcg(s))return s->error;
    }
    s->ready=true;return TG_DOCK_CLOCK_OK;
}
enum tg_dock_clock_result tg_dock_clock_stop(struct tg_dock_clock *s)
{
    if(!s)return TG_DOCK_CLOCK_INVALID;if(!s->owned)return TG_DOCK_CLOCK_OK;
    /* Parent retired the AUX transaction and detached/disabled DCB first. */
    if(s->pad_dirty&&!tg_dock_clock_pad(s,!(s->dpd&DPDPAD)))return s->error;
    if(!gate(s,0,DCB,true))return s->error;delay(s,10);
    if(!change(s,TG_DOCK_MC,0x200,BIT(3),BIT(3))||!poll(s,TG_DOCK_MC,0x204,BIT(3),BIT(3),100000,true))return s->error;
    delay(s,10);if(!resets(s,true))return s->error;delay(s,10);
    if(!tg_dock_clock_macro(s,false)||!restore_slcg(s)||!gate(s,0,DCB,false)||
       !gate(s,2,SOR,false)||!gate(s,3,AUX,false))return s->error;
    delay(s,10);
    if(!s->disb_on&&!partition(s,false))return s->error;
    if(!pll_off(s,1)||!pll_off(s,0)||!change(s,TG_DOCK_CAR,0x410,3u<<14,s->source[0])||
       !change(s,TG_DOCK_CAR,0x13c,7u<<29,s->source[1])||!change(s,TG_DOCK_MC,0x200,BIT(3),s->flush))return s->error;
    for(unsigned i=0;i<4;++i) {
        if(!gate(s,i,gate_masks[i]&~s->gates[i],false)||!gate(s,i,gate_masks[i]&s->gates[i],true))return s->error;
    }
    s->owned=s->ready=s->pad_dirty=false;s->error=TG_DOCK_CLOCK_OK;return TG_DOCK_CLOCK_OK;
}
