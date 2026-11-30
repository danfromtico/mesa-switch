/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TG_T210_DP_LINK_H
#define TG_T210_DP_LINK_H
#include "t210_dpaux.h"

/* Values match the Battery dock-status v1 board field. Hoag=1 has no DP. */
enum tg_dp_board { TG_DP_ICOSA=0,TG_DP_IOWA=2,TG_DP_AULA=3 };
struct tg_dp_drive { uint8_t current,pre,post,tx_pu; };
bool tg_dp_drive_config(unsigned board,unsigned vs,unsigned pe,unsigned pc,struct tg_dp_drive *);
struct tg_dp_link_io {
    void *context;
    /* The parent already owns the SOR1 clock/rail/reset lease and a detached
     * display head. configure changes only this link's rate/lane settings. */
    bool (*configure)(void *,unsigned rate,unsigned lanes,bool enhanced,bool spread);
    bool (*pattern)(void *,unsigned pattern,unsigned lanes);
    bool (*drive)(void *,const struct tg_dp_drive *,unsigned lanes);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *,uint32_t);
    bool (*cancelled)(void *);
};
enum tg_dp_link_phase { TG_DP_OFF,TG_DP_CLOCK_RECOVERY,TG_DP_EQUALIZATION,TG_DP_READY,TG_DP_FAILED };
enum tg_dp_link_result { TG_DP_OK,TG_DP_WAIT,TG_DP_INVALID,TG_DP_IO_ERROR,TG_DP_AUX_ERROR,
    TG_DP_TIMEOUT,TG_DP_BAD_PEER,TG_DP_BANDWIDTH,TG_DP_CANCELLED,TG_DP_TRAINING_FAILED };
struct tg_dp_link {
    struct tg_dp_link_io io;
    struct tg_dpaux *aux;
    unsigned board,lanes,rate,max_rate,pixel_khz,phase,cr_attempts,cr_same,eq_attempts;
    unsigned aux_interval,tps,cr_mask;
    uint8_t vs[4],pe[4],pc[4],sink_power;
    uint64_t due,deadline;
    enum tg_dpaux_result aux_error;
    enum tg_dp_link_result error;
    bool enhanced,spread,owned,power_saved,trained;
};
/* All calls are passive and serialized. The first successful begin starts
 * full handshake training; no cached/fast training is assumed on Switch.
 * step never loops over the entire training sequence. Its parent schedules
 * another step after due, while stop/cancel always has priority.
 */
enum tg_dp_link_result tg_dp_link_begin(struct tg_dp_link *,struct tg_dpaux *,
    const struct tg_dp_link_io *,unsigned board,unsigned negotiated_lanes,unsigned pixel_khz);
enum tg_dp_link_result tg_dp_link_step(struct tg_dp_link *);
enum tg_dp_link_result tg_dp_link_stop(struct tg_dp_link *);
#endif
