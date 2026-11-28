/* SPDX-License-Identifier: MIT */
/* Actual production builder/validator, with instrumented allocation and BO
 * read callbacks. Portable CPU test; not a Windows SDK or GPU execution test.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
   fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); \
} } while (0)

static struct {
   unsigned attempts, allocations, frees, header_copies;
   size_t bytes, header_bytes;
   uint8_t *raw, *data;
   bool fail;
} heap;

static void *
payload_malloc(size_t bytes)
{
   heap.attempts++;
   CHECK(!heap.data && bytes <= 32 + 64 * 1024);
   if (heap.fail)
      return NULL;
   /* Red zones on both sides, with enough alignment for command words. */
   heap.raw = malloc(bytes + 64);
   CHECK(heap.raw);
   memset(heap.raw, 0xa5, bytes + 64);
   heap.data = heap.raw + 32;
   memset(heap.data, 0xcd, bytes);
   heap.bytes = bytes;
   heap.allocations++;
   return heap.data;
}

static void
payload_free(void *ptr)
{
   CHECK(ptr && ptr == heap.data);
   for (unsigned i = 0; i < 32; i++)
      CHECK(heap.raw[i] == 0xa5 && heap.data[heap.bytes + i] == 0xa5);
   free(heap.raw);
   heap.raw = heap.data = NULL;
   heap.frees++;
}

static void *
payload_memcpy(void *dst, const void *src, size_t bytes)
{
   heap.header_copies++;
   heap.header_bytes += bytes;
   return memcpy(dst, src, bytes);
}

/* Compile the production inline code with observable malloc/free/memcpy.
 * The rest of this test (fixtures and reference serialization) uses libc.
 */
#define malloc payload_malloc
#define free payload_free
#ifdef memcpy
#undef memcpy /* Some host SDKs provide a fortified libc macro. */
#endif
#define memcpy payload_memcpy
#include "indirect_payload.h"
#undef memcpy
#undef free
#undef malloc

#define INCR(method, count) (0x20000000u | ((count) << 16) | ((method) >> 2))
#define ONEINCR(method, count) (0xa0000000u | ((count) << 16) | ((method) >> 2))

struct source {
   uint64_t address, bytes;
   uint8_t *data;
};
struct fixture {
   struct source source[3]; /* prefix, GPU-only parameters, optional suffix */
   unsigned copies, live_checks, fail_copy;
   uint32_t copied_bytes;
   bool not_live, mutate_prefix;
};

static void
reset(void)
{
   CHECK(!heap.data && heap.allocations == heap.frees);
   memset(&heap, 0, sizeof(heap));
}

static bool
contains(const struct source *source, uint64_t address, uint32_t bytes)
{
   if (address < source->address || address - source->address >= source->bytes ||
       bytes > UINT64_MAX - address)
      return false;
   return bytes <= source->bytes - (address - source->address);
}

static bool
copy_words(void *context, uint64_t address, uint32_t bytes, void *dst)
{
   struct fixture *f = context;
   f->copies++;
   CHECK(heap.data && (uint8_t *)dst >= heap.data + TG_GPU_INDIRECT_HEADER_BYTES &&
         (uint8_t *)dst <= heap.data + heap.bytes &&
         bytes <= (size_t)(heap.data + heap.bytes - (uint8_t *)dst));
   if (f->copies == f->fail_copy)
      return false;
   for (unsigned i = 0; i < 3; i++) {
      if (!contains(&f->source[i], address, bytes))
         continue;
      CHECK(i != 1 && f->source[i].data); /* Never CPU-read indirect parameters. */
      memcpy(dst, f->source[i].data + (address - f->source[i].address), bytes);
      f->copied_bytes += bytes;
      if (i == 0 && f->mutate_prefix)
         memset(f->source[i].data, 0xff, (size_t)f->source[i].bytes);
      return true;
   }
   return false;
}

