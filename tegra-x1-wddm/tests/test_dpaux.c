/* MMIO/AUX sink model. Does not execute display hardware. */
#include "../platform/t210_dpaux.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
struct model {
    uint32_t regs[128];uint64_t time;unsigned ops,writes,requests;
    unsigned fail_at,after,defers,hwerrors,reply,short_read,zero_read,overread;
    unsigned busy,unplug_at,cancel,offset,segment;
    uint8_t dpcd[1<<20],edid[512];
};
static struct model m;static struct tg_dpaux a;
static void finish(void)
{
    unsigned cmd=(m.regs[TG_AUX_CONTROL]>>12)&15,size=(m.regs[TG_AUX_CONTROL]&0xff)+1,addr=m.regs[TG_AUX_ADDRESS];
    if(m.regs[TG_AUX_CONTROL]&0x100)size=0;
    assert(size<=16);uint32_t stat=TG_AUX_HPD;unsigned reply=m.reply;
    if(m.defers){--m.defers;reply=2;}if(m.hwerrors){--m.hwerrors;stat|=0x100;}
    stat|=reply<<16;
    if(!reply&&!(stat&0xf00)) {
        uint8_t data[16]={0};
        for(unsigned i=0;i<16;++i)data[i]=(uint8_t)(m.regs[TG_AUX_WRITE_DATA(i/4)]>>(8*(i%4)));
        if(cmd==8)memcpy(m.dpcd+addr,data,size);
        else if(cmd==0||cmd==4){if(addr==0x30){assert(size==1);m.segment=data[0];}else if(addr==0x50&&size){assert(size==1);m.offset=data[0];}}
        else if(cmd&1) {
            unsigned n=m.zero_read?0:m.overread?size+1:m.short_read&&size>3?3:size;
            stat|=n;memset(data,0,sizeof(data));
            if(n<=16){
                if(cmd==9)memcpy(data,m.dpcd+addr,n);
                else if(size){assert(m.segment*256+m.offset+n<=512);memcpy(data,m.edid+m.segment*256+m.offset,n);m.offset=(m.offset+n)&255;}
                for(unsigned i=0;i<4;++i)m.regs[TG_AUX_READ_DATA(i)]=(uint32_t)data[i*4]|((uint32_t)data[i*4+1]<<8)|((uint32_t)data[i*4+2]<<16)|((uint32_t)data[i*4+3]<<24);
            }
        }
    }
    m.regs[TG_AUX_STATUS]=stat;m.regs[TG_AUX_CONTROL]&=~TG_AUX_PENDING;
    if(m.unplug_at&&m.requests>=m.unplug_at)m.regs[TG_AUX_STATUS]&=~TG_AUX_HPD;
}
static bool read32(void *ctx,uint32_t r,uint32_t *out)
{
    assert(ctx==&m&&r<128);if(++m.ops==m.fail_at)return false;
    if(r==TG_AUX_CONTROL&&(m.regs[r]&TG_AUX_PENDING)&&!m.busy)finish();
    *out=m.regs[r];return true;
}
static bool write32(void *ctx,uint32_t r,uint32_t v)
{
    assert(ctx==&m&&r<128);bool bad=++m.ops==m.fail_at;++m.writes;
    if(!bad||m.after){
        if(r==TG_AUX_STATUS)m.regs[r]&=~(v&0xf00);
        else {m.regs[r]=v;if(r==TG_AUX_CONTROL&&(v&TG_AUX_PENDING))++m.requests;}
    }return !bad;
}
static uint64_t now(void *ctx){assert(ctx==&m);return m.time;}
static void delay(void *ctx,uint32_t us){assert(ctx==&m);m.time+=us;}
static bool cancelled(void *ctx){assert(ctx==&m);return m.cancel!=0;}
static struct tg_dpaux_io io={&m,read32,write32,now,delay,cancelled};
static void reset(void)
{
    memset(&a,0,sizeof(a));memset(&m,0,sizeof(m));m.regs[TG_AUX_STATUS]=TG_AUX_HPD;
    m.regs[TG_AUX_CONTROL]=0x200;m.regs[TG_AUX_ADDRESS]=0x45;m.regs[TG_AUX_PAD]=0xa500c001;m.regs[TG_AUX_SPARE]=0x53;
    m.regs[TG_AUX_HPD_CONFIG]=0x12345678;m.regs[TG_AUX_HPD_IRQ_CONFIG]=0x55;
    for(unsigned i=0;i<sizeof(m.edid);++i)m.edid[i]=(uint8_t)(i*7+i/128);
    for(unsigned i=0;i<sizeof(m.dpcd);++i)m.dpcd[i]=(uint8_t)(i^0xa5);
}
static void open_aux(void){assert(tg_dpaux_open(&a,&io,false)==TG_AUX_OK);assert(a.owned&&a.ready);assert(m.regs[TG_AUX_PAD]==0xa50024c2&&m.regs[TG_AUX_SPARE]==0x52);assert(m.regs[TG_AUX_HPD_CONFIG]==(250u|(2000u<<16))&&m.regs[TG_AUX_HPD_IRQ_CONFIG]==250);}
static void close_aux(void){assert(tg_dpaux_close(&a)==TG_AUX_OK);assert(!a.owned&&!a.ready);assert(m.regs[TG_AUX_PAD]==0xa500c001&&m.regs[TG_AUX_SPARE]==0x53&&m.regs[TG_AUX_CONTROL]==0x200&&m.regs[TG_AUX_ADDRESS]==0x45);assert(m.regs[TG_AUX_HPD_CONFIG]==0x12345678&&m.regs[TG_AUX_HPD_IRQ_CONFIG]==0x55);}
#ifndef TEST_DPAUX_MODEL_ONLY
int main(void)
{
    uint8_t b[132],v[40];reset();assert(tg_dpaux_open(&a,&io,true)==TG_AUX_OK&&m.regs[TG_AUX_PAD]==0xa50023a2);close_aux();
    reset();open_aux();assert(tg_dpaux_read(&a,0x123,b,40)==TG_AUX_OK);assert(!memcmp(b,m.dpcd+0x123,40));
    memset(v,0x3a,sizeof(v));assert(tg_dpaux_write(&a,0x220,v,40)==TG_AUX_OK);assert(!memcmp(v,m.dpcd+0x220,40));close_aux();
    for(unsigned block=0;block<4;++block){reset();open_aux();memset(b,0xe5,sizeof(b));assert(tg_dpaux_edid_block(&a,block,b+2)==TG_AUX_OK);assert(b[0]==0xe5&&b[1]==0xe5&&b[130]==0xe5&&b[131]==0xe5);assert(!memcmp(b+2,m.edid+block*128,128));assert(!a.mot&&!a.segment&&!m.segment);close_aux();}
    reset();open_aux();m.short_read=1;assert(tg_dpaux_read(&a,0x200,b,40)==TG_AUX_OK);assert(!memcmp(b,m.dpcd+0x200,40));assert(tg_dpaux_edid_block(&a,3,b)==TG_AUX_OK&&!memcmp(b,m.edid+384,128));close_aux();
    reset();open_aux();m.defers=7;assert(tg_dpaux_read(&a,0,b,1)==TG_AUX_OK&&m.requests==8&&m.time==2800);close_aux();
    reset();open_aux();m.defers=8;assert(tg_dpaux_read(&a,0,b,1)==TG_AUX_DEFER_LIMIT&&m.requests==8);m.defers=0;close_aux();
    reset();open_aux();m.hwerrors=3;assert(tg_dpaux_read(&a,0,b,1)==TG_AUX_OK&&m.requests==4);close_aux();
    reset();open_aux();m.hwerrors=4;assert(tg_dpaux_read(&a,0,b,1)==TG_AUX_TIMEOUT&&m.requests==4);m.hwerrors=0;close_aux();
    for(unsigned reply=1;reply<16;++reply)if(reply!=2&&reply!=8){reset();open_aux();m.reply=reply;enum tg_dpaux_result r=tg_dpaux_read(&a,0,b,1);assert(r==(reply==1||reply==4?TG_AUX_NACK:TG_AUX_PROTOCOL));assert(m.requests==1);m.reply=0;close_aux();}
    reset();open_aux();m.zero_read=1;assert(tg_dpaux_read(&a,0,b,1)==TG_AUX_PROTOCOL);m.zero_read=0;m.overread=1;assert(tg_dpaux_read(&a,0,b,16)==TG_AUX_PROTOCOL);m.overread=0;close_aux();
    reset();open_aux();m.busy=1;assert(tg_dpaux_read(&a,0,b,1)==TG_AUX_TIMEOUT&&a.pending&&m.requests==1&&m.time==1000000);assert(tg_dpaux_write(&a,0,v,1)==TG_AUX_BUSY&&m.requests==1);assert(tg_dpaux_close(&a)==TG_AUX_TIMEOUT&&a.owned);m.busy=0;close_aux();
    reset();open_aux();m.cancel=1;assert(tg_dpaux_read(&a,0,b,1)==TG_AUX_CANCELLED&&!m.requests);close_aux();
    reset();open_aux();m.unplug_at=2;assert(tg_dpaux_edid_block(&a,0,b)==TG_AUX_UNPLUGGED);assert(!a.mot&&!a.pending);close_aux();
    reset();m.regs[TG_AUX_CONTROL]|=TG_AUX_PENDING;m.busy=1;assert(tg_dpaux_open(&a,&io,false)==TG_AUX_BUSY&&!a.owned&&!m.writes);
    reset();m.regs[TG_AUX_INTR_ENABLE]=1;assert(tg_dpaux_open(&a,&io,false)==TG_AUX_BUSY&&!m.writes);
    reset();open_aux();unsigned before=m.ops;assert(tg_dpaux_read(&a,0xfffff,b,2)==TG_AUX_INVALID&&m.ops==before);assert(tg_dpaux_edid_block(&a,256,b)==TG_AUX_INVALID&&m.ops==before);close_aux();
    /* Every read/write failure in acquisition, E-DDC segment+MOT data+STOP,
     * and restoration, before and after a write's side effect. */
    reset();open_aux();assert(tg_dpaux_edid_block(&a,3,b)==TG_AUX_OK);close_aux();unsigned steps=m.ops,controls=0;
    for(unsigned effect=0;effect<2;++effect)for(unsigned f=1;f<=steps;++f){
        reset();m.fail_at=f;m.after=effect;enum tg_dpaux_result r=tg_dpaux_open(&a,&io,false);
        if(r==TG_AUX_OK)r=tg_dpaux_edid_block(&a,3,b);
        if(r==TG_AUX_OK)r=tg_dpaux_close(&a);
        assert(r!=TG_AUX_OK);m.fail_at=0;
        if(a.owned)close_aux();else assert(!m.writes);
        ++controls;
    }
    printf("DPAUX: native/EDID segments, short reads, DEFER/error bounds, HPD/cancel, pending-owner retention, original-state restore and %u I/O faults PASS (CPU register model)\n",controls);
}

#endif
