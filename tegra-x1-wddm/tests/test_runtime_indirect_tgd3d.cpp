/* SPDX-License-Identifier: MIT */
/* tgd3d half of tests/test_runtime_indirect_submit.py.
 *
 * Compiles the queue types, result(), the context guard, submit(),
 * payload_command_bytes() and submit_payload() from
 * src/nouveau/tgd3d/tgd3d_runtime_queue.cpp. Win32 locks and interlocked
 * calls are host stand-ins; pfnSubmitCommandCb is a fake that records the
 * D3DDDICB_SUBMITCOMMAND the D3D runtime would receive.
 *
 * NVK's runtime-owned records are replayed in order: linear words through
 * submit(), serialized payloads through submit_payload(). The callback
 * arguments go to the KMD stage. Not a D3D runtime or dxgkrnl test.
 */
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <thread>
#include <vector>

#include "vulkan/vulkan_core.h"
#define _Static_assert static_assert
#include "nouveau/vulkan/nvkmd/windows/submit_abi.h"
#undef _Static_assert

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

using BYTE = unsigned char;
using UINT = uint32_t;
using LONG = int32_t;
using UINT64 = uint64_t;
using HRESULT = int32_t;
using HANDLE = void *;
using D3DKMT_HANDLE = uint32_t;
using SRWLOCK = std::shared_mutex;
#define SRWLOCK_INIT {}
static void AcquireSRWLockShared(SRWLOCK *l) { l->lock_shared(); }
static void ReleaseSRWLockShared(SRWLOCK *l) { l->unlock_shared(); }
static void AcquireSRWLockExclusive(SRWLOCK *l) { l->lock(); }
static void ReleaseSRWLockExclusive(SRWLOCK *l) { l->unlock(); }
static LONG InterlockedIncrement(LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedDecrement(LONG *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static void MemoryBarrier() { std::atomic_thread_fence(std::memory_order_seq_cst); }
template <typename... T> static void trace(T...) {}
#define SUCCEEDED(hr) ((HRESULT)(hr) >= 0)
#define FAILED(hr) ((HRESULT)(hr) < 0)
constexpr HRESULT S_OK = 0;
constexpr HRESULT E_PENDING = (HRESULT)0x8000000Au;
constexpr HRESULT E_FAIL = (HRESULT)0x80004005u;
constexpr HRESULT E_OUTOFMEMORY = (HRESULT)0x8007000Eu;
constexpr HRESULT E_INVALIDARG = (HRESULT)0x80070057u;
constexpr HRESULT DXGI_ERROR_UNSUPPORTED = (HRESULT)0x887A0004u;
constexpr HRESULT D3DDDIERR_OUTOFVIDEOMEMORY = (HRESULT)0x88760BB8u;
constexpr int TGD3D_TRACE_RUNTIME_TRANSPORT = 0;
constexpr UINT D3DDDI_MAX_WRITTEN_PRIMARIES = 16;
constexpr UINT D3DDDI_MAX_BROADCAST_CONTEXT = 64;

/* The members tgd3d writes, in d3dumddi.h order. */
struct D3DDDICB_SUBMITCOMMAND {
   UINT64 Commands;
   UINT CommandLength;
   struct { UINT Value; } Flags;
   UINT BroadcastContextCount;
   HANDLE BroadcastContext[D3DDDI_MAX_BROADCAST_CONTEXT];
   void *pPrivateDriverData;
   UINT PrivateDriverDataSize;
   UINT NumPrimaries;
   D3DKMT_HANDLE WrittenPrimaries[D3DDDI_MAX_WRITTEN_PRIMARIES];
   UINT RenderCBSequence;
};
struct Device {
   struct { HRESULT (*pfnSubmitCommandCb)(HANDLE, const D3DDDICB_SUBMITCOMMAND *); } kt{};
   struct { HANDLE handle; } hRTDevice{};
};

namespace tgd3d {
#include TG_TGD3D_TYPES_FRAGMENT
#include TG_TGD3D_RESULT_FRAGMENT
#include TG_TGD3D_GUARD_FRAGMENT
#include TG_TGD3D_SUBMIT_FRAGMENT
#include TG_TGD3D_PAYLOAD_FRAGMENT
}
using namespace tgd3d;

/* NVK stage record (test_runtime_indirect_nvk.c, struct record minus data). */
struct NvkRecord {
   uint32_t kind, scenario, count, bytes;
   uint64_t address;
   uint32_t written[16];
};
static_assert(sizeof(NvkRecord) == 88, "NVK record header");
/* What the D3D runtime hands to dxgkrnl, for the KMD stage. */
struct DmaRecord {
   uint32_t scenario, sequence;
   uint64_t commands;
   uint32_t command_length, private_bytes, count, kind;
   uint32_t written[16];
};
static_assert(sizeof(DmaRecord) == 96, "DMA record header");

static HANDLE const runtime_device = reinterpret_cast<HANDLE>(uintptr_t(0xd3d0));
static HRESULT callback_status = S_OK;
static unsigned callbacks;
static D3DDDICB_SUBMITCOMMAND last;
static std::vector<BYTE> last_private;

static HRESULT record_callback(HANDLE device, const D3DDDICB_SUBMITCOMMAND *args)
{
   CHECK(device == runtime_device && args && args->pPrivateDriverData && args->PrivateDriverDataSize);
   ++callbacks;
   last = *args;
   const BYTE *p = static_cast<const BYTE *>(args->pPrivateDriverData);
   last_private.assign(p, p + args->PrivateDriverDataSize);
   return callback_status;
}

/* Threaded phase: the per-context lock must serialize callbacks. */
static std::atomic<int> inside[2];
static std::mutex seen_lock;
static std::vector<UINT> seen_sequences[2];
static HANDLE thread_handles[2] = {reinterpret_cast<HANDLE>(uintptr_t(0x61)),
                                   reinterpret_cast<HANDLE>(uintptr_t(0x62))};
static HRESULT threaded_callback(HANDLE device, const D3DDDICB_SUBMITCOMMAND *args)
{
   CHECK(device == runtime_device && args->BroadcastContextCount == 1);
   const int i = args->BroadcastContext[0] == thread_handles[1];
   CHECK(args->BroadcastContext[0] == thread_handles[i]);
   CHECK(!inside[i].exchange(1));
   std::this_thread::yield();
   {
      std::lock_guard<std::mutex> g(seen_lock);
      seen_sequences[i].push_back(args->RenderCBSequence);
   }
   inside[i] = 0;
   return S_OK;
}

static tg_gpu_submit_request header_of(const std::vector<BYTE> &payload)
{
   tg_gpu_submit_request r;
   CHECK(payload.size() >= sizeof(r));
   std::memcpy(&r, payload.data(), sizeof(r));
   return r;
}

int main(int argc, char **argv)
{
   CHECK(argc == 3); /* NVK runtime-route records in, DMA records out */
   std::vector<std::pair<NvkRecord, std::vector<BYTE>>> records;
   {
      FILE *f = std::fopen(argv[1], "rb");
      CHECK(f);
      NvkRecord h;
      while (std::fread(&h, sizeof(h), 1, f) == 1) {
         CHECK((h.kind == 1 || h.kind == 2) && h.count <= 16 && h.bytes);
         std::vector<BYTE> data(h.bytes);
         CHECK(std::fread(data.data(), 1, h.bytes, f) == h.bytes);
         records.emplace_back(h, std::move(data));
      }
      CHECK(std::feof(f) && !std::fclose(f));
   }
   CHECK(!records.empty());

   Device dev;
   dev.kt.pfnSubmitCommandCb = record_callback;
   dev.hRTDevice.handle = runtime_device;
   auto *ctx = new RuntimeSubmitContext;
   ctx->handle = reinterpret_cast<HANDLE>(uintptr_t(0x44));
   auto *closing = new RuntimeSubmitContext;
   closing->handle = reinterpret_cast<HANDLE>(uintptr_t(0x45));
   closing->closing = true;
   closing->next = ctx;
   RuntimeQueueState state;
   state.device = &dev;
   state.contexts = closing;
   RuntimeSubmitContext stranger; /* never registered */
   stranger.handle = reinterpret_cast<HANDLE>(uintptr_t(0x46));

   FILE *out = std::fopen(argv[2], "wb");
   CHECK(out);
   UINT expected_sequence = 0, v1 = 0, v2 = 0;
   for (auto &[h, data] : records) {
      const unsigned before = callbacks;
      const VkResult r = h.kind == 1 ?
         submit(&state, ctx, h.address, data.data(), h.bytes, h.count, h.count ? h.written : nullptr) :
         submit_payload(&state, ctx, h.address, data.data(), h.bytes, h.count, h.count ? h.written : nullptr);
      CHECK(r == VK_SUCCESS && callbacks == before + 1);
      /* One sequence across both kinds of submission on a context. */
      CHECK(last.RenderCBSequence == ++expected_sequence && ctx->sequence == expected_sequence);
      CHECK(last.Commands == h.address && last.Flags.Value == 0 && last.BroadcastContextCount == 1 &&
            last.BroadcastContext[0] == ctx->handle && last.NumPrimaries == h.count);
      for (UINT i = 0; i < 16; ++i)
         CHECK(last.WrittenPrimaries[i] == (i < h.count ? h.written[i] : 0u));
      const tg_gpu_submit_request q = header_of(last_private);
      if (h.kind == 1) {
         /* Linear words: tgd3d builds the version 1 header in its scratch. */
         CHECK(last.pPrivateDriverData == ctx->scratch.get());
         CHECK(q.version == TG_GPU_SUBMIT_ABI && q.size == sizeof(q) + h.bytes &&
               q.command_bytes == h.bytes && !q.reserved);
         CHECK(last.CommandLength == h.bytes && last.PrivateDriverDataSize == q.size);
         CHECK(!std::memcmp(last_private.data() + sizeof(q), data.data(), h.bytes));
         ++v1;
      } else {
         /* NVK's serialized payload goes through unchanged and uncopied. */
         CHECK(last.pPrivateDriverData == data.data());
         CHECK(last.PrivateDriverDataSize == h.bytes && last_private == data);
         CHECK(q.version == TG_GPU_SUBMIT_ABI_INDIRECT && last.CommandLength == q.command_bytes &&
               last.CommandLength + sizeof(q) + sizeof(tg_gpu_submit_indirect) == h.bytes);
         ++v2;
      }
      DmaRecord d = {h.scenario, last.RenderCBSequence, last.Commands, last.CommandLength,
                     last.PrivateDriverDataSize, last.NumPrimaries, h.kind, {}};
      std::memcpy(d.written, last.WrittenPrimaries, sizeof(d.written));
      CHECK(std::fwrite(&d, sizeof(d), 1, out) == 1);
      CHECK(std::fwrite(last_private.data(), 1, last_private.size(), out) == last_private.size());
   }
   CHECK(!std::fclose(out) && v2);

   /* Malformed payloads, bad metadata and dead tokens never reach the
    * runtime and do not consume a sequence number. */
   const auto *good_record = &records[0];
   for (auto &r : records)
      if (r.first.kind == 2) { good_record = &r; break; }
   const NvkRecord gh = good_record->first;
   const std::vector<BYTE> good = good_record->second;
   CHECK(gh.kind == 2 && gh.count >= 1);
   const tg_gpu_submit_request gq = header_of(good);
   tg_gpu_submit_indirect gi;
   std::memcpy(&gi, good.data() + sizeof(gq), sizeof(gi));
   unsigned rejected = 0;
   auto expect = [&](const char *name, VkResult want, std::vector<BYTE> payload, uint64_t address,
                     UINT count, const UINT *written, void *token, UINT bytes) {
      const unsigned before = callbacks;
      const UINT sequence = ctx->sequence;
      const VkResult got = submit_payload(&state, token, address, payload.empty() ? nullptr : payload.data(),
                                          bytes, count, written);
      if (got != want || callbacks != before || ctx->sequence != sequence) {
         std::fprintf(stderr, "case %s: result %d (want %d), callbacks %u->%u\n", name, int(got),
                      int(want), before, callbacks);
         std::exit(1);
      }
      ++rejected;
   };
   auto edit = [&](auto change) {
      std::vector<BYTE> p = good;
      tg_gpu_submit_request q; tg_gpu_submit_indirect i;
      std::memcpy(&q, p.data(), sizeof(q)); std::memcpy(&i, p.data() + sizeof(q), sizeof(i));
      change(q, i, p);
      std::memcpy(p.data(), &q, sizeof(q)); std::memcpy(p.data() + sizeof(q), &i, sizeof(i));
      return p;
   };
   const UINT n = UINT(good.size());
   const VkResult bad = VK_ERROR_FEATURE_NOT_PRESENT;
   expect("version 3", bad, edit([](auto &q, auto &, auto &) { q.version = 3; }), gh.address, gh.count, gh.written, ctx, n);
   expect("version 0", bad, edit([](auto &q, auto &, auto &) { q.version = 0; }), gh.address, gh.count, gh.written, ctx, n);
   for (UINT version : {0u, 3u}) { /* otherwise consistent with the version 1 layout */
      std::vector<BYTE> p(sizeof(gq) + 8);
      const tg_gpu_submit_request q = {version, UINT(p.size()), 8, 0};
      std::memcpy(p.data(), &q, sizeof(q));
      expect("unknown version", bad, p, gh.address, 0, nullptr, ctx, UINT(p.size()));
   }
   expect("reserved", bad, edit([](auto &q, auto &, auto &) { q.reserved = 1; }), gh.address, gh.count, gh.written, ctx, n);
   expect("size", bad, edit([](auto &q, auto &, auto &) { q.size += 4; }), gh.address, gh.count, gh.written, ctx, n);
   expect("short span", bad, good, gh.address, gh.count, gh.written, ctx, n - 4);
   expect("header only", bad, good, gh.address, gh.count, gh.written, ctx, sizeof(gq));
   expect("no payload", bad, {}, gh.address, gh.count, gh.written, ctx, n);
   expect("v2 as v1", bad, edit([](auto &q, auto &, auto &) { q.version = TG_GPU_SUBMIT_ABI; }),
          gh.address, gh.count, gh.written, ctx, n);
   expect("command length", bad, edit([](auto &q, auto &, auto &) { q.command_bytes -= 4; }),
          gh.address, gh.count, gh.written, ctx, n);
   expect("indirect address", bad, edit([](auto &, auto &i, auto &) { i.address = 0; }), gh.address, gh.count, gh.written, ctx, n);
   expect("indirect alignment", bad, edit([](auto &, auto &i, auto &) { i.address |= 2; }), gh.address, gh.count, gh.written, ctx, n);
   expect("indirect empty", bad, edit([](auto &, auto &i, auto &) { i.bytes = 0; }), gh.address, gh.count, gh.written, ctx, n);
   expect("indirect odd", bad, edit([](auto &, auto &i, auto &) { i.bytes = 6; }), gh.address, gh.count, gh.written, ctx, n);
   expect("indirect large", bad, edit([](auto &, auto &i, auto &) { i.bytes = TG_GPU_SUBMIT_MAX_BYTES + 4; }),
          gh.address, gh.count, gh.written, ctx, n);
   expect("suffix alignment", bad, edit([](auto &, auto &i, auto &) { i.suffix_offset = 2; }), gh.address, gh.count, gh.written, ctx, n);
   expect("suffix at end", bad, edit([&](auto &q, auto &i, auto &) { i.suffix_offset = q.command_bytes; }),
          gh.address, gh.count, gh.written, ctx, n);
   expect("address zero", bad, good, 0, gh.count, gh.written, ctx, n);
   expect("address alignment", bad, good, gh.address | 2, gh.count, gh.written, ctx, n);
   expect("address wrap", bad, good, UINT64_MAX & ~uint64_t(3), gh.count, gh.written, ctx, n);
   const UINT many[17] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17};
   expect("17 primaries", bad, good, gh.address, 17, many, ctx, n);
   expect("missing primaries", bad, good, gh.address, 1, nullptr, ctx, n);
   const UINT zero[2] = {0x51, 0}, dup[2] = {0x51, 0x51};
   expect("null primary", VK_ERROR_INVALID_EXTERNAL_HANDLE, good, gh.address, 2, zero, ctx, n);
   expect("duplicate primary", VK_ERROR_INVALID_EXTERNAL_HANDLE, good, gh.address, 2, dup, ctx, n);
   expect("unregistered token", VK_ERROR_INVALID_EXTERNAL_HANDLE, good, gh.address, gh.count, gh.written, &stranger, n);
   expect("closing context", VK_ERROR_INVALID_EXTERNAL_HANDLE, good, gh.address, gh.count, gh.written, closing, n);
   CHECK(!closing->sequence && !stranger.sequence);

   /* Accepted edges: a version 1 payload and the largest command length. */
   {
      std::vector<BYTE> v1p(sizeof(tg_gpu_submit_request) + 8);
      const tg_gpu_submit_request q = {TG_GPU_SUBMIT_ABI, UINT(v1p.size()), 8, 0};
      std::memcpy(v1p.data(), &q, sizeof(q));
      CHECK(submit_payload(&state, ctx, 0x1000, v1p.data(), UINT(v1p.size()), 0, nullptr) == VK_SUCCESS);
      CHECK(last.pPrivateDriverData == v1p.data() && last.CommandLength == 8 &&
            last.RenderCBSequence == ++expected_sequence && !last.NumPrimaries);
      std::vector<BYTE> big(sizeof(gq) + sizeof(gi) + TG_GPU_SUBMIT_MAX_BYTES);
      const tg_gpu_submit_request bq = {TG_GPU_SUBMIT_ABI_INDIRECT, UINT(big.size()), TG_GPU_SUBMIT_MAX_BYTES, 0};
      const tg_gpu_submit_indirect bi = {gi.address, gi.bytes, TG_GPU_SUBMIT_MAX_BYTES - 4};
      std::memcpy(big.data(), &bq, sizeof(bq)); std::memcpy(big.data() + sizeof(bq), &bi, sizeof(bi));
      CHECK(submit_payload(&state, ctx, 0x1000, big.data(), UINT(big.size()), 0, nullptr) == VK_SUCCESS);
      CHECK(last.CommandLength == TG_GPU_SUBMIT_MAX_BYTES && last.PrivateDriverDataSize == big.size() &&
            last.RenderCBSequence == ++expected_sequence);
      big.resize(big.size() + 4);
      tg_gpu_submit_request over = bq; over.size += 4; over.command_bytes += 4;
      std::memcpy(big.data(), &over, sizeof(over));
      expect("over maximum", bad, big, 0x1000, 0, nullptr, ctx, UINT(big.size()));
   }

   /* Runtime failures are reported. The sequence was spent on the call, as
    * for linear submissions. */
   callback_status = E_FAIL;
   CHECK(submit_payload(&state, ctx, gh.address, good.data(), n, gh.count, gh.written) == VK_ERROR_DEVICE_LOST);
   CHECK(ctx->sequence == ++expected_sequence);
   callback_status = E_OUTOFMEMORY;
   CHECK(submit_payload(&state, ctx, gh.address, good.data(), n, gh.count, gh.written) ==
         VK_ERROR_OUT_OF_HOST_MEMORY);
   CHECK(ctx->sequence == ++expected_sequence);
   callback_status = S_OK;
   const unsigned before_exhausted = callbacks;
   ctx->sequence = 0x7fffffffu;
   CHECK(submit_payload(&state, ctx, gh.address, good.data(), n, gh.count, gh.written) == VK_ERROR_DEVICE_LOST);
   CHECK(submit(&state, ctx, 0x1000, good.data(), 16, 0, nullptr) == VK_ERROR_DEVICE_LOST);
   CHECK(callbacks == before_exhausted);

   /* Two contexts, two threads each, mixing linear and payload submissions. */
   enum { THREADS = 4, PER_THREAD = 200 };
   dev.kt.pfnSubmitCommandCb = threaded_callback;
   auto *ta = new RuntimeSubmitContext, *tb = new RuntimeSubmitContext;
   ta->handle = thread_handles[0]; tb->handle = thread_handles[1];
   AcquireSRWLockExclusive(&state.lock);
   ta->next = tb; tb->next = state.contexts; state.contexts = ta;
   ReleaseSRWLockExclusive(&state.lock);
   std::vector<std::thread> threads;
   std::atomic<unsigned> failures{0};
   for (int t = 0; t < THREADS; ++t) {
      threads.emplace_back([&, t] {
         RuntimeSubmitContext *c = t & 1 ? tb : ta;
         const UINT words[4] = {UINT(t), 1, 2, 3};
         for (int i = 0; i < PER_THREAD; ++i) {
            const VkResult r = i & 1 ?
               submit(&state, c, 0x2000, words, sizeof(words), 1, gh.written) :
               submit_payload(&state, c, gh.address, good.data(), n, gh.count, gh.written);
            if (r != VK_SUCCESS) ++failures;
         }
      });
   }
   for (auto &t : threads) t.join();
   CHECK(!failures);
   for (int i = 0; i < 2; ++i) {
      auto &s = seen_sequences[i];
      CHECK(s.size() == THREADS / 2 * PER_THREAD);
      std::vector<bool> hit(s.size() + 1);
      for (UINT q : s) { CHECK(q >= 1 && q <= s.size() && !hit[q]); hit[q] = true; }
   }
   CHECK(ta->sequence == THREADS / 2 * PER_THREAD && tb->sequence == ta->sequence);

   /* Release everything; ASan reports leaks. */
   state.contexts = nullptr;
   for (auto *c : {ta, tb, ctx, closing}) context_unref(c);
   std::printf("PASS tgd3d: %zu NVK submissions replayed (%u linear, %u payload) with one context sequence, "
               "payloads forwarded uncopied with CommandLength = command_bytes; %u malformed or "
               "unowned submissions rejected before the callback; %d threaded submissions serialized "
               "per context\n", records.size(), v1, v2, rejected, THREADS * PER_THREAD);
   return 0;
}