static bool
range_live(void *context, uint64_t address, uint32_t bytes)
{
   struct fixture *f = context;
   f->live_checks++;
   CHECK(address == f->source[1].address && bytes == f->source[1].bytes);
   return !f->not_live && contains(&f->source[1], address, bytes);
}

static struct fixture
fixture_for(const struct tg_win_exec_slice *slices, uint32_t count,
            uint32_t *prefix, uint32_t *suffix)
{
   struct fixture f = {
      .source = {
         {slices[0].addr, slices[0].size_B, (uint8_t *)prefix},
         {slices[1].addr, slices[1].size_B, NULL},
      },
   };
   if (count > 2)
      f.source[2] = (struct source){slices[2].addr, slices[2].size_B, (uint8_t *)suffix};
   return f;
}

/* Independent reference of the old serializer's bytes. It does not use the
 * new write_header helper, and includes the exact zero reserved field.
 */
static void
check_wire(const struct tg_win_indirect_payload *p, const uint32_t *prefix,
           uint32_t prefix_bytes, const uint32_t *suffix, uint32_t suffix_bytes)
{
   const uint32_t bytes = prefix_bytes + suffix_bytes;
   const uint32_t size = TG_GPU_INDIRECT_HEADER_BYTES + bytes;
   uint8_t *expected = malloc(size);
   CHECK(expected);
   const struct tg_gpu_submit_request request = {TG_GPU_SUBMIT_ABI_INDIRECT, size, bytes, 0};
   memcpy(expected, &request, sizeof(request));
   memcpy(expected + sizeof(request), &p->packet.indirect, sizeof(p->packet.indirect));
   memcpy(expected + TG_GPU_INDIRECT_HEADER_BYTES, prefix, prefix_bytes);
   if (suffix_bytes)
      memcpy(expected + TG_GPU_INDIRECT_HEADER_BYTES + prefix_bytes, suffix, suffix_bytes);
   CHECK(p->data == heap.data && p->size_B == size && !memcmp(expected, p->data, size));
   CHECK(heap.attempts == 1 && heap.allocations == 1 && !heap.frees);
   /* Only the two wire headers are copied by the builder. Body copies use
    * the callbacks directly into this same allocation, not a B-sized scratch.
    */
   CHECK(heap.header_copies == 2 && heap.header_bytes == TG_GPU_INDIRECT_HEADER_BYTES);
   CHECK(tg_native_payload_command_bytes(9, 0x100000, p->data, p->size_B, 0, NULL, 16) == bytes);
   free(expected);
}

