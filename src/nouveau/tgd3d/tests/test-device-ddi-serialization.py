#!/usr/bin/env python3
"""Exercise the production DDI wrappers with two real calling threads."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = (root / "tgd3d.h").read_text()
mutex = header[header.index("struct DeviceDdiMutex {"):header.index("struct FrameStats {")]
scope = header[header.index("struct DeviceDdiScope {"):header.index("static inline Resource *R(")]
source = r'''
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <cassert>
#include <cstdio>
#define APIENTRY
using CRITICAL_SECTION = std::recursive_mutex;
void InitializeCriticalSection(CRITICAL_SECTION *) {}
void DeleteCriticalSection(CRITICAL_SECTION *) {}
void EnterCriticalSection(CRITICAL_SECTION *p) { p->lock(); }
void LeaveCriticalSection(CRITICAL_SECTION *p) { p->unlock(); }
''' + mutex + r'''
struct Device { DeviceDdiMutex ddiMutex; int value=0; };
struct D3D10DDI_HDEVICE { Device *pDrvPrivate; };
struct Args { Device *hDevice; };
Device *D(D3D10DDI_HDEVICE h) { return h.pDrvPrivate; }
Device *DD(Device *h) { return h; }
''' + scope + r'''
struct Table { int (*pfnDraw)(D3D10DDI_HDEVICE, int); int (*pfnTrim)(Args *); };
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
 h.pDrvPrivate->value=value; return value;
}
int Trim(Args *args) {
 if(!args || !args->hDevice) return -1;
 trim_entered=true; args->hDevice->value=0; return 0;
}
int Inner(D3D10DDI_HDEVICE h, int value) { return h.pDrvPrivate->value+=value; }
int Outer(D3D10DDI_HDEVICE h, int value) {
 Table t{};TGD3D_DEVICE_ENTRY(&t,pfnDraw,Inner);return t.pfnDraw(h,value);
}
int main() {
 Device a,b; Table table{};
 TGD3D_DEVICE_ENTRY(&table,pfnDraw,Draw);
 TGD3D_DEVICE_ENTRY(&table,pfnTrim,Trim);
 std::thread drawing([&]{assert(table.pfnDraw({&a},7)==7);});
 bounded_wait(draw_entered);
 Args arg{&a};
 std::thread trimming([&]{trim_attempted=true;assert(table.pfnTrim(&arg)==0);});
 bounded_wait(trim_attempted);
 std::this_thread::sleep_for(std::chrono::milliseconds(30));
 assert(!trim_entered); // a live draw owns the cache/resource state
 Table nested{};TGD3D_DEVICE_ENTRY(&nested,pfnDraw,Outer);
 assert(nested.pfnDraw({&b},3)==3); // a second device is independent; nested DDI11 entry is legal
 assert(table.pfnTrim(nullptr)==-1); // retain the callback's own invalid-argument result
 release_draw=true;drawing.join();trimming.join();
 assert(trim_entered && a.value==0 && b.value==3);
 for(int i=0;i<1000;++i) assert(nested.pfnDraw({&b},1)==i+4);
 std::puts("PASS draw/trim exclusion, independent devices, recursive shim entry, null DXGI arguments and 1000 repeated calls");
}
'''
with tempfile.TemporaryDirectory(prefix="tgd3d-ddi-serialization-") as temp:
    cpp = Path(temp) / "test.cpp"
    exe = Path(temp) / "test"
    cpp.write_text(source)
    subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++20", "-pthread", "-O1", str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=8)
