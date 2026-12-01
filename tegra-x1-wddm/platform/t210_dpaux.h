/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TG_T210_DPAUX_H
#define TG_T210_DPAUX_H
#include <stdbool.h>
#include <stdint.h>

/* DPAUX word indices, shared by T210 and T210B01. Source: NVIDIA/CTCaer
 * dc/dpaux{,_regs}.{c,h}, 76e6d48970b451c242c20f298b8d63027836bb0b.
 * Switch uses DPAUX1; clock/rail/pad ownership is supplied by its caller.
 * This is DisplayPort AUX, not a second owner of the board's SPB I2C buses.
 */
#define TG_AUX_INTR_ENABLE 0x01u
#define TG_AUX_INTR_STATUS 0x05u
#define TG_AUX_WRITE_DATA(i) (0x09u+4u*(i))
#define TG_AUX_READ_DATA(i) (0x19u+4u*(i))
#define TG_AUX_ADDRESS 0x29u
#define TG_AUX_CONTROL 0x2du
#define TG_AUX_STATUS 0x31u
#define TG_AUX_HPD_CONFIG 0x3du
#define TG_AUX_HPD_IRQ_CONFIG 0x41u
#define TG_AUX_PAD 0x49u
#define TG_AUX_SPARE 0x4du
#define TG_AUX_PENDING (1u<<16)
#define TG_AUX_HPD (1u<<28)
enum tg_dpaux_result { TG_AUX_OK, TG_AUX_INVALID, TG_AUX_BUSY, TG_AUX_IO_ERROR,
    TG_AUX_TIMEOUT, TG_AUX_UNPLUGGED, TG_AUX_NACK, TG_AUX_DEFER_LIMIT,
    TG_AUX_PROTOCOL, TG_AUX_CANCELLED };
struct tg_dpaux_io {
    void *context;
    bool (*read32)(void *,uint32_t,uint32_t *);
    bool (*write32)(void *,uint32_t,uint32_t);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *,uint32_t);
    bool (*cancelled)(void *);
};
struct tg_dpaux {
    struct tg_dpaux_io io;
    uint32_t pad,spare,control,address,status,hpd_config,hpd_irq_config;
    bool owned,ready,pending,mot,segment;
};
/* Caller serializes all entry points, owns enabled clock/reset and the
 * exclusive resource, and a validated SoC identity (B01 or T210).
 * An incomplete open or close retains owned=true until close succeeds.
 */
enum tg_dpaux_result tg_dpaux_open(struct tg_dpaux *,const struct tg_dpaux_io *,
                                   bool is_b01);
enum tg_dpaux_result tg_dpaux_close(struct tg_dpaux *);
/* Retirement remains bounded but ignores the parent's normal-work cancel
 * flag. Reconcile an interrupted transaction before restoring sink state. */
enum tg_dpaux_result tg_dpaux_quiesce(struct tg_dpaux *);
enum tg_dpaux_result tg_dpaux_retire_write(struct tg_dpaux *,uint32_t,const uint8_t *,uint32_t);
enum tg_dpaux_result tg_dpaux_hpd(struct tg_dpaux *,bool *);
enum tg_dpaux_result tg_dpaux_read(struct tg_dpaux *,uint32_t,uint8_t *,uint32_t);
enum tg_dpaux_result tg_dpaux_write(struct tg_dpaux *,uint32_t,const uint8_t *,uint32_t);
/* One 128-byte EDID block with the E-DDC segment/offset and a confirmed STOP.
 * The cache/mode consumer validates header/checksum and bounds block count.
 */
enum tg_dpaux_result tg_dpaux_edid_block(struct tg_dpaux *,unsigned,uint8_t[128]);
#endif
