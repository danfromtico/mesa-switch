/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_PANEL_SNAPSHOT_H
#define TG_GPU_PANEL_SNAPSHOT_H
#include <stdint.h>

/* One privileged, read-only D3DKMT_ESCAPE_DRIVERPRIVATE request. No caller
 * address, offset, register selector or GPU command is accepted. Samples are
 * observations of the active backing, not a GPU fence or physical-screen pass.
 */
#define TG_GPU_PANEL_SNAPSHOT_MAGIC 0x53504754u
#define TG_GPU_PANEL_SNAPSHOT_VERSION 1u
#define TG_GPU_PANEL_SNAPSHOT_STABLE 1u
#define TG_GPU_PANEL_SNAPSHOT_LAYOUT 2u
#define TG_GPU_PANEL_SNAPSHOT_PIXELS 4u

struct tg_gpu_panel_snapshot {
    uint32_t magic, version, size, flags;
    uint32_t luid_low;
    int32_t luid_high;
    uint32_t path_rotation, source_visible, target_active;
    uint32_t state_control_before, state_control_after, interrupt_status, underflow;
    uint32_t options, pitch, h_offset, v_offset, surface_kind;
    uint32_t output_size, prescaled_size, dda, panel_active;
    uint64_t address, pending_address, displayed_address;
    uint64_t pending_present, displayed_present;
    uint32_t rotation, width, height, reserved;
    struct { uint32_t x, y, bgra; } pixels[4];
};

/* v2 adds scalar copies of the exact OS binding descriptions. No allocation
 * pointer is retained or dereferenced by the reader. v1 remains supported. */
#define TG_GPU_PANEL_SNAPSHOT_VERSION2 2u
enum tg_gpu_panel_binding_origin {
    TG_GPU_PANEL_BINDING_UNKNOWN, TG_GPU_PANEL_BINDING_LEGACY,
    TG_GPU_PANEL_BINDING_MPO, TG_GPU_PANEL_BINDING_POST
};
struct tg_gpu_panel_storage {
    uint32_t width, height, pitch, rotation, mode_rotation, plane_rotation, origin;
};
struct tg_gpu_panel_binding_snapshot {
    uint64_t address, present, submission;
    struct tg_gpu_panel_storage storage;
    uint32_t physical_rotation, visible, reserved;
};
struct tg_gpu_panel_snapshot_v2 {
    struct tg_gpu_panel_snapshot base;
    struct tg_gpu_panel_binding_snapshot pending, displayed;
    uint64_t next_submission, completed_submission;
};
#endif
