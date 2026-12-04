#!/usr/bin/env python3
"""Exercise the production DDI wrappers, amortized dispatch, and lifetime."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = (root / "tgd3d.h").read_text()
device_cpp = (root / "tgd3d_device.cpp").read_text()
mutex = header[header.index("struct DeviceDdiMutex {"):header.index("struct FrameCounters {")]
scope = header[header.index("struct DeviceDdiScope {"):header.index("static inline Resource *R(")]
amortized = device_cpp[
    device_cpp.index("void mark_amortized_processing("):
    device_cpp.index("static void APIENTRY DestroyDevice(")
]

source = r'''
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cassert>
#include <cstdio>
#include <type_traits>
#define APIENTRY
using UINT = unsigned int;
using LONG = long;
using HRESULT = int32_t;
using DWORD = uint32_t;
constexpr HRESULT S_OK = 0;
constexpr HRESULT DXGI_ERROR_DEVICE_REMOVED = (int32_t)0x887A0005u;
static inline bool SUCCEEDED(HRESULT hr) { return hr >= 0; }
static inline bool FAILED(HRESULT hr) { return hr < 0; }
using CRITICAL_SECTION = std::recursive_mutex;
using CONDITION_VARIABLE = std::condition_variable_any;
using SRWLOCK = std::mutex;
constexpr DWORD INFINITE = 0xFFFFFFFFu;
void InitializeCriticalSection(CRITICAL_SECTION *) {}
void DeleteCriticalSection(CRITICAL_SECTION *) {}
void EnterCriticalSection(CRITICAL_SECTION *p) { p->lock(); }
void LeaveCriticalSection(CRITICAL_SECTION *p) { p->unlock(); }
void WakeAllConditionVariable(CONDITION_VARIABLE *cv) { cv->notify_all(); }
void SleepConditionVariableCS(CONDITION_VARIABLE *cv, CRITICAL_SECTION *cs, DWORD) { cv->wait(*cs); }
void AcquireSRWLockExclusive(SRWLOCK *m) { m->lock(); }
void ReleaseSRWLockExclusive(SRWLOCK *m) { m->unlock(); }
static DWORD GetCurrentThreadId() {
 return static_cast<DWORD>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}
template<typename T> static inline LONG InterlockedIncrement(volatile T *p) {
 return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST);
}
template<typename T> static inline LONG InterlockedDecrement(volatile T *p) {
 return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST);
}
namespace tgd3d {
struct Device;
struct Resource;
struct D3D10DDI_HRTCORELAYER { void *handle = nullptr; };
typedef void (APIENTRY *PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB)(D3D10DDI_HRTCORELAYER);
struct D3D10DDI_HDEVICE { void *pDrvPrivate = nullptr; };
struct Adapter {
 SRWLOCK teardownLock;
 Device *undrainedDevices = nullptr;
};
static inline std::atomic<int> device_destructions{0};
static inline void trace_error(HRESULT, const char *, unsigned) {}
static inline void trace_message(const char *) {}
''' + mutex + r'''
struct Device {
 DeviceDdiMutex ddiMutex;
 CONDITION_VARIABLE amortizedCv;
 Adapter *adapter = nullptr;
 volatile LONG ddiRefs = 1;
 bool destroying = false;
 HRESULT lost = S_OK;
 D3D10DDI_HRTCORELAYER hRTCoreLayer{};
 PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB performAmortizedProcessing = nullptr;
 Device *nextUndrained = nullptr;
 bool allowTeardown = true;
 int value = 0;
 ~Device() { ++device_destructions; }
};
struct DeviceSlot { Device *state = nullptr; };
static bool device_teardown(Device *dev) { return dev->allowTeardown; }
static void seal_runtime_owners(Device *) {}
Device *D(D3D10DDI_HDEVICE h) { return static_cast<Device *>(h.pDrvPrivate); }
struct Args { Device *hDevice; };
Device *DD(Device *h) { return h; }
''' + scope + "\n" + amortized + r'''
} // namespace tgd3d
using namespace tgd3d;
struct Table {
 int (*pfnDraw)(D3D10DDI_HDEVICE, int);
 int (*pfnTrim)(Args *);
 void (*pfnFlush)(D3D10DDI_HDEVICE);
 void (*pfnDestroy)(D3D10DDI_HDEVICE);
};
std::atomic<bool> draw_entered=false, release_draw=false, trim_attempted=false, trim_entered=false;
static void bounded_wait(std::atomic<bool> &flag) {
 const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 while(!flag.load()) {
  assert(std::chrono::steady_clock::now()<end);
  std::this_thread::yield();
 }
}
int Draw(D3D10DDI_HDEVICE h, int value) {
 draw_entered=true; bounded_wait(release_draw);
 static_cast<Device *>(h.pDrvPrivate)->value=value; return value;
}
int Trim(Args *args) {
 if(!args || !args->hDevice) return -1;
 trim_entered=true; args->hDevice->value=0; return 0;
}
void FlushMarked(D3D10DDI_HDEVICE h) {
 Device *d = D(h);
 d->value += 10;
 mark_amortized_processing(d);
}
void ReentrantDestroy(D3D10DDI_HDEVICE h) {
 Device *d = D(h);
 d->value += 100;
 mark_amortized_processing(d);
}
int Inner(D3D10DDI_HDEVICE h, int value) {
 Device *d = D(h);
 d->value += value;
 mark_amortized_processing(d);
 return d->value;
}
int Outer(D3D10DDI_HDEVICE h, int value) {
 Table t{}; TGD3D_DEVICE_ENTRY(&t, pfnDraw, Inner);
 int r = t.pfnDraw(h, value);
 mark_amortized_processing(D(h));
 return r;
}
int main() {
 Adapter adapter;
 {
  Device a, b;
  a.adapter = b.adapter = &adapter;
  Table table{};
  TGD3D_DEVICE_ENTRY(&table, pfnDraw, Draw);
  TGD3D_DEVICE_ENTRY(&table, pfnTrim, Trim);
  std::thread drawing([&]{assert(table.pfnDraw({&a},7)==7);});
  bounded_wait(draw_entered);
  Args arg{&a};
  std::thread trimming([&]{trim_attempted=true;assert(table.pfnTrim(&arg)==0);});
  bounded_wait(trim_attempted);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  assert(!trim_entered);
  Table nested{}; TGD3D_DEVICE_ENTRY(&nested, pfnDraw, Outer);
  assert(nested.pfnDraw({&b}, 3) == 3);
  assert(table.pfnTrim(nullptr) == -1);
  release_draw=true; drawing.join(); trimming.join();
  assert(trim_entered && a.value==0 && b.value==3);
  for(int i=0; i<1000; ++i) assert(nested.pfnDraw({&b}, 1) == i+4);
 }

 // Amortized processing: same thread, outside lock, reentrant DDI, nested single-shot.
 static Device *cb_dev = nullptr;
 static Table *cb_table = nullptr;
 static DWORD cb_thread = 0;
 static std::atomic<int> cb_count{0};
 static bool cb_unlocked = false, cb_depth_zero = false, cb_in_amortized = false;
 Device *c = new Device();
 c->adapter = &adapter;
 c->hRTCoreLayer = {c};
 c->performAmortizedProcessing = [](D3D10DDI_HRTCORELAYER layer) {
  auto *d = static_cast<Device *>(layer.handle);
  cb_count++;
  cb_thread = GetCurrentThreadId();
  cb_depth_zero = (d->ddiMutex.depth == 0);
  cb_in_amortized = d->ddiMutex.inAmortized;
  cb_unlocked = d->ddiMutex.section.try_lock();
  if (cb_unlocked) d->ddiMutex.section.unlock();
  cb_table->pfnDestroy({d});
 };
 Table amb{};
 TGD3D_DEVICE_ENTRY(&amb, pfnFlush, FlushMarked);
 TGD3D_DEVICE_ENTRY(&amb, pfnDestroy, ReentrantDestroy);
 TGD3D_DEVICE_ENTRY(&amb, pfnDraw, Outer);
 cb_dev = c; cb_table = &amb;
 const DWORD main_tid = GetCurrentThreadId();
 amb.pfnFlush({c});
 assert(cb_count == 1 && cb_thread == main_tid && cb_unlocked && cb_depth_zero && cb_in_amortized);
 assert(c->value == 110 && !c->ddiMutex.inAmortized && !c->ddiMutex.amortizedPending);
 // Nested entry executes amortized callback only once at outermost exit.
 cb_count = 0;
 assert(amb.pfnDraw({c}, 5) == 115);
 assert(cb_count == 1 && c->value == 215);
 // Release waits cleanly across threads when callback is in flight.
 device_destructions = 0;
 std::atomic<bool> in_cb{false}, dtor_started{false}, proceed_cb{false};
 static std::atomic<bool> *p_in = &in_cb, *p_go = &proceed_cb;
 c->performAmortizedProcessing = [](D3D10DDI_HRTCORELAYER) {
  *p_in = true;
  bounded_wait(*p_go);
 };
 DeviceSlot slot{c};
 std::thread dtor_thread([&]{
  bounded_wait(in_cb);
  dtor_started = true;
  release_device(&slot);
 });
 std::thread releaser_thread([&]{
  bounded_wait(dtor_started);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  assert(device_destructions == 0);
  proceed_cb = true;
 });
 amb.pfnFlush({c});
 dtor_thread.join();
 releaser_thread.join();
 assert(!slot.state && device_destructions == 1 && !adapter.undrainedDevices);

 // Undrained device_teardown keeps dev alive on adapter.undrainedDevices.
 Device *d = new Device();
 d->adapter = &adapter;
 d->allowTeardown = false;
 DeviceSlot dslot{d};
 release_device(&dslot);
 assert(!dslot.state && adapter.undrainedDevices == d && device_destructions == 1);
 adapter.undrainedDevices = nullptr;
 delete d;
 assert(device_destructions == 2);
 std::puts("PASS draw/trim exclusion, independent devices, recursive shim entry, amortized unlocked/reentrant/nested/lifetime, null DXGI arguments and 1000 repeated calls");
}
'''
with tempfile.TemporaryDirectory(prefix="tgd3d-ddi-serialization-") as temp:
    cpp = Path(temp) / "test.cpp"
    exe = Path(temp) / "test"
    cpp.write_text(source)
    subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++20", "-fsanitize=address,undefined", "-pthread", "-O1", str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=8)
