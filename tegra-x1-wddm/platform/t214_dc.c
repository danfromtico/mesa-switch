/* SPDX-License-Identifier: MIT */
#include "t214_dc.h"
#include "t214_resources.h"
#include <stddef.h>

static uint32_t read_reg(const struct tg_t214_dc_io *io, uint32_t word)
{
    return io->read32(io->context, word);
}

static void write_reg(const struct tg_t214_dc_io *io, uint32_t word, uint32_t value)
{
    io->write32(io->context, word, value);
}

static bool activation_pending(const struct tg_t214_dc_io *io)
{
    return (read_reg(io, T214_DC_STATE_CONTROL) &
        (T214_DC_GENERAL_ACT_REQ | T214_DC_WIN_A_ACT_REQ)) != 0;
}

static void activate(const struct tg_t214_dc_io *io, uint32_t group)
{
    /* Copy assembly to the armed bank, then request the hardware latch. */
    write_reg(io, T214_DC_STATE_CONTROL, group << 8);
    (void)read_reg(io, T214_DC_STATE_CONTROL);
    write_reg(io, T214_DC_STATE_CONTROL, group);
    (void)read_reg(io, T214_DC_STATE_CONTROL);
}

bool tg_t214_dc_get_layout(enum tg_t214_dc_rotation rotation, struct tg_t214_dc_layout *layout)
{
    if (!layout || rotation < TG_T214_DC_IDENTITY || rotation > TG_T214_DC_CCW270)
        return false;
    const bool column = rotation == TG_T214_DC_CCW90 || rotation == TG_T214_DC_CCW270;
    const bool reverse_x = rotation == TG_T214_DC_CCW90 || rotation == TG_T214_DC_CCW180;
    const bool reverse_y = rotation == TG_T214_DC_CCW180 || rotation == TG_T214_DC_CCW270;
    const uint32_t width = column ? T214_DC_PANEL_HEIGHT : T214_DC_PANEL_WIDTH;
    const uint32_t height = column ? T214_DC_PANEL_WIDTH : T214_DC_PANEL_HEIGHT;
    /* Full-panel column fetch swaps source axes before prescaling. Output
     * geometry and unit DDA stay fixed. NVIDIA T210's packed-pixel decrement
     * origin is the last BYTE of the row, not the last pixel's first byte. */
    *layout = (struct tg_t214_dc_layout){width, height, width * 4u,
        (column ? T214_DC_WIN_SCAN_COLUMN : 0) |
        (reverse_x ? T214_DC_WIN_H_DECREMENT : 0) |
        (reverse_y ? T214_DC_WIN_V_DECREMENT : 0),
        reverse_x ? width * 4u - 1 : 0, reverse_y ? height - 1 : 0};
    return true;
}

bool tg_t214_dc_has_boot_mode(const struct tg_t214_dc_io *io)
{
    return !activation_pending(io) &&
        (read_reg(io, T214_DC_COMMAND) & T214_DC_MODE_MASK) == T214_DC_MODE_CONTINUOUS &&
        (read_reg(io, T214_DC_OUTPUT_OPTIONS) & T214_DC_DSI_ENABLE) != 0 &&
        read_reg(io, T214_DC_ACTIVE_SIZE) == T214_DC_PANEL_ACTIVE &&
        read_reg(io, T214_DC_SYNC_WIDTH) == T214_DC_PANEL_SYNC &&
        read_reg(io, T214_DC_BACK_PORCH) == T214_DC_PANEL_BACK &&
        read_reg(io, T214_DC_FRONT_PORCH) == T214_DC_PANEL_FRONT &&
        read_reg(io, T214_DC_WIN_A_OPTIONS) == T214_DC_WIN_ENABLE &&
        read_reg(io, T214_DC_WIN_A_BYTE_SWAP) == 0 &&
        read_reg(io, T214_DC_WIN_A_BUFFER) == 0 &&
        read_reg(io, T214_DC_WIN_A_COLOR) == T214_DC_COLOR_BGRA8888 &&
        read_reg(io, T214_DC_WIN_A_POSITION) == 0 &&
        read_reg(io, T214_DC_WIN_A_SIZE) == T214_DC_PANEL_ACTIVE &&
        read_reg(io, T214_DC_WIN_A_PRESCALED) == T214_DC_PANEL_PRESCALED &&
        read_reg(io, T214_DC_WIN_A_H_INITIAL_DDA) == 0 &&
        read_reg(io, T214_DC_WIN_A_V_INITIAL_DDA) == 0 &&
        read_reg(io, T214_DC_WIN_A_DDA) == T214_DC_DDA_IDENTITY &&
        (read_reg(io, T214_DC_WIN_A_STRIDE) & 0xffffu) == T214_DC_PANEL_PITCH &&
        read_reg(io, T214_DC_WIN_A_ADDR) == T214_GPU_POST_FB_BASE &&
        read_reg(io, T214_DC_WIN_A_ADDR_HI) == 0 &&
        read_reg(io, T214_DC_WIN_A_H_OFFSET) == 0 &&
        read_reg(io, T214_DC_WIN_A_V_OFFSET) == 0 &&
        read_reg(io, T214_DC_WIN_A_SURFACE_KIND) == 0 &&
        !activation_pending(io);
}

