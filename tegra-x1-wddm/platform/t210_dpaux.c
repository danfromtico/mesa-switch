/* SPDX-License-Identifier: GPL-2.0-only
 * Tegra AUX register protocol from NVIDIA (2014-2019), CTCaer (2022),
 * Switchroot NVIDIA companion 76e6d48970b451c242c20f298b8d63027836bb0b.
 * Polling bounds/retry delays follow its dpaux.h. A software timeout never
 * starts another transaction over a still-pending controller operation.
 */
#include "t210_dpaux.h"
#include <string.h>

static bool rd(struct tg_dpaux *a,uint32_t r,uint32_t *v)
{ return a->io.read32(a->io.context,r,v); }
static bool wr(struct tg_dpaux *a,uint32_t r,uint32_t v)
{ return a->io.write32(a->io.context,r,v); }
static enum tg_dpaux_result idle(struct tg_dpaux *a,bool cancellable)
{
    uint64_t start=a->io.now_us(a->io.context);
    do {
        uint32_t ctl;
        if(!rd(a,TG_AUX_CONTROL,&ctl))return TG_AUX_IO_ERROR;
        if(!(ctl&TG_AUX_PENDING)){a->pending=false;return TG_AUX_OK;}
        if(cancellable&&a->io.cancelled&&a->io.cancelled(a->io.context))return TG_AUX_CANCELLED;
        a->io.delay_us(a->io.context,100);
    }while(a->io.now_us(a->io.context)-start<1000000);
    return TG_AUX_TIMEOUT;
}
enum tg_dpaux_result tg_dpaux_hpd(struct tg_dpaux *a,bool *connected)
{
    uint32_t status;
    if(!a||!a->owned||!connected)return TG_AUX_INVALID;
    if(!rd(a,TG_AUX_STATUS,&status))return TG_AUX_IO_ERROR;
    *connected=(status&TG_AUX_HPD)!=0;return TG_AUX_OK;
}
enum tg_dpaux_result tg_dpaux_open(struct tg_dpaux *a,const struct tg_dpaux_io *io,
                                   bool is_b01)
{
    /* SoC DTS 3125ad611fe2bb8ad635db9e6b239d96d32652cb:
     * tegra210-prods vs tegra210b01-soc-prods, prod_c_dpaux_dp. */
    const uint32_t mask=0x37fe,value=is_b01?0x23a2:0x24c2;
    if(!a||!io||!io->read32||!io->write32||!io->now_us||!io->delay_us)return TG_AUX_INVALID;
    if(a->owned)return TG_AUX_BUSY;
    a->io=*io;uint32_t ctl,stat,intr;
    if(!rd(a,TG_AUX_CONTROL,&ctl)||!rd(a,TG_AUX_STATUS,&stat)||
       !rd(a,TG_AUX_INTR_ENABLE,&intr))return TG_AUX_IO_ERROR;
    if((ctl&(TG_AUX_PENDING|0x80000000u))||(stat&0xf00000)||intr)return TG_AUX_BUSY;
    if(!rd(a,TG_AUX_PAD,&a->pad)||!rd(a,TG_AUX_SPARE,&a->spare)||
       !rd(a,TG_AUX_ADDRESS,&a->address)||!rd(a,TG_AUX_HPD_CONFIG,&a->hpd_config)||
       !rd(a,TG_AUX_HPD_IRQ_CONFIG,&a->hpd_irq_config))return TG_AUX_IO_ERROR;
    a->control=ctl;a->owned=true;a->ready=false;
    uint32_t pad=(a->pad&~(mask|0xc001u))|value;
    /* Change mode with the pad off, then power up. Preserve unrelated
     * spare/voltage bits and restore them when this lease retires. */
    if(!wr(a,TG_AUX_SPARE,a->spare|1u)||!wr(a,TG_AUX_PAD,pad)||!wr(a,TG_AUX_SPARE,a->spare&~1u)||
       !rd(a,TG_AUX_PAD,&stat)||stat!=pad||!rd(a,TG_AUX_SPARE,&stat)||stat!=(a->spare&~1u))
        return TG_AUX_IO_ERROR;
    /* tegra_dp_hpd_config: 250us plug/IRQ, 2ms unplug debounce. */
    if(!wr(a,TG_AUX_HPD_CONFIG,250u|(2000u<<16))||!wr(a,TG_AUX_HPD_IRQ_CONFIG,250)||
       !rd(a,TG_AUX_HPD_CONFIG,&stat)||stat!=(250u|(2000u<<16))||
       !rd(a,TG_AUX_HPD_IRQ_CONFIG,&stat)||stat!=250)return TG_AUX_IO_ERROR;
    a->ready=true;return TG_AUX_OK;
}

