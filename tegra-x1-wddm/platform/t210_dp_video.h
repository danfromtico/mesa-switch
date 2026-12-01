/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TG_T210_DP_VIDEO_H
#define TG_T210_DP_VIDEO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Small initial SST RGB8 mode set. Mode support is intersected with the real
 * sink EDID and trained link bandwidth; a connected dock alone grants none. */
enum tg_dp_mode_id { TG_DP_720P60=1,TG_DP_1080P60=2 };
struct tg_dp_mode {unsigned id,vic,width,height,pixel_khz,h_sync,h_back,h_front,v_sync,v_back,v_front;};
struct tg_dp_tu {unsigned size,count,fraction,polarity,watermark,hblank,vblank;};
const struct tg_dp_mode *tg_dp_mode(unsigned id);
/* Complete, checksum-valid EDID blocks (including declared extensions). */
unsigned tg_dp_edid_modes(const uint8_t *,size_t);
bool tg_dp_tu_config(const struct tg_dp_mode *,unsigned link_rate,unsigned lanes,bool enhanced,struct tg_dp_tu *);
struct tg_dp_video_io {
    void *context;
    bool (*read32)(void *,bool sor,uint32_t word,uint32_t *);
    bool (*write32)(void *,bool sor,uint32_t word,uint32_t);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *,uint32_t);
    bool (*cancelled)(void *);
};
enum tg_dp_video_result { TG_DP_VIDEO_OK,TG_DP_VIDEO_INVALID,TG_DP_VIDEO_BUSY,
    TG_DP_VIDEO_IO,TG_DP_VIDEO_TIMEOUT,TG_DP_VIDEO_CANCELLED };
struct tg_dp_video {
    struct tg_dp_video_io io;
    const struct tg_dp_mode *mode;
    enum tg_dp_video_result error;
    bool owned,ready,irq;
};
/* DCB was reset by the parent; SOR1 link has completed full training.
 * Parent owns coherent/pinned physical scanout. Calls are serialized with
 * the DCB interrupt handler; start/stop/poll waits run at PASSIVE_LEVEL.
 * Failed stop retains owned until the actual detach/stop is confirmed.
 */
enum tg_dp_video_result tg_dp_video_start(struct tg_dp_video *,const struct tg_dp_video_io *,
    unsigned mode,unsigned rate,unsigned lanes,bool enhanced);
enum tg_dp_video_result tg_dp_video_stop(struct tg_dp_video *);
/* The following operations do not wait and can run under display interrupt
 * synchronization. Window A flips latch at VBlank. No synthetic completion. */
enum tg_dp_video_result tg_dp_video_queue(struct tg_dp_video *,uint64_t address,unsigned pitch,bool visible);
/* Recovery only: replace an armed request under the same interrupt lock.
 * The caller must keep both bindings alive until the replacement latches. */
enum tg_dp_video_result tg_dp_video_restore(struct tg_dp_video *,uint64_t address,unsigned pitch,bool visible);
bool tg_dp_video_latched(struct tg_dp_video *,uint64_t *address,unsigned *pitch,bool *visible);
bool tg_dp_video_vblank(struct tg_dp_video *,bool enable);
bool tg_dp_video_ack_vblank(struct tg_dp_video *);
#endif
