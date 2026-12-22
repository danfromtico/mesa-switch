#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the production tgd3d query DDI code against a host GPU model.

The model tracks, for every VkQueryPool, the last submission sequence that
recorded into each slot. A host reset, a destroy or a result read of a slot
that the modeled GPU has not finished fails the run, and so does a read of a
slot that was not written after its last reset. Pool create/destroy counts are
the measured quantity; they are CPU-side controls, not GPU time or FPS.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = (root / "tgd3d.h").read_text()
query_cpp = (root / "tgd3d_query.cpp").read_text()
cmd_cpp = (root / "tgd3d_cmd.cpp").read_text()
offer_cpp = (root / "tgd3d_offer.cpp").read_text()
resource_cpp = (root / "tgd3d_resource.cpp").read_text()


def slice_between(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i + len(start))]


h_query = slice_between(header, "enum class QueryState : uint8_t", "/* Shaders")
h_reserve = slice_between(header, "struct DeferredReserveScope {", "void defer(")
queries = slice_between(query_cpp, "static inline Query *Q(", "static void APIENTRY CheckCounterInfo(")
sequence_done = slice_between(cmd_cpp, "bool sequence_done(Device *dev, uint64_t seq)", "HRESULT sync_create(")
resource_result = slice_between(resource_cpp, "HRESULT resource_result(VkResult result)", "static inline View *V(")

trim = slice_between(offer_cpp, "HRESULT trim_memory(Device *dev)", "HRESULT trim_residency_for_allocation(")