static uint64_t active_address(const struct tg_t214_dc_io *io, bool *visible)
{
    uint32_t access = read_reg(io, T214_DC_STATE_ACCESS);
    write_reg(io, T214_DC_STATE_ACCESS, access | T214_DC_READ_ACTIVE);
    uint32_t lo = read_reg(io, T214_DC_WIN_A_ADDR);
    uint32_t hi = read_reg(io, T214_DC_WIN_A_ADDR_HI);
    if (visible)
        *visible = (read_reg(io, T214_DC_WIN_A_OPTIONS) & T214_DC_WIN_ENABLE) != 0;
    write_reg(io, T214_DC_STATE_ACCESS, access);
    (void)read_reg(io, T214_DC_STATE_ACCESS);
    return ((uint64_t)hi << 32) | lo;
}

enum tg_t214_dc_result tg_t214_dc_acquire(struct tg_t214_dc *dc,
    const struct tg_t214_dc_io *io)
{
    if (!dc || !io || !io->read32 || !io->write32)
        return TG_T214_DC_INVALID;
    if (dc->owned || read_reg(io, T214_DC_STATE_ACCESS) != 0)
        return TG_T214_DC_BUSY;
    uint32_t mask = read_reg(io, T214_DC_INT_MASK);
    uint32_t enable = read_reg(io, T214_DC_INT_ENABLE);
    if ((mask & enable) || ((mask | enable) & T214_DC_VBLANK_INT))
        return TG_T214_DC_BUSY;
    bool boot_visible;
    if (!tg_t214_dc_has_boot_mode(io) || active_address(io, &boot_visible) != T214_GPU_POST_FB_BASE)
        return TG_T214_DC_MODE_MISMATCH;

    uint32_t act = read_reg(io, T214_DC_REG_ACT_CONTROL);
    dc->io = *io;
    dc->boot_hcounter = (act & T214_DC_WIN_A_HCOUNTER) != 0;
    dc->boot_visible = boot_visible;
    dc->vblank = false;
    dc->owned = true;
    if (dc->boot_hcounter) {
        write_reg(io, T214_DC_REG_ACT_CONTROL, act & ~T214_DC_WIN_A_HCOUNTER);
        activate(io, T214_DC_GENERAL_ACT_REQ);
    }
    return TG_T214_DC_OK;
}

void tg_t214_dc_set_vblank(struct tg_t214_dc *dc, bool enabled)
{
    if (!dc->owned || dc->vblank == enabled)
        return;
    const struct tg_t214_dc_io *io = &dc->io;
    uint32_t mask = read_reg(io, T214_DC_INT_MASK);
    uint32_t enable = read_reg(io, T214_DC_INT_ENABLE);
    if (enabled) {
        write_reg(io, T214_DC_INT_STATUS, T214_DC_VBLANK_INT);
        write_reg(io, T214_DC_INT_ENABLE, enable | T214_DC_VBLANK_INT);
        write_reg(io, T214_DC_INT_MASK, mask | T214_DC_VBLANK_INT);
    } else {
        write_reg(io, T214_DC_INT_MASK, mask & ~T214_DC_VBLANK_INT);
        write_reg(io, T214_DC_INT_ENABLE, enable & ~T214_DC_VBLANK_INT);
        write_reg(io, T214_DC_INT_STATUS, T214_DC_VBLANK_INT);
    }
    (void)read_reg(io, T214_DC_INT_STATUS);
    dc->vblank = enabled;
}

