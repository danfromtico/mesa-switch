/* SPDX-License-Identifier: MIT */
#ifndef T214_PTIMER_H
#define T214_PTIMER_H
#include <stdbool.h>
#include <stdint.h>

#define TG_PTIMER_HZ (UINT64_C(19200000) * 32)
#define TG_PTIMER_MASK ((UINT64_C(1) << 61) - 1)

struct tg_gpu_ptimer_calibration {
    uint64_t gpu, cpu, last_gpu;
    uint32_t epoch;
    bool sampled, verified;
};

/* The caller serializes observations of the same powered counter. Take the
 * first pair as an anchor. Keep it across short calls so frequent sampling
 * still produces a full 10 ms interval. Delta GPU is modulo its 61-bit width. */
static inline bool tg_gpu_ptimer_observe(struct tg_gpu_ptimer_calibration *c,
    uint32_t epoch, uint64_t gpu, uint64_t cpu, uint64_t qpc_hz)
{
    if (!gpu || !qpc_hz || qpc_hz > UINT64_MAX / TG_PTIMER_HZ) {
        *c = (struct tg_gpu_ptimer_calibration){0};
        return false;
    }
    bool verified = false;
    if (c->sampled && c->epoch == epoch && cpu >= c->cpu) {
        uint64_t ticks = cpu - c->cpu;
        if (ticks < (qpc_hz + 99) / 100) {
            /* Short samples preserve the anchor. A backwards or impossible
             * step, including across wrap, invalidates the qualification. */
            uint64_t step = (gpu - c->last_gpu) & TG_PTIMER_MASK;
            if (step <= TG_PTIMER_HZ / 100 + TG_PTIMER_HZ / 10000 + 32) {
                c->last_gpu = gpu;
                return c->verified;
            }
        } else {
            /* Split seconds and remainder so widely separated callbacks work
             * without overflowing the ticks * GPU frequency product. */
            uint64_t seconds = ticks / qpc_hz;
            if (seconds <= TG_PTIMER_MASK / TG_PTIMER_HZ) {
                uint64_t expected = seconds * TG_PTIMER_HZ +
                                    (ticks % qpc_hz) * TG_PTIMER_HZ / qpc_hz;
                uint64_t observed = (gpu - c->gpu) & TG_PTIMER_MASK;
                uint64_t error = observed > expected ? observed - expected : expected - observed;
                verified = expected <= TG_PTIMER_MASK && error <= expected / 100;
            }
        }
    }
    *c = (struct tg_gpu_ptimer_calibration){.gpu=gpu,.cpu=cpu,.last_gpu=gpu,.epoch=epoch,
                                            .sampled=true,.verified=verified};
    return verified;
}
#endif