program = r'''
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <string.h>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
#define APIENTRY
#define VKAPI_CALL
using UINT = uint32_t; using UINT64 = uint64_t; using BOOL = int; using VOID = void; using SIZE_T = size_t;
using HRESULT = int32_t; using BYTE = unsigned char; using LPSTR = char *;
constexpr HRESULT S_OK = 0, E_FAIL = int32_t(0x80004005), E_OUTOFMEMORY = int32_t(0x8007000E),
   E_NOTIMPL = int32_t(0x80004001), D3DDDIERR_DEVICEREMOVED = int32_t(0x88760870),
   DXGI_DDI_ERR_WASSTILLDRAWING = int32_t(0x887B0001), DXGI_ERROR_DEVICE_REMOVED = int32_t(0x887A0005),
   DXGI_ERROR_DEVICE_RESET = int32_t(0x887A0007), DXGI_ERROR_UNSUPPORTED = int32_t(0x887A0004);
constexpr bool SUCCEEDED(HRESULT hr) { return hr >= 0; }
constexpr bool FAILED(HRESULT hr) { return hr < 0; }
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

enum D3D10DDI_QUERY { D3D10DDI_QUERY_EVENT, D3D10DDI_QUERY_OCCLUSION, D3D10DDI_QUERY_TIMESTAMP,
   D3D10DDI_QUERY_TIMESTAMPDISJOINT, D3D10DDI_QUERY_PIPELINESTATS, D3D10DDI_QUERY_OCCLUSIONPREDICATE,
   D3D10DDI_QUERY_STREAMOUTPUTSTATS, D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE, D3D11DDI_QUERY_PIPELINESTATS };
enum { D3D10_DDI_GET_DATA_DO_NOT_FLUSH = 1 };
struct D3D10DDI_HDEVICE { void *pDrvPrivate; };
struct D3D10DDI_HQUERY { void *pDrvPrivate; };
struct D3D10DDI_HRTQUERY { void *handle; };
struct D3D10DDI_HRTCORELAYER { void *handle; };
struct D3D10DDIARG_CREATEQUERY { D3D10DDI_QUERY Query; UINT MiscFlags; };
struct D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT { UINT64 Frequency; BOOL Disjoint; };
struct D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS {
   UINT64 IAVertices, IAPrimitives, VSInvocations, GSInvocations, GSPrimitives, CInvocations, CPrimitives, PSInvocations;
};
struct D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS {
   UINT64 IAVertices, IAPrimitives, VSInvocations, GSInvocations, GSPrimitives, CInvocations, CPrimitives, PSInvocations,
      HSInvocations, DSInvocations, CSInvocations;
};

enum VkResult { VK_SUCCESS = 0, VK_NOT_READY = 1, VK_ERROR_OUT_OF_HOST_MEMORY = -1,
                VK_ERROR_OUT_OF_DEVICE_MEMORY = -2, VK_ERROR_DEVICE_LOST = -4, VK_ERROR_MEMORY_MAP_FAILED = -5,
                VK_ERROR_FORMAT_NOT_SUPPORTED = -11 };
using VkDevice = uintptr_t; using VkCommandBuffer = uintptr_t; using VkQueryPool = uintptr_t;
using VkDescriptorPool = uintptr_t;
using VkBuffer = uintptr_t; using VkDeviceSize = uint64_t;
#define VK_NULL_HANDLE 0
using VkFlags = uint32_t; using VkQueryPipelineStatisticFlags = VkFlags; using VkQueryControlFlags = VkFlags;
using VkQueryResultFlags = VkFlags;
enum VkStructureType { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO = 11 };
enum VkQueryType { VK_QUERY_TYPE_OCCLUSION, VK_QUERY_TYPE_PIPELINE_STATISTICS, VK_QUERY_TYPE_TIMESTAMP };
enum VkPipelineStageFlagBits { VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 0x10000 };
constexpr VkFlags VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT = 1u << 0,
   VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT = 1u << 1,
   VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT = 1u << 2,
   VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT = 1u << 3,
   VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_PRIMITIVES_BIT = 1u << 4,
   VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT = 1u << 5,
   VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT = 1u << 6,
   VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT = 1u << 7,
   VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_CONTROL_SHADER_PATCHES_BIT = 1u << 8,
   VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT = 1u << 9,
   VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT = 1u << 10,
   VK_QUERY_CONTROL_PRECISE_BIT = 1, VK_QUERY_RESULT_64_BIT = 1;
struct VkQueryPoolCreateInfo {
   VkStructureType sType; const void *pNext = nullptr; VkFlags flags = 0;
   VkQueryType queryType = VK_QUERY_TYPE_OCCLUSION; uint32_t queryCount = 0;
   VkQueryPipelineStatisticFlags pipelineStatistics = 0;
};
struct VkAllocationCallbacks;
struct VkBufferCopy { VkDeviceSize srcOffset, dstOffset, size; };

struct Device;
struct Slice {
   VkDeviceSize offset = 0;
   VkBuffer buffer() const { return 0; }
   const void *cpu() const { static const uint32_t zero[3] = {}; return zero; }
};
struct Resource { Slice slice; };

struct VulkanCaps {
   bool occlusionQueryPrecise = true, tessellationShader = false, pipelineStatistics = true;
   uint32_t timestampValidBits = 64; float timestampPeriod = 1.0f;
};
struct VkDeviceApi {
   void (*DestroyDescriptorPool)(VkDevice, VkDescriptorPool, const VkAllocationCallbacks *);
   void (*FreeCommandBuffers)(VkDevice, uintptr_t, uint32_t, const VkCommandBuffer *);
   VkResult (*CreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo *, const VkAllocationCallbacks *, VkQueryPool *);
   void (*ResetQueryPool)(VkDevice, VkQueryPool, uint32_t, uint32_t);
   void (*CmdBeginQuery)(VkCommandBuffer, VkQueryPool, uint32_t, VkQueryControlFlags);
   void (*CmdEndQuery)(VkCommandBuffer, VkQueryPool, uint32_t);
   void (*CmdWriteTimestamp)(VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool, uint32_t);
   void (*CmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *);
   VkResult (*GetQueryPoolResults)(VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void *, VkDeviceSize, VkQueryResultFlags);
};
''' + h_query + r'''
static uint64_t g_completed;             /* modeled GPU completion */
static bool g_completion_fails;          /* the fence query reports removal */
struct Device {
   HRESULT lost = S_OK;
   VkDevice vkdev = 1;
   VkDeviceApi vk{};
   const VulkanCaps *caps = nullptr;
   std::vector<Query *> activeQueries;
   size_t querySparePools = 0;
   Query *queriesWithSpares = nullptr;
   std::vector<VkDescriptorPool> freePools;
   std::vector<VkCommandBuffer> freeCommands;
   uintptr_t cmdPool = 1;
   VkCommandBuffer cmd = 0;
   bool cmdHasWork = false;
   uint64_t submitted = 0, completedCache = 0;
   size_t deferredReserved = 0;
   struct { void (*pfnSetErrorCb)(D3D10DDI_HRTCORELAYER, HRESULT) = nullptr; } um;
   D3D10DDI_HRTCORELAYER hRTCoreLayer{};
   /* Same as tgd3d.h. */
   uint64_t recordingSeq() const { return submitted + 1; }
   uint64_t lastSeq() const { return cmdHasWork ? recordingSeq() : submitted; }
   uint64_t completed();
};
enum class DeferredType : uint8_t { QueryPool };

/* ---- Host GPU model ---------------------------------------------------- */
static Device *g_dev;
static unsigned g_creates, g_destroys, g_resets, g_fail_create_at, g_unexpected_errors;
struct PoolModel { bool live = true; std::vector<uint64_t> written; /* 0 = reset */ uint64_t lastUse = 0; };
static std::map<VkQueryPool, PoolModel> g_pools;
static VkQueryPool g_next_pool = 0x100;
struct DeferredPool { VkQueryPool pool; uint64_t seq; };
static std::vector<DeferredPool> g_deferred;

static void use(VkQueryPool pool, uint32_t slot) {
   auto it = g_pools.find(pool);
   CHECK(it != g_pools.end() && it->second.live && slot < it->second.written.size());
   /* cmd_draw/cmd_begin mark the open command buffer first, so lastSeq() covers it. */
   CHECK(g_dev->cmd && g_dev->cmdHasWork);
   const uint64_t seq = g_dev->recordingSeq();
   it->second.written[slot] = seq;
   it->second.lastUse = std::max(it->second.lastUse, seq);
}
static bool gpu_done_with(const PoolModel &pool) { return pool.lastUse <= g_completed; }

static void trace_error(HRESULT, const char *, unsigned) {}
/* Device::setError without the removal-only scope: only removal codes mark the device lost. */
static void set_error(Device *dev, HRESULT hr) {
   if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == D3DDDIERR_DEVICEREMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
      dev->lost = hr;
      hr = D3DDDIERR_DEVICEREMOVED;
   }
   if (dev->um.pfnSetErrorCb) dev->um.pfnSetErrorCb(dev->hRTCoreLayer, hr);
}
#define TG_ERROR(dev, hr) set_error((dev), (hr))
/* Device::completed(): a failed fence query removes the device and reports 0. */
HRESULT trim_memory(Device *);
static bool g_trim_on_completion;
uint64_t Device::completed() {
   if (FAILED(lost)) return 0;
   if (g_completion_fails) { TG_ERROR(this, DXGI_ERROR_DEVICE_REMOVED); return 0; }
   if (g_trim_on_completion) {
      g_trim_on_completion = false;
      CHECK(trim_memory(this) == S_OK);
   }
   completedCache = std::min(g_completed, submitted);
   return completedCache;
}
static inline Device *D(D3D10DDI_HDEVICE h) { return static_cast<Device *>(h.pDrvPrivate); }
''' + resource_result + r'''
bool reserve_deferred(Device *dev, size_t count) { dev->deferredReserved += count; return true; }
void unreserve_deferred(Device *dev, size_t count) { dev->deferredReserved -= std::min(count, dev->deferredReserved); }
''' + h_reserve + r'''
void defer(Device *dev, DeferredType, uint64_t handle, uint64_t seq) {
   if (!handle) return;
   /* Every live pool holds one reservation; this record consumes it. */
   CHECK(dev->deferredReserved > 0);
   --dev->deferredReserved;
   g_deferred.push_back({VkQueryPool(handle), seq});
}
/* tgd3d retire() for query pools: nothing while lost unless forced, then
 * destroy each record whose sequence has completed. */
static void retire_pools(Device *dev, bool force = false) {
   if (!force && FAILED(dev->lost)) return;
   for (auto it = g_deferred.begin(); it != g_deferred.end();) {
      if (force || it->seq <= g_completed) {
         auto &pool = g_pools.at(it->pool);
         CHECK(pool.live && (force || gpu_done_with(pool)));
         pool.live = false; ++g_destroys;
         it = g_deferred.erase(it);
      } else ++it;
   }
}
''' + sequence_done + r'''
static void end_rendering(Device *dev) {
   extern void query_pass_end(Device *, VkCommandBuffer);
   if (dev->cmd) query_pass_end(dev, dev->cmd);
}
static void flush_pending_clears(Device *, const void *) {}
static VkCommandBuffer cmd_begin(Device *dev) { dev->cmd = 1; dev->cmdHasWork = true; return dev->cmd; }
static HRESULT flush(Device *dev, bool) {
   if (dev->cmd && dev->cmdHasWork) { ++dev->submitted; dev->cmdHasWork = false; }
   retire_pools(dev);
   return S_OK;
}
static HRESULT slice_alloc(Device *, VkDeviceSize, VkDeviceSize, Slice *out) { *out = {}; return S_OK; }
static void slice_release(Device *, Slice, uint64_t) {}
static HRESULT slice_map(Device *, Slice) { return S_OK; }
static void buffer_written(Device *) {}
static void command_barrier(Device *) {}
''' + queries + r'''

/* Exercise the actual Trim entry with no unrelated upload or command caches. */
static void upload_trim(Device *) {}
static void retire(Device *dev) { retire_pools(dev); }
''' + trim + r'''

/* ---- Harness ----------------------------------------------------------- */
static void reset_model() {
   g_creates = g_destroys = g_resets = g_fail_create_at = g_unexpected_errors = 0;
   g_completed = 0; g_completion_fails = false; g_pools.clear(); g_deferred.clear();
}

static void install(Device &dev) {
   g_dev = &dev;
   dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *info, const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
      ++g_creates;
      if (g_creates == g_fail_create_at) { *out = VK_NULL_HANDLE; return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
      *out = ++g_next_pool;
      PoolModel model; model.written.assign(info->queryCount, 0);
      g_pools[*out] = model;
      return VK_SUCCESS;
   };
   dev.vk.ResetQueryPool = [](VkDevice, VkQueryPool pool, uint32_t first, uint32_t count) VKAPI_CALL {
      auto &model = g_pools.at(pool);
      /* vkResetQueryPool: submitted commands using the range must have completed. */
      CHECK(model.live && gpu_done_with(model) && first + count <= model.written.size());
      std::fill(model.written.begin() + first, model.written.begin() + first + count, 0);
      ++g_resets;
   };
   dev.vk.CmdBeginQuery = [](VkCommandBuffer, VkQueryPool pool, uint32_t slot, VkQueryControlFlags) VKAPI_CALL {
      auto &model = g_pools.at(pool);
      CHECK(model.live && slot < model.written.size() && !model.written[slot]); /* reset before reuse */
   };
   dev.vk.CmdEndQuery = [](VkCommandBuffer, VkQueryPool pool, uint32_t slot) VKAPI_CALL { use(pool, slot); };
   dev.vk.CmdWriteTimestamp = [](VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool pool, uint32_t slot) VKAPI_CALL {
      CHECK(!g_pools.at(pool).written[slot]); use(pool, slot);
   };
   dev.vk.CmdCopyBuffer = [](VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *) VKAPI_CALL {};
   dev.vk.GetQueryPoolResults = [](VkDevice, VkQueryPool pool, uint32_t first, uint32_t count, size_t size, void *data,
                                   VkDeviceSize stride, VkQueryResultFlags) VKAPI_CALL {
      auto &model = g_pools.at(pool);
      CHECK(model.live && first + count <= model.written.size() && size >= count * stride);
      for (uint32_t i = 0; i < count; ++i) {
         const uint64_t seq = model.written[first + i];
         /* QueryGetData reads only after q->seq completed: every slot it asks
          * for must be written since the last reset and finished on the GPU. */
         CHECK(seq && seq <= g_completed);
         BYTE *slot = static_cast<BYTE *>(data) + i * stride;
         std::memset(slot, 0, stride);
         const uint64_t one = 1;
         std::memcpy(slot, &one, sizeof(one));
      }
      return VK_SUCCESS;
   };
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) {
      if (hr != DXGI_DDI_ERR_WASSTILLDRAWING) ++g_unexpected_errors;
   };
}

/* Returns whether QueryGetData produced data, and checks its value. */
static bool read_result(Device &dev, BYTE *storage, D3D10DDI_QUERY type, unsigned passes, UINT flags) {
   D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS out;
   std::memset(&out, 0xff, sizeof(out));
   const bool stats = type == D3D10DDI_QUERY_PIPELINESTATS || type == D3D11DDI_QUERY_PIPELINESTATS;
   const UINT size = stats ? UINT(sizeof(out)) :
      type == D3D10DDI_QUERY_OCCLUSIONPREDICATE ? UINT(sizeof(BOOL)) : UINT(sizeof(uint64_t));
   QueryGetData({&dev}, {storage}, &out, size, flags);
   if (type == D3D10DDI_QUERY_OCCLUSIONPREDICATE) {
      BOOL value; std::memcpy(&value, &out, sizeof(value));
      if (value == BOOL(-1)) return false;
      CHECK(value == (passes != 0));
      return true;
   }
   if (out.IAVertices == UINT64_MAX) return false;
   if (type == D3D10DDI_QUERY_OCCLUSION || stats) CHECK(out.IAVertices == passes);
   else CHECK(out.IAVertices == 1);  /* timestamp ticks from the model */
   return true;
}

struct Totals { unsigned creates, destroys, resets, values; };

/* One D3D query object reused every frame, as applications do for occlusion
 * culling or GPU timing. The GPU finishes `latency` submissions behind.
 * `midframe` records a draw into the open command buffer before Begin. */
static Totals frame_loop(D3D10DDI_QUERY type, unsigned frames, unsigned latency, unsigned passes, bool midframe) {
   reset_model();
   VulkanCaps caps; Device dev; dev.caps = &caps; install(dev);
   alignas(Query) BYTE storage[sizeof(Query)];
   D3D10DDIARG_CREATEQUERY desc{type, 0};
   CreateQuery({&dev}, &desc, {storage}, {});
   CHECK(SUCCEEDED(dev.lost) && dev.deferredReserved == 1);
   unsigned values = 0;
   for (unsigned frame = 0; frame < frames; ++frame) {
      const bool timestamp = type == D3D10DDI_QUERY_TIMESTAMP;
      if (midframe) { dev.cmd = 1; dev.cmdHasWork = true; }
      if (!timestamp) QueryBegin({&dev}, {storage});
      for (unsigned p = 0; p < passes; ++p) {
         dev.cmd = 1; dev.cmdHasWork = true;           /* cmd_draw */
         query_pass_begin(&dev, dev.cmd, false);
         query_pass_end(&dev, dev.cmd);
      }
      QueryEnd({&dev}, {storage});
      CHECK(SUCCEEDED(dev.lost));
      flush(&dev, false);
      g_completed = dev.submitted > latency ? dev.submitted - latency : 0;
      retire_pools(&dev);
      values += read_result(dev, storage, type, passes, D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
   }
   /* Drain: every result becomes available, then the query is destroyed. */
   g_completed = dev.submitted;
   CHECK(read_result(dev, storage, type, passes, 0));
   DestroyQuery({&dev}, {storage});
   retire_pools(&dev);
   CHECK(g_deferred.empty() && dev.deferredReserved == 0 && !dev.querySparePools && !g_unexpected_errors);
   for (const auto &entry : g_pools) CHECK(!entry.second.live);   /* nothing leaked */
   CHECK(g_creates == g_destroys);
   return {g_creates, g_destroys, g_resets, values};
}

int main() {
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   constexpr unsigned frames = 240;
   struct Case { const char *name; D3D10DDI_QUERY type; unsigned latency, passes; bool midframe; };
   const Case cases[] = {
      {"occlusion", D3D10DDI_QUERY_OCCLUSION, 2, 3, false},
      {"occlusion-midframe", D3D10DDI_QUERY_OCCLUSION, 2, 3, true},
      {"occlusion-latency0", D3D10DDI_QUERY_OCCLUSION, 0, 2, true},
      {"occlusion-predicate", D3D10DDI_QUERY_OCCLUSIONPREDICATE, 2, 1, true},
      {"pipeline-stats", D3D11DDI_QUERY_PIPELINESTATS, 2, 2, true},
      {"timestamp", D3D10DDI_QUERY_TIMESTAMP, 2, 1, true},
      {"timestamp-latency1", D3D10DDI_QUERY_TIMESTAMP, 1, 1, true},
      {"occlusion-rollover", D3D10DDI_QUERY_OCCLUSION, 2, QUERY_SLOTS + 1, true},
      {"occlusion-deep-queue", D3D10DDI_QUERY_OCCLUSION, 4, 1, true},
   };
   unsigned steadyCreates = 0;
   for (const auto &c : cases) {
      const Totals t = frame_loop(c.type, frames, c.latency, c.passes, c.midframe);
      std::printf("CONTROL %s: frames=%u latency=%u passes=%u pool creates=%u destroys=%u host resets=%u ready results=%u\n",
                  c.name, frames, c.latency, c.passes, t.creates, t.destroys, t.resets, t.values);
      if (!c.latency) CHECK(t.values == frames);
      if (c.latency <= QUERY_SPARE_POOLS && c.passes <= QUERY_SLOTS) steadyCreates = std::max(steadyCreates, t.creates);
   }
   /* Steady state: the current pool plus QUERY_SPARE_POOLS still in flight. */
   CHECK(steadyCreates <= 1 + QUERY_SPARE_POOLS);

   /* Many query objects: the device budget bounds spares held by queries that
    * go idle; retirements past it are destroyed after completion as before. */
   {
      reset_model();
      VulkanCaps caps; Device dev; dev.caps = &caps; install(dev);
      constexpr unsigned count = 300, frames = 12;
      std::vector<std::vector<BYTE>> storage(count, std::vector<BYTE>(sizeof(Query) + alignof(Query)));
      std::vector<BYTE *> handles(count);
      D3D10DDIARG_CREATEQUERY desc{D3D10DDI_QUERY_OCCLUSION, 0};
      for (unsigned i = 0; i < count; ++i) {
         void *p = storage[i].data(); size_t space = storage[i].size();
         handles[i] = static_cast<BYTE *>(std::align(alignof(Query), sizeof(Query), p, space));
         CreateQuery({&dev}, &desc, {handles[i]}, {});
      }
      size_t peak = 0;
      for (unsigned frame = 0; frame < frames; ++frame) {
         for (unsigned i = 0; i < count; ++i) {
            dev.cmd = 1; dev.cmdHasWork = true;
            QueryBegin({&dev}, {handles[i]});
            query_pass_begin(&dev, dev.cmd, false); query_pass_end(&dev, dev.cmd);
            QueryEnd({&dev}, {handles[i]});
            peak = std::max(peak, dev.querySparePools);
         }
         flush(&dev, false);
         g_completed = dev.submitted > 2 ? dev.submitted - 2 : 0;
         retire_pools(&dev);
      }
      size_t held = 0;
      for (BYTE *h : handles) held += reinterpret_cast<Query *>(h)->spareCount;
      CHECK(peak <= QUERY_SPARE_POOL_BUDGET && held == dev.querySparePools && SUCCEEDED(dev.lost));
      const unsigned creates = g_creates;
      g_completed = dev.submitted;
      for (BYTE *h : handles) { CHECK(read_result(dev, h, D3D10DDI_QUERY_OCCLUSION, 1, 0)); DestroyQuery({&dev}, {h}); }
      retire_pools(&dev);
      CHECK(!dev.querySparePools && !dev.deferredReserved && g_deferred.empty() && g_creates == g_destroys && !g_unexpected_errors);
      std::printf("CONTROL many-queries: %u queries x %u frames, budget %d, peak spares %zu, pool creates %u (%u without reuse)\n",
                  count, frames, int(QUERY_SPARE_POOL_BUDGET), peak, creates, count * frames);
   }

   /* Trim must reclaim completed spares and defer those still in use.
    * Destroy a middle owner first, then exercise a second trim after reuse. */
   {
      reset_model();
      VulkanCaps caps; Device dev; dev.caps = &caps; install(dev);
      alignas(Query) BYTE storage[3][sizeof(Query)];
      D3D10DDIARG_CREATEQUERY desc{D3D10DDI_QUERY_TIMESTAMP, 0};
      for (auto &h : storage) CreateQuery({&dev}, &desc, {h}, {});
      for (unsigned frame = 0; frame < 3; ++frame) {
         for (auto &h : storage) QueryEnd({&dev}, {h});
         flush(&dev, false);
      }
      CHECK(dev.querySparePools == 6 && g_creates == 9);
      DestroyQuery({&dev}, {storage[1]});
      CHECK(dev.querySparePools == 4);
      g_completed = 1;
      CHECK(trim_memory(&dev) == S_OK);
      CHECK(!dev.querySparePools && !dev.queriesWithSpares);
      CHECK(g_destroys == 3 && g_deferred.size() == 4 && dev.deferredReserved == 2);
      CHECK(dev.submitted == 3 && g_completed == 1 && g_resets == 9);
      g_completed = 3;
      CHECK(trim_memory(&dev) == S_OK && g_destroys == 7 && g_deferred.empty());
      for (unsigned i : {0u, 2u}) {
         CHECK(read_result(dev, storage[i], desc.Query, 1, 0));
         QueryEnd({&dev}, {storage[i]});
      }
      CHECK(dev.querySparePools == 2 && g_creates == 11);
      CHECK(trim_memory(&dev) == S_OK && g_destroys == 9 && !dev.queriesWithSpares);
      flush(&dev, false);
      g_completed = dev.submitted;
      for (unsigned i : {0u, 2u}) DestroyQuery({&dev}, {storage[i]});
      retire_pools(&dev);
      CHECK(!dev.deferredReserved && g_deferred.empty() && g_destroys == g_creates && !g_unexpected_errors);
      std::puts("CONTROL trim: completed spares freed, queued spares deferred, current results preserved");
   }

   /* A nested Trim during the fence read can take the very spare being
    * considered for reuse. Never reset the removed pool or uncharge it twice. */
   {
      reset_model();
      VulkanCaps caps; Device dev; dev.caps = &caps; install(dev);
      alignas(Query) BYTE storage[sizeof(Query)];
      D3D10DDIARG_CREATEQUERY desc{D3D10DDI_QUERY_TIMESTAMP, 0};
      CreateQuery({&dev}, &desc, {storage}, {});
      for (int i = 0; i < 2; ++i) { QueryEnd({&dev}, {storage}); flush(&dev, false); }
      g_completed = dev.submitted;
      g_trim_on_completion = true;
      QueryEnd({&dev}, {storage});
      CHECK(!g_trim_on_completion && g_creates == 3 && g_destroys == 1);
      CHECK(dev.querySparePools == 1 && dev.deferredReserved == 2);
      DestroyQuery({&dev}, {storage});
      CHECK(!dev.queriesWithSpares && !dev.querySparePools && !dev.deferredReserved);
      flush(&dev, false);
      CHECK(g_destroys == 2 && g_deferred.size() == 1);
      g_completed = dev.submitted;
      retire_pools(&dev);
      CHECK(g_creates == g_destroys && g_deferred.empty() && !g_unexpected_errors);
      std::puts("CONTROL nested trim: no stale reset or double release after a fence callback");
   }

   /* Begin on a still-active query: the open command buffer recorded into the
    * pool after the last End, so q->seq no longer bounds its use. A stale
    * bound would let the next Begin reset a pool the GPU may still write. */
   {
      reset_model();
      VulkanCaps caps; Device dev; dev.caps = &caps; install(dev);
      alignas(Query) BYTE storage[sizeof(Query)];
      D3D10DDIARG_CREATEQUERY desc{D3D10DDI_QUERY_OCCLUSION, 0};
      CreateQuery({&dev}, &desc, {storage}, {});
      auto pass = [&] { dev.cmd = 1; dev.cmdHasWork = true; query_pass_begin(&dev, dev.cmd, false); query_pass_end(&dev, dev.cmd); };
      QueryBegin({&dev}, {storage}); pass(); QueryEnd({&dev}, {storage});
      flush(&dev, false); g_completed = dev.submitted;              /* seq 1 done */
      QueryBegin({&dev}, {storage}); pass();                         /* P2 in open seq 2 */
      QueryBegin({&dev}, {storage}); pass(); QueryEnd({&dev}, {storage}); /* reuses P1, P2 spare */
      QueryBegin({&dev}, {storage});                                 /* P2 is still in seq 2 */
      CHECK(g_creates == 3 && SUCCEEDED(dev.lost));
      pass(); QueryEnd({&dev}, {storage});
      flush(&dev, false); g_completed = dev.submitted; retire_pools(&dev);
      CHECK(read_result(dev, storage, D3D10DDI_QUERY_OCCLUSION, 1, 0));
      DestroyQuery({&dev}, {storage}); retire_pools(&dev);
      CHECK(g_deferred.empty() && dev.deferredReserved == 0 && !dev.querySparePools && g_creates == g_destroys && !g_unexpected_errors);
      std::printf("CONTROL rebegin-active: pool creates=%u, no reset of a pool used by the open command buffer\n", g_creates);
   }

   /* A GPU that never completes: every Begin must still get a fresh pool, and
    * no spare may be reset or reused. Overflow keeps the old deferred path. */
   {
      reset_model();
      VulkanCaps caps; Device dev; dev.caps = &caps; install(dev);
      alignas(Query) BYTE storage[sizeof(Query)];
      D3D10DDIARG_CREATEQUERY desc{D3D10DDI_QUERY_OCCLUSION, 0};
      CreateQuery({&dev}, &desc, {storage}, {});
      for (unsigned frame = 0; frame < 16; ++frame) {
         QueryBegin({&dev}, {storage});
         dev.cmd = 1; dev.cmdHasWork = true;
         query_pass_begin(&dev, dev.cmd, false); query_pass_end(&dev, dev.cmd);
         QueryEnd({&dev}, {storage});
         flush(&dev, false);
      }
      CHECK(g_creates == 16 && g_resets == 16 && !g_destroys && !g_unexpected_errors);
      /* Failure while the older pools are still in flight: q->pool keeps ownership. */
      Query *q = reinterpret_cast<Query *>(storage);
      const VkQueryPool owned = q->pool;
      g_fail_create_at = g_creates + 1;
      QueryBegin({&dev}, {storage});
      CHECK(FAILED(dev.lost) && q->pool == owned && g_unexpected_errors == 1);
      DestroyQuery({&dev}, {storage});
      CHECK(dev.deferredReserved == 0 && !dev.querySparePools);
      retire_pools(&dev);
      CHECK(!g_destroys);                 /* a removed device fakes no completion */
      retire_pools(&dev, true);           /* teardown */
      CHECK(g_deferred.empty() && g_creates - 1 == g_destroys);
      std::printf("CONTROL stalled-gpu: begins=16 pool creates=%u (one per Begin), failed acquire keeps current pool\n", g_creates - 1);
   }

   /* Removal with reusable spares: no further reuse or creation, the spares
    * stay owned until teardown, and DestroyQuery hands each one to retire. */
   {
      reset_model();
      VulkanCaps caps; Device dev; dev.caps = &caps; install(dev);
      alignas(Query) BYTE storage[sizeof(Query)];
      D3D10DDIARG_CREATEQUERY desc{D3D10DDI_QUERY_TIMESTAMP, 0};
      CreateQuery({&dev}, &desc, {storage}, {});
      for (unsigned frame = 0; frame < 3; ++frame) { QueryEnd({&dev}, {storage}); flush(&dev, false); }
      Query *q = reinterpret_cast<Query *>(storage);
      CHECK(g_creates == 3 && q->spareCount == 2);
      g_completed = dev.submitted;
      dev.lost = DXGI_ERROR_DEVICE_REMOVED;
      CHECK(FAILED(trim_memory(&dev)) && dev.querySparePools == 2 && !g_destroys);
      const unsigned resets = g_resets;
      QueryEnd({&dev}, {storage});
      CHECK(g_creates == 3 && g_resets == resets && q->spareCount == 2);
      DestroyQuery({&dev}, {storage});
      CHECK(g_deferred.size() == 3 && dev.deferredReserved == 0 && !dev.querySparePools);
      retire_pools(&dev);
      CHECK(g_deferred.size() == 3 && !g_destroys);
      retire_pools(&dev, true);
      CHECK(g_deferred.empty() && g_destroys == 3);
   }

   /* Removal discovered by the spare's completion query: nothing is reset or
    * allocated for the removed device, and every pool keeps one owner. */
   {
      reset_model();
      VulkanCaps caps; Device dev; dev.caps = &caps; install(dev);
      alignas(Query) BYTE storage[sizeof(Query)];
      D3D10DDIARG_CREATEQUERY desc{D3D10DDI_QUERY_TIMESTAMP, 0};
      CreateQuery({&dev}, &desc, {storage}, {});
      for (unsigned frame = 0; frame < 3; ++frame) { QueryEnd({&dev}, {storage}); flush(&dev, false); }
      Query *q = reinterpret_cast<Query *>(storage);
      const VkQueryPool owned = q->pool;
      const unsigned resets = g_resets;
      CHECK(g_creates == 3 && q->spareCount == 2 && !g_unexpected_errors);
      g_completion_fails = true;
      QueryEnd({&dev}, {storage});
      CHECK(FAILED(dev.lost) && g_creates == 3 && g_resets == resets && q->pool == owned && q->spareCount == 2);
      DestroyQuery({&dev}, {storage});
      CHECK(g_deferred.size() == 3 && dev.deferredReserved == 0 && !dev.querySparePools);
      retire_pools(&dev);
      CHECK(!g_destroys);
      retire_pools(&dev, true);
      CHECK(g_deferred.empty() && g_destroys == 3);
      std::puts("CONTROL completion-removal: acquire allocates no pool after the fence query removes the device");
   }
   std::puts("PASS query pool reuse: no host reset/destroy/read before modeled GPU completion; failure keeps ownership; reservations balance");
   return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="tgd3d-query-pool-reuse-") as temp:
    cpp = Path(temp) / "test.cpp"
    exe = Path(temp) / "test"
    cpp.write_text(program)
    subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++20", "-fsanitize=address,undefined", "-O1",
                    str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=60)