static void
test_draw_and_stable_prefix(void)
{
   uint32_t prefix[] = {
      INCR(NVB06F_WFI, 1), NVB06F_WFI_SCOPE_ALL,
      ONEINCR(NVB197_CALL_MME_MACRO(NVK_MME_DRAW_INDIRECT), 12), 2, 1,
   };
   const uint32_t original[5] = {
      INCR(NVB06F_WFI, 1), NVB06F_WFI_SCOPE_ALL,
      ONEINCR(NVB197_CALL_MME_MACRO(NVK_MME_DRAW_INDIRECT), 12), 2, 1,
   };
   uint32_t later[] = {0x11223344, 0x55667788};
   struct tg_win_exec_slice slices[3] = {
      {.addr = 0x100000, .size_B = sizeof(prefix), .incomplete = true},
      {.addr = 0x200000, .size_B = 40, .no_prefetch = true},
      {.addr = 0x300000, .size_B = sizeof(later)},
   };
   for (uint32_t count = 2; count <= 3; count++) {
      reset();
      memcpy(prefix, original, sizeof(prefix));
      struct fixture f = fixture_for(slices, count, prefix, later);
      f.mutate_prefix = true; /* Parser/serializer must use the captured copy. */
      struct tg_win_indirect_payload p;
      CHECK(tg_win_indirect_payload_build(slices, count, copy_words, range_live, &f, &p) == TG_WIN_PAYLOAD_SUCCESS);
      CHECK(p.packet.consumed == 2 && p.packet.mme_slot == NVK_MME_DRAW_INDIRECT &&
            p.packet.indirect.address == slices[1].addr && p.packet.indirect.bytes == 40 &&
            !p.packet.indirect.suffix_offset);
      CHECK(f.copies == 1 && f.copied_bytes == sizeof(prefix) && f.live_checks == 1);
      CHECK(heap.bytes == TG_GPU_INDIRECT_HEADER_BYTES + sizeof(prefix) + (count == 3 ? sizeof(later) : 0));
      check_wire(&p, original, sizeof(original), NULL, 0);
      if (count == 3) {
         /* Extra capacity is not serialized and is rejected as wire length. */
         CHECK(tg_native_payload_command_bytes(9, slices[0].addr, p.data, (uint32_t)heap.bytes, 0, NULL, 16) == 0);
         for (size_t i = p.size_B; i < heap.bytes; i++) CHECK(heap.data[i] == 0xcd);
      }
      payload_free(p.data);
   }

   /* An unrelated oversized/invalid third slice must not reject a valid draw. */
   const struct tg_win_exec_slice later_cases[] = {
      {.addr = 0x300000, .size_B = UINT64_MAX - 3},
      {.addr = 0x300000, .size_B = 4, .no_prefetch = true},
      {.addr = 0x300000, .size_B = 4, .incomplete = true},
      {.addr = 0, .size_B = 0},
   };
   for (unsigned i = 0; i < sizeof(later_cases) / sizeof(later_cases[0]); i++) {
      reset(); memcpy(prefix, original, sizeof(prefix)); slices[2] = later_cases[i];
      struct fixture f = fixture_for(slices, 3, prefix, NULL);
      struct tg_win_indirect_payload p;
      CHECK(tg_win_indirect_payload_build(slices, 3, copy_words, range_live, &f, &p) == TG_WIN_PAYLOAD_SUCCESS);
      CHECK(p.packet.consumed == 2 && f.copies == 1 && heap.bytes == TG_GPU_INDIRECT_HEADER_BYTES + sizeof(prefix));
      check_wire(&p, original, sizeof(original), NULL, 0);
      payload_free(p.data);
   }
}

static void
test_xfb_macros(void)
{
   for (unsigned load = 0; load < 2; load++) {
      reset();
      uint32_t prefix[] = {
         ONEINCR(NVB197_CALL_MME_MACRO(load ? NVK_MME_XFB_COUNTER_LOAD : NVK_MME_XFB_DRAW_INDIRECT),
                 load ? 2u : 3u),
         4, 16,
      };
      const uint32_t prefix_bytes = load ? 8 : 12;
      const struct tg_win_exec_slice slices[2] = {
         {.addr = 0x100000, .size_B = prefix_bytes, .incomplete = true},
         {.addr = 0x200000, .size_B = 4, .no_prefetch = true},
      };
      struct fixture f = fixture_for(slices, 2, prefix, NULL);
      struct tg_win_indirect_payload p;
      CHECK(tg_win_indirect_payload_build(slices, 2, copy_words, range_live, &f, &p) == TG_WIN_PAYLOAD_SUCCESS);
      CHECK(p.packet.consumed == 2 && p.packet.indirect.bytes == 4 && !p.packet.indirect.suffix_offset &&
            p.packet.mme_slot == (load ? NVK_MME_XFB_COUNTER_LOAD : NVK_MME_XFB_DRAW_INDIRECT));
      CHECK(f.copies == 1 && f.copied_bytes == prefix_bytes && f.live_checks == 1);
      check_wire(&p, prefix, prefix_bytes, NULL, 0);
      payload_free(p.data);
   }
}

