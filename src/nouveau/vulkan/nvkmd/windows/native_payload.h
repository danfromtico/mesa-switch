/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_NATIVE_PAYLOAD_H
#define TG_GPU_NATIVE_PAYLOAD_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "submit_abi.h"

#define TG_GPU_INDIRECT_HEADER_BYTES \
   ((uint32_t)(sizeof(struct tg_gpu_submit_request) + sizeof(struct tg_gpu_submit_indirect)))

/* Shared by the copying API and the already-built-payload API. This is the
 * existing UMD admission check, not a substitute for KMD command validation.
 * max_written comes from the SDK's D3DDDI_MAX_WRITTEN_PRIMARIES.
 */
static inline bool
tg_native_submit_valid(uint32_t context, uint64_t address, uint32_t bytes,
                       const struct tg_gpu_submit_indirect *indirect,
                       uint32_t count, const uint32_t *allocations,
                       uint32_t max_written)
{
   if (!context || !address || !bytes || (bytes & 3u) ||
       bytes > TG_GPU_SUBMIT_MAX_BYTES || count > max_written ||
       (count && !allocations))
      return false;
   if (indirect && (!indirect->address || (indirect->address & 3u) ||
       !indirect->bytes || (indirect->bytes & 3u) ||
       indirect->bytes > TG_GPU_SUBMIT_MAX_BYTES ||
       (indirect->suffix_offset & 3u) || indirect->suffix_offset >= bytes))
      return false;

   for (uint32_t i = 0; i < count; i++) {
      if (!allocations[i])
         return false;
      for (uint32_t j = 0; j < i; j++)
         if (allocations[i] == allocations[j])
            return false;
   }
   return true;
}

/* The caller has reserved header_bytes + bytes and validated the metadata.
 * Only the header is written here; command words go straight into its tail.
 */
static inline uint32_t
tg_native_payload_write_header(void *payload, uint32_t bytes,
                               const struct tg_gpu_submit_indirect *indirect)
{
   const uint32_t header_bytes = (uint32_t)sizeof(struct tg_gpu_submit_request) +
      (indirect ? (uint32_t)sizeof(*indirect) : 0u);
   const struct tg_gpu_submit_request request = {
      .version = indirect ? TG_GPU_SUBMIT_ABI_INDIRECT : TG_GPU_SUBMIT_ABI,
      .size = header_bytes + bytes,
      .command_bytes = bytes,
      .reserved = 0,
   };
   memcpy(payload, &request, sizeof(request));
   if (indirect)
      memcpy((uint8_t *)payload + sizeof(request), indirect, sizeof(*indirect));
   return request.size;
}

/* Validate the exact serialized span, not its allocation capacity. Return the
 * command length, or zero on invalid input. memcpy permits an unaligned span
 * and avoids reading either header until its entire extent has been checked.
 */
static inline uint32_t
tg_native_payload_command_bytes(uint32_t context, uint64_t address,
                                const void *payload, uint32_t payload_bytes,
                                uint32_t count, const uint32_t *allocations,
                                uint32_t max_written)
{
   if (!payload || payload_bytes < sizeof(struct tg_gpu_submit_request))
      return 0;

   struct tg_gpu_submit_request request;
   memcpy(&request, payload, sizeof(request));
   if (request.reserved || request.size != payload_bytes)
      return 0;

   uint32_t header_bytes = sizeof(request);
   struct tg_gpu_submit_indirect indirect;
   const struct tg_gpu_submit_indirect *ind = NULL;
   if (request.version == TG_GPU_SUBMIT_ABI_INDIRECT) {
      header_bytes += sizeof(indirect);
      if (payload_bytes < header_bytes)
         return 0;
      memcpy(&indirect, (const uint8_t *)payload + sizeof(request), sizeof(indirect));
      ind = &indirect;
   } else if (request.version != TG_GPU_SUBMIT_ABI) {
      return 0;
   }

   if (!tg_native_submit_valid(context, address, request.command_bytes, ind,
                               count, allocations, max_written))
      return 0;
   /* command_bytes <= 64 KiB above, so this addition cannot overflow. */
   if (payload_bytes != header_bytes + request.command_bytes)
      return 0;
   return request.command_bytes;
}

#endif