uint32_t tg_t214_dc_ack_interrupt(struct tg_t214_dc *dc)
{
    if (!dc->owned)
        return 0;
    const struct tg_t214_dc_io *io = &dc->io;
    uint32_t pending = read_reg(io, T214_DC_INT_STATUS);
    if (!pending || pending == UINT32_MAX)
        return 0;
    const uint32_t expected = dc->vblank ? T214_DC_VBLANK_INT : 0;
    uint32_t observed = pending;
    if (pending & ~expected) {
        /* Acquire requires no effective IRQ routes. An unexpected source can
         * drive the owned DC line only when both MASK and ENABLE are set.
         * Preserve masked status (notably Aula's polled FRAME_END), producer
         * enables, and unrelated routes when both route reads are valid. */
        const uint32_t mask = read_reg(io, T214_DC_INT_MASK);
        const uint32_t enable = read_reg(io, T214_DC_INT_ENABLE);
        if (mask == UINT32_MAX || enable == UINT32_MAX) {
            /* Report the observed anomaly, but W1C only our owned status:
             * Aula polls FRAME_END independently of interrupt delivery. */
            write_reg(io, T214_DC_INT_MASK, expected);
            pending &= expected;
            ++dc->invalid_route_count;
        } else {
            pending &= mask & enable;
            observed = pending;
            const uint32_t unexpected = pending & ~expected;
            if (unexpected)
                write_reg(io, T214_DC_INT_MASK, mask & ~unexpected);
        }
    }
    if (pending) {
        write_reg(io, T214_DC_INT_STATUS, pending);
        (void)read_reg(io, T214_DC_INT_STATUS);
    }
    return observed;
}

bool tg_t214_dc_ack_vblank(struct tg_t214_dc *dc)
{
    return (tg_t214_dc_ack_interrupt(dc) & T214_DC_VBLANK_INT) && dc->vblank;
}

uint64_t tg_t214_dc_active_address(struct tg_t214_dc *dc)
{
    return dc->owned ? active_address(&dc->io, NULL) : 0;
}

bool tg_t214_dc_latched_scanout(const struct tg_t214_dc *dc, uint64_t *address, bool *visible)
{
    struct tg_t214_dc_scanout scanout;
    if (!tg_t214_dc_latched_surface(dc, &scanout))
        return false;
    *address = scanout.address;
    if (visible) *visible = scanout.visible;
    return true;
}