static void
test_dispatch_and_failures(void)
{
   uint32_t prefix[] = {INCR(NVB06F_WFI, 1), NVB06F_WFI_SCOPE_ALL,
      ONEINCR(NVB197_CALL_MME_MACRO(NVK_MME_DISPATCH_INDIRECT), 8)};
   uint32_t suffix[74];
   for (unsigned i = 0; i < 74; i++) suffix[i] = 0x13579bdfu ^ (i * 0x10203u);
   const struct tg_win_exec_slice slices[3] = {
      {.addr = 0x100000, .size_B = sizeof(prefix), .incomplete = true},
      {.addr = 0x200000, .size_B = 12, .no_prefetch = true},
      {.addr = 0x300000, .size_B = sizeof(suffix)},
   };
   for (unsigned failure = 0; failure <= 4; failure++) {
      reset();
      struct fixture f = fixture_for(slices, 3, prefix, suffix);
      heap.fail = failure == 1;
      f.fail_copy = failure == 2 ? 1 : failure == 4 ? 2 : 0;
      f.not_live = failure == 3;
      struct tg_win_indirect_payload p;
      enum tg_win_payload_status status = tg_win_indirect_payload_build(slices, 3, copy_words, range_live, &f, &p);
      CHECK(heap.attempts == 1);
      if (!failure) {
         CHECK(status == TG_WIN_PAYLOAD_SUCCESS && p.packet.consumed == 3 &&
               p.packet.mme_slot == NVK_MME_DISPATCH_INDIRECT &&
               p.packet.indirect.address == slices[1].addr && p.packet.indirect.bytes == 12 &&
               p.packet.indirect.suffix_offset == sizeof(prefix));
         CHECK(f.copies == 2 && f.copied_bytes == sizeof(prefix) + sizeof(suffix) && f.live_checks == 1);
         check_wire(&p, prefix, sizeof(prefix), suffix, sizeof(suffix));
         payload_free(p.data);
      } else {
         CHECK(!p.data && !p.size_B && !heap.data && heap.allocations == heap.frees);
         CHECK(status == (failure == 1 ? TG_WIN_PAYLOAD_NO_MEMORY :
                          failure == 3 ? TG_WIN_PAYLOAD_INDIRECT_NOT_LIVE : TG_WIN_PAYLOAD_COPY_FAILED));
         CHECK(f.copies == (failure == 1 ? 0u : failure == 4 ? 2u : 1u));
         CHECK(f.live_checks == (failure >= 3 ? 1u : 0u));
         CHECK(!heap.header_bytes);
      }
   }

   /* Missing continuation, huge suffix and unsupported prefix fail before
    * reading GPU parameters or a suffix; the allocation is still released. */
   for (unsigned bad = 0; bad < 5; bad++) {
      reset();
      struct tg_win_exec_slice invalid[3]; memcpy(invalid, slices, sizeof(invalid));
      uint32_t bad_prefix[3]; memcpy(bad_prefix, prefix, sizeof(bad_prefix));
      const uint32_t count = bad == 0 ? 2 : 3;
      if (bad == 1) invalid[2].size_B = UINT64_MAX - 3;
      if (bad == 2) invalid[2].incomplete = true;
      if (bad == 3) bad_prefix[2] = ONEINCR(NVB197_CALL_MME_MACRO(NVK_MME_DRAW), 8);
      if (bad == 4) bad_prefix[2] = 0xffffffffu;
      struct fixture f = fixture_for(invalid, count, bad_prefix, suffix);
      struct tg_win_indirect_payload p;
      CHECK(tg_win_indirect_payload_build(invalid, count, copy_words, range_live, &f, &p) == TG_WIN_PAYLOAD_INVALID_EXEC);
      CHECK(f.copies == 1 && !f.live_checks && heap.allocations == 1 && heap.frees == 1 && !p.data);
      CHECK(p.packet.status == (bad == 0 || bad == 2 ? TG_WIN_EXEC_MISSING_CONTINUATION :
            bad == 1 ? TG_WIN_EXEC_OVERSIZED : bad == 3 ? TG_WIN_EXEC_UNSUPPORTED_INDIRECT_MACRO :
            TG_WIN_EXEC_MALFORMED_PREFIX));
   }
}

