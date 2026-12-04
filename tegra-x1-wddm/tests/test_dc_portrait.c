/* SPDX-License-Identifier: MIT */
#include "../platform/t214_dc.h"
#include "../platform/aula_dsi.h"
#include "../platform/t214_resources.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define DC_CHECK assert
#include "dc_model.h"

static void portrait(const struct display_model *m)
{
    assert(!(m->active[T214_DC_WIN_A_OPTIONS] & 0x15));
    assert(m->active[T214_DC_WIN_A_STRIDE] == 2880);
    assert(!m->active[T214_DC_WIN_A_H_OFFSET] && !m->active[T214_DC_WIN_A_V_OFFSET]);
    for (unsigned y=0; y<1280; ++y) for (unsigned x=0; x<720; ++x) {
        const uint64_t offset=(uint64_t)y*m->active[T214_DC_WIN_A_STRIDE]+4*x;
        assert(offset==((uint64_t)y*720+x)*4 && offset+4<=T214_GPU_POST_FB_SIZE);
    }
}
int main(void)
{
    static struct display_model m;
    /* Firmware's assembly bank can still describe an enabled POST window
     * while its active bank is blank. Preserve the latched visibility at
     * takeover, then exercise the ordinary visible-POST path below. */
    initialize(&m);
    m.active[T214_DC_WIN_A_OPTIONS] = 0;
    struct tg_t214_dc hidden={0};
    const struct tg_t214_dc_io hidden_io={&m,read_reg,write_reg};
    assert(tg_t214_dc_acquire(&hidden,&hidden_io)==TG_T214_DC_OK && !hidden.boot_visible);
    assert(!m.active[T214_DC_WIN_A_OPTIONS] && m.assembly[T214_DC_STATE_ACCESS]==0);
    initialize(&m);
    struct tg_t214_dc dc={0};
    const struct tg_t214_dc_io io={&m,read_reg,write_reg};
    assert(tg_t214_dc_acquire(&dc,&io)==TG_T214_DC_OK && dc.boot_visible);
    for (unsigned i=0; i<4; ++i) {
        dc.vblank=(i&2u)!=0;
        const uint32_t expected=dc.vblank ? T214_DC_VBLANK_INT : 0;
        m.assembly[T214_DC_INT_MASK]=(i&1u) ? UINT32_MAX : 0x200u;
        const uint32_t enable=(i&1u) ? 0x400u : UINT32_MAX;
        m.assembly[T214_DC_INT_ENABLE]=enable;
        const uint32_t foreign=0x600u|TG_DC_FRAME_END; /* FRAME_END is polled by Aula */
        m.assembly[T214_DC_INT_STATUS]=foreign|expected;
        assert(tg_t214_dc_ack_interrupt(&dc)==(foreign|expected));
        assert(dc.invalid_route_count==i+1 && m.assembly[T214_DC_INT_STATUS]==foreign &&
               m.assembly[T214_DC_INT_MASK]==expected && m.assembly[T214_DC_INT_ENABLE]==enable);
    }
    const unsigned before_invalid=m.writes;
    m.assembly[T214_DC_INT_STATUS]=UINT32_MAX;
    assert(!tg_t214_dc_ack_interrupt(&dc) && m.writes==before_invalid && dc.invalid_route_count==4);
    m.assembly[T214_DC_INT_STATUS]=0;
    tg_t214_dc_set_vblank(&dc,false);
    latch(&m,true);
    struct tg_t214_dc_scanout active;
    assert(tg_t214_dc_latched_surface(&dc,&active));portrait(&m);
    for(unsigned i=0;i<3;++i) {
        struct tg_t214_dc_scanout next={.address=0xc1000000+i*0x400000,.visible=true};
        assert(tg_t214_dc_queue_surface(&dc,&next,false)==TG_T214_DC_OK);
        assert(!tg_t214_dc_latched_surface(&dc,&active));
        latch(&m,false);assert(!tg_t214_dc_latched_surface(&dc,&active));
        latch(&m,true);assert(tg_t214_dc_latched_surface(&dc,&active) && active.address==next.address);
        portrait(&m);
        next.address+=0x400000;
        assert(tg_t214_dc_queue_surface(&dc,&next,true)==TG_T214_DC_OK);
        latch(&m,false);assert(tg_t214_dc_latched_surface(&dc,&active) && active.address==next.address);
        latch(&m,true);
        m.active[T214_DC_WIN_A_OPTIONS]|=0x10;
        assert(!tg_t214_dc_latched_surface(&dc,&active));
        m.active[T214_DC_WIN_A_OPTIONS]&=~0x10u;
        m.active[T214_DC_WIN_A_STRIDE]^=64;
        assert(!tg_t214_dc_latched_surface(&dc,&active));
        m.active[T214_DC_WIN_A_STRIDE]^=64;
        m.active[T214_DC_WIN_A_H_OFFSET]=4;
        assert(!tg_t214_dc_latched_surface(&dc,&active));
        m.active[T214_DC_WIN_A_H_OFFSET]=0;
        assert(m.assembly[T214_DC_STATE_ACCESS]==0);
    }
    /* A stuck ACT_REQ consumes one sample, with no polling or writes. The
     * recovery entry may replace the armed request without waiting for it. */
    const struct tg_t214_dc_scanout previous = active;
    m.assembly[T214_DC_STATE_CONTROL] = T214_DC_WIN_A_ACT_REQ;
    const unsigned before_reads=m.reads, before_writes=m.writes;
    assert(tg_t214_dc_queue_surface(&dc,&previous,false)==TG_T214_DC_BUSY);
    assert(m.reads==before_reads+1 && m.writes==before_writes);
    assert(!tg_t214_dc_latched_surface(&dc,&active));
    assert(m.reads==before_reads+2 && m.writes==before_writes);
    assert(tg_t214_dc_restore_surface(&dc,&previous)==TG_T214_DC_OK);
    assert(m.assembly[T214_DC_STATE_CONTROL] & T214_DC_WIN_A_ACT_REQ);
    assert(!tg_t214_dc_latched_surface(&dc,&active));
    latch(&m,true);
    assert(tg_t214_dc_latched_surface(&dc,&active) && active.address==previous.address);

    unsigned writes=m.writes;
    struct tg_t214_dc_scanout bad={.address=0xfff00000,.visible=true};
    assert(tg_t214_dc_queue_surface(&dc,&bad,false)==TG_T214_DC_INVALID && m.writes==writes);
    bad.address=0xc1000004;
    assert(tg_t214_dc_queue_surface(&dc,&bad,false)==TG_T214_DC_INVALID && m.writes==writes);
    assert(tg_t214_dc_queue_scanout(&dc,T214_GPU_POST_FB_BASE,true)==TG_T214_DC_OK);
    assert(tg_t214_dc_release(&dc)==TG_T214_DC_BUSY);
    latch(&m,true);portrait(&m);
    assert(tg_t214_dc_release(&dc)==TG_T214_DC_BUSY);
    latch(&m,true);assert(tg_t214_dc_release(&dc)==TG_T214_DC_OK && !dc.owned);
    puts("T214 portrait-only fetch, foreign-layout rejection, full-frame addressing and latch: PASS (model only)");
    return 0;
}
