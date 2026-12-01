/* SPDX-License-Identifier: MIT */
#ifndef TG_AULA_DSI_H
#define TG_AULA_DSI_H
#include <stdbool.h>
#include <stdint.h>

/* Register protocol checked against Hekate 8e1392d bdk/display/di.{c,h}.
 * Windows owns only DCS packets, not the panel's power/clock initialization.
 * Frame-end is polled with its CPU interrupt masked. update_dc must serialize
 * the masked RMW with the display ISR, preserving the driver's VBlank bit.
 */
#define TG_DSI_SYNC_CONTROL 0x01u
#define TG_DSI_WRITE_DATA 0x0au
#define TG_DSI_POWER 0x0bu
#define TG_DSI_CONTROL 0x10u
#define TG_DSI_TRIGGER 0x13u
#define TG_DSI_VIDEO_CONTROL 0x4eu
#define TG_DC_BRIGHTNESS_SCRATCH 0x326u
#define TG_DC_FRAME_END (1u<<1)

struct tg_aula_dsi_io {
    void *context;
    uint32_t (*read_dsi)(void *,uint32_t);
    bool (*write_dsi)(void *,uint32_t,uint32_t);
    uint32_t (*read_dc)(void *,uint32_t);
    bool (*write_dc)(void *,uint32_t,uint32_t);
    bool (*update_dc)(void *,uint32_t,uint32_t,uint32_t);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *,uint32_t);
};
enum tg_aula_dsi_result { TG_AULA_DSI_OK, TG_AULA_DSI_INVALID, TG_AULA_DSI_BUSY,
    TG_AULA_DSI_TIMEOUT, TG_AULA_DSI_IO_ERROR };
struct tg_aula_dsi {
    struct tg_aula_dsi_io io;
    uint32_t video, sync, frame_enable;
    uint8_t boot_duty, applied_duty, pending_duty;
    bool valid, dirty, queued, packet_complete, applied_valid;
};
enum tg_aula_dsi_result tg_aula_dsi_acquire(struct tg_aula_dsi *,const struct tg_aula_dsi_io *);
enum tg_aula_dsi_result tg_aula_dsi_set(struct tg_aula_dsi *,unsigned duty);
enum tg_aula_dsi_result tg_aula_dsi_release(struct tg_aula_dsi *);
#endif
