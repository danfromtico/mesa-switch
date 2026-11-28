/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_INDIRECT_PAYLOAD_H
#define TG_GPU_INDIRECT_PAYLOAD_H

#include <stdlib.h>

#include "exec_transport.h"
#include "native_payload.h"

enum tg_win_payload_status {
   TG_WIN_PAYLOAD_SUCCESS,
   TG_WIN_PAYLOAD_INVALID_EXEC,
   TG_WIN_PAYLOAD_NO_MEMORY,
   TG_WIN_PAYLOAD_COPY_FAILED,
   TG_WIN_PAYLOAD_INDIRECT_NOT_LIVE,
};

struct tg_win_indirect_payload {
   struct tg_win_exec_packet packet;
   void *data;
   uint32_t size_B;
};

/* Each copy must independently look up and retain the source BO, check the
 * full range, map/copy/unmap and drop its reference. live checks only the GPU
 * parameter range; it must not read back the indirect parameters on the CPU.
 * A callback may retain a richer error in its caller-owned context.
 */
typedef bool (*tg_win_payload_copy)(void *context, uint64_t address,
                                    uint32_t bytes, void *dst);
typedef bool (*tg_win_payload_live)(void *context, uint64_t address,
                                    uint32_t bytes);

/* Build the final private payload with one allocation and one copy of each
 * CPU command slice. Parse the copied prefix, never parse then recapture the
 * source. The optional third slice can belong to a later packet rather than
 * this one; reserve its space only if it could be a valid dispatch suffix,
 * without rejecting a two-slice draw on account of that later slice.
 *
 * Success transfers data to the caller, which frees it after synchronous KMT
 * capture returns (including failure). All builder failures free it here.
 * The unused allocation capacity is never included in size_B or transmitted.
 */
static inline enum tg_win_payload_status
tg_win_indirect_payload_build(const struct tg_win_exec_slice *slices,
                              uint32_t count, tg_win_payload_copy copy,
                              tg_win_payload_live live, void *context,
                              struct tg_win_indirect_payload *out)
{
   if (!out)
      return TG_WIN_PAYLOAD_INVALID_EXEC;
   *out = (struct tg_win_indirect_payload) {
      .packet = {.status = TG_WIN_EXEC_INVALID_SLICE, .mme_slot = NVK_MME_COUNT},
   };
   if (count > 3 || !copy || !live)
      return TG_WIN_PAYLOAD_INVALID_EXEC;
   out->packet.status = tg_win_exec_check_head(slices, 0, count);
   if (out->packet.status != TG_WIN_EXEC_INDIRECT)
      return TG_WIN_PAYLOAD_INVALID_EXEC;

   uint32_t capacity = (uint32_t)slices[0].size_B;
   if (count > 2 && tg_win_exec_slice_valid_bounds(&slices[2]) &&
       !slices[2].incomplete && !slices[2].no_prefetch &&
       slices[2].size_B <= TG_GPU_SUBMIT_MAX_BYTES - capacity)
      capacity += (uint32_t)slices[2].size_B;

   void *payload = malloc(TG_GPU_INDIRECT_HEADER_BYTES + capacity);
   if (!payload)
      return TG_WIN_PAYLOAD_NO_MEMORY;
   uint32_t *words = (uint32_t *)((uint8_t *)payload + TG_GPU_INDIRECT_HEADER_BYTES);
   enum tg_win_payload_status result = TG_WIN_PAYLOAD_COPY_FAILED;
   if (!copy(context, slices[0].addr, (uint32_t)slices[0].size_B, words))
      goto fail;

   out->packet = tg_win_exec_plan_step(slices, 0, count, words);
   if (out->packet.status != TG_WIN_EXEC_INDIRECT) {
      result = TG_WIN_PAYLOAD_INVALID_EXEC;
      goto fail;
   }
   if (out->packet.command_bytes > capacity) {
      out->packet.status = TG_WIN_EXEC_OVERSIZED;
      result = TG_WIN_PAYLOAD_INVALID_EXEC;
      goto fail;
   }
   if (!live(context, out->packet.indirect.address, out->packet.indirect.bytes)) {
      result = TG_WIN_PAYLOAD_INDIRECT_NOT_LIVE;
      goto fail;
   }
   if (out->packet.indirect.suffix_offset &&
       !copy(context, slices[2].addr,
             out->packet.command_bytes - out->packet.indirect.suffix_offset,
             (uint8_t *)words + out->packet.indirect.suffix_offset))
      goto fail;

   out->size_B = tg_native_payload_write_header(payload, out->packet.command_bytes,
                                                &out->packet.indirect);
   out->data = payload;
   return TG_WIN_PAYLOAD_SUCCESS;

fail:
   free(payload);
   return result;
}

#endif