bool tg_t214_dc_latched_surface(const struct tg_t214_dc *dc, struct tg_t214_dc_scanout *scanout)
{
    if (!dc || !dc->owned || !scanout ||
        (read_reg(&dc->io, T214_DC_STATE_CONTROL) & T214_DC_WIN_A_ACT_REQ))
        return false;
    const struct tg_t214_dc_io *io = &dc->io;
    const uint32_t access = read_reg(io, T214_DC_STATE_ACCESS);
    write_reg(io, T214_DC_STATE_ACCESS, access | T214_DC_READ_ACTIVE);
    const uint64_t address = (uint64_t)read_reg(io, T214_DC_WIN_A_ADDR) |
        (uint64_t)read_reg(io, T214_DC_WIN_A_ADDR_HI) << 32;
    const uint32_t options = read_reg(io, T214_DC_WIN_A_OPTIONS);
    const uint32_t pitch = read_reg(io, T214_DC_WIN_A_STRIDE) & 0xffffu;
    const uint32_t h_offset = read_reg(io, T214_DC_WIN_A_H_OFFSET);
    const uint32_t v_offset = read_reg(io, T214_DC_WIN_A_V_OFFSET);
    const bool geometry =
        read_reg(io, T214_DC_WIN_A_BYTE_SWAP) == 0 &&
        read_reg(io, T214_DC_WIN_A_BUFFER) == 0 &&
        read_reg(io, T214_DC_WIN_A_COLOR) == T214_DC_COLOR_BGRA8888 &&
        read_reg(io, T214_DC_WIN_A_POSITION) == 0 &&
        read_reg(io, T214_DC_WIN_A_SIZE) == T214_DC_PANEL_ACTIVE &&
        read_reg(io, T214_DC_WIN_A_PRESCALED) == T214_DC_PANEL_PRESCALED &&
        read_reg(io, T214_DC_WIN_A_H_INITIAL_DDA) == 0 &&
        read_reg(io, T214_DC_WIN_A_V_INITIAL_DDA) == 0 &&
        read_reg(io, T214_DC_WIN_A_DDA) == T214_DC_DDA_IDENTITY &&
        read_reg(io, T214_DC_WIN_A_SURFACE_KIND) == 0;
    write_reg(io, T214_DC_STATE_ACCESS, access);
    (void)read_reg(io, T214_DC_STATE_ACCESS);
    if (!geometry || (address & 0xfffu) || address < 0x80000000u ||
        address > (UINT64_C(1) << 32) - T214_GPU_POST_FB_SIZE ||
        (read_reg(io, T214_DC_STATE_CONTROL) & T214_DC_WIN_A_ACT_REQ))
        return false;
    for (unsigned r = TG_T214_DC_IDENTITY; r <= TG_T214_DC_CCW270; ++r) {
        struct tg_t214_dc_layout layout;
        (void)tg_t214_dc_get_layout((enum tg_t214_dc_rotation)r, &layout);
        if ((options & T214_DC_WIN_TRANSFORM_BITS) == layout.options &&
            pitch == layout.pitch && h_offset == layout.h_offset && v_offset == layout.v_offset) {
            *scanout = (struct tg_t214_dc_scanout){address,
                (options & T214_DC_WIN_ENABLE) != 0, (enum tg_t214_dc_rotation)r};
            return true;
        }
    }
    return false;
}

static enum tg_t214_dc_result queue_surface(struct tg_t214_dc *dc,
    const struct tg_t214_dc_scanout *scanout, bool immediate, bool restore)
{
    struct tg_t214_dc_layout layout;
    if (!dc || !dc->owned || !scanout || !tg_t214_dc_get_layout(scanout->rotation, &layout) ||
        (scanout->address & 0xfffu) || scanout->address < 0x80000000u ||
        scanout->address > (UINT64_C(1) << 32) - T214_GPU_POST_FB_SIZE)
        return TG_T214_DC_INVALID;
    const struct tg_t214_dc_io *io = &dc->io;
    if (!restore && activation_pending(io))
        return TG_T214_DC_BUSY;
    struct tg_t214_dc_scanout active = {0};
    if (!restore && !tg_t214_dc_latched_surface(dc, &active))
        return TG_T214_DC_MODE_MISMATCH;
    uint32_t options = read_reg(io, T214_DC_WIN_A_OPTIONS);
    /* Assembly and active can differ even without ACT_REQ (for example after
     * an interrupted writer). Never classify a changed armed fetch as an
     * address-only HBlank update just because the old active bank matches. */
    const bool same_layout = !restore && active.rotation == scanout->rotation &&
        (options & T214_DC_WIN_TRANSFORM_BITS) == layout.options &&
        (read_reg(io, T214_DC_WIN_A_STRIDE) & 0xffffu) == layout.pitch &&
        read_reg(io, T214_DC_WIN_A_H_OFFSET) == layout.h_offset &&
        read_reg(io, T214_DC_WIN_A_V_OFFSET) == layout.v_offset;
    const bool hcounter = immediate && same_layout &&
        scanout->visible == active.visible;
    const uint32_t act = read_reg(io, T214_DC_REG_ACT_CONTROL);
    const uint32_t next = (act & ~T214_DC_WIN_A_HCOUNTER) | (hcounter ? T214_DC_WIN_A_HCOUNTER : 0);
    uint32_t group = T214_DC_WIN_A_ACT_REQ;
    if (next != act) {
        write_reg(io, T214_DC_REG_ACT_CONTROL, next);
        group |= T214_DC_GENERAL_ACT_REQ;
    }
    write_reg(io, T214_DC_WIN_A_OPTIONS,
        (options & ~(T214_DC_WIN_ENABLE | T214_DC_WIN_TRANSFORM_BITS)) |
        layout.options | (scanout->visible ? T214_DC_WIN_ENABLE : 0));
    if (!same_layout) {
        write_reg(io, T214_DC_WIN_A_STRIDE,
            (read_reg(io, T214_DC_WIN_A_STRIDE) & 0xffff0000u) | layout.pitch);
        write_reg(io, T214_DC_WIN_A_H_OFFSET, layout.h_offset);
        write_reg(io, T214_DC_WIN_A_V_OFFSET, layout.v_offset);
    }
    write_reg(io, T214_DC_WIN_A_ADDR, (uint32_t)scanout->address);
    activate(io, group);
    return TG_T214_DC_OK;
}

