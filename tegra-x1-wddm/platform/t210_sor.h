/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TG_T210_SOR_H
#define TG_T210_SOR_H
#include "t210_dp_link.h"
struct tg_sor_io {
    void *context;
    bool (*read32)(void *,uint32_t,uint32_t *);
    bool (*write32)(void *,uint32_t,uint32_t);
    /* Parent owns and snapshots the PMC pad lease. true exits DPD. */
    bool (*pad_power)(void *,bool);
    bool (*link_spread)(void *,bool); /* parent's PLLDP SSC lease */
    bool (*link_clock)(void *,bool); /* false=safe, true=calibrated SOR brick */
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *,uint32_t);
    bool (*cancelled)(void *);
};
enum tg_sor_result { TG_SOR_OK,TG_SOR_INVALID,TG_SOR_BUSY,TG_SOR_IO_ERROR,TG_SOR_TIMEOUT,TG_SOR_CANCELLED };
struct tg_sor {
    struct tg_sor_io io;
    uint32_t saved[18];
    unsigned board,lanes,rate;
    enum tg_sor_result error;
    bool owned,ready,dirty,powered,lanes_dirty,pad_dirty;
};
/* Cold SOR1 only: the parent acquired the pad rail, partition and clock,
 * proved that the external head has no prior owner, and reset SOR1. A live
 * port or attached head is rejected without writes. Port A within SOR1 is
 * register bank 0, not bank 1. */
enum tg_sor_result tg_sor_open(struct tg_sor *,const struct tg_sor_io *,unsigned board);
enum tg_sor_result tg_sor_close(struct tg_sor *);
/* Hardware callbacks for tg_dp_link_io. PLLDP remains 270 MHz under the
 * parent lease. spread must match that lease's actual SSC setting. */
bool tg_sor_configure(void *,unsigned rate,unsigned lanes,bool enhanced,bool spread);
bool tg_sor_pattern(void *,unsigned pattern,unsigned lanes);
bool tg_sor_drive(void *,const struct tg_dp_drive *,unsigned lanes);
#endif