static void
test_limits(void)
{
   uint32_t *prefix = calloc(TG_GPU_SUBMIT_MAX_BYTES / 4, sizeof(uint32_t));
   uint32_t *suffix = calloc(TG_GPU_SUBMIT_MAX_BYTES / 4, sizeof(uint32_t));
   CHECK(prefix && suffix);
   const unsigned last = TG_GPU_SUBMIT_MAX_BYTES / 4 - 3;
   prefix[last] = ONEINCR(NVB197_CALL_MME_MACRO(NVK_MME_DRAW_INDEXED_INDIRECT), 7);
   prefix[last + 1] = 1;
   struct tg_win_exec_slice slices[3] = {
      {.addr = 0x100000, .size_B = TG_GPU_SUBMIT_MAX_BYTES, .incomplete = true},
      {.addr = 0x200000, .size_B = 20, .no_prefetch = true},
      {.addr = 0x300000, .size_B = 4},
   };
   reset();
   struct fixture f = fixture_for(slices, 3, prefix, suffix);
   struct tg_win_indirect_payload p;
   CHECK(tg_win_indirect_payload_build(slices, 3, copy_words, range_live, &f, &p) == TG_WIN_PAYLOAD_SUCCESS);
   CHECK(p.packet.command_bytes == TG_GPU_SUBMIT_MAX_BYTES && p.packet.consumed == 2);
   check_wire(&p, prefix, TG_GPU_SUBMIT_MAX_BYTES, NULL, 0);
   payload_free(p.data);

   /* Exactly 64 KiB of prefix + suffix succeeds; +4 is rejected, never copied. */
   prefix[0] = ONEINCR(NVB197_CALL_MME_MACRO(NVK_MME_DISPATCH_INDIRECT), 8);
   slices[0].size_B = 4; slices[1].size_B = 12;
   for (unsigned over = 0; over < 2; over++) {
      reset(); slices[2].size_B = TG_GPU_SUBMIT_MAX_BYTES - 4 + 4 * over;
      f = fixture_for(slices, 3, prefix, suffix);
      enum tg_win_payload_status status = tg_win_indirect_payload_build(slices, 3, copy_words, range_live, &f, &p);
      if (over) {
         CHECK(status == TG_WIN_PAYLOAD_INVALID_EXEC && p.packet.status == TG_WIN_EXEC_OVERSIZED);
         CHECK(f.copies == 1 && !f.live_checks && heap.allocations == heap.frees && !p.data);
      } else {
         CHECK(status == TG_WIN_PAYLOAD_SUCCESS && p.packet.command_bytes == TG_GPU_SUBMIT_MAX_BYTES);
         check_wire(&p, prefix, 4, suffix, TG_GPU_SUBMIT_MAX_BYTES - 4);
         payload_free(p.data);
      }
   }

   /* Invalid head bounds are rejected before allocation or source access. */
   for (unsigned bad = 0; bad < 6; bad++) {
      reset();
      struct tg_win_exec_slice invalid[3]; memcpy(invalid, slices, sizeof(invalid));
      if (bad == 0) invalid[0].size_B = TG_GPU_SUBMIT_MAX_BYTES + 4;
      if (bad == 1) invalid[0].addr = 0;
      if (bad == 2) invalid[0].addr++;
      if (bad == 3) invalid[1].size_B = UINT64_MAX - 3;
      if (bad == 4) invalid[1].no_prefetch = false;
      if (bad == 5) invalid[0].no_prefetch = true;
      f = fixture_for(invalid, 3, prefix, suffix);
      CHECK(tg_win_indirect_payload_build(invalid, 3, copy_words, range_live, &f, &p) == TG_WIN_PAYLOAD_INVALID_EXEC);
      CHECK(!heap.attempts && !f.copies && !f.live_checks && !p.data);
   }
   reset();
   CHECK(tg_win_indirect_payload_build(NULL, 0, copy_words, range_live, &f, &p) == TG_WIN_PAYLOAD_INVALID_EXEC);
   CHECK(tg_win_indirect_payload_build(slices, 4, copy_words, range_live, &f, &p) == TG_WIN_PAYLOAD_INVALID_EXEC);
   CHECK(!heap.attempts);
   free(suffix); free(prefix);
}