enum tg_t214_dc_result tg_t214_dc_queue_surface(struct tg_t214_dc *dc,
    const struct tg_t214_dc_scanout *scanout, bool immediate)
{
    return queue_surface(dc, scanout, immediate, false);
}

enum tg_t214_dc_result tg_t214_dc_restore_surface(struct tg_t214_dc *dc,
    const struct tg_t214_dc_scanout *scanout)
{
    return queue_surface(dc, scanout, false, true);
}

enum tg_t214_dc_result tg_t214_dc_queue_flip(struct tg_t214_dc *dc, uint64_t address)
{
    if (!dc || !dc->owned) return TG_T214_DC_INVALID;
    const struct tg_t214_dc_scanout scanout = {address,
        (read_reg(&dc->io, T214_DC_WIN_A_OPTIONS) & T214_DC_WIN_ENABLE) != 0, TG_T214_DC_IDENTITY};
    return tg_t214_dc_queue_surface(dc, &scanout, false);
}

enum tg_t214_dc_result tg_t214_dc_queue_scanout(struct tg_t214_dc *dc,
    uint64_t address, bool visible)
{
    const struct tg_t214_dc_scanout scanout = {address, visible, TG_T214_DC_IDENTITY};
    return tg_t214_dc_queue_surface(dc, &scanout, false);
}

enum tg_t214_dc_result tg_t214_dc_queue_immediate(struct tg_t214_dc *dc,
    uint64_t address,bool visible)
{
    const struct tg_t214_dc_scanout scanout = {address, visible, TG_T214_DC_IDENTITY};
    return tg_t214_dc_queue_surface(dc, &scanout, true);
}

enum tg_t214_dc_result tg_t214_dc_release(struct tg_t214_dc *dc)
{
    if (!dc->owned)
        return TG_T214_DC_OK;
    const struct tg_t214_dc_io *io = &dc->io;
    struct tg_t214_dc_scanout scanout;
    if (activation_pending(io) || !tg_t214_dc_latched_surface(dc, &scanout) ||
        scanout.address != T214_GPU_POST_FB_BASE || !scanout.visible ||
        scanout.rotation != TG_T214_DC_IDENTITY)
        return TG_T214_DC_BUSY;

    uint32_t act = read_reg(io, T214_DC_REG_ACT_CONTROL);
    uint32_t boot_act = (act & ~T214_DC_WIN_A_HCOUNTER) |
        (dc->boot_hcounter ? T214_DC_WIN_A_HCOUNTER : 0);
    if (act != boot_act) {
        write_reg(io, T214_DC_REG_ACT_CONTROL, boot_act);
        activate(io, T214_DC_GENERAL_ACT_REQ);
        if (activation_pending(io))
            return TG_T214_DC_BUSY;
    }
    tg_t214_dc_set_vblank(dc, false);
    dc->owned = false;
    return TG_T214_DC_OK;
}

/* Switchroot tegra_dc_get_v_count reads DISPLAY_DBG_TIMING directly. This
 * live timing register requires neither a window selector nor a bank switch. */
uint32_t tg_t214_dc_raster_word(const struct tg_t214_dc *dc)
{
    return dc && dc->owned ? read_reg(&dc->io,T214_DC_DISPLAY_DBG_TIMING) : UINT32_MAX;
}
