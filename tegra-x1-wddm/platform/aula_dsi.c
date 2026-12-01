/* SPDX-License-Identifier: MIT */
#include "aula_dsi.h"
#include "t214_dc.h"

static bool ready(const struct tg_aula_dsi_io *io)
{
    uint32_t power=io->read_dsi(io->context,TG_DSI_POWER);
    uint32_t control=io->read_dsi(io->context,TG_DSI_CONTROL);
    uint32_t output=io->read_dc(io->context,T214_DC_OUTPUT_OPTIONS);
    return power!=UINT32_MAX && (power&1) && control!=UINT32_MAX &&
        (control&2) && output!=UINT32_MAX && (output&T214_DC_DSI_ENABLE);
}

enum tg_aula_dsi_result tg_aula_dsi_acquire(struct tg_aula_dsi *d,const struct tg_aula_dsi_io *io)
{
    if(!d || !io || !io->read_dsi || !io->write_dsi || !io->read_dc ||
       !io->write_dc || !io->update_dc || !io->now_us || !io->delay_us)
        return TG_AULA_DSI_INVALID;
    if(d->valid || d->dirty)return TG_AULA_DSI_BUSY;
    if(!ready(io))return TG_AULA_DSI_INVALID;
    uint32_t video=io->read_dsi(io->context,TG_DSI_VIDEO_CONTROL);
    uint32_t sync=io->read_dsi(io->context,TG_DSI_SYNC_CONTROL);
    uint32_t trigger=io->read_dsi(io->context,TG_DSI_TRIGGER);
    uint32_t mask=io->read_dc(io->context,T214_DC_INT_MASK);
    uint32_t duty=io->read_dc(io->context,TG_DC_BRIGHTNESS_SCRATCH);
    // A live host transaction or a separately owned frame-end IRQ is not ours.
    if(video || sync==UINT32_MAX || (sync&1) || trigger==UINT32_MAX ||
       (trigger&3) || mask==UINT32_MAX || (mask&TG_DC_FRAME_END) || duty>255)
        return TG_AULA_DSI_BUSY;
    d->io=*io;d->boot_duty=d->applied_duty=(uint8_t)duty;
    d->valid=d->applied_valid=true;
    return TG_AULA_DSI_OK;
}

static enum tg_aula_dsi_result wait_frame(struct tg_aula_dsi *d)
{
    const struct tg_aula_dsi_io *io=&d->io;
    if(!io->write_dc(io->context,T214_DC_INT_STATUS,TG_DC_FRAME_END))return TG_AULA_DSI_IO_ERROR;
    uint64_t start=io->now_us(io->context);
    do {
        uint32_t status=io->read_dc(io->context,T214_DC_INT_STATUS);
        if(status==UINT32_MAX)return TG_AULA_DSI_IO_ERROR;
        if(status&TG_DC_FRAME_END)return TG_AULA_DSI_OK;
        io->delay_us(io->context,100);
    }while(io->now_us(io->context)-start<250000);
    return TG_AULA_DSI_TIMEOUT;
}

static bool restore(struct tg_aula_dsi *d)
{
    const struct tg_aula_dsi_io *io=&d->io;
    // The two source delays are minimum settling times, not tight deadlines.
    if(d->queued){
        io->delay_us(io->context,14);
        if(!io->write_dsi(io->context,TG_DSI_SYNC_CONTROL,d->sync|1))return false;
        io->delay_us(io->context,300);
        if(!io->write_dsi(io->context,TG_DSI_SYNC_CONTROL,d->sync))return false;
        io->delay_us(io->context,300);
    }
    if(!io->write_dsi(io->context,TG_DSI_VIDEO_CONTROL,d->video) ||
       !io->update_dc(io->context,T214_DC_INT_ENABLE,TG_DC_FRAME_END,d->frame_enable) ||
       !io->write_dc(io->context,T214_DC_INT_STATUS,TG_DC_FRAME_END))return false;
    uint32_t enable=io->read_dc(io->context,T214_DC_INT_ENABLE);
    if(io->read_dsi(io->context,TG_DSI_VIDEO_CONTROL)!=d->video ||
       io->read_dsi(io->context,TG_DSI_SYNC_CONTROL)!=d->sync ||
       enable==UINT32_MAX || (enable&TG_DC_FRAME_END)!=d->frame_enable)return false;
    d->dirty=false;
    return true;
}

