/* SPDX-License-Identifier: MIT
 * CPU register-bank/address model, not physical column-scan acceptance. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define DC_CHECK assert
#include "dc_model.h"

static void check_pixels(const struct display_model *m, unsigned rotation)
{
    const uint32_t options = m->active[T214_DC_WIN_A_OPTIONS];
    const uint32_t pitch = m->active[T214_DC_WIN_A_STRIDE];
    const uint32_t h = m->active[T214_DC_WIN_A_H_OFFSET];
    const uint32_t v = m->active[T214_DC_WIN_A_V_OFFSET];
    const bool column = (options & T214_DC_WIN_SCAN_COLUMN) != 0;
    for (unsigned y = 0; y < 1280; ++y) for (unsigned x = 0; x < 720; ++x) {
        const unsigned dx = column ? y : x, dy = column ? x : y;
        const uint64_t offset = (options & T214_DC_WIN_H_DECREMENT ? h - dx * 4u - 3u : h + dx * 4u) +
            (uint64_t)(options & T214_DC_WIN_V_DECREMENT ? v - dy : v + dy) * pitch;
        const unsigned sx = rotation == 1 ? 1279-y : rotation == 2 ? 719-x : rotation == 3 ? y : x;
        const unsigned sy = rotation == 1 ? x : rotation == 2 ? 1279-y : rotation == 3 ? 719-x : y;
        assert(offset == ((uint64_t)sy * (column ? 1280 : 720) + sx) * 4);
        assert(offset + 4 <= T214_GPU_POST_FB_SIZE);
    }
}

int main(void)
{
    static struct display_model m;
    initialize(&m);
    struct tg_t214_dc dc = {0};
    const struct tg_t214_dc_io io = {&m, read_reg, write_reg};
    assert(tg_t214_dc_acquire(&dc, &io) == TG_T214_DC_OK);
    latch(&m, true);
    const unsigned bits[] = {0, 0x11, 5, 0x14}, pitch[] = {2880,5120,2880,5120};
    const unsigned h[] = {0,5119,2879,0}, v[] = {0,0,1279,719};
    for (unsigned r=0; r<4; ++r) {
        struct tg_t214_dc_layout l;
        assert(tg_t214_dc_get_layout(r, &l));
        assert(l.options==bits[r] && l.pitch==pitch[r] && l.h_offset==h[r] && l.v_offset==v[r]);
        struct tg_t214_dc_scanout next = {.address=0xc1000000, .visible=true, .rotation=r};
        assert(tg_t214_dc_queue_surface(&dc, &next, false)==TG_T214_DC_OK);
        latch(&m, true);
        check_pixels(&m, r);
        for (unsigned q=0; q<4; ++q) for (unsigned visible=0; visible<2; ++visible) {
            /* Return to r, then change layout/enable on the same address. */
            next.rotation=r;next.visible=true;
            assert(tg_t214_dc_queue_surface(&dc,&next,false)==TG_T214_DC_OK);latch(&m,true);
            next.rotation=q;next.visible=visible!=0;
            assert(tg_t214_dc_queue_surface(&dc,&next,true)==TG_T214_DC_OK);
            struct tg_t214_dc_scanout active;
            assert(!tg_t214_dc_latched_surface(&dc,&active));
            assert(tg_t214_dc_queue_surface(&dc,&next,false)==TG_T214_DC_BUSY);
            latch(&m,false);
            const bool hblank=r==q && visible;
            assert(tg_t214_dc_latched_surface(&dc,&active)==hblank);
            latch(&m,true);
            assert(tg_t214_dc_latched_surface(&dc,&active));
            assert(active.address==next.address && active.rotation==next.rotation && active.visible==next.visible);
            check_pixels(&m,q);
        }
    }
    const unsigned fields[]={T214_DC_WIN_A_BYTE_SWAP,T214_DC_WIN_A_BUFFER,T214_DC_WIN_A_COLOR,
        T214_DC_WIN_A_POSITION,T214_DC_WIN_A_SIZE,T214_DC_WIN_A_PRESCALED,
        T214_DC_WIN_A_H_INITIAL_DDA,T214_DC_WIN_A_V_INITIAL_DDA,T214_DC_WIN_A_DDA,
        T214_DC_WIN_A_SURFACE_KIND,T214_DC_WIN_A_STRIDE,T214_DC_WIN_A_H_OFFSET,T214_DC_WIN_A_V_OFFSET};
    for(unsigned i=0;i<sizeof(fields)/sizeof(fields[0]);++i) {
        m.active[fields[i]]^=1;
        struct tg_t214_dc_scanout active={.address=42};
        assert(!tg_t214_dc_latched_surface(&dc,&active) && active.address==42);
        m.active[fields[i]]^=1;
        assert(m.assembly[T214_DC_STATE_ACCESS]==0);
    }
    struct tg_t214_dc_scanout bad={.address=0xc1000000,.visible=true,.rotation=4};
    const unsigned writes=m.writes;
    assert(tg_t214_dc_queue_surface(&dc,&bad,false)==TG_T214_DC_INVALID && writes==m.writes);
    /* A timed-out layout must not survive in armed registers and latch after
     * its failing DDI returns. Both allocations remain pinned in this model. */
    struct tg_t214_dc_scanout previous;
    assert(tg_t214_dc_latched_surface(&dc,&previous));
    const struct tg_t214_dc_scanout failed={.address=0xc1400000,.visible=true,.rotation=TG_T214_DC_CCW90};
    assert(tg_t214_dc_queue_surface(&dc,&failed,false)==TG_T214_DC_OK);
    assert(tg_t214_dc_restore_surface(&dc,&previous)==TG_T214_DC_OK);
    struct tg_t214_dc_scanout active;
    assert(!tg_t214_dc_latched_surface(&dc,&active));
    latch(&m,false);assert(!tg_t214_dc_latched_surface(&dc,&active));
    latch(&m,true);assert(tg_t214_dc_latched_surface(&dc,&active));
    assert(active.address==previous.address && active.rotation==previous.rotation && active.visible==previous.visible);
    assert(tg_t214_dc_queue_scanout(&dc,T214_GPU_POST_FB_BASE,true)==TG_T214_DC_OK);
    assert(tg_t214_dc_release(&dc)==TG_T214_DC_BUSY);latch(&m,true);
    check_pixels(&m,0);
    while(tg_t214_dc_release(&dc)==TG_T214_DC_BUSY)latch(&m,true);
    assert(!dc.owned);
    puts("PASS: four-direction full-frame fetch, 32 immediate layout/visibility transitions, bank corruption, armed cancellation and POST retirement (CPU model)");
}
