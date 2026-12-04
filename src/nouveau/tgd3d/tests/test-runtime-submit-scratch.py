#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Observe allocation lifetime, OOM rollback and payload reuse in production submit()."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "tgd3d_runtime_queue.cpp").read_text()
context = source[source.index("struct RuntimeSubmitContext {"):source.index("struct RuntimeSubmitFence {")]
guard = source[source.index("static void context_unref("):source.index("static VkResult destroy_context(")]
submit = source[source.index("static VkResult submit("):source.index("static RuntimeSubmitFence *fence_ref(")]
program = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
using BYTE = unsigned char;
using UINT = uint32_t;
using LONG = int32_t;
using HRESULT = int;
using HANDLE = void *;
using SRWLOCK = std::mutex;
#define SRWLOCK_INIT {}
void AcquireSRWLockExclusive(SRWLOCK *p) { p->lock(); }
void ReleaseSRWLockExclusive(SRWLOCK *p) { p->unlock(); }
void AcquireSRWLockShared(SRWLOCK *p) { p->lock(); }
void ReleaseSRWLockShared(SRWLOCK *p) { p->unlock(); }
LONG InterlockedIncrement(LONG *p) { return ++*p; }
LONG InterlockedDecrement(LONG *p) { return --*p; }
void MemoryBarrier() {}
void trace(int, int, uint64_t, UINT) {}
enum VkResult { VK_SUCCESS, VK_ERROR_INVALID_EXTERNAL_HANDLE, VK_ERROR_FEATURE_NOT_PRESENT,
                VK_ERROR_DEVICE_LOST, VK_ERROR_OUT_OF_HOST_MEMORY };
constexpr UINT TG_GPU_SUBMIT_MAX_BYTES = 4096, D3DDDI_MAX_WRITTEN_PRIMARIES = 16, TG_GPU_SUBMIT_ABI = 1;
constexpr int E_PENDING = -1, TGD3D_TRACE_RUNTIME_TRANSPORT = 0;
struct tg_gpu_submit_request { UINT version, size, command_bytes, reserved; };
struct D3DDDICB_SUBMITCOMMAND {
   uint64_t Commands; UINT CommandLength, BroadcastContextCount; HANDLE BroadcastContext[1];
   void *pPrivateDriverData; UINT PrivateDriverDataSize, NumPrimaries, WrittenPrimaries[16], RenderCBSequence;
};
struct Device {
   struct { HRESULT (*pfnSubmitCommandCb)(HANDLE, D3DDDICB_SUBMITCOMMAND *); } kt{};
   struct { HANDLE handle; } hRTDevice{};
};
static unsigned allocations, releases, callbacks;
static bool refuse;
void *operator new[](size_t n, const std::nothrow_t &) noexcept {
   if (refuse) return nullptr;
   ++allocations; return std::malloc(n);
}
void operator delete[](void *p) noexcept { ++releases; std::free(p); }
VkResult result(HRESULT hr) { return hr == 0 ? VK_SUCCESS : VK_ERROR_DEVICE_LOST; }
""" + context + """
struct RuntimeQueueState { Device *device; SRWLOCK lock; RuntimeSubmitContext *contexts; };
""" + guard + submit + r"""
int main() {
   Device dev;
   dev.kt.pfnSubmitCommandCb = [](HANDLE, D3DDDICB_SUBMITCOMMAND *args) {
      auto *req = static_cast<tg_gpu_submit_request *>(args->pPrivateDriverData);
      assert(req->command_bytes == args->CommandLength && req->size == args->PrivateDriverDataSize);
      auto *data = reinterpret_cast<UINT *>(req + 1);
      assert(data[req->command_bytes / 4 - 1] == req->command_bytes);
      ++callbacks; return 0;
   };
   auto *a = new RuntimeSubmitContext, *b = new RuntimeSubmitContext;
   a->next = b; RuntimeQueueState queue{&dev,{},a};
   UINT words[64]{};
   auto send = [&](RuntimeSubmitContext *ctx, UINT n) {
      words[n/4-1] = n; return submit(&queue, ctx, 0x1000, words, n, 0, nullptr);
   };
   assert(send(a,16)==VK_SUCCESS && send(a,16)==VK_SUCCESS && allocations==1 && !releases);
   assert(send(b,16)==VK_SUCCESS && allocations==2 && a->scratch.get()!=b->scratch.get());
   const auto first = a->scratch.get();
   refuse = true;
   assert(send(a,128)==VK_ERROR_OUT_OF_HOST_MEMORY && a->scratch.get()==first && a->sequence==2 && callbacks==3);
   assert(send(a,8)==VK_SUCCESS && allocations==2 && !releases);
   refuse = false;
   assert(send(a,128)==VK_SUCCESS && allocations==3 && releases==1);
   assert(send(a,64)==VK_SUCCESS && allocations==3 && releases==1);
   queue.contexts = b; context_unref(a);
   assert(releases==2 && send(b,8)==VK_SUCCESS);
   queue.contexts = nullptr; context_unref(b);
   assert(allocations==releases && callbacks==7);
   std::puts("PASS submit scratch: 7 callbacks, 2 isolated contexts, failed growth preserved storage/sequence, 3 allocations and 3 frees");
}
"""
with tempfile.TemporaryDirectory(prefix="tgd3d-submit-scratch-") as tmp:
    cpp = Path(tmp) / "test.cpp"
    exe = Path(tmp) / "test"
    cpp.write_text(program)
    subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", cpp, "-o", exe], check=True)
    subprocess.run([exe], check=True)