static void
test_wire_validation(void)
{
   uint8_t storage[128];
   uint8_t *data = storage + 1; /* The wire validator must tolerate unaligned input. */
   uint32_t allocations[17];
   for (unsigned i = 0; i < 17; i++) allocations[i] = 100 + i;
   const struct tg_gpu_submit_indirect indirect = {.address = 0x200000, .bytes = 12, .suffix_offset = 4};
   for (unsigned version = 1; version <= 2; version++) {
      memset(storage, 0, sizeof(storage));
      const uint32_t size = tg_native_payload_write_header(data, 16, version == 2 ? &indirect : NULL);
      for (unsigned count = 0; count <= 16; count++)
         CHECK(tg_native_payload_command_bytes(9, 0x100000, data, size, count, allocations, 16) == 16);
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 17, allocations, 16));
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 1, NULL, 16));
      allocations[0] = 0;
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 1, allocations, 16));
      allocations[0] = allocations[1];
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 2, allocations, 16));
      allocations[0] = 100;
      CHECK(!tg_native_payload_command_bytes(0, 0x100000, data, size, 0, NULL, 16));
      CHECK(!tg_native_payload_command_bytes(9, 0, data, size, 0, NULL, 16));
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, NULL, size, 0, NULL, 16));
      for (unsigned short_size = 0; short_size < size; short_size++)
         CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, short_size, 0, NULL, 16));
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size + 4, 0, NULL, 16));

      struct tg_gpu_submit_request request;
      memcpy(&request, data, sizeof(request));
      for (unsigned bad = 0; bad < 7; bad++) {
         struct tg_gpu_submit_request broken = request;
         if (bad == 0) broken.reserved = 1;
         if (bad == 1) broken.version = 3;
         if (bad == 2) broken.command_bytes = 0;
         if (bad == 3) broken.command_bytes = 15;
         if (bad == 4) broken.command_bytes = TG_GPU_SUBMIT_MAX_BYTES + 4;
         if (bad == 5) broken.command_bytes = UINT32_MAX;
         if (bad == 6) broken.size = UINT32_MAX;
         memcpy(data, &broken, sizeof(broken));
         CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 0, NULL, 16));
      }
      memcpy(data, &request, sizeof(request));
      if (version == 2) {
         for (unsigned bad = 0; bad < 8; bad++) {
            struct tg_gpu_submit_indirect broken = indirect;
            if (bad == 0) broken.address = 0;
            if (bad == 1) broken.address++;
            if (bad == 2) broken.bytes = 0;
            if (bad == 3) broken.bytes++;
            if (bad == 4) broken.bytes = TG_GPU_SUBMIT_MAX_BYTES + 4;
            if (bad == 5) broken.suffix_offset = 16;
            if (bad == 6) broken.suffix_offset++;
            if (bad == 7) broken.suffix_offset = UINT32_MAX;
            memcpy(data + sizeof(request), &broken, sizeof(broken));
            CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 0, NULL, 16));
         }
      }
   }
}

int
main(void)
{
   test_draw_and_stable_prefix();
   test_xfb_macros();
   test_dispatch_and_failures();
   test_limits();
   test_wire_validation();
   CHECK(!heap.data && heap.allocations == heap.frees);
   puts("PASS: actual indirect payload builder/validator; exact bytes, one allocation, direct slice copies, stable prefix, 64KiB/written limits and failure cleanup (CPU only)");
   return 0;
}
