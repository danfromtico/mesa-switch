/* SPDX-License-Identifier: MIT */
#include "../platform/aula_dsi.h"
#include "../platform/t214_dc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct model {
    uint32_t dc[4096],dsi[256],fifo[4];
    unsigned words,writes,fail_write,write_after,frames,stop_frame;
    uint64_t now,due;
};
static uint32_t rd(void *ctx,uint32_t reg){struct model*m=ctx;assert(reg<256);return m->dsi[reg];}
static bool wd(void *ctx,uint32_t reg,uint32_t value)
{
    struct model*m=ctx;bool fail=++m->writes==m->fail_write;
    assert(reg==TG_DSI_VIDEO_CONTROL||reg==TG_DSI_SYNC_CONTROL||reg==TG_DSI_WRITE_DATA);
    if(!fail||m->write_after){
        if(reg==TG_DSI_WRITE_DATA){assert(m->words<4);m->fifo[m->words++]=value;}
        else m->dsi[reg]=value;
    }
    return !fail;
}
static uint32_t rc(void *ctx,uint32_t reg)
{
    struct model*m=ctx;assert(reg<4096);
    if(reg==T214_DC_INT_STATUS && m->due && m->now>=m->due &&
       (!m->stop_frame||m->frames<m->stop_frame)){
        m->dc[reg]|=TG_DC_FRAME_END;++m->frames;m->due=0;
    }
    return m->dc[reg];
}
static bool wc(void *ctx,uint32_t reg,uint32_t value)
{
    struct model*m=ctx;bool fail=++m->writes==m->fail_write;
    assert(reg==T214_DC_INT_STATUS||reg==TG_DC_BRIGHTNESS_SCRATCH);
    if(!fail||m->write_after){
        if(reg==T214_DC_INT_STATUS){assert(value==TG_DC_FRAME_END);m->dc[reg]&=~value;m->due=m->now+16667;}
        else m->dc[reg]=value;
    }
    return !fail;
}
static bool update(void *ctx,uint32_t reg,uint32_t mask,uint32_t value)
{
    struct model*m=ctx;bool fail=++m->writes==m->fail_write;
    assert(reg==T214_DC_INT_ENABLE&&mask==TG_DC_FRAME_END&&!(value&~mask));
    // A display ISR owns the other bits; masked RMW must not undo its update.
    m->dc[reg]|=1u<<20;
    if(!fail||m->write_after)m->dc[reg]=(m->dc[reg]&~mask)|value;
    return !fail;
}
static uint64_t now(void*ctx){return ((struct model*)ctx)->now;}
static void delay(void*ctx,uint32_t us){assert(us&&us<=100000);((struct model*)ctx)->now+=us;}
static void init(struct model*m,struct tg_aula_dsi*d)
{
    memset(m,0,sizeof(*m));memset(d,0,sizeof(*d));m->now=1;
    m->dsi[TG_DSI_POWER]=1;m->dsi[TG_DSI_CONTROL]=2;m->dsi[TG_DSI_SYNC_CONTROL]=0x100;
    m->dc[T214_DC_OUTPUT_OPTIONS]=T214_DC_DSI_ENABLE;
    m->dc[T214_DC_INT_ENABLE]=m->dc[T214_DC_INT_MASK]=m->dc[T214_DC_INT_STATUS]=T214_DC_VBLANK_INT;
    m->dc[TG_DC_BRIGHTNESS_SCRATCH]=150;
    struct tg_aula_dsi_io io={m,rd,wd,rc,wc,update,now,delay};
    assert(tg_aula_dsi_acquire(d,&io)==TG_AULA_DSI_OK&&m->writes==0);
}
int main(void)
{
    struct model m;struct tg_aula_dsi d;
    init(&m,&d);assert(tg_aula_dsi_set(&d,256)==TG_AULA_DSI_INVALID&&!m.writes);
    assert(tg_aula_dsi_set(&d,150)==TG_AULA_DSI_OK&&!m.writes);
    assert(tg_aula_dsi_set(&d,255)==TG_AULA_DSI_OK&&m.words==2&&m.fifo[0]==0x339&&m.fifo[1]==0xff0751);
    unsigned steps=m.writes;
    assert(m.dc[TG_DC_BRIGHTNESS_SCRATCH]==255&&d.applied_duty==255&&!d.dirty);
    assert(m.dc[T214_DC_INT_STATUS]&T214_DC_VBLANK_INT);
    assert(m.dc[T214_DC_INT_MASK]==T214_DC_VBLANK_INT);
    assert(m.dc[T214_DC_INT_ENABLE]==(T214_DC_VBLANK_INT|(1u<<20))&&m.dsi[TG_DSI_SYNC_CONTROL]==0x100);
    m.words=0;uint64_t start=m.now;assert(tg_aula_dsi_set(&d,0)==TG_AULA_DSI_OK&&m.now-start>=100000&&m.fifo[1]==0x51);
    m.words=0;assert(tg_aula_dsi_release(&d)==TG_AULA_DSI_OK&&!d.valid&&m.dc[TG_DC_BRIGHTNESS_SCRATCH]==150);
    init(&m,&d);m.stop_frame=1;assert(tg_aula_dsi_set(&d,100)==TG_AULA_DSI_TIMEOUT&&d.dirty&&d.queued&&!d.applied_valid);
    assert(m.dc[TG_DC_BRIGHTNESS_SCRATCH]==150&&m.words==2);m.stop_frame=0;m.words=0;
    assert(tg_aula_dsi_set(&d,100)==TG_AULA_DSI_OK&&!d.dirty&&d.applied_duty==100&&m.words==0); // finishes existing packet
    for(unsigned after=0;after<2;++after)for(unsigned n=1;n<=steps;++n){
        init(&m,&d);m.fail_write=n;m.write_after=after;enum tg_aula_dsi_result result=tg_aula_dsi_set(&d,200);assert(result!=TG_AULA_DSI_OK);
        m.fail_write=0;
        if(d.queued&&!d.packet_complete){unsigned w=m.writes;assert(tg_aula_dsi_release(&d)==TG_AULA_DSI_IO_ERROR&&m.writes==w&&d.valid&&d.dirty);}
        else {m.words=0;assert(tg_aula_dsi_release(&d)==TG_AULA_DSI_OK&&!d.valid&&!d.dirty);}
        assert(m.dc[T214_DC_INT_STATUS]&T214_DC_VBLANK_INT);
    }
    init(&m,&d);m.dsi[TG_DSI_POWER]=0;assert(tg_aula_dsi_set(&d,100)==TG_AULA_DSI_IO_ERROR&&!m.writes);
    init(&m,&d);m.dc[T214_DC_INT_MASK]|=TG_DC_FRAME_END;assert(tg_aula_dsi_set(&d,100)==TG_AULA_DSI_BUSY&&!m.writes);
    printf("Aula DCS: packet/byte order, masked frame waits, preserved VBlank, off settling, restore, timeout continuation and %u write faults x2 PASS (register model only)\n",steps);
}
