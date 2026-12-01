/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TG_T210_DOCK_CLOCK_H
#define TG_T210_DOCK_CLOCK_H
#include <stdint.h>
#include <stdbool.h>

enum tg_dock_block { TG_DOCK_CAR,TG_DOCK_PMC,TG_DOCK_MC };
struct tg_dock_clock_io {
    void *context;
    bool (*read32)(void *,enum tg_dock_block,uint32_t,uint32_t *);
    bool (*write32)(void *,enum tg_dock_block,uint32_t,uint32_t);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *,uint32_t);
    bool (*cancelled)(void *);
};
enum tg_dock_clock_result { TG_DOCK_CLOCK_OK,TG_DOCK_CLOCK_INVALID,TG_DOCK_CLOCK_BUSY,
    TG_DOCK_CLOCK_IO,TG_DOCK_CLOCK_TIMEOUT,TG_DOCK_CLOCK_CANCELLED,TG_DOCK_CLOCK_CONFIGURATION };
struct tg_dock_clock {
    struct tg_dock_clock_io io;
    uint32_t pll[12],source[2],gates[4],flush,dpd,sample,timer,level2;
    unsigned board;
    enum tg_dock_clock_result error;
    bool owned,ready,disb_on,pad_dirty,slcg_dirty;
};
/* Parent serializes CAR/PMC/MC commands with the adapter's other engines.
 * Requires the acquired internal panel's shared SOR/DISA domain to be on;
 * never resets/gates that domain or DSI. External head is a cold handoff:
 * DCB/SOR1/AUX1 in reset, PLLD2/PLLDP disabled, no live SOR0 consumer.
 * SwitchFan LDO8 token is acquired/enabled before start, released after stop.
 * Failure can leave owned set. Keep resources and retry stop in that case.
 */
enum tg_dock_clock_result tg_dock_clock_start(struct tg_dock_clock *,const struct tg_dock_clock_io *,unsigned board);
enum tg_dock_clock_result tg_dock_clock_stop(struct tg_dock_clock *);
bool tg_dock_clock_pad(void *,bool up);
bool tg_dock_clock_spread(void *,bool enable);
/* SOR pad has been powered/calibrated, link training has not started. */
bool tg_dock_clock_macro(struct tg_dock_clock *,bool use_macro);
#endif
