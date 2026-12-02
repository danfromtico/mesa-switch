/* SPDX-License-Identifier: GPL-2.0-only
 * Full handshake sequence and limits from NVIDIA/CTCaer dp_lt.c/dp_lt.h,
 * companion 76e6d48970b451c242c20f298b8d63027836bb0b. This core does not
 * invent pad/PLL voltages; source SOR callbacks consume pinned board tables.
 */
#include "t210_dp_link.h"
#include <string.h>
#include "t210_dp_drive_tables.h"

static bool board_ok(unsigned b){return b==TG_DP_ICOSA||b==TG_DP_IOWA||b==TG_DP_AULA;}
bool tg_dp_drive_config(unsigned board,unsigned vs,unsigned pe,unsigned pc,struct tg_dp_drive *d)
{
    static const unsigned row[]={0,4,7,9};
    if(!d||!board_ok(board)||vs>3||pe>3||pc>3||vs+pe>3)return false;
    unsigned i=row[vs]+pe;
    *d=(struct tg_dp_drive){board==TG_DP_AULA?dp_aula_vs[pc][i]:dp_vs[pc][i],
        dp_pe[pc][i],dp_pc[pc][i],dp_pu[pc][i]};return true;
}
static enum tg_dp_link_result failed(struct tg_dp_link *d,enum tg_dp_link_result r)
{d->phase=TG_DP_FAILED;d->trained=false;d->error=r;return r;}
static enum tg_dp_link_result read_aux(struct tg_dp_link *d,uint32_t addr,uint8_t *p,unsigned n)
{
    d->aux_error=tg_dpaux_read(d->aux,addr,p,n);
    return d->aux_error==TG_AUX_OK?TG_DP_OK:failed(d,TG_DP_AUX_ERROR);
}
static enum tg_dp_link_result write_aux(struct tg_dp_link *d,uint32_t addr,const uint8_t *p,unsigned n)
{
    d->aux_error=tg_dpaux_write(d->aux,addr,p,n);
    return d->aux_error==TG_AUX_OK?TG_DP_OK:failed(d,TG_DP_AUX_ERROR);
}
static bool fits(unsigned rate,unsigned lanes,unsigned pixel_khz)
{
    /* 8b/10b wire efficiency, RGB 8bpc. TU packing is checked separately
     * by the SOR video configuration before a head can be attached. */
    return (uint64_t)pixel_khz*24 < (uint64_t)rate*270000*lanes*8/10;
}
static enum tg_dp_link_result pattern(struct tg_dp_link *d,unsigned p)
{
    uint8_t value=(uint8_t)(p?(0x20|p):0);
    if(!d->io.pattern(d->io.context,p,d->lanes))return failed(d,TG_DP_IO_ERROR);
    return write_aux(d,0x102,&value,1);
}
static enum tg_dp_link_result drive(struct tg_dp_link *d)
{
    struct tg_dp_drive cfg[4]={{0}};uint8_t values[4]={0},pc2[2]={0};
    for(unsigned i=0;i<d->lanes;++i) {
        if(!tg_dp_drive_config(d->board,d->vs[i],d->pe[i],d->pc[i],&cfg[i]))return failed(d,TG_DP_BAD_PEER);
        values[i]=(uint8_t)(d->vs[i]|(d->pe[i]<<3)|(d->vs[i]==3?4:0)|(d->pe[i]==3?32:0));
        pc2[i/2]|=(uint8_t)((d->pc[i]|(d->pc[i]==3?4:0))<<(4*(i%2)));
    }
    if(!d->io.drive(d->io.context,cfg,d->lanes))return failed(d,TG_DP_IO_ERROR);
    d->io.delay_us(d->io.context,15);
    enum tg_dp_link_result r=write_aux(d,0x103,values,d->lanes);
    if(r==TG_DP_OK&&d->tps==3)r=write_aux(d,0x10f,pc2,(d->lanes+1)/2);
    return r;
}
static void schedule(struct tg_dp_link *d,bool cr)
{d->due=d->io.now_us(d->io.context)+(d->aux_interval?d->aux_interval*4000:cr?150:450);}
static enum tg_dp_link_result configure(struct tg_dp_link *d)
{
    d->trained=false;d->cr_attempts=d->cr_same=d->eq_attempts=0;
    memset(d->vs,0,sizeof(d->vs));memset(d->pe,0,sizeof(d->pe));memset(d->pc,0,sizeof(d->pc));
    if(!d->io.configure(d->io.context,d->rate,d->lanes,d->enhanced,d->spread))return failed(d,TG_DP_IO_ERROR);
    uint8_t cfg[2]={(uint8_t)d->rate,(uint8_t)(d->lanes|(d->enhanced?0x80:0))};
    enum tg_dp_link_result r=write_aux(d,0x100,cfg,2);if(r!=TG_DP_OK)return r;
    cfg[0]=d->spread?0x10:0;cfg[1]=1; /* downspread + ANSI 8b10b */
    r=write_aux(d,0x107,cfg,2);if(r!=TG_DP_OK)return r;
    r=pattern(d,1);if(r!=TG_DP_OK)return r;
    r=drive(d);if(r!=TG_DP_OK)return r;
    d->phase=TG_DP_CLOCK_RECOVERY;schedule(d,true);return TG_DP_WAIT;
}
enum tg_dp_link_result tg_dp_link_begin(struct tg_dp_link *d,struct tg_dpaux *aux,
    const struct tg_dp_link_io *io,unsigned board,unsigned lanes,unsigned pixel_khz)
{
    if(!d||!aux||!aux->ready||!io||!io->configure||!io->pattern||!io->drive||!io->now_us||!io->delay_us||
       !board_ok(board)||(lanes!=1&&lanes!=2&&lanes!=4)||(board!=TG_DP_AULA&&lanes>2)||
       !pixel_khz||d->owned)return TG_DP_INVALID;
    memset(d,0,sizeof(*d));d->io=*io;d->aux=aux;d->board=board;d->pixel_khz=pixel_khz;
    uint8_t caps[16];enum tg_dp_link_result r=read_aux(d,0,caps,sizeof(caps));if(r!=TG_DP_OK)return r;
    if(caps[14]&0x80){r=read_aux(d,0x2200,caps,sizeof(caps));if(r!=TG_DP_OK)return r;}
    unsigned sink_lanes=caps[2]&31;
    if(caps[0]<0x10||(sink_lanes!=1&&sink_lanes!=2&&sink_lanes!=4)||
       (caps[1]!=6&&caps[1]!=10&&caps[1]!=20&&caps[1]!=30)||(caps[14]&0x40))return failed(d,TG_DP_BAD_PEER);
    d->lanes=lanes<sink_lanes?lanes:sink_lanes;d->max_rate=d->rate=caps[1]>20?20:caps[1];
    if(!fits(d->rate,d->lanes,pixel_khz))return failed(d,TG_DP_BANDWIDTH);
    d->enhanced=(caps[2]&0x80)!=0;d->tps=(caps[2]&0x40)?3:2;
    d->spread=(caps[3]&1)!=0;d->aux_interval=caps[14]&0x3f;
    d->deadline=io->now_us(io->context)+10000000; /* source LT_TIMEOUT_MS */
    if(caps[0]>=0x11) {
        r=read_aux(d,0x600,&d->sink_power,1);if(r!=TG_DP_OK)return r;
        if(!(d->sink_power&3))return failed(d,TG_DP_BAD_PEER);
        d->power_saved=true;
    }
    d->owned=true; /* writes below may partially complete */
    if(d->power_saved) {
        uint8_t on=(uint8_t)((d->sink_power&~3u)|1u);r=write_aux(d,0x600,&on,1);if(r!=TG_DP_OK)return r;
        d->io.delay_us(d->io.context,1000);
    }
    return configure(d);
}
static enum tg_dp_link_result fallback(struct tg_dp_link *d)
{
    unsigned rate=d->rate==20?10:d->rate==10?6:0;
    enum tg_dp_link_result r=pattern(d,0);if(r!=TG_DP_OK)return r;
    if(rate&&fits(rate,d->lanes,d->pixel_khz)){d->rate=rate;return configure(d);}
    /* Only a confirmed functioning lower lane subset justifies fewer lanes. */
    unsigned lanes=d->lanes/2,mask=lanes?(1u<<lanes)-1:0;
    if(lanes&&d->cr_mask==mask&&fits(d->max_rate,lanes,d->pixel_khz)) {
        d->lanes=lanes;d->rate=d->max_rate;return configure(d);
    }
    return failed(d,TG_DP_TRAINING_FAILED);
}
enum tg_dp_link_result tg_dp_link_step(struct tg_dp_link *d)
{
    if(!d||!d->owned)return TG_DP_INVALID;
    if(d->io.cancelled&&d->io.cancelled(d->io.context))return failed(d,TG_DP_CANCELLED);
    if(d->phase==TG_DP_FAILED)return d->error;
    uint64_t now=d->io.now_us(d->io.context);
    if(d->phase!=TG_DP_READY&&now>=d->deadline)return failed(d,TG_DP_TIMEOUT);
    if(now<d->due)return TG_DP_WAIT;
    uint8_t stat[6],pc2=0;enum tg_dp_link_result r=read_aux(d,0x202,stat,sizeof(stat));if(r!=TG_DP_OK)return r;
    d->cr_mask=0;bool eq=(stat[2]&1)!=0;
    for(unsigned i=0;i<d->lanes;++i) {
        unsigned s=(stat[i/2]>>(4*(i%2)))&15;
        if(s&1)d->cr_mask|=1u<<i;
        eq=eq&&((s&7)==7);
    }
    bool cr=d->cr_mask==((1u<<d->lanes)-1);
    if(d->phase==TG_DP_READY)return cr&&eq?TG_DP_OK:failed(d,TG_DP_TRAINING_FAILED);
    if(d->phase==TG_DP_CLOCK_RECOVERY&&cr) {
        r=pattern(d,d->tps);if(r!=TG_DP_OK)return r;
        d->phase=TG_DP_EQUALIZATION;schedule(d,false);return TG_DP_WAIT;
    }
    if(d->phase==TG_DP_EQUALIZATION) {
        if(!cr)return fallback(d);
        if(eq){r=pattern(d,0);if(r!=TG_DP_OK)return r;d->trained=true;d->phase=TG_DP_READY;return TG_DP_OK;}
        if(++d->eq_attempts>=5)return fallback(d);
    }else if(d->phase!=TG_DP_CLOCK_RECOVERY)return failed(d,TG_DP_INVALID);
    if(d->tps==3){r=read_aux(d,0x20c,&pc2,1);if(r!=TG_DP_OK)return r;}
    bool same=true,max=true;
    for(unsigned i=0;i<d->lanes;++i) {
        unsigned v=(stat[4+i/2]>>(4*(i%2)))&15;
        uint8_t vs=(uint8_t)(v&3),pe=(uint8_t)(v>>2);
        same=same&&d->vs[i]==vs;max=max&&d->vs[i]==3&&vs==3;
        d->vs[i]=vs;d->pe[i]=pe;d->pc[i]=(uint8_t)((pc2>>(2*i))&3);
        if(vs+pe>3)return failed(d,TG_DP_BAD_PEER);
    }
    if(d->phase==TG_DP_CLOCK_RECOVERY) {
        d->cr_same=same?d->cr_same+1:1;
        if(++d->cr_attempts>=10||d->cr_same>=5||max)return fallback(d);
    }
    r=drive(d);if(r!=TG_DP_OK)return r;
    schedule(d,d->phase==TG_DP_CLOCK_RECOVERY);return TG_DP_WAIT;
}
enum tg_dp_link_result tg_dp_link_stop(struct tg_dp_link *d)
{
    if(!d)return TG_DP_INVALID;if(!d->owned)return TG_DP_OK;
    d->trained=false;
    if(!d->io.pattern(d->io.context,0,d->lanes))return failed(d,TG_DP_IO_ERROR);
    d->aux_error=tg_dpaux_quiesce(d->aux);
    if(d->aux_error!=TG_AUX_OK)return failed(d,TG_DP_AUX_ERROR);
    bool hpd;d->aux_error=tg_dpaux_hpd(d->aux,&hpd);
    if(d->aux_error!=TG_AUX_OK)return failed(d,TG_DP_AUX_ERROR);
    if(hpd) {
        uint8_t zero=0;d->aux_error=tg_dpaux_retire_write(d->aux,0x102,&zero,1);
        if(d->aux_error!=TG_AUX_OK)return failed(d,TG_DP_AUX_ERROR);
        if(d->power_saved){d->aux_error=tg_dpaux_retire_write(d->aux,0x600,&d->sink_power,1);
            if(d->aux_error!=TG_AUX_OK)return failed(d,TG_DP_AUX_ERROR);}
    }
    /* Parent still owns SOR lanes/pads/DC and retires that lease separately. */
    d->owned=false;d->phase=TG_DP_OFF;return TG_DP_OK;
}