static enum tg_dpaux_result transfer(struct tg_dpaux *a,unsigned cmd,uint32_t address,
                                      uint8_t *data,unsigned size,unsigned *actual,bool cleanup)
{
    if(!a||!a->owned||(!a->ready&&!cleanup)||size>16||(size&&!data)||
       address>0xfffff||(cmd!=0&&cmd!=1&&cmd!=4&&cmd!=5&&cmd!=8&&cmd!=9)||
       ((cmd<8)&&address>0x7f)||((cmd>=8)&&(!size||size>0x100000-address)))return TG_AUX_INVALID;
    *actual=0;
    if(a->pending)return TG_AUX_BUSY;
    uint32_t ctl,status;
    if(!rd(a,TG_AUX_CONTROL,&ctl)||!rd(a,TG_AUX_STATUS,&status))return TG_AUX_IO_ERROR;
    if(ctl&TG_AUX_PENDING)return TG_AUX_BUSY;
    unsigned errors=0,defers=0;
    for(;;) {
        if(!cleanup&&a->io.cancelled&&a->io.cancelled(a->io.context))return TG_AUX_CANCELLED;
        if(!rd(a,TG_AUX_STATUS,&status))return TG_AUX_IO_ERROR;
        if(!(status&TG_AUX_HPD))return TG_AUX_UNPLUGGED;
        if(!wr(a,TG_AUX_STATUS,0xf00)||!wr(a,TG_AUX_ADDRESS,address))return TG_AUX_IO_ERROR;
        if(!(cmd&1))for(unsigned i=0;i<4;++i) {
            uint32_t word=0;for(unsigned j=0;j<4;++j)if(i*4+j<size)word|=(uint32_t)data[i*4+j]<<(j*8);
            if(!wr(a,TG_AUX_WRITE_DATA(i),word))return TG_AUX_IO_ERROR;
        }
        ctl=(ctl&~0x1f1ffu)|(cmd<<12)|(size?size-1:0x100);
        if(!wr(a,TG_AUX_CONTROL,ctl))return TG_AUX_IO_ERROR;
        a->pending=true;
        if(cmd==4||cmd==5)a->mot=true;
        if(!wr(a,TG_AUX_CONTROL,ctl|TG_AUX_PENDING))return TG_AUX_IO_ERROR;
        enum tg_dpaux_result result=idle(a,!cleanup);
        if(result!=TG_AUX_OK)return result;
        if(!rd(a,TG_AUX_STATUS,&status))return TG_AUX_IO_ERROR;
        a->status=status;
        if(!(status&TG_AUX_HPD))return TG_AUX_UNPLUGGED;
        if(status&0xf00) {
            if(errors++>=3)return (status&0x100)?TG_AUX_TIMEOUT:TG_AUX_IO_ERROR;
        }else {
            unsigned reply=(status>>16)&15;
            if(reply==2||reply==8) {
                if(defers++>=7)return TG_AUX_DEFER_LIMIT;
            }else if(reply==1||reply==4)return TG_AUX_NACK;
            else if(reply)return TG_AUX_PROTOCOL;
            else {
                if(cmd&1) {
                    unsigned count=status&255;
                    if(count>size||(size&&!count))return TG_AUX_PROTOCOL;
                    uint8_t bytes[16];
                    for(unsigned i=0;i<4;++i) {
                        uint32_t word;if(!rd(a,TG_AUX_READ_DATA(i),&word))return TG_AUX_IO_ERROR;
                        for(unsigned j=0;j<4;++j)bytes[i*4+j]=(uint8_t)(word>>(j*8));
                    }
                    if(count)memcpy(data,bytes,count);*actual=count;
                }else *actual=size;
                if(cmd==0||cmd==1)a->mot=false;
                return TG_AUX_OK;
            }
        }
        a->io.delay_us(a->io.context,400);
    }
}
enum tg_dpaux_result tg_dpaux_read(struct tg_dpaux *a,uint32_t address,uint8_t *data,uint32_t size)
{
    if(!data||!size||address>0xfffff||size>0x100000-address)return TG_AUX_INVALID;
    while(size) {
        unsigned n=size>16?16:size,done;
        enum tg_dpaux_result r=transfer(a,9,address,data,n,&done,false);
        if(r!=TG_AUX_OK)return r;
        size-=done;address+=done;data+=done;
    }return TG_AUX_OK;
}
static enum tg_dpaux_result native_write(struct tg_dpaux *a,uint32_t address,const uint8_t *data,uint32_t size,bool cleanup)
{
    if(!data||!size||address>0xfffff||size>0x100000-address)return TG_AUX_INVALID;
    while(size) {
        uint8_t bytes[16];unsigned n=size>16?16:size,done;memcpy(bytes,data,n);
        enum tg_dpaux_result r=transfer(a,8,address,bytes,n,&done,cleanup);
        if(r!=TG_AUX_OK)return r;
        size-=done;address+=done;data+=done;
    }return TG_AUX_OK;
}
enum tg_dpaux_result tg_dpaux_write(struct tg_dpaux *a,uint32_t address,const uint8_t *data,uint32_t size)
{return native_write(a,address,data,size,false);}
enum tg_dpaux_result tg_dpaux_retire_write(struct tg_dpaux *a,uint32_t address,const uint8_t *data,uint32_t size)
{return native_write(a,address,data,size,true);}
static enum tg_dpaux_result stop_i2c(struct tg_dpaux *a)
{
    enum tg_dpaux_result r=idle(a,false);if(r!=TG_AUX_OK)return r;
    bool hpd;r=tg_dpaux_hpd(a,&hpd);if(r!=TG_AUX_OK)return r;
    if(!hpd){a->mot=a->segment=false;return TG_AUX_OK;}
    unsigned done;
    if(a->mot){r=transfer(a,1,0x50,0,0,&done,true);if(r!=TG_AUX_OK)return r;}
    if(a->segment){uint8_t zero=0;r=transfer(a,0,0x30,&zero,1,&done,true);if(r!=TG_AUX_OK)return r;a->segment=false;}
    return TG_AUX_OK;
}
enum tg_dpaux_result tg_dpaux_quiesce(struct tg_dpaux *a)
{return !a||!a->owned?TG_AUX_INVALID:stop_i2c(a);}
enum tg_dpaux_result tg_dpaux_edid_block(struct tg_dpaux *a,unsigned block,uint8_t data[128])
{
    if(!a||!a->ready||!data||block>255)return TG_AUX_INVALID;
    unsigned done;uint8_t offset=(uint8_t)((block&1)*128),segment=(uint8_t)(block/2);
    enum tg_dpaux_result r=stop_i2c(a);if(r!=TG_AUX_OK)return r;
    if(segment) {
        a->segment=true; /* even a failed write may change the E-DDC segment */
        r=transfer(a,0,0x30,&segment,1,&done,false);if(r!=TG_AUX_OK)goto out;
    }
    r=transfer(a,4,0x50,&offset,1,&done,false);if(r!=TG_AUX_OK)goto out;
    for(unsigned pos=0;pos<128;) {
        unsigned n=128-pos>16?16:128-pos;
        r=transfer(a,5,0x50,data+pos,n,&done,false);if(r!=TG_AUX_OK)goto out;
        pos+=done;
    }
out:
    {
        enum tg_dpaux_result cleanup=stop_i2c(a);
        return cleanup==TG_AUX_OK?r:cleanup;
    }
}
enum tg_dpaux_result tg_dpaux_close(struct tg_dpaux *a)
{
    if(!a)return TG_AUX_INVALID;if(!a->owned)return TG_AUX_OK;
    enum tg_dpaux_result r=stop_i2c(a);if(r!=TG_AUX_OK)return r;
    uint32_t v;
    if(!wr(a,TG_AUX_SPARE,a->spare|1u)||!wr(a,TG_AUX_PAD,a->pad)||!wr(a,TG_AUX_SPARE,a->spare)||
       !wr(a,TG_AUX_ADDRESS,a->address)||!wr(a,TG_AUX_CONTROL,a->control)||
       !wr(a,TG_AUX_HPD_CONFIG,a->hpd_config)||!wr(a,TG_AUX_HPD_IRQ_CONFIG,a->hpd_irq_config)||
       !rd(a,TG_AUX_SPARE,&v)||v!=a->spare||!rd(a,TG_AUX_PAD,&v)||v!=a->pad||
       !rd(a,TG_AUX_ADDRESS,&v)||v!=a->address||!rd(a,TG_AUX_CONTROL,&v)||v!=a->control||
       !rd(a,TG_AUX_HPD_CONFIG,&v)||v!=a->hpd_config||
       !rd(a,TG_AUX_HPD_IRQ_CONFIG,&v)||v!=a->hpd_irq_config)
        return TG_AUX_IO_ERROR;
    a->ready=a->owned=false;return TG_AUX_OK;
}