static enum tg_aula_dsi_result finish(struct tg_aula_dsi *d)
{
    // A partial/unconfirmed FIFO write is not a completed DCS packet. Keep
    // ownership; do not append another command or claim a brightness result.
    if(d->queued && !d->packet_complete)return TG_AULA_DSI_IO_ERROR;
    if(d->queued){
        enum tg_aula_dsi_result result=wait_frame(d);
        if(result!=TG_AULA_DSI_OK)return result;
    }
    if(!restore(d))return TG_AULA_DSI_IO_ERROR;
    if(d->queued){
        if(!d->pending_duty)d->io.delay_us(d->io.context,100000); // six frames at the inherited 60 Hz
        if(!d->io.write_dc(d->io.context,TG_DC_BRIGHTNESS_SCRATCH,d->pending_duty)){
            d->applied_valid=false;d->queued=false;return TG_AULA_DSI_IO_ERROR;
        }
        d->applied_duty=d->pending_duty;d->applied_valid=true;d->queued=false;
    }
    return TG_AULA_DSI_OK;
}

enum tg_aula_dsi_result tg_aula_dsi_set(struct tg_aula_dsi *d,unsigned duty)
{
    if(!d || !d->valid || duty>255)return TG_AULA_DSI_INVALID;
    const struct tg_aula_dsi_io *io=&d->io;
    if(!ready(io))return TG_AULA_DSI_IO_ERROR;
    if(d->dirty){
        enum tg_aula_dsi_result result=finish(d);
        if(result!=TG_AULA_DSI_OK)return result;
    }
    if(d->applied_valid && duty==d->applied_duty)return TG_AULA_DSI_OK;
    uint32_t video=io->read_dsi(io->context,TG_DSI_VIDEO_CONTROL);
    uint32_t sync=io->read_dsi(io->context,TG_DSI_SYNC_CONTROL);
    uint32_t mask=io->read_dc(io->context,T214_DC_INT_MASK);
    uint32_t enable=io->read_dc(io->context,T214_DC_INT_ENABLE);
    uint32_t trigger=io->read_dsi(io->context,TG_DSI_TRIGGER);
    if(video || sync==UINT32_MAX || (sync&1) || mask==UINT32_MAX ||
       (mask&TG_DC_FRAME_END) || enable==UINT32_MAX || trigger==UINT32_MAX || (trigger&3))
        return TG_AULA_DSI_BUSY;
    d->video=video;d->sync=sync;d->frame_enable=enable&TG_DC_FRAME_END;
    d->dirty=true;d->queued=false;d->packet_complete=false;d->pending_duty=(uint8_t)duty;
    if(!io->update_dc(io->context,T214_DC_INT_ENABLE,TG_DC_FRAME_END,TG_DC_FRAME_END) ||
       !io->write_dsi(io->context,TG_DSI_VIDEO_CONTROL,1|(4u<<1)))goto before_packet_failure;
    enum tg_aula_dsi_result result=wait_frame(d);
    if(result!=TG_AULA_DSI_OK){
        return restore(d)?result:TG_AULA_DSI_IO_ERROR;
    }
    unsigned level=duty*2047u/255u;
    // Three-byte DCS payload: command 0x51, 11-bit brightness, MSB first.
    // The two FIFO writes are one video command, emitted on scanline 4.
    d->queued=true;d->applied_valid=false;
    if(!io->write_dsi(io->context,TG_DSI_WRITE_DATA,0x339) ||
       !io->write_dsi(io->context,TG_DSI_WRITE_DATA,0x51|((level>>8)<<8)|((level&255)<<16)))
        return TG_AULA_DSI_IO_ERROR;
    d->packet_complete=true;
    return finish(d);
before_packet_failure:
    (void)restore(d);
    return TG_AULA_DSI_IO_ERROR;
}

enum tg_aula_dsi_result tg_aula_dsi_release(struct tg_aula_dsi *d)
{
    if(!d)return TG_AULA_DSI_INVALID;
    if(!d->valid)return d->dirty?TG_AULA_DSI_BUSY:TG_AULA_DSI_OK;
    enum tg_aula_dsi_result result=tg_aula_dsi_set(d,d->boot_duty);
    if(result==TG_AULA_DSI_OK)d->valid=false;
    return result;
}
