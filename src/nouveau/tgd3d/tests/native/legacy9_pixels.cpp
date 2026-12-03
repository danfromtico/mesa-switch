/* SPDX-License-Identifier: MIT
 * Native legacy9 DDI pixel checks with real KMT context/paging and NVK.
 * Unshared offscreen resources use the ICD-owned queue. This is not a D3D9
 * runtime, presentation, shared-allocation or game acceptance test.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "winddk_compat.h"
#include <d3d9.h>
#include <d3dumddi.h>
#include <d3dkmthk.h>
#include <wincrypt.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include "legacy9_semantic_cases.h"
#include <vector>
#include "legacy9_flow_shaders.h"
#include "legacy9_fixed_cases.h"
#include "legacy9_point_cases.h"
#include "legacy9_line_cases.h"
extern "C" {
#include "kmt.h"
}

static void require(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
static void check(HRESULT hr, const char *message) {
   if (FAILED(hr)) { std::fprintf(stderr, "%s: %08lx\n", message, (unsigned long)hr); throw std::runtime_error(message); }
}
static HRESULT status(LONG result) { return result < 0 ? HRESULT_FROM_NT(result) : S_OK; }

struct Run {
   HMODULE gdi = nullptr, umd = nullptr;
   D3DKMT_HANDLE adapter = 0, kernelDevice = 0;
   HANDLE driverAdapter = nullptr, device = nullptr;
   D3DDDI_ADAPTERFUNCS adapters{};
   D3DDDI_DEVICEFUNCS api{};
   std::vector<HANDLE> resources, declarations, vertexShaders, pixelShaders, queries;
   HANDLE target = nullptr;
   HANDLE lockedResource = nullptr;
   UINT lockedSubresource = 0;
   unsigned contexts = 0, contextsClosed = 0, queues = 0, queuesClosed = 0, cleanupErrors = 0;
   unsigned fences = 0, fencesClosed = 0;
   unsigned images = 0;
   std::wstring output;

   template<typename T> T proc(const char *name) {
      auto p = reinterpret_cast<T>(GetProcAddress(gdi, name));
      require(p != nullptr, name); return p;
   }
   static HRESULT APIENTRY query(HANDLE h, const D3DDDICB_QUERYADAPTERINFO *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_QUERYADAPTERINFO q{}; q.hAdapter = r.adapter; q.Type = KMTQAITYPE_UMDRIVERPRIVATE;
      q.pPrivateDriverData = a->pPrivateDriverData; q.PrivateDriverDataSize = a->PrivateDriverDataSize;
      return status(r.proc<PFND3DKMT_QUERYADAPTERINFO>("D3DKMTQueryAdapterInfo")(&q));
   }
   static HRESULT APIENTRY createContext(HANDLE h, D3DDDICB_CREATECONTEXTVIRTUAL *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_CREATECONTEXTVIRTUAL q{}; q.hDevice = r.kernelDevice;
      q.NodeOrdinal = a->NodeOrdinal; q.EngineAffinity = a->EngineAffinity; q.Flags.Value = a->Flags.Value;
      q.pPrivateDriverData = a->pPrivateDriverData; q.PrivateDriverDataSize = a->PrivateDriverDataSize;
      HRESULT hr = status(r.proc<PFND3DKMT_CREATECONTEXTVIRTUAL>("D3DKMTCreateContextVirtual")(&q));
      if (SUCCEEDED(hr)) { a->hContext = reinterpret_cast<HANDLE>(uintptr_t(q.hContext)); ++r.contexts; }
      return hr;
   }
   static HRESULT APIENTRY destroyContext(HANDLE h, const D3DDDICB_DESTROYCONTEXT *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_DESTROYCONTEXT q{}; q.hContext = D3DKMT_HANDLE(uintptr_t(a->hContext));
      HRESULT hr = status(r.proc<PFND3DKMT_DESTROYCONTEXT>("D3DKMTDestroyContext")(&q));
      if (SUCCEEDED(hr)) ++r.contextsClosed; else ++r.cleanupErrors;
      return hr;
   }
   static HRESULT APIENTRY createQueue(HANDLE h, D3DDDICB_CREATEPAGINGQUEUE *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_CREATEPAGINGQUEUE q{}; q.hDevice = r.kernelDevice; q.Priority = a->Priority;
      HRESULT hr = status(r.proc<PFND3DKMT_CREATEPAGINGQUEUE>("D3DKMTCreatePagingQueue")(&q));
      if (SUCCEEDED(hr)) {
         a->hPagingQueue = q.hPagingQueue; a->hSyncObject = q.hSyncObject;
         a->FenceValueCPUVirtualAddress = q.FenceValueCPUVirtualAddress; ++r.queues;
      }
      return hr;
   }
   static HRESULT APIENTRY destroyQueue(HANDLE h, const D3DDDI_DESTROYPAGINGQUEUE *a) {
      auto &r = *static_cast<Run *>(h);
      D3DDDI_DESTROYPAGINGQUEUE q = *a;
      HRESULT hr = status(r.proc<PFND3DKMT_DESTROYPAGINGQUEUE>("D3DKMTDestroyPagingQueue")(&q));
      if (SUCCEEDED(hr)) ++r.queuesClosed; else ++r.cleanupErrors;
      return hr;
   }
   static HRESULT APIENTRY createFence(HANDLE h, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_CREATESYNCHRONIZATIONOBJECT2 q{}; q.hDevice = r.kernelDevice; q.Info = a->Info;
      HRESULT hr = status(r.proc<PFND3DKMT_CREATESYNCHRONIZATIONOBJECT2>("D3DKMTCreateSynchronizationObject2")(&q));
      if (SUCCEEDED(hr)) { a->hSyncObject = q.hSyncObject; a->Info = q.Info; ++r.fences; }
      std::printf("create-fence\t%08lx\n",(unsigned long)hr);
      return hr;
   }
   static HRESULT APIENTRY destroyFence(HANDLE h, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_DESTROYSYNCHRONIZATIONOBJECT q{}; q.hSyncObject = a->hSyncObject;
      HRESULT hr = status(r.proc<PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT>("D3DKMTDestroySynchronizationObject")(&q));
      if (SUCCEEDED(hr)) ++r.fencesClosed; else ++r.cleanupErrors;
      return hr;
   }
   static HRESULT APIENTRY waitGpu(HANDLE h, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU q{}; q.hContext = D3DKMT_HANDLE(uintptr_t(a->hContext));
      q.ObjectCount = a->ObjectCount; q.ObjectHandleArray = a->ObjectHandleArray; q.MonitoredFenceValueArray = a->MonitoredFenceValueArray;
      return status(r.proc<PFND3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU>("D3DKMTWaitForSynchronizationObjectFromGpu")(&q));
   }
   static HRESULT APIENTRY signalGpu(HANDLE h, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU q{}; q.hContext = D3DKMT_HANDLE(uintptr_t(a->hContext));
      q.ObjectCount = a->ObjectCount; q.ObjectHandleArray = a->ObjectHandleArray; q.MonitoredFenceValueArray = a->MonitoredFenceValueArray;
      return status(r.proc<PFND3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU>("D3DKMTSignalSynchronizationObjectFromGpu")(&q));
   }
   static HRESULT APIENTRY waitCpu(HANDLE h, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU q{}; q.hDevice = r.kernelDevice;
      q.ObjectCount = a->ObjectCount; q.ObjectHandleArray = a->ObjectHandleArray; q.FenceValueArray = a->FenceValueArray;
      q.hAsyncEvent = a->hAsyncEvent; q.Flags = a->Flags;
      return status(r.proc<PFND3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU>("D3DKMTWaitForSynchronizationObjectFromCpu")(&q));
   }
   static HRESULT APIENTRY signalCpu(HANDLE h, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU *a) {
      auto &r = *static_cast<Run *>(h);
      D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU q{}; q.hDevice = r.kernelDevice;
      q.ObjectCount = a->ObjectCount; q.ObjectHandleArray = a->ObjectHandleArray; q.FenceValueArray = a->FenceValueArray;
      return status(r.proc<PFND3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU>("D3DKMTSignalSynchronizationObjectFromCpu")(&q));
   }
   void open(const wchar_t *dll, bool capsOnly = false) {
      tg_kmt_scan scan{};
      check(status(tg_gpu_kmt_scan_system(&scan)), "KMT scan");
      const auto &gpu = scan.first_ready;
      require(scan.native_ready == 1 && gpu.vendor == 0x10de && gpu.sm == 53 &&
         (gpu.chipset == 0x12b || gpu.chipset == 0x12e), "one ready GM20B");
      std::printf("hardware\tLUID=%08x%08x\tvendor=%04x\tchipset=%x\tsm=%u\n",
         unsigned(gpu.luid_high), gpu.luid_low, gpu.vendor, gpu.chipset, gpu.sm);
      gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      require(gdi != nullptr, "system gdi32");
      D3DKMT_OPENADAPTERFROMLUID a{}; a.AdapterLuid = {gpu.luid_low, gpu.luid_high};
      check(status(proc<PFND3DKMT_OPENADAPTERFROMLUID>("D3DKMTOpenAdapterFromLuid")(&a)), "open KMT adapter"); adapter = a.hAdapter;
      D3DKMT_CREATEDEVICE d{}; d.hAdapter = adapter;
      check(status(proc<PFND3DKMT_CREATEDEVICE>("D3DKMTCreateDevice")(&d)), "create KMT device"); kernelDevice = d.hDevice;
      umd = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
      require(umd != nullptr, "load specified native UMD");
      auto open9 = reinterpret_cast<PFND3DDDI_OPENADAPTER>(GetProcAddress(umd, "OpenAdapter"));
      require(open9 != nullptr, "OpenAdapter export");
      D3DDDI_ADAPTERCALLBACKS ac{}; ac.pfnQueryAdapterInfoCb = query;
      D3DDDIARG_OPENADAPTER oa{}; oa.hAdapter = this; oa.Interface = 9;
      oa.Version = D3D_UMD_INTERFACE_VERSION_WDDM2_0; oa.pAdapterCallbacks = &ac; oa.pAdapterFuncs = &adapters;
      check(open9(&oa), "legacy OpenAdapter"); driverAdapter = oa.hAdapter;
      require(adapters.pfnCreateDevice && adapters.pfnCloseAdapter, "legacy adapter functions");
      if(capsOnly)return; // Diagnose public capability rejection without a UMD device or GPU submissions.
      D3DDDI_DEVICECALLBACKS cb{};
      cb.pfnCreateContextVirtualCb = createContext; cb.pfnDestroyContextCb = destroyContext;
      cb.pfnCreatePagingQueueCb = createQueue; cb.pfnDestroyPagingQueueCb = destroyQueue;
      cb.pfnCreateSynchronizationObject2Cb = createFence; cb.pfnDestroySynchronizationObjectCb = destroyFence;
      cb.pfnWaitForSynchronizationObjectFromGpuCb = waitGpu; cb.pfnSignalSynchronizationObjectFromGpuCb = signalGpu;
      cb.pfnWaitForSynchronizationObjectFromCpuCb = waitCpu; cb.pfnSignalSynchronizationObjectFromCpuCb = signalCpu;
      // These are not used by unshared offscreen resources. A surprise runtime
      // allocation/VA/lock request must fail visibly, never receive a fake handle.
#define UNUSED_CALLBACK(name, type) cb.name = [](HANDLE, type *) APIENTRY -> HRESULT { \
         std::fprintf(stderr, "unexpected callback: " #name "\n"); return E_NOTIMPL; }
      UNUSED_CALLBACK(pfnAllocateCb, D3DDDICB_ALLOCATE);
      UNUSED_CALLBACK(pfnDeallocateCb, const D3DDDICB_DEALLOCATE);
      UNUSED_CALLBACK(pfnMakeResidentCb, D3DDDI_MAKERESIDENT);
      UNUSED_CALLBACK(pfnMapGpuVirtualAddressCb, D3DDDI_MAPGPUVIRTUALADDRESS);
      UNUSED_CALLBACK(pfnFreeGpuVirtualAddressCb, const D3DDDICB_FREEGPUVIRTUALADDRESS);
      UNUSED_CALLBACK(pfnLock2Cb, D3DDDICB_LOCK2);
      UNUSED_CALLBACK(pfnUnlock2Cb, const D3DDDICB_UNLOCK2);
#undef UNUSED_CALLBACK
      D3DDDIARG_CREATEDEVICE create{}; create.hDevice = this; create.Interface = 9;
      create.Version = D3D_UMD_INTERFACE_VERSION_WDDM2_0; create.pCallbacks = &cb; create.pDeviceFuncs = &api;
      check(adapters.pfnCreateDevice(driverAdapter, &create), "legacy CreateDevice"); device = create.hDevice;
      std::printf("device\treal KMT context/paging; ICD-owned graphics queue; unshared resources\n");
   }
   HANDLE resource(D3DDDIFORMAT format, UINT width, UINT height, const void *bytes = nullptr, bool index = false) {
      D3DDDI_SURFACEINFO info{}; info.Width = width; info.Height = height; info.Depth = 1;
      info.pSysMem = bytes; info.SysMemPitch = width;
      D3DDDIARG_CREATERESOURCE2 create{}; create.Format = format; create.Pool = D3DDDIPOOL_VIDEOMEMORY;
      create.pSurfList = &info; create.SurfCount = create.MipLevels = 1;
      if (format == D3DDDIFMT_A8R8G8B8) create.Flags.RenderTarget = 1;
      else if (index) create.Flags.IndexBuffer = 1; else create.Flags.VertexBuffer = 1;
      check(api.pfnCreateResource2(device, &create), "create resource"); resources.push_back(create.hResource); return create.hResource;
   }
   void state(D3DDDIRENDERSTATETYPE name, UINT value) {
      D3DDDIARG_RENDERSTATE a{name, value}; check(api.pfnSetRenderState(device, &a), "render state");
   }
   void clear() {
      D3DDDIARG_CLEAR c{}; c.Flags = D3DCLEAR_TARGET; c.FillColor = 0xffff00ff;
      const RECT rect{0,0,32,32};
      check(api.pfnClear(device, &c, 1, &rect), "clear magenta");
   }
   void save(const std::string &name, const BYTE *bytes, DWORD size) {
      const std::wstring file = output + L"\\" + std::wstring(name.begin(), name.end());
      HANDLE f = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      require(f != INVALID_HANDLE_VALUE, "new pixel artifact"); DWORD written = 0;
      const BOOL saved = WriteFile(f, bytes, size, &written, nullptr); CloseHandle(f);
      require(saved && written == size, "save pixel artifact");
   }
   void read(const std::string &name, const std::array<BYTE,4> &expected, const RECT *inside = nullptr,
             const std::array<BYTE,4> &outside = {0,0,0,0}, UINT compareMask = 15, UINT side = 32, UINT subresource = 0) {
      D3DDDIARG_LOCK lock{}; lock.hResource = target; lock.Flags.ReadOnly = 1; lock.SubResourceIndex = subresource;
      check(api.pfnLock(device, &lock), "readback lock"); lockedResource = target; lockedSubresource = subresource;
      require(lock.pSurfData && lock.Pitch >= side * 4, "readback layout");
      std::vector<BYTE> image(size_t(side) * side * 4); unsigned mismatches = 0;
      const unsigned bgra[]{2,1,0,3};
      for (UINT y = 0; y < side; ++y) {
         const auto *row = static_cast<const BYTE *>(lock.pSurfData) + y * size_t(lock.Pitch);
         std::memcpy(image.data() + y * size_t(side) * 4, row, size_t(side) * 4);
         for (UINT x = 0; x < side; ++x) {
            const auto &value = !inside || (LONG(x) >= inside->left && LONG(x) < inside->right &&
               LONG(y) >= inside->top && LONG(y) < inside->bottom) ? expected : outside;
            for (UINT c = 0; c < 4; ++c)
               if (compareMask & (1u << bgra[c])) mismatches += std::abs(int(row[4*x+c]) - int(value[bgra[c]])) > 1;
         }
      }
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource = target; unlock.SubResourceIndex = subresource;
      check(api.pfnUnlock(device, &unlock), "readback unlock"); lockedResource = nullptr; lockedSubresource = 0;
      save(name+".bgra",image.data(),DWORD(image.size()));
      std::printf("pixels\t%s\t%ux%u\tRGBA=%u,%u,%u,%u\tcompare-mask=%u\tmismatches=%u\n", name.c_str(),
         side,side,expected[0],expected[1],expected[2],expected[3],compareMask,mismatches);
      require(!mismatches, "GPU pixel mismatch");
      ++images;
   }
   void read_grid(const std::string &name,const legacy9_point_test::Grid &reference) {
      require(reference.size()==32*32,"pixel grid extent");
      D3DDDIARG_LOCK lock{};lock.hResource=target;lock.Flags.ReadOnly=1;
      check(api.pfnLock(device,&lock),"grid readback lock");lockedResource=target;lockedSubresource=0;
      require(lock.pSurfData && lock.Pitch>=32*4,"grid readback layout");
      std::vector<BYTE> image(32*32*4),expected(image.size());unsigned mismatches=0;
      const unsigned bgra[]{2,1,0,3};
      for(UINT y=0;y<32;++y) {
         const auto *row=static_cast<const BYTE *>(lock.pSurfData)+size_t(y)*lock.Pitch;
         std::memcpy(image.data()+y*128,row,128);
         for(UINT x=0;x<32;++x)for(UINT c=0;c<4;++c) {
            const BYTE value=reference[y*32+x][bgra[c]];expected[(y*32+x)*4+c]=value;
            mismatches+=std::abs(int(row[x*4+c])-int(value))>1;
         }
      }
      D3DDDIARG_UNLOCK unlock{};unlock.hResource=target;check(api.pfnUnlock(device,&unlock),"grid readback unlock");lockedResource=nullptr;
      save(name+".bgra",image.data(),DWORD(image.size()));save(name+".reference.bgra",expected.data(),DWORD(expected.size()));
      std::printf("pixels\t%s\t32x32\tRGBA=grid\tcompare-mask=15\tmismatches=%u\n",name.c_str(),mismatches);
      require(!mismatches,"GPU grid mismatch");++images;
   }
   legacy9_point_test::Grid capture_line_grid(const std::string &name) {
      D3DDDIARG_LOCK lock{};lock.hResource=target;lock.Flags.ReadOnly=1;
      check(api.pfnLock(device,&lock),"smooth line readback lock");lockedResource=target;lockedSubresource=0;
      require(lock.pSurfData && lock.Pitch>=32*4,"smooth line readback layout");
      std::vector<BYTE> image(32*32*4);legacy9_point_test::Grid grid(32*32);
      for(UINT y=0;y<32;++y) {
         const auto *row=static_cast<const BYTE *>(lock.pSurfData)+size_t(y)*lock.Pitch;
         std::memcpy(image.data()+y*128,row,128);
         for(UINT x=0;x<32;++x)grid[y*32+x]={row[x*4+2],row[x*4+1],row[x*4],row[x*4+3]};
      }
      D3DDDIARG_UNLOCK unlock{};unlock.hResource=target;check(api.pfnUnlock(device,&unlock),"smooth line readback unlock");lockedResource=nullptr;
      save(name+".bgra",image.data(),DWORD(image.size()));return grid;
   }
   void closed(HRESULT hr) { if (FAILED(hr)) { ++cleanupErrors; std::fprintf(stderr,"cleanup: %08lx\n",(unsigned long)hr); } }
   void close() {
      if (device) {
         if (lockedResource) { D3DDDIARG_UNLOCK a{}; a.hResource = lockedResource; a.SubResourceIndex = lockedSubresource; closed(api.pfnUnlock(device, &a)); lockedResource = nullptr; }
         for (auto x : queries) closed(api.pfnDestroyQuery(device,x)); queries.clear();
         for (auto x : declarations) closed(api.pfnDeleteVertexShaderDecl(device,x)); declarations.clear();
         for (auto x : pixelShaders) closed(api.pfnDeletePixelShader(device,x)); pixelShaders.clear();
         for (auto x : vertexShaders) closed(api.pfnDeleteVertexShaderFunc(device,x)); vertexShaders.clear();
         for (auto it = resources.rbegin(); it != resources.rend(); ++it) closed(api.pfnDestroyResource(device,*it)); resources.clear();
         closed(api.pfnDestroyDevice(device)); device = nullptr;
      }
      if (driverAdapter) { closed(adapters.pfnCloseAdapter(driverAdapter)); driverAdapter = nullptr; }
      if (kernelDevice) {
         D3DKMT_DESTROYDEVICE d{}; d.hDevice = kernelDevice;
         closed(status(proc<PFND3DKMT_DESTROYDEVICE>("D3DKMTDestroyDevice")(&d))); kernelDevice = 0;
      }
      if (adapter) {
         D3DKMT_CLOSEADAPTER a{}; a.hAdapter = adapter;
         closed(status(proc<PFND3DKMT_CLOSEADAPTER>("D3DKMTCloseAdapter")(&a))); adapter = 0;
      }
      if (umd) { FreeLibrary(umd); umd = nullptr; } if (gdi) { FreeLibrary(gdi); gdi = nullptr; }
   }
   ~Run() { close(); }
};

static void module_hash(HMODULE module) {
   require(module != nullptr,"loaded module"); wchar_t path[32768];
   const DWORD n = GetModuleFileNameW(module,path,DWORD(std::size(path))); require(n && n < std::size(path),"module path");
   HANDLE file = CreateFileW(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
   require(file != INVALID_HANDLE_VALUE,"open loaded module");
   HCRYPTPROV provider = 0; HCRYPTHASH hash = 0;
   bool ok = CryptAcquireContextW(&provider,nullptr,nullptr,PROV_RSA_AES,CRYPT_VERIFYCONTEXT) && CryptCreateHash(provider,CALG_SHA_256,0,0,&hash);
   BYTE buffer[65536]; DWORD count = 0;
   while (ok) { ok = ReadFile(file,buffer,sizeof(buffer),&count,nullptr); if (!ok || !count) break; ok = CryptHashData(hash,buffer,count,0); }
   BYTE digest[32]; DWORD size = sizeof(digest); ok = ok && CryptGetHashParam(hash,HP_HASHVAL,digest,&size,0) && size == 32;
   if (hash) CryptDestroyHash(hash); if (provider) CryptReleaseContext(provider,0); CloseHandle(file); require(ok,"module SHA-256");
   std::printf("module\t%ls\t",path); for (BYTE b : digest) std::printf("%02x",b); std::putchar('\n');
}

struct Case {
   std::string name; BYTE type; std::array<BYTE,16> raw{};
   std::array<FLOAT,4> scale{1,1,1,1}, bias{};
   std::array<BYTE,4> expected{0,0,0,255}; bool missing = false;
};
template<typename T> static Case sample(const char *name, BYTE type, std::initializer_list<T> values, std::array<BYTE,4> expected) {
   Case c; c.name = name; c.type = type; c.expected = expected;
   require(values.size()*sizeof(T) <= c.raw.size(),"sample payload"); std::memcpy(c.raw.data(),values.begin(),values.size()*sizeof(T)); return c;
}
static std::vector<Case> cases() {
   std::vector<Case> v;
   v.push_back(sample<float>("float1",D3DDECLTYPE_FLOAT1,{.25f},{64,0,0,255}));
   v.push_back(sample<float>("float2",D3DDECLTYPE_FLOAT2,{.25f,.5f},{64,128,0,255}));
   v.push_back(sample<float>("float3",D3DDECLTYPE_FLOAT3,{.25f,.5f,.75f},{64,128,191,255}));
   v.push_back(sample<float>("float4",D3DDECLTYPE_FLOAT4,{.25f,.5f,.75f,.125f},{64,128,191,32}));
   v.push_back(sample<uint32_t>("d3dcolor",D3DDECLTYPE_D3DCOLOR,{0x203f80bf},{63,128,191,32}));
   v.push_back(sample<BYTE>("ubyte4",D3DDECLTYPE_UBYTE4,{0,1,127,255},{0,1,127,255})); v.back().scale.fill(1.0f/255);
   v.push_back(sample<int16_t>("short2",D3DDECLTYPE_SHORT2,{-32768,32767},{0,255,0,255}));
   v.back().scale[0] = v.back().scale[1] = 1.0f/65535; v.back().bias[0] = v.back().bias[1] = 32768.0f/65535;
   v.push_back(sample<int16_t>("short4",D3DDECLTYPE_SHORT4,{-32768,32767,0,-16384},{0,255,128,64}));
   v.back().scale.fill(1.0f/65535); v.back().bias.fill(32768.0f/65535);
   v.push_back(sample<BYTE>("ubyte4n",D3DDECLTYPE_UBYTE4N,{0,1,127,255},{0,1,127,255}));
   v.push_back(sample<int16_t>("short2n",D3DDECLTYPE_SHORT2N,{-32768,32767},{0,255,0,255}));
   v.back().scale[0] = v.back().scale[1] = .5f; v.back().bias[0] = v.back().bias[1] = .5f;
   v.push_back(sample<int16_t>("short4n",D3DDECLTYPE_SHORT4N,{-32768,32767,0,-16384},{0,255,128,64}));
   v.back().scale.fill(.5f); v.back().bias.fill(.5f);
   v.push_back(sample<uint16_t>("ushort2n",D3DDECLTYPE_USHORT2N,{0,65535},{0,255,0,255}));
   v.push_back(sample<uint16_t>("ushort4n",D3DDECLTYPE_USHORT4N,{0,65535,32768,16384},{0,255,128,64}));
   for (unsigned alpha = 0; alpha < 4; ++alpha) {
      auto u = sample<uint32_t>("udec3",D3DDECLTYPE_UDEC3,{(alpha<<30)|(1023u<<20)|(511u<<10)},{0,127,255,255});
      u.name += std::to_string(alpha); u.scale[0] = u.scale[1] = u.scale[2] = 1.0f/1023; v.push_back(u);
      auto s = sample<uint32_t>("dec3n",D3DDECLTYPE_DEC3N,{(alpha<<30)|(511u<<20)|(1023u<<10)|512u},{0,127,255,255});
      s.name += std::to_string(alpha); for (unsigned i=0;i<3;++i) { s.scale[i]=.5f; s.bias[i]=.5f; } v.push_back(s);
   }
   v.push_back(sample<uint16_t>("float16_2",D3DDECLTYPE_FLOAT16_2,{0x3400,0x3800},{64,128,0,255}));
   v.push_back(sample<uint16_t>("float16_4",D3DDECLTYPE_FLOAT16_4,{0x3400,0x3800,0x3a00,0x3000},{64,128,191,32}));
   Case missing; missing.name="missing"; missing.type=D3DDECLTYPE_FLOAT4; missing.missing=true; v.push_back(missing);
   return v;
}

static void pixels(Run &r) {
   auto &a = r.api; const HANDLE d = r.device;
   r.target = r.resource(D3DDDIFMT_A8R8G8B8,32,32);
   D3DDDIARG_SETRENDERTARGET target{}; target.hRenderTarget = r.target; check(a.pfnSetRenderTarget(d,&target),"target");
   D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32}; check(a.pfnSetViewport(d,&viewport),"viewport");
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE); r.state(D3DDDIRS_ZENABLE,FALSE); r.state(D3DDDIRS_ZWRITEENABLE,FALSE);
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0x90e40000,0x04000004,0xe00f0000,0x90e40001,0xa0e40000,0xa0e40001,0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x02000001,0x800f0800,0xb0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)}; check(a.pfnCreateVertexShaderFunc(d,&v,vs),"VS2"); r.vertexShaders.push_back(v.ShaderHandle);
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)}; check(a.pfnCreatePixelShader(d,&p,ps),"PS2"); r.pixelShaders.push_back(p.ShaderHandle);
   check(a.pfnSetVertexShaderFunc(d,v.ShaderHandle),"bind VS"); check(a.pfnSetPixelShader(d,p.ShaderHandle),"bind PS");
   const uint16_t indices[]{0,1,2}; HANDLE ib = r.resource(D3DDDIFMT_INDEX16,sizeof(indices),1,indices,true);
   D3DDDIARG_SETINDICES setIndex{}; setIndex.hIndexBuffer=ib; setIndex.Stride=2; check(a.pfnSetIndices(d,&setIndex),"index buffer");
   for (const auto &c : cases()) {
      struct Vertex { FLOAT pos[4]; BYTE attribute[16]; } vertices[]{
         {{-1,-1,.5f,1},{}},{{-1,3,.5f,1},{}},{{3,-1,.5f,1},{}}};
      for (auto &vertex : vertices) std::memcpy(vertex.attribute,c.raw.data(),c.raw.size());
      const D3DDDIVERTEXELEMENT elements[]{{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
         {0,16,c.type,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0}};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements=c.missing?1:2;
      check(a.pfnCreateVertexShaderDecl(d,&decl,elements),"vertex declaration"); r.declarations.push_back(decl.ShaderHandle);
      check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"bind declaration");
      D3DDDIARG_SETVERTEXSHADERCONST constants{0,1}; check(a.pfnSetVertexShaderConst(d,&constants,c.scale.data()),"scale");
      constants.Register=1; check(a.pfnSetVertexShaderConst(d,&constants,c.bias.data()),"bias");
      D3DDDIARG_SETSTREAMSOURCEUM up{0,sizeof(Vertex)}; check(a.pfnSetStreamSourceUm(d,&up,vertices),"UP stream");
      D3DDDIARG_DRAWPRIMITIVE draw{}; draw.PrimitiveType=D3DPT_TRIANGLELIST; draw.PrimitiveCount=1;
      r.clear(); check(a.pfnDrawPrimitive(d,&draw,nullptr),"UP draw");
      check(a.pfnDrawPrimitive(d,&draw,nullptr),"UP warm draw"); r.read(c.name+"-up",c.expected);
      HANDLE vb = r.resource(D3DDDIFMT_VERTEXDATA,sizeof(vertices),1,vertices);
      D3DDDIARG_SETSTREAMSOURCE stream{}; stream.hVertexBuffer=vb; stream.Stride=sizeof(Vertex);
      check(a.pfnSetStreamSource(d,&stream),"resident stream");
      D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{}; indexed.PrimitiveType=D3DPT_TRIANGLELIST; indexed.NumVertices=3; indexed.PrimitiveCount=1;
      r.clear(); check(a.pfnDrawIndexedPrimitive(d,&indexed),"resident indexed draw");
      check(a.pfnDrawIndexedPrimitive(d,&indexed),"resident indexed warm draw"); r.read(c.name+"-resident",c.expected);
   }
}

static std::array<BYTE,4> rgba(UINT argb, bool opaque = false, bool srgb = false) {
   std::array<BYTE,4> value{BYTE(argb >> 16), BYTE(argb >> 8), BYTE(argb), opaque ? BYTE(255) : BYTE(argb >> 24)};
   if (srgb) for (unsigned i = 0; i < 3; ++i) {
      const double c = value[i] / 255.0;
      value[i] = BYTE(std::lround(255.0 * (c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4))));
   }
   return value;
}

static constexpr UINT mipColors[]{0x608040c0, 0x6020c860, 0x60e01030};
static constexpr UINT faceColors[]{0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00, 0xff00ffff, 0xffff00ff};

// Padded rows/slices make the physical upload exercise the source pitches too.
static HANDLE texture(Run &r, unsigned dimension, bool opaque = false, unsigned levels = 3,
                      bool faces = false, bool checker = false) {
   const unsigned count = levels * (dimension == 1 ? 6 : 1);
   std::vector<D3DDDI_SURFACEINFO> info(count);
   std::vector<std::vector<BYTE>> data(count);
   for (unsigned sub = 0; sub < count; ++sub) {
      const unsigned level = sub % levels, side = (checker ? 2 : 4) >> level;
      const unsigned depth = dimension == 2 ? side : 1, pitch = side * 4 + 8, slice = pitch * side + 16;
      data[sub].assign(slice * depth, 0xcd);
      for (unsigned z = 0; z < depth; ++z) for (unsigned y = 0; y < side; ++y) for (unsigned x = 0; x < side; ++x) {
         const UINT quad[]{0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff};
         const UINT color = checker ? quad[y * 2 + x] : faces ? faceColors[sub / levels] : mipColors[level];
         std::memcpy(data[sub].data() + z * slice + y * pitch + x * 4, &color, 4);
      }
      info[sub] = {side, side, depth, data[sub].data(), pitch, slice};
   }
   D3DDDIARG_CREATERESOURCE2 create{};
   create.Format = opaque ? D3DDDIFMT_X8R8G8B8 : D3DDDIFMT_A8R8G8B8;
   create.Pool = D3DDDIPOOL_VIDEOMEMORY; create.Flags.Texture = 1;
   create.Flags.CubeMap = dimension == 1; create.Flags.Volume = dimension == 2;
   create.MipLevels = levels; create.SurfCount = count; create.pSurfList = info.data();
   check(r.api.pfnCreateResource2(r.device, &create), "create sampled texture");
   r.resources.push_back(create.hResource); return create.hResource;
}

static void sampler_pixels(Run &r) {
   auto &a = r.api; const HANDLE d = r.device;
   r.target = r.resource(D3DDDIFMT_A8R8G8B8,32,32);
   D3DDDIARG_SETRENDERTARGET rt{}; rt.hRenderTarget = r.target; check(a.pfnSetRenderTarget(d,&rt),"sampler target");
   D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32}; check(a.pfnSetViewport(d,&viewport),"sampler viewport");
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE); r.state(D3DDDIRS_ZENABLE,FALSE); r.state(D3DDDIRS_ZWRITEENABLE,FALSE);
   const FLOAT vertices[][4]{{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1}};
   HANDLE vb = r.resource(D3DDDIFMT_VERTEXDATA,sizeof(vertices),1,vertices);
   D3DDDIARG_SETSTREAMSOURCE stream{}; stream.hVertexBuffer = vb; stream.Stride = sizeof(vertices[0]);
   check(a.pfnSetStreamSource(d,&stream),"sampler vertex buffer");
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements = 1;
   check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"sampler declaration"); r.declarations.push_back(decl.ShaderHandle);
   check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"sampler bind declaration");
   const auto vs = [&](const std::vector<UINT> &code) {
      D3DDDIARG_CREATEVERTEXSHADERFUNC c{UINT(code.size()*4)}; check(a.pfnCreateVertexShaderFunc(d,&c,code.data()),"sampler VS");
      r.vertexShaders.push_back(c.ShaderHandle); return c.ShaderHandle;
   };
   const auto ps = [&](const std::vector<UINT> &code) {
      D3DDDIARG_CREATEPIXELSHADER c{UINT(code.size()*4)}; check(a.pfnCreatePixelShader(d,&c,code.data()),"sampler PS");
      r.pixelShaders.push_back(c.ShaderHandle); return c.ShaderHandle;
   };
   const auto bind = [&](HANDLE vertex, HANDLE pixel) {
      check(a.pfnSetVertexShaderFunc(d,vertex),"sampler bind VS"); check(a.pfnSetPixelShader(d,pixel),"sampler bind PS");
   };
   const auto set = [&](UINT slot, D3DDDITEXTURESTAGESTATETYPE name, UINT value) {
      const D3DDDIARG_TEXTURESTAGESTATE state{slot,name,value}; check(a.pfnSetTextureStageState(d,&state),"sampler state");
   };
   const auto reset = [&](UINT slot) {
      for (auto name : {D3DDDITSS_ADDRESSU,D3DDDITSS_ADDRESSV,D3DDDITSS_ADDRESSW}) set(slot,name,D3DTADDRESS_CLAMP);
      set(slot,D3DDDITSS_MINFILTER,D3DTEXF_POINT); set(slot,D3DDDITSS_MAGFILTER,D3DTEXF_POINT);
      set(slot,D3DDDITSS_MIPFILTER,D3DTEXF_NONE); set(slot,D3DDDITSS_MAXMIPLEVEL,0);
      set(slot,D3DDDITSS_MIPMAPLODBIAS,0); set(slot,D3DDDITSS_SRGBTEXTURE,0);
   };
   const auto coords = [&](std::array<FLOAT,4> value) {
      D3DDDIARG_SETVERTEXSHADERCONST c{0,1}; check(a.pfnSetVertexShaderConst(d,&c,value.data()),"sampler coordinates");
   };
   const auto sample = [&](const std::string &name, std::array<BYTE,4> expected) {
      D3DDDIARG_DRAWPRIMITIVE draw{}; draw.PrimitiveType=D3DPT_TRIANGLELIST; draw.PrimitiveCount=1;
      r.clear(); check(a.pfnDrawPrimitive(d,&draw,nullptr),"sampler draw");
      check(a.pfnDrawPrimitive(d,&draw,nullptr),"sampler warm draw"); r.read(name,expected);
   };
   const UINT types[]{0x90000000,0x98000000,0xa0000000};
   const HANDLE passVs = vs({0xfffe0300,0x0200001f,0x80000000,0x900f0000,
      0x0200001f,0x80000000,0xe00f0000,0x0200001f,0x80000005,0xe00f0001,
      0x02000001,0xe00f0000,0x90e40000,0x02000001,0xe00f0001,0xa0e40000,0xffff});
   const HANDLE copyPs = ps({0xffff0300,0x0200001f,0x80000005,0x900f0000,
      0x02000001,0x800f0800,0x90e40000,0xffff});
   const auto samplingPs = [&](unsigned dim, unsigned slot, bool lod = false) {
      return ps({0xffff0300,0x0200001f,0x80000005,0x900f0000,0x0200001f,types[dim],0xa00f0800u|slot,
         lod ? 0x0300005fu : 0x03000042u,0x800f0000,0x90e40000,0xa0e40800u|slot,
         0x02000001,0x800f0800,0x80e40000,0xffff});
   };
   HANDLE textures[6], staticPs[3];
   for (unsigned dim=0;dim<3;++dim) staticPs[dim]=samplingPs(dim,15);
   // Linear/sRGB view switches and MIPFILTER=NONE versus MAXMIPLEVEL.
   for (unsigned kind=0;kind<6;++kind) {
      const unsigned dim=kind%3; const bool opaque=kind>=3;
      textures[kind]=texture(r,dim,opaque); bind(passVs,staticPs[dim]); reset(15); coords({.25f,.5f,.75f,0});
      check(a.pfnSetTexture(d,15,textures[kind]),"bind sampled texture"); const std::string name="static-"+std::to_string(kind);
      sample(name+"-linear",rgba(mipColors[0],opaque));
      set(15,D3DDDITSS_SRGBTEXTURE,1); sample(name+"-srgb",rgba(mipColors[0],opaque,true));
      set(15,D3DDDITSS_SRGBTEXTURE,0); sample(name+"-linear-again",rgba(mipColors[0],opaque));
      set(15,D3DDDITSS_MAXMIPLEVEL,2); sample(name+"-none-max2",rgba(mipColors[0],opaque));
      set(15,D3DDDITSS_MIPFILTER,D3DTEXF_POINT); set(15,D3DDDITSS_MAXMIPLEVEL,1);
      sample(name+"-point-max1",rgba(mipColors[1],opaque));
      set(15,D3DDDITSS_MAXMIPLEVEL,2); sample(name+"-point-max2",rgba(mipColors[2],opaque));
      set(15,D3DDDITSS_MIPFILTER,D3DTEXF_NONE); sample(name+"-none-again",rgba(mipColors[0],opaque));
   }
   bind(passVs,samplingPs(0,15,true)); reset(15); check(a.pfnSetTexture(d,15,textures[0]),"bind LOD texture");
   set(15,D3DDDITSS_MIPFILTER,D3DTEXF_POINT); coords({.25f,.5f,.75f,1}); sample("explicit-lod1",rgba(mipColors[1]));
   set(15,D3DDDITSS_MIPFILTER,D3DTEXF_LINEAR); coords({.25f,.5f,.75f,1.5f}); sample("explicit-lod1-5",{128,108,72,96});
   // Every vertex sampler, using the public API aliases for binding and DDI
   // aliases for state. Sampling happens in VS, then PS copies its result.
   for (unsigned dim=0;dim<3;++dim) for (unsigned slot=0;slot<4;++slot) {
      HANDLE vertex=vs({0xfffe0300,0x0200001f,0x80000000,0x900f0000,
         0x0200001f,0x80000000,0xe00f0000,0x0200001f,0x80000005,0xe00f0001,
         0x0200001f,types[dim],0xa00f0800u|slot,
         0x0300005f,0x800f0000,0xa0e40000,0xa0e40800u|slot,
         0x02000001,0xe00f0000,0x90e40000,0x02000001,0xe00f0001,0x80e40000,0xffff});
      bind(vertex,copyPs); reset(17+slot); coords({.25f,.5f,.75f,0});
      check(a.pfnSetTexture(d,D3DVERTEXTEXTURESAMPLER0+slot,textures[dim]),"bind VS texture");
      sample("vs-"+std::to_string(dim)+"-"+std::to_string(slot),rgba(mipColors[0]));
   }
   // PS15 was exercised above; prove the remaining fifteen real bindings.
   for (unsigned slot=0;slot<15;++slot) {
      bind(passVs,samplingPs(0,slot)); reset(slot); coords({.25f,.5f,.75f,0});
      check(a.pfnSetTexture(d,slot,textures[0]),"bind PS slot"); sample("ps-slot-"+std::to_string(slot),rgba(mipColors[0]));
   }
   // These SM1 tokens are also exercised by native_dynamic_textures. Keep the
   // shader fixed while null/type/sRGB changes are delivered through constants.
   for (unsigned minor=1;minor<=4;++minor) {
      const unsigned slot=minor==4?5:3;
      HANDLE vertex=vs({0xfffe0200,0x0200001f,0x80000000,0x900f0000,
         0x02000001,0xc00f0000,0x90e40000,0x02000001,0xe00f0000u|slot,0xa0e40000,0xffff});
      HANDLE pixel=ps(minor==4 ? std::vector<UINT>{0xffff0104,0x42,0x800f0005,0xb0e40005,1,0x800f0000,0x80e40005,0xffff} :
         std::vector<UINT>{0xffff0100u|minor,0x42,0xb00f0003,1,0x800f0000,0xb0e40003,0xffff});
      bind(vertex,pixel); reset(slot); coords({.25f,.5f,.75f,1});
      check(a.pfnSetTexture(d,slot,nullptr),"SM1 null binding"); const std::string name="sm1-"+std::to_string(minor);
      sample(name+"-null",{0,0,0,255});
      for (unsigned dim=0;dim<3;++dim) {
         set(slot,D3DDDITSS_SRGBTEXTURE,0); check(a.pfnSetTexture(d,slot,textures[dim]),"SM1 dynamic dimension");
         sample(name+"-dim-"+std::to_string(dim),rgba(mipColors[0]));
         set(slot,D3DDDITSS_SRGBTEXTURE,1); sample(name+"-srgb-"+std::to_string(dim),rgba(mipColors[0],false,true));
      }
      check(a.pfnSetTexture(d,slot,nullptr),"SM1 null after dimension"); sample(name+"-null-again",{0,0,0,255});
   }
   HANDLE cube=texture(r,1,false,1,true); bind(passVs,staticPs[1]); reset(15);
   check(a.pfnSetTexture(d,15,cube),"bind face-colored cube");
   set(15,D3DDDITSS_MINFILTER,D3DTEXF_LINEAR); set(15,D3DDDITSS_MAGFILTER,D3DTEXF_LINEAR);
   for (unsigned face=0;face<6;++face) for (unsigned edge=0;edge<2;++edge) {
      std::array<FLOAT,4> direction{}; direction[face/2]=(face&1)?-1.f:1.f;
      if(edge) direction[(face/2+1)%3]=.999f;
      coords(direction); sample("cube-face-"+std::to_string(face)+(edge?"-edge":"-center"),rgba(faceColors[face]));
   }
   HANDLE quad=texture(r,0,false,1,false,true); bind(passVs,staticPs[0]); reset(15);
   check(a.pfnSetTexture(d,15,quad),"bind address quad"); const UINT border=0x802d63b1; set(15,D3DDDITSS_BORDERCOLOR,border);
   for (UINT mode : {D3DTADDRESS_WRAP,D3DTADDRESS_MIRROR,D3DTADDRESS_CLAMP,D3DTADDRESS_BORDER,D3DTADDRESS_MIRRORONCE}) {
      set(15,D3DDDITSS_ADDRESSU,mode);
      for (unsigned side=0;side<2;++side) {
         coords({side?1.25f:-.25f,.25f,0,0});
         const UINT color=mode==D3DTADDRESS_BORDER?border:mode==D3DTADDRESS_WRAP?(side?faceColors[0]:faceColors[1]):(side?faceColors[1]:faceColors[0]);
         sample("address-"+std::to_string(mode)+"-"+std::to_string(side),rgba(color));
      }
   }
   set(15,D3DDDITSS_ADDRESSU,D3DTADDRESS_CLAMP); set(15,D3DDDITSS_MINFILTER,D3DTEXF_LINEAR); set(15,D3DDDITSS_MAGFILTER,D3DTEXF_LINEAR);
   coords({.5f,.5f,0,0}); sample("bilinear-center",{128,128,128,255});
}

static void stream_pixels(Run &r) {
   auto &a=r.api; const HANDLE d=r.device;
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);
   D3DDDIARG_SETRENDERTARGET rt{}; rt.hRenderTarget=r.target; check(a.pfnSetRenderTarget(d,&rt),"stream target");
   D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32}; check(a.pfnSetViewport(d,&viewport),"stream viewport");
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE); r.state(D3DDDIRS_ZENABLE,FALSE); r.state(D3DDDIRS_ZWRITEENABLE,FALSE);
   const auto vertexShader=[&](const std::vector<UINT> &code) {
      D3DDDIARG_CREATEVERTEXSHADERFUNC c{UINT(code.size()*4)}; check(a.pfnCreateVertexShaderFunc(d,&c,code.data()),"stream VS");
      r.vertexShaders.push_back(c.ShaderHandle); return c.ShaderHandle;
   };
   const auto pixelShader=[&](const std::vector<UINT> &code) {
      D3DDDIARG_CREATEPIXELSHADER c{UINT(code.size()*4)}; check(a.pfnCreatePixelShader(d,&c,code.data()),"stream PS");
      r.pixelShaders.push_back(c.ShaderHandle); return c.ShaderHandle;
   };
   const HANDLE vs=vertexShader({0xfffe0200,0x0200001f,0x80000000,0x900f0000,
      0x0200001f,0x80000005,0x900f0001,0x02000001,0xc00f0000,0x90e40000,
      0x02000001,0xe00f0000,0x90e40001,0xffff});
   const HANDLE ps=pixelShader({0xffff0200,0x0200001f,0x80000000,0xb00f0000,
      0x02000001,0x800f0800,0xb0e40000,0xffff});
   check(a.pfnSetVertexShaderFunc(d,vs),"stream bind VS"); check(a.pfnSetPixelShader(d,ps),"stream bind PS");
   const auto declaration=[&](const std::vector<D3DDDIVERTEXELEMENT> &elements) {
      D3DDDIARG_CREATEVERTEXSHADERDECL c{}; c.NumVertexElements=UINT(elements.size());
      check(a.pfnCreateVertexShaderDecl(d,&c,elements.data()),"stream declaration"); r.declarations.push_back(c.ShaderHandle);
      check(a.pfnSetVertexShaderDecl(d,c.ShaderHandle),"stream bind declaration");
   };
   const auto layout=[&](WORD position,WORD color,WORD colorOffset=4,bool unused=false) {
      std::vector<D3DDDIVERTEXELEMENT> elements{
         {position,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
         {color,colorOffset,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0}};
      if (unused) elements.push_back({7,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,1});
      declaration(elements);
   };
   const auto bind=[&](UINT slot,HANDLE buffer,UINT offset,UINT stride) {
      const D3DDDIARG_SETSTREAMSOURCE s{slot,buffer,offset,stride}; check(a.pfnSetStreamSource(d,&s),"stream binding");
   };
   std::array<BYTE,128> positions{};
   const FLOAT triangle[][4]{{10,10,.5f,1},{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1},{10,10,.5f,1}};
   for(UINT i=0;i<5;++i) std::memcpy(positions.data()+8+i*24,triangle[i],16);
   std::array<BYTE,80> colors{};
   const UINT baseColor=0x804080c0, changedColor=0x4020e060, zeroColor=0xff00ff00;
   const auto fillColors=[&](UINT first,UINT last,UINT color) {
      for(UINT i=first;i<=last;++i) std::memcpy(colors.data()+8+i*12,&color,4);
   };
   fillColors(0,4,baseColor); fillColors(0,0,zeroColor);
   const HANDLE positionBuffer=r.resource(D3DDDIFMT_VERTEXDATA,positions.size(),1,positions.data());
   const HANDLE colorBuffer=r.resource(D3DDDIFMT_VERTEXDATA,colors.size(),1,colors.data());
   const HANDLE constantColor=r.resource(D3DDDIFMT_VERTEXDATA,4,1,&baseColor);
   D3DDDIARG_DRAWPRIMITIVE draw{}; draw.PrimitiveType=D3DPT_TRIANGLELIST; draw.PrimitiveCount=1; draw.VStart=1;
   const auto sample=[&](const std::string &name,UINT color) {
      r.clear(); check(a.pfnDrawPrimitive(d,&draw,nullptr),"multi-stream draw");
      check(a.pfnDrawPrimitive(d,&draw,nullptr),"multi-stream warm draw"); r.read(name,rgba(color));
   };
   for(WORD slot=0;slot<16;++slot) {
      const WORD next=(slot+1)%16; layout(slot,next,0);
      bind(slot,positionBuffer,8,24); bind(next,constantColor,0,0);
      sample("stream-slot-"+std::to_string(slot),baseColor);
   }
   layout(3,15); bind(3,positionBuffer,8,24); bind(15,colorBuffer,4,12);
   sample("stream-resident",baseColor);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{}; indexed.PrimitiveType=D3DPT_TRIANGLELIST; indexed.PrimitiveCount=1;
   indexed.BaseVertexIndex=-1; indexed.MinIndex=2; indexed.NumVertices=3;
   for(UINT size:{2u,4u}) {
      const UINT16 small[]{2,3,4}; const UINT large[]{2,3,4};
      HANDLE ib=r.resource(size==2?D3DDDIFMT_INDEX16:D3DDDIFMT_INDEX32,3*size,1,size==2?static_cast<const void *>(small):large,true);
      D3DDDIARG_SETINDICES si{}; si.hIndexBuffer=ib; si.Stride=size; check(a.pfnSetIndices(d,&si),"stream index binding");
      r.clear(); check(a.pfnDrawIndexedPrimitive(d,&indexed),"stream signed indexed draw");
      check(a.pfnDrawIndexedPrimitive(d,&indexed),"stream signed indexed warm draw"); r.read("stream-index-"+std::to_string(size*8),rgba(baseColor));
   }
   D3DDDIARG_SETSTREAMSOURCEUM up{15,12}; check(a.pfnSetStreamSourceUm(d,&up,colors.data()+4),"stream UP binding");
   sample("stream-up",baseColor); fillColors(1,3,changedColor); sample("stream-up-mutated",changedColor);
   bind(15,colorBuffer,4,12); sample("stream-resident-again",baseColor);
   bind(15,colorBuffer,4,0); sample("stream-zero-stride",zeroColor);
   bind(15,colorBuffer,4,12); bind(7,nullptr,0,0); layout(3,15,4,true); sample("stream-unused",baseColor);
   layout(0,15); bind(0,positionBuffer,8,24);
   const HANDLE missing=vertexShader({0xfffe0200,0x0200001f,0x80000000,0x900f0000,
      0x0200001f,0x80000005,0x900f0001,0x0200001f,0x80010005,0x900f0002,
      0x02000001,0xc00f0000,0x90e40000,0x03000002,0xe00f0000,0x90e40001,0x90e40002,0xffff});
   check(a.pfnSetVertexShaderFunc(d,missing),"stream missing-input VS"); sample("stream-missing",baseColor|0xff000000);
   check(a.pfnSetVertexShaderFunc(d,vs),"stream restore VS"); sample("stream-missing-restored",baseColor);
   const UINT offsetColor=0xffd03070;
   fillColors(0,2,offsetColor); fillColors(3,4,changedColor);
   HANDLE byteColors=r.resource(D3DDDIFMT_VERTEXDATA,colors.size(),1,colors.data()); bind(15,byteColors,4,12);
   D3DDDIARG_DRAWPRIMITIVE2 draw2{D3DPT_TRIANGLELIST,24,1};
   r.clear(); check(a.pfnDrawPrimitive2(d,&draw2),"stream-zero byte offset");
   check(a.pfnDrawPrimitive2(d,&draw2),"stream-zero byte offset warm"); r.read("stream-draw2",rgba(offsetColor));
   fillColors(2,4,changedColor); HANDLE indexedColors=r.resource(D3DDDIFMT_VERTEXDATA,colors.size(),1,colors.data()); bind(15,indexedColors,4,12);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed2{D3DPT_TRIANGLELIST,-24,2,3,0,1}; const UINT16 indices[]{2,3,4};
   r.clear(); check(a.pfnDrawIndexedPrimitive2(d,&indexed2,2,indices,nullptr),"indexed stream-zero byte offset");
   check(a.pfnDrawIndexedPrimitive2(d,&indexed2,2,indices,nullptr),"indexed stream-zero byte offset warm"); r.read("stream-indexed2",rgba(changedColor));
   std::vector<UINT> code{0xfffe0300}; std::vector<D3DDDIVERTEXELEMENT> all;
   const FLOAT contribution[]{1.f/32,1.f/64,1.f/128,1.f/32};
   for(UINT i=0;i<16;++i) {
      code.insert(code.end(),{0x0200001f,i?0x80000005u|((i-1)<<16):0x80000000u,0x900f0000u|i});
      all.push_back({WORD(i),0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,BYTE(i?D3DDECLUSAGE_TEXCOORD:D3DDECLUSAGE_POSITION),BYTE(i?i-1:0)});
      if(i) bind(i,r.resource(D3DDDIFMT_VERTEXDATA,sizeof(contribution),1,contribution),0,0);
   }
   bind(0,positionBuffer,8,24);
   code.insert(code.end(),{0x0200001f,0x80000000,0xe00f0000,0x0200001f,0x80000005,0xe00f0001,
      0x02000001,0xe00f0000,0x90e40000,0x02000001,0x800f0000,0x90e40001});
   for(UINT i=2;i<16;++i) code.insert(code.end(),{0x03000002,0x800f0000,0x80e40000,0x90e40000u|i});
   code.insert(code.end(),{0x02000001,0xe00f0001,0x80e40000,0xffff});
   HANDLE full=vertexShader(code), copy=pixelShader({0xffff0300,0x0200001f,0x80000005,0x900f0000,
      0x02000001,0x800f0800,0x90e40000,0xffff});
   declaration(all); check(a.pfnSetVertexShaderFunc(d,full),"all streams VS"); check(a.pfnSetPixelShader(d,copy),"all streams PS");
   r.clear(); check(a.pfnDrawPrimitive(d,&draw,nullptr),"all sixteen streams");
   check(a.pfnDrawPrimitive(d,&draw,nullptr),"all sixteen streams warm"); r.read("stream-all-sixteen",{120,60,30,120});
}

static void instance_pixels(Run &r) {
   auto &a=r.api;const HANDLE d=r.device;
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);
   D3DDDIARG_SETRENDERTARGET rt{};rt.hRenderTarget=r.target;check(a.pfnSetRenderTarget(d,&rt),"instance target");
   D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32};check(a.pfnSetViewport(d,&viewport),"instance viewport");
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_ZWRITEENABLE,FALSE);
   r.state(D3DDDIRS_SRCBLEND,D3DBLEND_ONE);r.state(D3DDDIRS_DESTBLEND,D3DBLEND_ONE);
   r.state(D3DDDIRS_BLENDOP,D3DBLENDOP_ADD);r.state(D3DDDIRS_ALPHABLENDENABLE,TRUE);
   const auto vertexShader=[&](const std::vector<UINT> &code) {
      D3DDDIARG_CREATEVERTEXSHADERFUNC c{UINT(code.size()*4)};check(a.pfnCreateVertexShaderFunc(d,&c,code.data()),"instance VS");
      r.vertexShaders.push_back(c.ShaderHandle);return c.ShaderHandle;
   };
   const HANDLE vs=vertexShader({0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0x90e40000,0x02000001,0xe00f0000,0x90e40001,0xffff});
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x02000001,0x800f0800,0xb0e40000,0xffff};
   D3DDDIARG_CREATEPIXELSHADER pc{sizeof(ps)};check(a.pfnCreatePixelShader(d,&pc,ps),"instance PS");r.pixelShaders.push_back(pc.ShaderHandle);
   check(a.pfnSetVertexShaderFunc(d,vs),"instance bind VS");check(a.pfnSetPixelShader(d,pc.ShaderHandle),"instance bind PS");
   const auto declaration=[&](const std::vector<D3DDDIVERTEXELEMENT> &elements) {
      D3DDDIARG_CREATEVERTEXSHADERDECL c{};c.NumVertexElements=UINT(elements.size());
      check(a.pfnCreateVertexShaderDecl(d,&c,elements.data()),"instance declaration");r.declarations.push_back(c.ShaderHandle);
      check(a.pfnSetVertexShaderDecl(d,c.ShaderHandle),"instance bind declaration");return c.ShaderHandle;
   };
   const HANDLE decl=declaration({{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
      {15,0,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0}});
   const auto bind=[&](UINT slot,HANDLE buffer,UINT offset,UINT stride) {
      const D3DDDIARG_SETSTREAMSOURCE s{slot,buffer,offset,stride};check(a.pfnSetStreamSource(d,&s),"instance stream binding");
   };
   const auto frequency=[&](UINT slot,UINT value) {
      const D3DDDIARG_SETSTREAMSOURCEFREQ f{slot,value};check(a.pfnSetStreamSourceFreq(d,&f),"instance frequency");
   };
   const auto rates=[&](UINT count,UINT divisor) {
      frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|count);frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|divisor);
   };
   const FLOAT vertices[][4]{{10,10,.5f,1},{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1},{10,10,.5f,1}};
   UINT colors[]{0,0x00200000,0x00002000,0x00000020};
   HANDLE geometry=r.resource(D3DDDIFMT_VERTEXDATA,sizeof(vertices),1,vertices);
   HANDLE color=r.resource(D3DDDIFMT_VERTEXDATA,sizeof(colors),1,colors);
   bind(0,geometry,0,16);bind(15,color,4,4);
   const UINT16 small[]{2,3,4};const UINT large[]{2,3,4};
   HANDLE ib=r.resource(D3DDDIFMT_INDEX16,sizeof(small),1,small,true);
   const auto indices=[&](HANDLE buffer,UINT size) {
      D3DDDIARG_SETINDICES s{};s.hIndexBuffer=buffer;s.Stride=size;check(a.pfnSetIndices(d,&s),"instance index binding");
   };
   indices(ib,2);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
   draw.BaseVertexIndex=-1;draw.MinIndex=2;draw.NumVertices=3;
   const auto clear=[&]() {
      D3DDDIARG_CLEAR c{};c.Flags=D3DCLEAR_TARGET;const RECT rect{0,0,32,32};check(a.pfnClear(d,&c,1,&rect),"clear instance black");
   };
   const auto sample=[&](const std::string &name,std::array<BYTE,4> expected,HRESULT wanted=S_OK) {
      clear();const HRESULT hr=a.pfnDrawIndexedPrimitive(d,&draw);
      if(SUCCEEDED(wanted)) check(hr,"indexed instance draw");else require(hr==wanted,"instance bounds must reject before drawing");
      r.read(name,expected);
   };
   // Additive overlapping instances make the count and each frequency divisor
   // visible in every pixel. Contributions stay below target saturation.
   rates(1,1);sample("inst-one",{32,0,0,0});
   rates(5,2);sample("inst-five-div2",{64,64,32,0});sample("inst-five-div2-warm",{64,64,32,0});
   rates(3,1);sample("inst-three-div1",{32,32,32,0});
   rates(2,2);sample("inst-two-div2",{64,0,0,0});
   rates(7,3);sample("inst-seven-div3",{96,96,32,0});
   const UINT shortColors[]{0,0x00200000};HANDLE shortColor=r.resource(D3DDDIFMT_VERTEXDATA,sizeof(shortColors),1,shortColors);
   bind(15,shortColor,4,4);rates(3,7);sample("inst-short-valid-div7",{96,0,0,0});
   rates(3,1);sample("inst-short-rejected",{0,0,0,0},E_INVALIDARG);
   D3DDDIARG_SETSTREAMSOURCEUM up{15,4};check(a.pfnSetStreamSourceUm(d,&up,colors+1),"instance UP");
   rates(5,2);sample("inst-up",{64,64,32,0});colors[2]=0x00001000;sample("inst-up-mutated",{64,32,32,0});
   bind(15,color,4,4);sample("inst-resident-restored",{64,64,32,0});
   bind(15,color,4,0);rates(3,1);sample("inst-zero-stride",{96,0,0,0});
   bind(15,color,4,4);rates(5,2);up={0,16};check(a.pfnSetStreamSourceUm(d,&up,vertices),"instance geometry UP");
   sample("inst-geometry-fallback",{64,64,32,0});
   bind(0,geometry,0,16);check(a.pfnSetIndicesUm(d,2,small),"instance index UP");sample("inst-index-fallback",{64,64,32,0});
   HANDLE wide=r.resource(D3DDDIFMT_INDEX32,sizeof(large),1,large,true);indices(wide,4);sample("inst-index32",{64,64,32,0});
   HANDLE pairVs=vertexShader({0xfffe0200,0x0200001f,0x80000000,0x900f0000,
      0x0200001f,0x80000005,0x900f0001,0x0200001f,0x80010005,0x900f0002,
      0x02000001,0xc00f0000,0x90e40000,0x03000002,0xe00f0000,0x90e40001,0x90e40002,0xffff});
   check(a.pfnSetVertexShaderFunc(d,pairVs),"two instance streams VS");
   declaration({{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
      {7,0,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0},
      {15,0,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,1}});
   const UINT first[]{0x00080000,0x00000800,0x00000008},second[]{0x00000008,0x00000800};
   bind(7,r.resource(D3DDDIFMT_VERTEXDATA,sizeof(first),1,first),0,4);
   bind(15,r.resource(D3DDDIFMT_VERTEXDATA,sizeof(second),1,second),0,4);
   frequency(7,D3DSTREAMSOURCE_INSTANCEDATA|2);rates(5,3);sample("inst-two-rates",{16,32,32,0});
   frequency(0,1);frequency(7,1);frequency(15,1);check(a.pfnSetVertexShaderFunc(d,vs),"restore ordinary VS");
   check(a.pfnSetVertexShaderDecl(d,decl),"restore ordinary declaration");bind(15,color,4,0);
   r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);
   D3DDDIARG_DRAWPRIMITIVE plain{};plain.PrimitiveType=D3DPT_TRIANGLELIST;plain.PrimitiveCount=1;plain.VStart=1;
   clear();check(a.pfnDrawPrimitive(d,&plain,nullptr),"ordinary draw after instancing reset");r.read("inst-reset-ordinary",{32,0,0,0});
}

static void depth_pixels(Run &r) {
   auto &a=r.api;const HANDLE d=r.device;
   UINT count=0;D3DDDIARG_GETCAPS caps{};caps.Type=D3DDDICAPS_GETFORMATCOUNT;caps.DataSize=sizeof(count);caps.pData=&count;
   check(r.adapters.pfnGetCaps(r.driverAdapter,&caps),"depth format count");require(count>=7 && count<64,"depth formats enumerated");
   std::vector<FORMATOP> formats(count);caps.Type=D3DDDICAPS_GETFORMATDATA;caps.DataSize=UINT(formats.size()*sizeof(FORMATOP));caps.pData=formats.data();
   check(r.adapters.pfnGetCaps(r.driverAdapter,&caps),"depth format table");
   for(auto f:{D3DDDIFMT_D16,D3DDDIFMT_D16_LOCKABLE,D3DDDIFMT_D24S8,D3DDDIFMT_D24X8,D3DDDIFMT_D32F_LOCKABLE})
      require(std::count_if(formats.begin(),formats.end(),[&](const auto &row){return row.Format==f && (row.Operations&FORMATOP_ZSTENCIL);})==1,"reported depth format");
   std::printf("depth-formats\tcount=%u\tD16/D16_LOCKABLE/D24S8/D24X8/D32F_LOCKABLE\n",count);
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);D3DDDIARG_SETRENDERTARGET rt{};rt.hRenderTarget=r.target;
   check(a.pfnSetRenderTarget(d,&rt),"depth color target");
   const auto viewport=[&](UINT width=32) {const D3DDDIARG_VIEWPORTINFO v{0,0,width,32};check(a.pfnSetViewport(d,&v),"depth viewport");};viewport();
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_SCISSORTESTENABLE,FALSE);
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC vc{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER pc{sizeof(ps)};
   check(a.pfnCreateVertexShaderFunc(d,&vc,vs),"depth VS");r.vertexShaders.push_back(vc.ShaderHandle);
   check(a.pfnCreatePixelShader(d,&pc,ps),"depth PS");r.pixelShaders.push_back(pc.ShaderHandle);
   check(a.pfnSetVertexShaderFunc(d,vc.ShaderHandle),"depth bind VS");check(a.pfnSetPixelShader(d,pc.ShaderHandle),"depth bind PS");
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"depth declaration");
   r.declarations.push_back(decl.ShaderHandle);check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"depth bind declaration");
   const auto surface=[&](D3DDDIFORMAT format,UINT size=32) {
      D3DDDI_SURFACEINFO info{};info.Width=info.Height=size;info.Depth=1;
      D3DDDIARG_CREATERESOURCE2 c{};c.Format=format;c.Pool=D3DDDIPOOL_VIDEOMEMORY;c.Flags.ZBuffer=1;
      c.SurfCount=c.MipLevels=1;c.pSurfList=&info;check(a.pfnCreateResource2(d,&c),"create depth surface");
      r.resources.push_back(c.hResource);return c.hResource;
   };
   const auto bind=[&](HANDLE depth) {const D3DDDIARG_SETDEPTHSTENCIL b{depth};check(a.pfnSetDepthStencil(d,&b),"bind depth surface");};
   const RECT full{0,0,32,32},left{0,0,16,32};
   const auto clear=[&](UINT flags,float z=1,UINT stencil=0,const RECT *rect=nullptr,UINT n=1) {
      if(!rect && n) rect=&full;
      D3DDDIARG_CLEAR c{};c.Flags=flags;c.FillDepth=z;c.FillStencil=stencil;check(a.pfnClear(d,&c,n,rect),"depth/stencil clear");
   };
   const auto draw=[&](float z,UINT color,bool reverse=false) {
      FLOAT v[][4]{{-1,-1,z,1},{-1,3,z,1},{3,-1,z,1}};
      if(reverse) for(unsigned i=0;i<4;++i) std::swap(v[1][i],v[2][i]);
      const auto bytes=rgba(color);const FLOAT c[]{bytes[0]/255.f,bytes[1]/255.f,bytes[2]/255.f,bytes[3]/255.f};
      const D3DDDIARG_SETPIXELSHADERCONST constant{0,1};check(a.pfnSetPixelShaderConst(d,&constant,c),"depth color constant");
      const D3DDDIARG_SETSTREAMSOURCEUM stream{0,16};check(a.pfnSetStreamSourceUm(d,&stream,v),"depth vertices");
      D3DDDIARG_DRAWPRIMITIVE p{};p.PrimitiveType=D3DPT_TRIANGLELIST;p.PrimitiveCount=1;return a.pfnDrawPrimitive(d,&p,nullptr);
   };
   const auto paint=[&](float z,UINT color,bool reverse=false) {check(draw(z,color,reverse),"depth/stencil draw");};
   const auto reset=[&]() {
      r.state(D3DDDIRS_ZENABLE,TRUE);r.state(D3DDDIRS_ZWRITEENABLE,TRUE);r.state(D3DDDIRS_ZFUNC,D3DCMP_LESS);
      r.state(D3DDDIRS_STENCILENABLE,FALSE);r.state(D3DDDIRS_TWOSIDEDSTENCILMODE,FALSE);r.state(D3DDDIRS_COLORWRITEENABLE,15);
      r.state(D3DDDIRS_STENCILMASK,0xff);r.state(D3DDDIRS_STENCILWRITEMASK,0xff);r.state(D3DDDIRS_STENCILREF,0);
      r.state(D3DDDIRS_STENCILFUNC,D3DCMP_ALWAYS);r.state(D3DDDIRS_STENCILFAIL,D3DSTENCILOP_KEEP);
      r.state(D3DDDIRS_STENCILZFAIL,D3DSTENCILOP_KEEP);r.state(D3DDDIRS_STENCILPASS,D3DSTENCILOP_KEEP);
   };
   constexpr UINT red=0xffff0000,green=0xff00ff00;
   HANDLE stencilSurface=nullptr;
   for(auto format:{D3DDDIFMT_D16,D3DDDIFMT_D16_LOCKABLE,D3DDDIFMT_D24S8,D3DDDIFMT_D24X8,D3DDDIFMT_D32F_LOCKABLE}) {
      HANDLE depth=surface(format);bind(depth);reset();const std::string name="depth-"+std::to_string(UINT(format));
      if(format==D3DDDIFMT_D24S8) stencilSurface=depth;
      for(UINT cmp=1;cmp<=8;++cmp) {
         clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER,.5f);r.state(D3DDDIRS_ZFUNC,cmp);paint(.25f,red);
         const bool pass=cmp==D3DCMP_LESS || cmp==D3DCMP_LESSEQUAL || cmp==D3DCMP_NOTEQUAL || cmp==D3DCMP_ALWAYS;
         r.read(name+"-cmp-"+std::to_string(cmp),rgba(pass?red:0));
      }
      r.state(D3DDDIRS_ZFUNC,D3DCMP_LESS);clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER);
      r.state(D3DDDIRS_ZWRITEENABLE,FALSE);paint(.25f,red);r.state(D3DDDIRS_ZWRITEENABLE,TRUE);paint(.5f,green);r.read(name+"-write-off",rgba(green));
      clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER);paint(.25f,red);paint(.5f,green);r.read(name+"-write-on",rgba(red));
      r.state(D3DDDIRS_ZENABLE,FALSE);paint(.75f,green);r.read(name+"-disabled",rgba(green));r.state(D3DDDIRS_ZENABLE,TRUE);
      bind(nullptr);paint(.9f,red);r.read(name+"-detached",rgba(red));bind(depth);
      clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER);clear(D3DCLEAR_ZBUFFER,0,0,&left);paint(.5f,red);r.read(name+"-rect",rgba(0),&left,rgba(red));
      clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER);viewport(16);clear(8|D3DCLEAR_ZBUFFER,0,0,nullptr,0);viewport();
      paint(.5f,red);r.read(name+"-compute-rect",rgba(0),&left,rgba(red));
      clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER);clear(D3DCLEAR_ZBUFFER,0,0,nullptr,0);paint(.5f,red);r.read(name+"-empty-clear",rgba(red));
      HANDLE small=surface(format,16);bind(small);clear(D3DCLEAR_TARGET);require(draw(.5f,red)==D3DERR_INVALIDCALL,"small depth rejected");
      r.read(name+"-small-rejected",rgba(0));bind(depth);
      const bool lockable=format==D3DDDIFMT_D16_LOCKABLE || format==D3DDDIFMT_D32F_LOCKABLE;
      D3DDDIARG_LOCK lock{};lock.hResource=depth;lock.Flags.ReadOnly=1;
      if(!lockable) require(a.pfnLock(d,&lock)==D3DERR_INVALIDCALL,"ordinary depth not lockable");
      else {
         clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER,.5f);check(a.pfnLock(d,&lock),"raw depth readback");r.lockedResource=depth;
         const UINT bytes=format==D3DDDIFMT_D16_LOCKABLE?2:4;require(lock.pSurfData && lock.Pitch>=32*bytes,"depth readback pitch");
         std::vector<BYTE> raw(32*32*bytes);unsigned mismatches=0;
         for(UINT y=0;y<32;++y) for(UINT x=0;x<32;++x) {
            const BYTE *from=static_cast<const BYTE *>(lock.pSurfData)+y*lock.Pitch+x*bytes;
            std::memcpy(raw.data()+(y*32+x)*bytes,from,bytes);
            if(bytes==2){UINT16 value;std::memcpy(&value,from,2);mismatches+=std::abs(int(value)-32768)>1;}
            else{float value;std::memcpy(&value,from,4);mismatches+=!std::isfinite(value)||std::abs(value-.5f)>1e-6f;}
         }
         require(draw(.25f,red)==D3DERR_INVALIDCALL,"locked depth rejects draw");
         D3DDDIARG_UNLOCK unlock{};unlock.hResource=depth;check(a.pfnUnlock(d,&unlock),"depth readback unlock");r.lockedResource=nullptr;
         r.save(name+".depth",raw.data(),DWORD(raw.size()));std::printf("depth-readback\t%s\tbytes=%u\tmismatches=%u\n",name.c_str(),bytes,mismatches);
         require(!mismatches,"depth numeric readback");r.read(name+"-locked-rejected",rgba(0));
         lock.Flags.ReadOnly=0;lock.Flags.WriteOnly=1;lock.Flags.AreaValid=1;lock.Area=left;
         check(a.pfnLock(d,&lock),"depth region write lock");r.lockedResource=depth;
         for(UINT y=0;y<32;++y) std::memset(static_cast<BYTE *>(lock.pSurfData)+y*lock.Pitch,0,16*bytes);
         check(a.pfnUnlock(d,&unlock),"depth region write unlock");r.lockedResource=nullptr;
         paint(.25f,red);r.read(name+"-locked-region-write",rgba(0),&left,rgba(red));
      }
      if(format!=D3DDDIFMT_D24S8) {D3DDDIARG_CLEAR bad{};bad.Flags=D3DCLEAR_TARGET|D3DCLEAR_STENCIL;
         require(a.pfnClear(d,&bad,1,&full)==D3DERR_INVALIDCALL,"absent stencil rejects entire clear");}
   }
   bind(stencilSurface);reset();r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,TRUE);
   for(UINT cmp=1;cmp<=8;++cmp) {
      clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER|D3DCLEAR_STENCIL,1,0x50);r.state(D3DDDIRS_STENCILFUNC,cmp);r.state(D3DDDIRS_STENCILREF,0x25);paint(.5f,red);
      const bool pass=cmp==D3DCMP_LESS || cmp==D3DCMP_LESSEQUAL || cmp==D3DCMP_NOTEQUAL || cmp==D3DCMP_ALWAYS;
      r.read("stencil-cmp-"+std::to_string(cmp),rgba(pass?red:0));
   }
   const auto stencilCheck=[&](const std::string &name,UINT value,bool reverse=false) {
      r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_COLORWRITEENABLE,15);r.state(D3DDDIRS_STENCILFUNC,D3DCMP_EQUAL);
      r.state(D3DDDIRS_STENCILREF,value);r.state(D3DDDIRS_STENCILFAIL,D3DSTENCILOP_KEEP);
      r.state(D3DDDIRS_STENCILZFAIL,D3DSTENCILOP_KEEP);r.state(D3DDDIRS_STENCILPASS,D3DSTENCILOP_KEEP);
      paint(.5f,green,reverse);r.read(name,rgba(green));
   };
   for(UINT trigger=0;trigger<3;++trigger) for(UINT op=1;op<=8;++op) {
      const UINT initial=op==D3DSTENCILOP_INCRSAT || op==D3DSTENCILOP_INCR?0xff:op==D3DSTENCILOP_DECRSAT || op==D3DSTENCILOP_DECR?0:0x3c;
      reset();r.state(D3DDDIRS_STENCILENABLE,TRUE);clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER|D3DCLEAR_STENCIL,.5f,initial);
      r.state(D3DDDIRS_COLORWRITEENABLE,0);r.state(D3DDDIRS_STENCILREF,0x27);
      r.state(D3DDDIRS_STENCILFUNC,trigger==1?D3DCMP_NEVER:D3DCMP_ALWAYS);
      r.state(D3DDDIRS_ZENABLE,trigger==2);r.state(D3DDDIRS_ZFUNC,D3DCMP_NEVER);
      r.state(trigger==0?D3DDDIRS_STENCILPASS:trigger==1?D3DDDIRS_STENCILFAIL:D3DDDIRS_STENCILZFAIL,op);paint(.5f,red);
      const UINT expected=op==D3DSTENCILOP_KEEP?initial:op==D3DSTENCILOP_ZERO?0:op==D3DSTENCILOP_REPLACE?0x27:
         op==D3DSTENCILOP_INCRSAT?std::min(initial+1,255u):op==D3DSTENCILOP_DECRSAT?(initial?initial-1:0):
         op==D3DSTENCILOP_INVERT?(initial^255):op==D3DSTENCILOP_INCR?((initial+1)&255):((initial-1)&255);
      stencilCheck("stencil-op-"+std::to_string(trigger)+"-"+std::to_string(op),expected);
   }
   reset();r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,TRUE);
   clear(D3DCLEAR_TARGET|D3DCLEAR_STENCIL,1,0xa5);r.state(D3DDDIRS_STENCILFUNC,D3DCMP_EQUAL);r.state(D3DDDIRS_STENCILREF,0x15);
   r.state(D3DDDIRS_STENCILMASK,0x0f);paint(.5f,red);r.read("stencil-read-mask",rgba(red));
   clear(D3DCLEAR_TARGET);r.state(D3DDDIRS_STENCILMASK,0xff);paint(.5f,red);r.read("stencil-read-mask-restored",rgba(0));
   clear(D3DCLEAR_TARGET|D3DCLEAR_STENCIL,1,0xa0);r.state(D3DDDIRS_STENCILWRITEMASK,0x0f);r.state(D3DDDIRS_STENCILFUNC,D3DCMP_ALWAYS);
   r.state(D3DDDIRS_STENCILPASS,D3DSTENCILOP_REPLACE);r.state(D3DDDIRS_STENCILREF,0x3c);r.state(D3DDDIRS_COLORWRITEENABLE,0);paint(.5f,red);
   stencilCheck("stencil-write-mask",0xac);r.state(D3DDDIRS_STENCILWRITEMASK,0xff);
   clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER|D3DCLEAR_STENCIL,1,0x66);clear(D3DCLEAR_ZBUFFER,.25f);stencilCheck("depth-clear-preserves-stencil",0x66);
   clear(D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER|D3DCLEAR_STENCIL,.25f,0);clear(D3DCLEAR_STENCIL,1,0x66);
   r.state(D3DDDIRS_ZENABLE,TRUE);r.state(D3DDDIRS_ZFUNC,D3DCMP_LESS);paint(.5f,red);r.read("stencil-clear-preserves-depth",rgba(0));
   r.state(D3DDDIRS_ZFUNC,D3DCMP_GREATER);paint(.5f,green);r.read("stencil-clear-depth-greater",rgba(green));
   clear(D3DCLEAR_TARGET|D3DCLEAR_STENCIL,1,0);clear(D3DCLEAR_STENCIL,1,7,&left);r.state(D3DDDIRS_ZENABLE,FALSE);
   r.state(D3DDDIRS_STENCILREF,7);paint(.5f,red);r.read("stencil-partial-clear",rgba(red),&left,rgba(0));
   for(UINT reverse=0;reverse<3;++reverse) {
      reset();r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,TRUE);clear(D3DCLEAR_TARGET|D3DCLEAR_STENCIL,1,0);
      r.state(D3DDDIRS_TWOSIDEDSTENCILMODE,reverse!=2);r.state(D3DDDIRS_STENCILFUNC,D3DCMP_ALWAYS);r.state(D3DDDIRS_CCW_STENCILFUNC,D3DCMP_ALWAYS);
      r.state(D3DDDIRS_STENCILPASS,D3DSTENCILOP_REPLACE);r.state(D3DDDIRS_CCW_STENCILPASS,D3DSTENCILOP_INVERT);
      r.state(D3DDDIRS_STENCILREF,7);r.state(D3DDDIRS_COLORWRITEENABLE,0);paint(.5f,red,reverse!=0);
      r.state(D3DDDIRS_TWOSIDEDSTENCILMODE,FALSE);stencilCheck("stencil-two-sided-"+std::to_string(reverse),reverse==1?255:7);
   }
   bind(nullptr);reset();
}

static void bias_pixels(Run &r) {
   auto &a=r.api;const HANDLE d=r.device;
   D3DCAPS9 publicCaps{};D3DDDIARG_GETCAPS query{};query.Type=D3DDDICAPS_GETD3D9CAPS;query.DataSize=sizeof(publicCaps);query.pData=&publicCaps;
   check(r.adapters.pfnGetCaps(r.driverAdapter,&query),"bias caps");
   require((publicCaps.RasterCaps&(D3DPRASTERCAPS_DEPTHBIAS|D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS))==
           (D3DPRASTERCAPS_DEPTHBIAS|D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS),"constant and slope bias exposed");
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);D3DDDIARG_SETRENDERTARGET rt{};rt.hRenderTarget=r.target;
   check(a.pfnSetRenderTarget(d,&rt),"bias target");
   const D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32};check(a.pfnSetViewport(d,&viewport),"bias viewport");
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_SCISSORTESTENABLE,FALSE);
   r.state(D3DDDIRS_ZENABLE,TRUE);r.state(D3DDDIRS_ZWRITEENABLE,TRUE);r.state(D3DDDIRS_ZFUNC,D3DCMP_LESS);
   r.state(D3DDDIRS_STENCILENABLE,FALSE);r.state(D3DDDIRS_COLORWRITEENABLE,15);
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC vc{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER pc{sizeof(ps)};
   check(a.pfnCreateVertexShaderFunc(d,&vc,vs),"bias VS");r.vertexShaders.push_back(vc.ShaderHandle);
   check(a.pfnCreatePixelShader(d,&pc,ps),"bias PS");r.pixelShaders.push_back(pc.ShaderHandle);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"bias declaration");
   r.declarations.push_back(decl.ShaderHandle);
   const D3DDDIVERTEXELEMENT fixedElements[]{
      {0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITIONT,0},
      {0,16,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_COLOR,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL fixedDecl{};fixedDecl.NumVertexElements=2;
   check(a.pfnCreateVertexShaderDecl(d,&fixedDecl,fixedElements),"bias fixed declaration");r.declarations.push_back(fixedDecl.ShaderHandle);
   const auto shaders=[&](bool fixed) {
      check(a.pfnSetVertexShaderFunc(d,fixed?nullptr:vc.ShaderHandle),"bias bind VS");
      check(a.pfnSetPixelShader(d,fixed?nullptr:pc.ShaderHandle),"bias bind PS");
      check(a.pfnSetVertexShaderDecl(d,fixed?fixedDecl.ShaderHandle:decl.ShaderHandle),"bias bind declaration");
   };shaders(false);
   const auto bits=[](float f){UINT u;std::memcpy(&u,&f,4);return u;};
   const auto bias=[&](float constant,float slope=0.f) {r.state(D3DDDIRS_DEPTHBIAS,bits(constant));r.state(D3DDDIRS_SLOPESCALEDEPTHBIAS,bits(slope));};
   const auto bind=[&](HANDLE surface){const D3DDDIARG_SETDEPTHSTENCIL b{surface};check(a.pfnSetDepthStencil(d,&b),"bias depth binding");};
   const RECT full{0,0,32,32};
   const auto clear=[&](float z=.5f,bool attached=true){D3DDDIARG_CLEAR c{};c.Flags=D3DCLEAR_TARGET|(attached?D3DCLEAR_ZBUFFER:0);c.FillDepth=z;check(a.pfnClear(d,&c,1,&full),"bias clear");};
   const auto draw=[&](float z,UINT color,float gradient=0.f,bool fixed=false) {
      const auto bytes=rgba(color);const FLOAT c[]{bytes[0]/255.f,bytes[1]/255.f,bytes[2]/255.f,bytes[3]/255.f};
      const D3DDDIARG_SETPIXELSHADERCONST constant{0,1};check(a.pfnSetPixelShaderConst(d,&constant,c),"bias color");
      FLOAT vertices[][4]{{-1,-1,z,1},{-1,3,z,1},{3,-1,z+gradient,1}};
      struct Fixed {FLOAT x,y,z,w;UINT color;};
      Fixed transformed[]{{-1,-1,z,1,color},{-1,65,z,1,color},{65,-1,z,1,color}};
      const D3DDDIARG_SETSTREAMSOURCEUM stream{0,fixed?UINT(sizeof(Fixed)):16};
      check(a.pfnSetStreamSourceUm(d,&stream,fixed?static_cast<const void *>(transformed):vertices),"bias vertices");
      D3DDDIARG_DRAWPRIMITIVE p{};p.PrimitiveType=D3DPT_TRIANGLELIST;p.PrimitiveCount=1;
      check(a.pfnDrawPrimitive(d,&p,nullptr),"bias draw");
   };
   constexpr UINT red=0xffff0000,blue=0xff0000ff;
   bias(.125f);
   for(D3DDDIFORMAT format : {D3DDDIFMT_D16_LOCKABLE,D3DDDIFMT_D24S8,D3DDDIFMT_D32F_LOCKABLE}) {
      D3DDDI_SURFACEINFO info{};info.Width=info.Height=32;info.Depth=1;
      D3DDDIARG_CREATERESOURCE2 create{};create.Format=format;create.Pool=D3DDDIPOOL_VIDEOMEMORY;create.Flags.ZBuffer=1;
      create.SurfCount=create.MipLevels=1;create.pSurfList=&info;check(a.pfnCreateResource2(d,&create),"bias depth resource");
      const HANDLE surface=create.hResource;r.resources.push_back(surface);bind(surface);
      const std::string name="bias-"+std::to_string(UINT(format));
      clear();draw(.4375f,red);r.read(name+"-format-positive",rgba(0));
      bias(-.125f);clear();draw(.5625f,red);r.read(name+"-negative",rgba(red));
      bias(0);clear();draw(.4375f,red);r.read(name+"-zero",rgba(red));
      bias(.125f);clear();draw(.4375f,red);bias(.125f);draw(.4375f,red);r.read(name+"-warm",rgba(0));
      bias(0,16);clear();draw(.4375f,red);r.read(name+"-flat-slope",rgba(red));
      bias(.125f);bind(nullptr);clear(.5f,false);draw(.4375f,red);r.read(name+"-detached",rgba(red));
      bind(surface);clear();draw(.4375f,red);r.read(name+"-reattached",rgba(0));
      bias(0);clear();draw(.4375f,red);r.read(name+"-zero-restored",rgba(red));
      struct Slope {float constant,slope;bool closer;};
      const Slope slopes[]{{0,16,false},{0,-16,true},{.0625f,-16,true},{-.1875f,16,true},{-.1875f,32,false}};
      for(UINT i=0;i<std::size(slopes);++i) {
         bias(0);r.state(D3DDDIRS_ZWRITEENABLE,TRUE);clear(1);draw(.25f,blue,.5f);
         r.state(D3DDDIRS_ZWRITEENABLE,FALSE);bias(slopes[i].constant,slopes[i].slope);draw(.25f,red,.5f);
         r.read(name+"-slope-"+std::to_string(i),rgba(slopes[i].closer?red:blue));
      }
      r.state(D3DDDIRS_ZWRITEENABLE,TRUE);bias(.125f);
      const D3DDDIARG_RENDERSTATE bad{D3DDDIRS_DEPTHBIAS,0x7fc00000};
      require(a.pfnSetRenderState(d,&bad)==E_INVALIDARG,"nonfinite bias rejected");
      clear();draw(.4375f,red);r.read(name+"-invalid-preserves",rgba(0));
      shaders(true);bias(.125f);clear();draw(.4375f,red,0,true);r.read(name+"-fixed-positive",rgba(0));
      bias(-.125f);clear();draw(.5625f,red,0,true);r.read(name+"-fixed-negative",rgba(red));shaders(false);
      if(format!=D3DDDIFMT_D24S8) for(float offset : {.125f,-.125f}) {
         bias(offset);r.state(D3DDDIRS_ZFUNC,D3DCMP_ALWAYS);clear();draw(.5f,red);
         const std::string rawName=name+(offset>0?"-raw-positive":"-raw-negative");
         D3DDDIARG_LOCK lock{};lock.hResource=surface;lock.Flags.ReadOnly=1;check(a.pfnLock(d,&lock),"bias depth readback");r.lockedResource=surface;
         const UINT bytes=format==D3DDDIFMT_D16_LOCKABLE?2:4;require(lock.pSurfData && lock.Pitch>=32*bytes,"bias depth pitch");
         std::vector<BYTE> raw(32*32*bytes);UINT mismatches=0;const float expected=.5f+offset;
         for(UINT y=0;y<32;++y) for(UINT x=0;x<32;++x) {
            const BYTE *value=static_cast<const BYTE *>(lock.pSurfData)+size_t(y)*lock.Pitch+x*bytes;
            std::memcpy(raw.data()+(y*32+x)*bytes,value,bytes);
            if(bytes==2) {uint16_t actual;std::memcpy(&actual,value,2);mismatches+=std::abs(int(actual)-int(std::lround(expected*65535)))>1;}
            else {float actual;std::memcpy(&actual,value,4);mismatches+=!std::isfinite(actual)||std::abs(actual-expected)>1e-7f;}
         }
         D3DDDIARG_UNLOCK unlock{};unlock.hResource=surface;check(a.pfnUnlock(d,&unlock),"bias depth unlock");r.lockedResource=nullptr;
         r.save(rawName+".depth",raw.data(),DWORD(raw.size()));
         std::printf("bias-readback\t%s\texpected=%.9g\tmismatches=%u\n",rawName.c_str(),expected,mismatches);
         require(!mismatches,"absolute bias depth value");r.read(rawName,rgba(red));
      }
      r.state(D3DDDIRS_ZFUNC,D3DCMP_LESS);bias(.125f); // Carry the value across a real format change.
   }
   bias(0);bind(nullptr);
}

static void mrt_pixels(Run &r) {
   auto &a=r.api;const HANDLE d=r.device;const unsigned firstImage=r.images;
   using Color=std::array<BYTE,4>;using Colors=std::array<Color,4>;
   const Colors colors{{{64,128,192,255},{32,96,160,224},{16,80,144,208},{48,112,176,240}}};
   const Colors alternate{{{192,128,64,255},{160,96,32,224},{144,80,16,208},{176,112,48,240}}};
   const auto uniform=[](Color c){return Colors{c,c,c,c};};
   const auto argb=[](Color c){return UINT(c[3])<<24|UINT(c[0])<<16|UINT(c[1])<<8|c[2];};
   D3DCAPS9 caps{};D3DDDIARG_GETCAPS query{};query.Type=D3DDDICAPS_GETD3D9CAPS;query.DataSize=sizeof(caps);query.pData=&caps;
   check(r.adapters.pfnGetCaps(r.driverAdapter,&query),"MRT caps");
   require(caps.NumSimultaneousRTs==4 && (caps.PrimitiveMiscCaps&D3DPMISCCAPS_INDEPENDENTWRITEMASKS),"four targets with independent masks");
   const auto surface=[&](D3DDDIFORMAT format,UINT width=32) {
      D3DDDI_SURFACEINFO info{};info.Width=width;info.Height=32;info.Depth=1;
      D3DDDIARG_CREATERESOURCE2 create{};create.Format=format;create.Pool=D3DDDIPOOL_VIDEOMEMORY;
      if(format==D3DDDIFMT_D24S8) create.Flags.ZBuffer=1;else create.Flags.RenderTarget=1;
      create.SurfCount=create.MipLevels=1;create.pSurfList=&info;check(a.pfnCreateResource2(d,&create),"MRT resource");
      r.resources.push_back(create.hResource);return create.hResource;
   };
   std::array<HANDLE,4> targets{};
   const auto bind=[&](UINT index,HANDLE handle) {
      D3DDDIARG_SETRENDERTARGET target{};target.RenderTargetIndex=index;target.hRenderTarget=handle;
      return a.pfnSetRenderTarget(d,&target);
   };
   for(UINT i=0;i<4;++i) {targets[i]=surface(D3DDDIFMT_A8R8G8B8);check(bind(i,targets[i]),"MRT bind");}
   r.target=targets[0];
   const auto viewport=[&](UINT width){const D3DDDIARG_VIEWPORTINFO v{0,0,width,32};check(a.pfnSetViewport(d,&v),"MRT viewport");};viewport(32);
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_SCISSORTESTENABLE,FALSE);
   r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,FALSE);
   const D3DDDIRENDERSTATETYPE maskStates[]{D3DDDIRS_COLORWRITEENABLE,D3DDDIRS_COLORWRITEENABLE1,D3DDDIRS_COLORWRITEENABLE2,D3DDDIRS_COLORWRITEENABLE3};
   const auto masks=[&](UINT value){for(auto state:maskStates) r.state(state,value);};masks(15);
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0x02000001,0x800f0801,0xa0e40001,
      0x02000001,0x800f0802,0xa0e40002,0x02000001,0x800f0803,0xa0e40003,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC vc{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER pc{sizeof(ps)};
   check(a.pfnCreateVertexShaderFunc(d,&vc,vs),"MRT VS");r.vertexShaders.push_back(vc.ShaderHandle);
   check(a.pfnCreatePixelShader(d,&pc,ps),"MRT four-output PS");r.pixelShaders.push_back(pc.ShaderHandle);
   check(a.pfnSetVertexShaderFunc(d,vc.ShaderHandle),"MRT bind VS");check(a.pfnSetPixelShader(d,pc.ShaderHandle),"MRT bind PS");
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"MRT declaration");
   r.declarations.push_back(decl.ShaderHandle);check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"MRT bind declaration");
   const auto constants=[&](const Colors &values) {
      FLOAT v[16];for(UINT i=0;i<4;++i) for(UINT c=0;c<4;++c) v[4*i+c]=values[i][c]/255.f;
      const D3DDDIARG_SETPIXELSHADERCONST set{0,4};check(a.pfnSetPixelShaderConst(d,&set,v),"MRT colors");
   };
   const auto draw=[&](float z=.5f) {
      FLOAT v[][4]{{-1,-1,z,1},{-1,3,z,1},{3,-1,z,1}};const D3DDDIARG_SETSTREAMSOURCEUM stream{0,16};
      check(a.pfnSetStreamSourceUm(d,&stream,v),"MRT vertices");D3DDDIARG_DRAWPRIMITIVE p{};p.PrimitiveType=D3DPT_TRIANGLELIST;p.PrimitiveCount=1;
      return a.pfnDrawPrimitive(d,&p,nullptr);
   };
   const auto paint=[&](){check(draw(),"MRT draw");};
   const RECT full{0,0,32,32},left{0,0,16,32};
   const auto clear=[&](Color color,UINT flags=D3DCLEAR_TARGET,const RECT *area=nullptr,UINT count=1) {
      D3DDDIARG_CLEAR c{};c.Flags=flags;c.FillColor=argb(color);c.FillDepth=.25f;c.FillStencil=0;
      return a.pfnClear(d,&c,count,area?area:count?&full:nullptr);
   };
   const auto reads=[&](const std::string &name,const Colors &expected,const RECT *inside=nullptr,Color outside=Color{},int opaque=-1) {
      for(UINT i=0;i<4;++i) if(targets[i]) {r.target=targets[i];r.read(name+"-rt"+std::to_string(i),expected[i],inside,outside,int(i)==opaque?7:15);}
      r.target=targets[0];
   };
   const auto drop=[&](HANDLE handle){check(a.pfnDestroyResource(d,handle),"MRT resource destruction");r.resources.erase(std::remove(r.resources.begin(),r.resources.end(),handle),r.resources.end());};
   const Color base{64,32,16,128},second{20,40,60,80},black{};
   check(clear(base),"MRT clear");reads("mrt-clear",uniform(base));
   constants(colors);paint();reads("mrt-cold",colors);paint();reads("mrt-warm",colors);
   constants(alternate);paint();reads("mrt-constant-update",alternate);
   for (UINT output=1;output<4;++output) {
      const UINT sparse[]{0xffff0300,0x02000001,0x800f0800|output,0xa0e40000|output,0xffff};
      D3DDDIARG_CREATEPIXELSHADER shader{sizeof(sparse)};check(a.pfnCreatePixelShader(d,&shader,sparse),"MRT sparse SM3 PS");
      r.pixelShaders.push_back(shader.ShaderHandle);check(a.pfnSetPixelShader(d,shader.ShaderHandle),"MRT bind sparse PS");
      check(clear(base),"MRT sparse setup");constants(colors);paint();Colors expected=uniform(base);expected[output]=colors[output];
      reads("mrt-sparse-sm3-"+std::to_string(output),expected);
   }
   check(a.pfnSetPixelShader(d,pc.ShaderHandle),"MRT restore contiguous PS");
   check(clear(base),"MRT mask setup");constants(colors);Colors masked=uniform(base);
   for(UINT i=0;i<4;++i) {r.state(maskStates[i],1u<<i);masked[i][i]=colors[i][i];}
   paint();reads("mrt-masks",masked);
   check(clear(second),"MRT clear ignores masks");reads("mrt-clear-ignores-masks",uniform(second));masks(15);
   check(clear(black),"MRT partial setup");const Color partial{16,32,48,64};check(clear(partial,D3DCLEAR_TARGET,&left),"MRT partial clear");
   reads("mrt-partial",uniform(partial),&left,black);
   viewport(16);check(bind(3,targets[3]),"MRT secondary rebind");check(clear({255,255,255,255},8|D3DCLEAR_TARGET,nullptr,0),"MRT computed clear");
   reads("mrt-computed",uniform({255,255,255,255}),&left,black);viewport(32);
   check(clear(base),"MRT hole setup");check(bind(1,nullptr),"MRT hole");check(clear(black),"MRT hole clear");paint();
   Colors hole=colors;hole[1]=base;reads("mrt-hole",hole);check(bind(1,targets[1]),"MRT restore hole");
   constants(alternate);paint();reads("mrt-hole-restored",alternate);
   require(bind(2,targets[0])==D3DERR_INVALIDCALL && bind(4,targets[2])==E_INVALIDARG && bind(1,(HANDLE)(uintptr_t)1)==E_INVALIDARG,"MRT invalid bindings");
   constants(colors);paint();reads("mrt-rejected-binding",colors);
   D3DDDIARG_LOCK lock{};lock.hResource=targets[3];lock.Flags.ReadOnly=1;check(a.pfnLock(d,&lock),"MRT lock bound target");r.lockedResource=targets[3];
   require(draw()==D3DERR_INVALIDCALL && clear(black)==E_INVALIDARG,"MRT locked draw and clear rejection");
   D3DDDIARG_UNLOCK unlock{};unlock.hResource=targets[3];check(a.pfnUnlock(d,&unlock),"MRT unlock");r.lockedResource=nullptr;
   reads("mrt-locked-rejected",colors);
   HANDLE small=surface(D3DDDIFMT_A8R8G8B8,16);check(bind(1,small),"MRT undersized binding");require(draw()==D3DERR_INVALIDCALL,"MRT mismatched draw rejected");
   check(bind(1,targets[1]),"MRT dimension restore");reads("mrt-size-rejected",colors);
   check(bind(0,nullptr),"MRT detach RT0");require(draw()==D3DERR_INVALIDCALL,"MRT requires RT0");check(bind(0,targets[0]),"MRT restore RT0");
   constants(alternate);paint();reads("mrt-rt0-restored",alternate);
   r.state(D3DDDIRS_ALPHABLENDENABLE,TRUE);r.state(D3DDDIRS_SRCBLEND,D3DBLEND_ONE);r.state(D3DDDIRS_DESTBLEND,D3DBLEND_ONE);
   r.state(D3DDDIRS_SEPARATEALPHABLENDENABLE,FALSE);constants(colors);check(clear(second),"MRT blend setup");paint();Colors blended=colors;
   for(UINT i=0;i<4;++i) for(UINT c=0;c<4;++c) blended[i][c]=BYTE(std::min(255,INT(colors[i][c])+second[c]));
   reads("mrt-additive",blended);
   r.state(D3DDDIRS_SEPARATEALPHABLENDENABLE,TRUE);r.state(D3DDDIRS_SRCBLENDALPHA,D3DBLEND_ZERO);r.state(D3DDDIRS_DESTBLENDALPHA,D3DBLEND_ONE);
   check(clear(second),"MRT separate alpha setup");paint();for(auto &color:blended) color[3]=second[3];reads("mrt-separate-alpha",blended);
   HANDLE original=targets[2];targets[2]=surface(D3DDDIFMT_X8R8G8B8);check(bind(2,targets[2]),"MRT opaque attachment");
   r.state(D3DDDIRS_SEPARATEALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_SRCBLEND,D3DBLEND_DESTALPHA);r.state(D3DDDIRS_DESTBLEND,D3DBLEND_ZERO);
   check(clear({0,0,0,64}),"MRT opaque setup");paint();Colors opaque=colors;
   for(UINT i=0;i<4;++i) if(i!=2) for(UINT c=0;c<4;++c) opaque[i][c]=BYTE(std::lround(colors[i][c]*64.f/255));
   reads("mrt-opaque-destination",opaque,nullptr,black,2);targets[2]=original;check(bind(2,original),"MRT restore alpha attachment");
   r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);HANDLE depth=surface(D3DDDIFMT_D24S8);
   const D3DDDIARG_SETDEPTHSTENCIL ds{depth};check(a.pfnSetDepthStencil(d,&ds),"MRT depth");
   check(clear(black,D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER|D3DCLEAR_STENCIL),"MRT all-plane clear");
   r.state(D3DDDIRS_ZENABLE,TRUE);r.state(D3DDDIRS_ZWRITEENABLE,TRUE);r.state(D3DDDIRS_ZFUNC,D3DCMP_LESS);paint();reads("mrt-depth-rejected",uniform(black));
   r.state(D3DDDIRS_ZFUNC,D3DCMP_GREATER);paint();reads("mrt-depth-passed",colors);
   r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,TRUE);r.state(D3DDDIRS_STENCILFUNC,D3DCMP_EQUAL);r.state(D3DDDIRS_STENCILREF,7);
   check(clear(black),"MRT stencil setup");paint();reads("mrt-stencil-rejected",uniform(black));
   r.state(D3DDDIRS_STENCILFUNC,D3DCMP_ALWAYS);r.state(D3DDDIRS_STENCILPASS,D3DSTENCILOP_REPLACE);masks(0);paint();
   masks(15);r.state(D3DDDIRS_STENCILFUNC,D3DCMP_EQUAL);paint();reads("mrt-stencil-passed",colors);
   drop(depth);check(clear(black),"MRT after depth destruction");paint();reads("mrt-depth-destroyed",colors);
   check(clear(black),"MRT pending destruction setup");constants(alternate);paint();drop(targets[2]);targets[2]=nullptr;
   reads("mrt-target-destroyed",alternate);
   drop(targets[0]);targets[0]=nullptr;require(draw()==D3DERR_INVALIDCALL,"destroyed RT0 rejects draw");
   targets[0]=surface(D3DDDIFMT_A8R8G8B8);check(bind(0,targets[0]),"MRT new RT0");constants(colors);paint();reads("mrt-rt0-recreated",colors);
   targets[2]=surface(D3DDDIFMT_A8R8G8B8);check(bind(2,targets[2]),"MRT new RT2");constants(alternate);paint();reads("mrt-rt2-recreated",alternate);
   for(UINT i=1;i<4;++i) check(bind(i,nullptr),"MRT final secondary detach");
   r.target=targets[0];constants(colors);paint();r.read("mrt-single-restored",colors[0]);
   require(r.images-firstImage==111,"MRT image count");
}

static void render_texture_pixels(Run &r) {
   auto &a = r.api; const HANDLE d = r.device; const unsigned first = r.images;
   using Color = std::array<BYTE,4>;
   const auto argb = [](Color c) { return UINT(c[3]) << 24 | UINT(c[0]) << 16 | UINT(c[1]) << 8 | c[2]; };
   const auto bind = [&](UINT slot, HANDLE h, UINT sub = 0) {
      const D3DDDIARG_SETRENDERTARGET v{slot,h,sub}; return a.pfnSetRenderTarget(d,&v);
   };
   const auto make = [&](bool cube, bool opaque, bool target, bool system) {
      std::vector<D3DDDI_SURFACEINFO> info(cube ? 18 : 3);
      for (UINT i = 0; i < info.size(); ++i) { info[i].Width = info[i].Height = 32 >> (i % 3); info[i].Depth = 1; }
      D3DDDIARG_CREATERESOURCE2 c{}; c.Format = opaque ? D3DDDIFMT_X8R8G8B8 : D3DDDIFMT_A8R8G8B8;
      c.Pool = system ? D3DDDIPOOL_SYSTEMMEM : D3DDDIPOOL_VIDEOMEMORY;
      c.Flags.Texture = 1; c.Flags.CubeMap = cube; c.Flags.RenderTarget = target;
      c.SurfCount = UINT(info.size()); c.MipLevels = 3; c.pSurfList = info.data();
      check(a.pfnCreateResource2(d,&c),"render-texture resource"); r.resources.push_back(c.hResource); return c.hResource;
   };
   const auto shader = [&](std::vector<UINT> code) {
      D3DDDIARG_CREATEPIXELSHADER c{UINT(code.size()*4)};
      check(a.pfnCreatePixelShader(d,&c,code.data()),"render-texture PS"); r.pixelShaders.push_back(c.ShaderHandle); return c.ShaderHandle;
   };
   const UINT vs[]{0xfffe0300,0x0200001f,0x80000000,0x900f0000,
      0x0200001f,0x80000000,0xe00f0000,0x0200001f,0x80000005,0xe00f0001,
      0x02000001,0xe00f0000,0x90e40000,0x02000001,0xe00f0001,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC vertex{sizeof(vs)}; check(a.pfnCreateVertexShaderFunc(d,&vertex,vs),"render-texture VS");
   r.vertexShaders.push_back(vertex.ShaderHandle); check(a.pfnSetVertexShaderFunc(d,vertex.ShaderHandle),"render-texture bind VS");
   const HANDLE solid = shader({0xffff0300,0x02000001,0x800f0800,0xa0e40000,0xffff});
   const HANDLE multi = shader({0xffff0300,0x02000001,0x800f0800,0xa0e40000,0x02000001,0x800f0801,0xa0e40001,
      0x02000001,0x800f0802,0xa0e40002,0x02000001,0x800f0803,0xa0e40003,0xffff});
   HANDLE sampled[2];
   for (UINT i=0;i<2;++i) sampled[i]=shader({0xffff0300,0x0200001f,0x80000005,0x900f0000,
      0x0200001f,i?0x98000000u:0x90000000u,0xa00f0800,0x0300005f,0x800f0000,0x90e40000,0xa0e40800,
      0x02000001,0x800f0800,0x80e40000,0xffff});
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements=1;
   check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"render-texture declaration"); r.declarations.push_back(decl.ShaderHandle);
   check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"render-texture bind declaration");
   const FLOAT vertices[][4]{{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1}};
   const D3DDDIARG_SETSTREAMSOURCEUM stream{0,16}; check(a.pfnSetStreamSourceUm(d,&stream,vertices),"render-texture vertices");
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE); r.state(D3DDDIRS_ZENABLE,FALSE); r.state(D3DDDIRS_STENCILENABLE,FALSE);
   r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE); r.state(D3DDDIRS_SCISSORTESTENABLE,FALSE);
   for (auto state : {D3DDDIRS_COLORWRITEENABLE,D3DDDIRS_COLORWRITEENABLE1,D3DDDIRS_COLORWRITEENABLE2,D3DDDIRS_COLORWRITEENABLE3}) r.state(state,15);
   const auto sampler = [&](D3DDDITEXTURESTAGESTATETYPE name,UINT value) {
      const D3DDDIARG_TEXTURESTAGESTATE s{0,name,value}; check(a.pfnSetTextureStageState(d,&s),"render-texture sampler");
   };
   for (auto state : {D3DDDITSS_MINFILTER,D3DDDITSS_MAGFILTER,D3DDDITSS_MIPFILTER}) sampler(state,D3DTEXF_POINT);
   for (auto state : {D3DDDITSS_ADDRESSU,D3DDDITSS_ADDRESSV,D3DDDITSS_ADDRESSW}) sampler(state,D3DTADDRESS_CLAMP);
   sampler(D3DDDITSS_MAXMIPLEVEL,0); sampler(D3DDDITSS_SRGBTEXTURE,0);
   const auto paint = [&]() { D3DDDIARG_DRAWPRIMITIVE v{}; v.PrimitiveType=D3DPT_TRIANGLELIST; v.PrimitiveCount=1; return a.pfnDrawPrimitive(d,&v,nullptr); };
   const auto constant = [&](UINT slot,Color c) {
      FLOAT values[4]; for(UINT i=0;i<4;++i) values[i]=c[i]/255.f;
      const D3DDDIARG_SETPIXELSHADERCONST v{slot,1}; check(a.pfnSetPixelShaderConst(d,&v,values),"render-texture color");
   };
   const auto clear = [&](Color c,const RECT *rect=nullptr) {
      D3DDDIARG_CLEAR v{}; v.Flags=D3DCLEAR_TARGET|(rect?0:8); v.FillColor=argb(c);
      check(a.pfnClear(d,&v,rect?1:0,rect),"render-texture clear");
   };
   const auto copy = [&](HANDLE dst,UINT ds,HANDLE src,UINT ss,RECT b,RECT c) {
      D3DDDIARG_BLT v{}; v.hSrcResource=src; v.hDstResource=dst; v.SrcSubResourceIndex=ss; v.DstSubResourceIndex=ds;
      v.SrcRect=c; v.DstRect=b; check(a.pfnBlt(d,&v),"render-texture Blt");
   };
   const FLOAT directions[6][3]{{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
   for (bool opaque : {false,true}) for (bool cube : {false,true}) {
      const std::string name=std::string("rttex-")+(opaque?"x8-":"a8-")+(cube?"cube":"2d");
      const HANDLE src=make(cube,opaque,true,false), back=make(cube,opaque,false,true), copied=make(cube,opaque,false,false);
      const HANDLE output=r.resource(D3DDDIFMT_A8R8G8B8,32,32);
      const auto color = [&](UINT face,UINT mip) { return Color{BYTE(24+face*24),BYTE(48+mip*48),BYTE(180-face*20),opaque?BYTE(255):BYTE(96+face*16+mip*8)}; };
      const auto read = [&](const std::string &suffix,UINT sub,Color expected,const RECT *inside=nullptr,Color outside=Color{}) {
         const UINT side=32>>(sub%3); const RECT area{0,0,LONG(side),LONG(side)};
         copy(back,sub,src,sub,area,area); r.target=back; r.read(name+suffix,expected,inside,outside,opaque?7:15,side,sub);
      };
      const auto sample = [&](const std::string &suffix,UINT face,UINT mip,Color expected) {
         check(bind(0,output),"render-texture sample output"); check(a.pfnSetTexture(d,0,src),"render-texture sample input");
         check(a.pfnSetPixelShader(d,sampled[cube]),"render-texture sample shader");
         FLOAT coord[]{.5f,.5f,0,FLOAT(mip)}; if(cube) std::copy(directions[face],directions[face]+3,coord);
         const D3DDDIARG_SETVERTEXSHADERCONST c{0,1}; check(a.pfnSetVertexShaderConst(d,&c,coord),"render-texture coordinates");
         check(paint(),"render-texture sample cold"); check(paint(),"render-texture sample warm");
         r.target=output; r.read(name+suffix,expected);
         check(a.pfnSetTexture(d,0,nullptr),"render-texture detach sampling");
      };
      for(UINT face=0;face<(cube?6u:1u);++face) for(UINT mip=0;mip<3;++mip) {
         const UINT sub=face*3+mip; const std::string suffix="-f"+std::to_string(face)+"-m"+std::to_string(mip);
         check(bind(0,src,sub),"render-texture bind subresource"); check(bind(0,src,sub),"render-texture warm view");
         D3DDDIARG_LOCK lock{}; lock.hResource=src; lock.SubResourceIndex=sub; lock.Flags.ReadOnly=1;
         require(a.pfnLock(d,&lock)==D3DERR_INVALIDCALL,"render-texture cannot Lock");
         const Color base{16,32,64,128}; clear(base); read(suffix+"-clear",sub,base);
         check(a.pfnSetPixelShader(d,solid),"render-texture solid shader"); constant(0,color(face,mip));
         check(paint(),"render-texture mip draw"); read(suffix+"-draw",sub,color(face,mip));
         check(a.pfnSetTexture(d,0,src),"render-texture feedback bind"); check(a.pfnSetPixelShader(d,sampled[cube]),"render-texture feedback shader");
         require(paint()==D3DERR_INVALIDCALL,"render-texture feedback rejected");
         check(a.pfnSetTexture(d,0,nullptr),"render-texture feedback detach");
         sample(suffix+"-sample",face,mip,color(face,mip));
      }
      require(FAILED(bind(0,src,cube?18:3)),"render-texture invalid subresource");
      for(UINT face=0;face<(cube?6u:1u);++face) {
         D3DDDIARG_TEXBLT1 v{}; v.hSrcResource=src; v.hDstResource=copied; v.CubeMapFace=face; v.SrcRect={0,0,32,32};
         check(a.pfnTexBlt1(d,&v),"rendered texture mip-chain copy");
         for(UINT mip=0;mip<3;++mip) {
            r.target=copied; r.read(name+"-copy-f"+std::to_string(face)+"-m"+std::to_string(mip),color(face,mip),nullptr,{},opaque?7:15,32>>mip,face*3+mip);
         }
      }
      check(bind(0,src,2),"render-texture partial target"); const RECT left{0,0,4,8}; const Color partial{220,60,100,255};
      clear(partial,&left); read("-partial-m2",2,partial,&left,color(0,2));
      if(cube) {
         check(a.pfnSetPixelShader(d,multi),"render-texture cube MRT shader");
         for(UINT slot=0;slot<4;++slot) {check(bind(slot,src,slot*3+1),"render-texture cube MRT face");constant(slot,color(slot,1));}
         require(bind(3,src,1)==D3DERR_INVALIDCALL,"render-texture duplicate face rejected");
         check(paint(),"render-texture cube MRT draw");
         for(UINT slot=0;slot<4;++slot) read("-mrt-face"+std::to_string(slot),slot*3+1,color(slot,1));
         for(UINT slot=1;slot<4;++slot) check(bind(slot,nullptr),"render-texture detach MRT");
      }
      check(bind(0,src,0),"render-texture overlap target"); const Color black{0,0,0,255},red{200,40,80,255}; clear(black);
      D3DDDIARG_COLORFILL fill{}; fill.hResource=src; fill.DstRect={0,0,16,32}; fill.Color=argb(red); check(a.pfnColorFill(d,&fill),"render-texture color fill");
      copy(src,0,src,0,{8,0,24,32},{0,0,16,32}); const RECT retained{0,0,24,32}; read("-overlap",0,red,&retained,black);
      D3DDDIARG_LOCK lock{}; lock.hResource=back; lock.SubResourceIndex=2; lock.Flags.WriteOnly=1;
      check(a.pfnLock(d,&lock),"render-texture upload source lock"); r.lockedResource=back; r.lockedSubresource=2;
      const Color blue{20,80,220,255}; const UINT packed=argb(blue);
      for(UINT y=0;y<8;++y) for(UINT x=0;x<8;++x) std::memcpy(static_cast<BYTE *>(lock.pSurfData)+size_t(y)*lock.Pitch+4*x,&packed,4);
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource=back; unlock.SubResourceIndex=2; check(a.pfnUnlock(d,&unlock),"render-texture upload source unlock");
      r.lockedResource=nullptr; r.lockedSubresource=0; copy(src,2,back,2,{0,0,8,8},{0,0,8,8}); sample("-system-upload",0,2,blue);
   }
   require(r.images-first==188,"render-texture image count");
}

template<typename T> static std::vector<BYTE> format_bytes(std::initializer_list<T> values) {
   std::vector<BYTE> bytes(values.size()*sizeof(T)); std::memcpy(bytes.data(),values.begin(),bytes.size()); return bytes;
}

static void resource_format_pixels(Run &r) {
   using Color=std::array<BYTE,4>;
   struct Case {const char *name; D3DDDIFORMAT format; std::vector<BYTE> bytes; Color value,zero; bool signedValues=false,srgb=false;};
   const auto u8=[](std::initializer_list<BYTE> v){return format_bytes(v);};
   const auto u16=[](std::initializer_list<UINT16> v){return format_bytes(v);};
   const auto u32=[](std::initializer_list<UINT> v){return format_bytes(v);};
   const auto fp=[](std::initializer_list<float> v){return format_bytes(v);};
   const Case cases[]{
      {"x8r8g8b8",D3DDDIFMT_X8R8G8B8,u32({0x004080c0}),{64,128,192,255},{0,0,0,255},false,true},
      {"a8r8g8b8",D3DDDIFMT_A8R8G8B8,u32({0xff4080c0}),{64,128,192,255},{0,0,0,0},false,true},
      {"r5g6b5",D3DDDIFMT_R5G6B5,u16({UINT16((8<<11)|(32<<5)|24)}),{66,130,197,255},{0,0,0,255}},
      {"a1r5g5b5",D3DDDIFMT_A1R5G5B5,u16({UINT16(0x8000|(8<<10)|(16<<5)|24)}),{66,132,197,255},{0,0,0,0}},
      {"x1r5g5b5",D3DDDIFMT_X1R5G5B5,u16({UINT16((8<<10)|(16<<5)|24)}),{66,132,197,255},{0,0,0,255}},
      {"a4r4g4b4",D3DDDIFMT_A4R4G4B4,u16({0xf48c}),{68,136,204,255},{0,0,0,0}},
      {"x4r4g4b4",D3DDDIFMT_X4R4G4B4,u16({0x048c}),{68,136,204,255},{0,0,0,255}},
      {"a8b8g8r8",D3DDDIFMT_A8B8G8R8,u32({0xffc08040}),{64,128,192,255},{0,0,0,0},false,true},
      {"x8b8g8r8",D3DDDIFMT_X8B8G8R8,u32({0x00c08040}),{64,128,192,255},{0,0,0,255},false,true},
      {"a2b10g10r10",D3DDDIFMT_A2B10G10R10,u32({(2u<<30)|(768u<<20)|(512u<<10)|256u}),{64,128,191,170},{0,0,0,0}},
      {"a2r10g10b10",D3DDDIFMT_A2R10G10B10,u32({(2u<<30)|(256u<<20)|(512u<<10)|768u}),{64,128,191,170},{0,0,0,0}},
      {"g16r16",D3DDDIFMT_G16R16,u16({16384,32768}),{64,128,255,255},{0,0,255,255}},
      {"rgba16",D3DDDIFMT_A16B16G16R16,u16({16384,32768,49152,65535}),{64,128,191,255},{0,0,0,0}},
      {"a8",D3DDDIFMT_A8,u8({128}),{0,0,0,128},{0,0,0,0}},
      {"l8",D3DDDIFMT_L8,u8({128}),{128,128,128,255},{0,0,0,255}},
      {"l16",D3DDDIFMT_L16,u16({32768}),{128,128,128,255},{0,0,0,255}},
      {"a8l8",D3DDDIFMT_A8L8,u8({128,64}),{128,128,128,64},{0,0,0,0}},
      {"r16f",D3DDDIFMT_R16F,u16({0x3400}),{64,255,255,255},{0,255,255,255}},
      {"rg16f",D3DDDIFMT_G16R16F,u16({0x3400,0x3800}),{64,128,255,255},{0,0,255,255}},
      {"rgba16f",D3DDDIFMT_A16B16G16R16F,u16({0x3400,0x3800,0x3a00,0x3c00}),{64,128,191,255},{0,0,0,0}},
      {"r32f",D3DDDIFMT_R32F,fp({.25f}),{64,255,255,255},{0,255,255,255}},
      {"rg32f",D3DDDIFMT_G32R32F,fp({.25f,.5f}),{64,128,255,255},{0,0,255,255}},
      {"rgba32f",D3DDDIFMT_A32B32G32R32F,fp({.25f,.5f,.75f,1}),{64,128,191,255},{0,0,0,0}},
      {"v8u8",D3DDDIFMT_V8U8,u8({0xc0,0x20}),{63,160,255,255},{128,128,255,255},true},
      {"v16u16",D3DDDIFMT_V16U16,u16({0xc000,0x2000}),{64,159,255,255},{128,128,255,255},true},
      {"q8w8v8u8",D3DDDIFMT_Q8W8V8U8,u8({0xc0,0x20,0xe0,0x7f}),{63,160,95,255},{128,128,128,128},true},
      {"q16w16v16u16",D3DDDIFMT_Q16W16V16U16,u16({0xc000,0x2000,0xe000,0x7fff}),{64,159,96,255},{128,128,128,128},true},
      {"dxt1",D3DDDIFMT_DXT1,u32({0x001ff800,0}),{255,0,0,255},{0,0,0,255},false,true},
      {"dxt2",D3DDDIFMT_DXT2,u32({0x88888888,0x88888888,0x001f8000,0}),{132,0,0,136},{0,0,0,0},false,true},
      {"dxt3",D3DDDIFMT_DXT3,u32({0x88888888,0x88888888,0x001ff800,0}),{255,0,0,136},{0,0,0,0},false,true},
      {"dxt4",D3DDDIFMT_DXT4,u32({0x00004080,0,0x001f7800,0}),{123,0,0,128},{0,0,0,0},false,true},
      {"dxt5",D3DDDIFMT_DXT5,u32({0x00004080,0,0x001ff800,0}),{255,0,0,128},{0,0,0,0},false,true},
   };
   static_assert(std::size(cases)==32); const unsigned first=r.images; auto &a=r.api;const HANDLE d=r.device;
   UINT count=0;D3DDDIARG_GETCAPS query{};query.Type=D3DDDICAPS_GETFORMATCOUNT;query.DataSize=sizeof(count);query.pData=&count;
   check(r.adapters.pfnGetCaps(r.driverAdapter,&query),"resource format count");require(count>=32 && count<=128,"resource format count range");
   std::vector<FORMATOP> formats(count);query.Type=D3DDDICAPS_GETFORMATDATA;query.DataSize=count*sizeof(FORMATOP);query.pData=formats.data();
   check(r.adapters.pfnGetCaps(r.driverAdapter,&query),"resource format operations");
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);const HANDLE output=r.target;const D3DDDIARG_SETRENDERTARGET rt{0,r.target,0};check(a.pfnSetRenderTarget(d,&rt),"format output");
   const D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32};check(a.pfnSetViewport(d,&viewport),"format viewport");
   r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,FALSE);r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);
   r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_SCISSORTESTENABLE,FALSE);r.state(D3DDDIRS_COLORWRITEENABLE,15);
   const UINT vs[]{0xfffe0300,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000000,0xe00f0000,
      0x0200001f,0x80000005,0xe00f0001,0x02000001,0xe00f0000,0x90e40000,0x02000001,0xe00f0001,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC vc{sizeof(vs)};check(a.pfnCreateVertexShaderFunc(d,&vc,vs),"format VS");r.vertexShaders.push_back(vc.ShaderHandle);
   check(a.pfnSetVertexShaderFunc(d,vc.ShaderHandle),"format bind VS");
   const UINT types[]{0x90000000,0x98000000,0xa0000000};HANDLE ps[3];
   for(UINT dim=0;dim<3;++dim) {
      const UINT code[]{0xffff0300,0x0200001f,0x80000005,0x900f0000,0x0200001f,types[dim],0xa00f0800,
         0x0300005f,0x800f0000,0x90e40000,0xa0e40800,0x04000004,0x800f0800,0x80e40000,0xa0e40000,0xa0e40001,0xffff};
      D3DDDIARG_CREATEPIXELSHADER pc{sizeof(code)};check(a.pfnCreatePixelShader(d,&pc,code),"format PS");ps[dim]=pc.ShaderHandle;r.pixelShaders.push_back(ps[dim]);
   }
   const UINT solidCode[]{0xffff0300,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEPIXELSHADER solid{sizeof(solidCode)};check(a.pfnCreatePixelShader(d,&solid,solidCode),"format target PS");
   r.pixelShaders.push_back(solid.ShaderHandle);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"format declaration");
   r.declarations.push_back(decl.ShaderHandle);check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"format bind declaration");
   const FLOAT vertices[][4]{{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1}};const HANDLE vb=r.resource(D3DDDIFMT_VERTEXDATA,sizeof(vertices),1,vertices);
   D3DDDIARG_SETSTREAMSOURCE stream{};stream.hVertexBuffer=vb;stream.Stride=16;check(a.pfnSetStreamSource(d,&stream),"format resident vertices");
   const auto state=[&](D3DDDITEXTURESTAGESTATETYPE n,UINT v){const D3DDDIARG_TEXTURESTAGESTATE s{0,n,v};check(a.pfnSetTextureStageState(d,&s),"format sampler state");};
   for(auto s:{D3DDDITSS_MINFILTER,D3DDDITSS_MAGFILTER,D3DDDITSS_MIPFILTER}) state(s,D3DTEXF_POINT);
   for(auto s:{D3DDDITSS_ADDRESSU,D3DDDITSS_ADDRESSV,D3DDDITSS_ADDRESSW}) state(s,D3DTADDRESS_CLAMP);
   state(D3DDDITSS_MAXMIPLEVEL,0);state(D3DDDITSS_MIPMAPLODBIAS,0);
   for(const auto &c:cases) for(UINT dim=0;dim<3;++dim) {
      const auto found=std::find_if(formats.begin(),formats.end(),[&](const FORMATOP &f){return f.Format==c.format;});
      const UINT operation=dim==2?FORMATOP_VOLUMETEXTURE:dim==1?FORMATOP_CUBETEXTURE:FORMATOP_TEXTURE;
      require(found!=formats.end() && (found->Operations&operation),"declared resource format/dimension");
      if(c.srgb) require(found->Operations&FORMATOP_SRGBREAD,"declared sRGB texture read");
      const bool compressed=c.format==D3DDDIFMT_DXT1 || c.format==D3DDDIFMT_DXT2 || c.format==D3DDDIFMT_DXT3 || c.format==D3DDDIFMT_DXT4 || c.format==D3DDDIFMT_DXT5;
      const UINT block=compressed?4:1, levels=3, surfaces=dim==1?18:3;
      std::vector<D3DDDI_SURFACEINFO> info(surfaces);std::vector<std::vector<BYTE>> data(surfaces);
      for(UINT sub=0;sub<surfaces;++sub) {
         const UINT mip=sub%levels, side=8>>mip, depth=dim==2?4>>mip:1;
         const UINT columns=(side+block-1)/block,rows=(side+block-1)/block,pitch=columns*UINT(c.bytes.size())+16,slice=pitch*(rows+1);
         data[sub].assign(slice*depth,0x6d);
         for(UINT z=0;z<depth;++z) for(UINT y=0;y<rows;++y) for(UINT x=0;x<columns;++x) {
            BYTE *dst=data[sub].data()+z*slice+y*pitch+x*c.bytes.size();
            if(mip==2) std::memset(dst,0,c.bytes.size());else std::memcpy(dst,c.bytes.data(),c.bytes.size());
         }
         info[sub]={side,side,depth,data[sub].data(),pitch,dim==2?slice:0};
      }
      D3DDDIARG_CREATERESOURCE2 create{};create.Format=c.format;create.Pool=D3DDDIPOOL_SYSTEMMEM;
      create.Flags.Texture=1;create.Flags.CubeMap=dim==1;create.Flags.Volume=dim==2;create.SurfCount=surfaces;create.MipLevels=levels;create.pSurfList=info.data();
      check(a.pfnCreateResource2(d,&create),"format system source");const HANDLE source=create.hResource;r.resources.push_back(source);
      for(auto &v:info) v.pSysMem=nullptr;
      create.hResource=nullptr;create.Pool=D3DDDIPOOL_VIDEOMEMORY;check(a.pfnCreateResource2(d,&create),"format GPU texture");
      const HANDLE texture=create.hResource;r.resources.push_back(texture);
      if(dim==2) {
         D3DDDIARG_VOLUMEBLT1 copy{};copy.hSrcResource=source;copy.hDstResource=texture;copy.SrcBox={0,0,8,8,0,4};
         check(a.pfnVolBlt1(d,&copy),"format volume upload");
      } else for(UINT face=0;face<(dim==1?6u:1u);++face) {
         D3DDDIARG_TEXBLT1 copy{};copy.hSrcResource=source;copy.hDstResource=texture;copy.CubeMapFace=face;copy.SrcRect={0,0,8,8};
         check(a.pfnTexBlt1(d,&copy),"format texture upload");
      }
      check(a.pfnDestroyResource(d,source),"format CPU source lifetime");r.resources.erase(std::remove(r.resources.begin(),r.resources.end(),source),r.resources.end());
      check(a.pfnSetTexture(d,0,texture),"format bind texture");check(a.pfnSetPixelShader(d,ps[dim]),"format bind PS");
      FLOAT constants[8];for(UINT i=0;i<4;++i) {constants[i]=c.signedValues?.5f:1.f;constants[4+i]=c.signedValues?.5f:0.f;}
      const D3DDDIARG_SETPIXELSHADERCONST pc{0,2};check(a.pfnSetPixelShaderConst(d,&pc,constants),"format signed normalization oracle");
      const std::string name=std::string("format-")+c.name+"-dim"+std::to_string(dim);
      const auto sample=[&](UINT mip,bool srgb,Color expected,const char *suffix=nullptr) {
         FLOAT coord[]{.5f,.5f,.5f,FLOAT(mip)};if(dim==1) {coord[0]=1;coord[1]=coord[2]=0;}
         const D3DDDIARG_SETVERTEXSHADERCONST v{0,1};check(a.pfnSetVertexShaderConst(d,&v,coord),"format explicit LOD");
         state(D3DDDITSS_SRGBTEXTURE,srgb);D3DDDIARG_DRAWPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
         check(a.pfnDrawPrimitive(d,&draw,nullptr),"format sample cold");check(a.pfnDrawPrimitive(d,&draw,nullptr),"format sample warm");
         r.read(name+(suffix?std::string(suffix):srgb?"-srgb":"-m"+std::to_string(mip)),expected);
      };
      sample(0,false,c.value);sample(2,false,c.zero);
      if(c.srgb) {const UINT packed=UINT(c.value[3])<<24|UINT(c.value[0])<<16|UINT(c.value[1])<<8|c.value[2];sample(0,true,rgba(packed,false,true));}
      // GM20B/NVK advertises 4444 texturing, but its format table has no
      // color-target encoding. Check that absence as well as supported targets.
      const bool packed4444=c.format==D3DDDIFMT_A4R4G4B4 || c.format==D3DDDIFMT_X4R4G4B4;
      const bool renderable=!packed4444 && !c.signedValues && !compressed && c.format!=D3DDDIFMT_A2R10G10B10 &&
         c.format!=D3DDDIFMT_L8 && c.format!=D3DDDIFMT_L16 && c.format!=D3DDDIFMT_A8L8;
      const DWORD targetOps=FORMATOP_OFFSCREEN_RENDERTARGET|FORMATOP_SAME_FORMAT_RENDERTARGET;
      require((found->Operations&targetOps)==(renderable?targetOps:0),"format target capability");
      if(!dim && renderable) {
         create.hResource=nullptr;create.Flags.RenderTarget=1;
         check(a.pfnCreateResource2(d,&create),"typed render texture");const HANDLE target=create.hResource;r.resources.push_back(target);
         const D3DDDIARG_SETRENDERTARGET bindTarget{0,target,0},bindOutput{0,output,0};
         check(a.pfnSetTexture(d,0,nullptr),"typed target detach source");check(a.pfnSetRenderTarget(d,&bindTarget),"typed target bind");
         D3DDDIARG_CLEAR clear{};clear.Flags=D3DCLEAR_TARGET|8;
         clear.FillColor=UINT(c.value[3])<<24|UINT(c.value[0])<<16|UINT(c.value[1])<<8|c.value[2];
         check(a.pfnClear(d,&clear,0,nullptr),"typed target clear");
         const auto show=[&](const char *label,Color expected) {
            check(a.pfnSetRenderTarget(d,&bindOutput),"typed target sample output");check(a.pfnSetTexture(d,0,target),"typed target sample input");
            check(a.pfnSetPixelShader(d,ps[0]),"typed target sampler shader");check(a.pfnSetPixelShaderConst(d,&pc,constants),"typed target sample constants");
            sample(0,false,expected,label);check(a.pfnSetTexture(d,0,nullptr),"typed target sampling done");
         };
         show("-rt-clear",c.value);
         Color changed{};
         for(UINT i=0;i<3;++i) changed[i]=c.format==D3DDDIFMT_A8?0:(c.zero[i]==255 && c.value[i]==255)?255:BYTE(255-c.value[i]);
         changed[3]=c.zero[3]==255?255:0;
         FLOAT color[4];for(UINT i=0;i<4;++i) color[i]=changed[i]/255.f;
         const bool floating=c.format==D3DDDIFMT_R16F || c.format==D3DDDIFMT_G16R16F || c.format==D3DDDIFMT_A16B16G16R16F ||
            c.format==D3DDDIFMT_R32F || c.format==D3DDDIFMT_G32R32F || c.format==D3DDDIFMT_A32B32G32R32F;
         if(floating) {
            color[0]=-1; color[1]=2; color[2]=.5f; color[3]=1;
            for(UINT i=0;i<4;++i) {constants[i]=.25f;constants[4+i]=.5f;}
            const bool redOnly=c.format==D3DDDIFMT_R16F || c.format==D3DDDIFMT_R32F;
            const bool two=redOnly || c.format==D3DDDIFMT_G16R16F || c.format==D3DDDIFMT_G32R32F;
            changed={64,redOnly?BYTE(191):BYTE(255),two?BYTE(191):BYTE(159),191};
         }
         check(a.pfnSetRenderTarget(d,&bindTarget),"typed target redraw bind");check(a.pfnSetPixelShader(d,solid.ShaderHandle),"typed target solid shader");
         const D3DDDIARG_SETPIXELSHADERCONST colorSlot{0,1};check(a.pfnSetPixelShaderConst(d,&colorSlot,color),"typed target color");
         D3DDDIARG_DRAWPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
         check(a.pfnDrawPrimitive(d,&draw,nullptr),"typed target draw");show("-rt-draw",changed);
      }
      check(a.pfnSetTexture(d,0,nullptr),"format unbind");
   }
   state(D3DDDITSS_SRGBTEXTURE,0);require(r.images-first==253,"resource format image count");
}

static void msaa_query_pixels(Run &r) {
   auto &a=r.api;const HANDLE d=r.device;const unsigned first=r.images;
   require(a.pfnCreateQuery && a.pfnIssueQuery && a.pfnGetQueryData && a.pfnDestroyQuery,"query callbacks");
   UINT queryCount=0;D3DDDIARG_GETCAPS cap{};cap.Type=D3DDDICAPS_GETD3DQUERYCOUNT;cap.pData=&queryCount;cap.DataSize=sizeof(queryCount);
   check(r.adapters.pfnGetCaps(r.driverAdapter,&cap),"query count");require(queryCount==2 || queryCount==5,"advertised native query types");
   std::vector<D3DDDIQUERYTYPE> types(queryCount);cap.Type=D3DDDICAPS_GETD3DQUERYDATA;cap.pData=types.data();cap.DataSize=UINT(types.size()*sizeof(types[0]));
   check(r.adapters.pfnGetCaps(r.driverAdapter,&cap),"query types");
   const auto makeQuery=[&](D3DDDIQUERYTYPE type) {
      require(std::count(types.begin(),types.end(),type)==1,"unique query capability");
      D3DDDIARG_CREATEQUERY create{type,nullptr};check(a.pfnCreateQuery(d,&create),"create native query");r.queries.push_back(create.hQuery);return create.hQuery;
   };
   const HANDLE occlusion=makeQuery(D3DDDIQUERYTYPE_OCCLUSION),other=makeQuery(D3DDDIQUERYTYPE_OCCLUSION),event=makeQuery(D3DDDIQUERYTYPE_EVENT);
   // Current Windows NVK deliberately has timestampValidBits=0. Event and
   // occlusion remain supported; do not invent a hardware timestamp capability.
   const bool timestamps=queryCount==5;
   const HANDLE start=timestamps?makeQuery(D3DDDIQUERYTYPE_TIMESTAMP):nullptr,end=timestamps?makeQuery(D3DDDIQUERYTYPE_TIMESTAMP):nullptr;
   const HANDLE frequency=timestamps?makeQuery(D3DDDIQUERYTYPE_TIMESTAMPFREQ):nullptr,disjoint=timestamps?makeQuery(D3DDDIQUERYTYPE_TIMESTAMPDISJOINT):nullptr;
   std::printf("queries\tcapabilities\ttypes=%u\ttimestamps=%s\n",queryCount,timestamps?"supported":"not-advertised");
   const auto issue=[&](HANDLE q,bool begin=false) {D3DDDIARG_ISSUEQUERY args{};args.hQuery=q;args.Flags.Begin=begin;args.Flags.End=!begin;check(a.pfnIssueQuery(d,&args),"issue native query");};
   const auto result=[&](HANDLE q,void *data) {
      const ULONGLONG until=GetTickCount64()+5000;D3DDDIARG_GETQUERYDATA args{q,data};HRESULT hr;
      do {hr=a.pfnGetQueryData(d,&args);if(hr!=S_FALSE) break;Sleep(1);}while(GetTickCount64()<until);
      require(hr==S_OK,"query ready without implicit flush");
   };
   const auto word=[&](HANDLE q) {struct {DWORD value,guard;} v{0,0xdeadbeef};result(q,&v.value);require(v.guard==0xdeadbeef,"DWORD query width");return v.value;};
   const auto wide=[&](HANDLE q) {struct {UINT64 value,guard;} v{0,UINT64_C(0x123456789abcdef0)};result(q,&v.value);require(v.guard==UINT64_C(0x123456789abcdef0),"UINT64 query width");return v.value;};
   const auto levels=[&](D3DDDIFORMAT format,D3DDDIMULTISAMPLE_TYPE type) {
      DDIMULTISAMPLEQUALITYLEVELSDATA data{format,FALSE,type,UINT_MAX};D3DDDIARG_GETCAPS q{};
      q.Type=D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS;q.pData=&data;q.DataSize=sizeof(data);
      check(r.adapters.pfnGetCaps(r.driverAdapter,&q),"multisample qualities");return data.QualityLevels;
   };
   require(levels(D3DDDIFMT_A8R8G8B8,D3DDDIMULTISAMPLE_NONMASKABLE)==3,"three nonmaskable modes");
   const auto surface=[&](D3DDDIFORMAT format,UINT samples,UINT quality=0,bool nonmaskable=false) {
      D3DDDI_SURFACEINFO info{};info.Width=info.Height=32;info.Depth=1;
      D3DDDIARG_CREATERESOURCE2 c{};c.Format=format;c.Pool=D3DDDIPOOL_VIDEOMEMORY;c.SurfCount=c.MipLevels=1;c.pSurfList=&info;
      c.Flags.ZBuffer=format==D3DDDIFMT_D16 || format==D3DDDIFMT_D24S8;c.Flags.RenderTarget=!c.Flags.ZBuffer;
      c.Flags.NotLockable=samples>1 || c.Flags.ZBuffer;
      c.MultisampleType=nonmaskable?D3DDDIMULTISAMPLE_NONMASKABLE:samples==1?D3DDDIMULTISAMPLE_NONE:D3DDDIMULTISAMPLE_TYPE(samples);
      c.MultisampleQuality=quality;check(a.pfnCreateResource2(d,&c),"create multisample surface");r.resources.push_back(c.hResource);return c.hResource;
   };
   const HANDLE output=surface(D3DDDIFMT_A8R8G8B8,1);r.target=output;
   const RECT full{0,0,32,32},inside{4,4,28,28},edge{16,4,17,28};
   const auto bind=[&](HANDLE target) {const D3DDDIARG_SETRENDERTARGET b{0,target,0};check(a.pfnSetRenderTarget(d,&b),"MSAA target");};
   const auto depth=[&](HANDLE target) {const D3DDDIARG_SETDEPTHSTENCIL b{target};check(a.pfnSetDepthStencil(d,&b),"MSAA depth");};
   const auto scissor=[&](const RECT &rect) {check(a.pfnSetScissorRect(d,&rect),"MSAA scissor");r.state(D3DDDIRS_SCISSORTESTENABLE,TRUE);};
   const auto clear=[&](UINT color=0,UINT planes=D3DCLEAR_TARGET,const RECT *rect=nullptr) {
      D3DDDIARG_CLEAR c{};c.Flags=planes;c.FillColor=color;c.FillDepth=1;c.FillStencil=0;check(a.pfnClear(d,&c,1,rect?rect:&full),"MSAA clear");
   };
   const auto copy=[&](HANDLE src,HANDLE dst,bool resolve=true) {
      D3DDDIARG_BLT b{};b.hSrcResource=src;b.hDstResource=dst;b.SrcRect=b.DstRect=full;b.Flags.Linear=resolve;b.Flags.Point=!resolve;
      check(a.pfnBlt(d,&b),resolve?"MSAA resolve":"MSAA whole copy");
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC vc{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER pc{sizeof(ps)};
   check(a.pfnCreateVertexShaderFunc(d,&vc,vs),"MSAA VS");check(a.pfnCreatePixelShader(d,&pc,ps),"MSAA PS");
   r.vertexShaders.push_back(vc.ShaderHandle);r.pixelShaders.push_back(pc.ShaderHandle);
   check(a.pfnSetVertexShaderFunc(d,vc.ShaderHandle),"MSAA bind VS");check(a.pfnSetPixelShader(d,pc.ShaderHandle),"MSAA bind PS");
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"MSAA declaration");
   r.declarations.push_back(decl.ShaderHandle);check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"MSAA bind declaration");
   const auto draw=[&](UINT color=0xffffffff,float z=.5f,bool half=false) {
      const auto c=rgba(color);FLOAT values[]{c[0]/255.f,c[1]/255.f,c[2]/255.f,c[3]/255.f};
      const D3DDDIARG_SETPIXELSHADERCONST constant{0,1};check(a.pfnSetPixelShaderConst(d,&constant,values),"MSAA solid color");
      const FLOAT triangle[][4]{{-1,-1,z,1},{-1,3,z,1},{3,-1,z,1}};
      const FLOAT quad[][4]{{-1,-1,z,1},{-1,1,z,1},{0,-1,z,1},{0,1,z,1}};
      const D3DDDIARG_SETSTREAMSOURCEUM stream{0,16};check(a.pfnSetStreamSourceUm(d,&stream,half?quad:triangle),"MSAA vertices");
      D3DDDIARG_DRAWPRIMITIVE p{};p.PrimitiveType=half?D3DPT_TRIANGLESTRIP:D3DPT_TRIANGLELIST;p.PrimitiveCount=half?2:1;
      check(a.pfnDrawPrimitive(d,&p,nullptr),"MSAA draw");
   };
   UINT pendingReads=0;
   const auto pending=[&](HANDLE q,DWORD expected) {
      DWORD value=0x13579bdf;D3DDDIARG_GETQUERYDATA get{q,&value};
      const HRESULT hr=a.pfnGetQueryData(d,&get);
      require(hr==S_OK || hr==S_FALSE,"nonblocking query poll");
      if(hr==S_FALSE){require(value==0x13579bdf,"pending query preserves output");++pendingReads;}
      else require(value==expected,"already-completed query value");
   };
   const auto counted=[&](const std::string &name,UINT expected,UINT color=0xffffffff,float z=.5f) {
      if(timestamps){issue(disjoint,true);issue(start);}issue(occlusion,true);issue(other,true);
      draw(color,z);issue(occlusion);issue(other);if(timestamps){issue(end);issue(frequency);issue(disjoint);}issue(event);
      pending(occlusion,expected);pending(event,TRUE);check(a.pfnFlush1(d,0),"explicit query flush");
      const DWORD count=word(occlusion),parallel=word(other),done=word(event);
      require(count==expected && parallel==expected && done==TRUE,"GPU event/occlusion query values");
      std::printf("queries\t%s\tsamples=%lu\tparallel=%lu\tevent=%lu",name.c_str(),(unsigned long)count,(unsigned long)parallel,(unsigned long)done);
      if(timestamps){
         const DWORD unstable=word(disjoint);const UINT64 begin=wide(start),finish=wide(end),hz=wide(frequency);
         require(!unstable && hz==1000000000 && finish>=begin,"GPU timestamp query values");
         std::printf("\tstart=%llu\tend=%llu\tfrequency=%llu\tdisjoint=%lu",(unsigned long long)begin,(unsigned long long)finish,(unsigned long long)hz,(unsigned long)unstable);
      }else std::printf("\ttimestamps=not-advertised");
      std::printf("\n");
   };
   r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_COLORWRITEENABLE,15);
   r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,FALSE);
   for(UINT samples:{2u,4u,8u}) {
      require(levels(D3DDDIFMT_A8R8G8B8,D3DDDIMULTISAMPLE_TYPE(samples))==1,"explicit MSAA quality");
      const std::string name="msaa-"+std::to_string(samples);
      const HANDLE target=surface(D3DDDIFMT_A8R8G8B8,samples),peer=surface(D3DDDIFMT_A8R8G8B8,samples);
      bind(target);scissor(inside);r.state(D3DDDIRS_MULTISAMPLEANTIALIAS,TRUE);r.state(D3DDDIRS_MULTISAMPLEMASK,UINT_MAX);
      D3DDDIARG_LOCK lock{};lock.hResource=target;lock.Flags.ReadOnly=1;require(a.pfnLock(d,&lock)==D3DERR_INVALIDCALL,"MSAA Lock rejected");
      clear(0xff204060);copy(target,output);r.read(name+"-clear-resolve",rgba(0xff204060));
      copy(target,peer,false);copy(peer,output);r.read(name+"-copy-resolve",rgba(0xff204060));
      for(UINT mask:{0u,1u,(1u<<samples)-1,0xaau&((1u<<samples)-1)}) {
         clear();scissor(inside);r.state(D3DDDIRS_MULTISAMPLEMASK,mask);
         const UINT enabled=UINT(__builtin_popcount(mask));const std::string label=name+"-mask-"+std::to_string(mask);
         counted(label,24*24*enabled);copy(target,output);
         const BYTE value=BYTE(std::lround(255.f*enabled/samples));r.read(label,{value,value,value,value},&inside);
      }
      const UINT quality=samples==2?0:samples==4?1:2;
      const HANDLE nonmask=surface(D3DDDIFMT_A8R8G8B8,samples,quality,true);bind(nonmask);scissor(inside);clear();
      r.state(D3DDDIRS_MULTISAMPLEMASK,1);counted(name+"-nonmaskable",24*24);copy(nonmask,output);
      const BYTE one=BYTE(std::lround(255.f/samples));r.read(name+"-nonmaskable",{one,one,one,one},&inside);
      bind(target);scissor(edge);r.state(D3DDDIRS_MULTISAMPLEMASK,UINT_MAX);
      for(UINT toggle=0;toggle<3;++toggle) {
         const UINT mode=toggle!=1;
         const char *suffix=toggle==0?"-edge-aa":toggle==1?"-edge-center":"-edge-aa-restored";
         clear();r.state(D3DDDIRS_MULTISAMPLEANTIALIAS,mode);draw(0xffffffff,.5f,true);copy(target,output);
         const BYTE value=mode?128:0;r.read(name+suffix,{value,value,value,value},&edge);
      }
      scissor(inside);
      for(auto format:{D3DDDIFMT_D16,D3DDDIFMT_D24S8}) {
         require(levels(format,D3DDDIMULTISAMPLE_TYPE(samples))==1,"multisample depth quality");
         depth(surface(format,samples));r.state(D3DDDIRS_MULTISAMPLEMASK,1);
         r.state(D3DDDIRS_ZENABLE,format==D3DDDIFMT_D16);r.state(D3DDDIRS_ZWRITEENABLE,TRUE);r.state(D3DDDIRS_ZFUNC,D3DCMP_LESS);
         r.state(D3DDDIRS_STENCILENABLE,format==D3DDDIFMT_D24S8);
         r.state(D3DDDIRS_STENCILFUNC,D3DCMP_ALWAYS);r.state(D3DDDIRS_STENCILPASS,D3DSTENCILOP_REPLACE);r.state(D3DDDIRS_STENCILREF,7);
         clear(0,D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER|(format==D3DDDIFMT_D24S8?D3DCLEAR_STENCIL:0));draw(0xffff0000,.5f);
         r.state(D3DDDIRS_MULTISAMPLEMASK,UINT_MAX);
         if(format==D3DDDIFMT_D24S8){r.state(D3DDDIRS_STENCILFUNC,D3DCMP_EQUAL);r.state(D3DDDIRS_STENCILPASS,D3DSTENCILOP_KEEP);}
         const std::string label=name+(format==D3DDDIFMT_D16?"-depth-mask":"-stencil-mask");
         counted(label,24*24*(format==D3DDDIFMT_D16?samples-1:1),0xff00ff00,.75f);copy(target,output);
         const BYTE red=format==D3DDDIFMT_D16?one:0,green=format==D3DDDIFMT_D16?BYTE(std::lround(255.f*(samples-1)/samples)):one,alpha=format==D3DDDIFMT_D16?255:one;
         r.read(label,{red,green,0,alpha},&inside);
         depth(nullptr);r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,FALSE);
      }
      clear();r.state(D3DDDIRS_MULTISAMPLEMASK,0);clear(0xff307090,D3DCLEAR_TARGET,&inside);copy(target,output);
      r.read(name+"-clear-ignores-mask",rgba(0xff307090),&inside);
   }
   bind(output);scissor(inside);clear();r.state(D3DDDIRS_MULTISAMPLEMASK,0);r.state(D3DDDIRS_MULTISAMPLEANTIALIAS,FALSE);
   counted("single-sample-mask-ignored",24*24);r.read("single-sample-mask-ignored",{255,255,255,255},&inside);
   // Reissuing End abandons the previous bracket; it must not return stale samples.
   issue(occlusion,true);draw();issue(occlusion);issue(occlusion);check(a.pfnFlush1(d,0),"reissued query flush");
   require(word(occlusion)==0,"reissued occlusion is empty,not stale");
   std::printf("queries\treissued-empty\tsamples=0\n");
   std::printf("queries\tpolling\tpending-observed=%u\n",pendingReads);
   require(r.images-first==40,"MSAA/query image count");
}

static void flow_pixels(Run &r) {
   auto &a=r.api;const HANDLE d=r.device;const UINT first=r.images;
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);
   const D3DDDIARG_SETRENDERTARGET target{0,r.target,0};check(a.pfnSetRenderTarget(d,&target),"flow target");
   const D3DDDIARG_SETDEPTHSTENCIL noDepth{};check(a.pfnSetDepthStencil(d,&noDepth),"flow no depth");
   const D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32};check(a.pfnSetViewport(d,&viewport),"flow viewport");
   const RECT full{0,0,32,32},inside{4,4,28,28};check(a.pfnSetScissorRect(d,&inside),"flow scissor");
   r.state(D3DDDIRS_SCISSORTESTENABLE,TRUE);r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);
   r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,FALSE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);
   r.state(D3DDDIRS_MULTISAMPLEMASK,UINT_MAX);r.state(D3DDDIRS_COLORWRITEENABLE,15);
   const auto clear=[&] {D3DDDIARG_CLEAR c{};c.Flags=D3DCLEAR_TARGET;check(a.pfnClear(d,&c,1,&full),"flow clear");};
   const auto shader=[&](bool vertex,const std::vector<uint32_t> &code) {
      if(vertex) {
         D3DDDIARG_CREATEVERTEXSHADERFUNC c{UINT(code.size()*4)};check(a.pfnCreateVertexShaderFunc(d,&c,code.data()),"flow VS");
         r.vertexShaders.push_back(c.ShaderHandle);return c.ShaderHandle;
      }
      D3DDDIARG_CREATEPIXELSHADER c{UINT(code.size()*4)};check(a.pfnCreatePixelShader(d,&c,code.data()),"flow PS");
      r.pixelShaders.push_back(c.ShaderHandle);return c.ShaderHandle;
   };
   const HANDLE plainVs=shader(true,{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff});
   const HANDLE plainPs=shader(false,{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff});
   const HANDLE bridgePs=shader(false,{0xffff0300,0x0200001f,0x80000005,0x900f0000,0x02000001,0x800f0800,0x90e40000,0xffff});
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;
   check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"flow declaration");r.declarations.push_back(decl.ShaderHandle);
   check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"flow bind declaration");
   const FLOAT triangle[][4]{{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1}};
   const D3DDDIARG_SETSTREAMSOURCEUM um{0,16};check(a.pfnSetStreamSourceUm(d,&um,triangle),"flow triangle");
   const D3DDDIARG_DRAWPRIMITIVE draw{D3DPT_TRIANGLELIST,0,1};
   for(bool vertex:{true,false}) for(UINT opcode:{0x28u,0x1au,0x60u}) for(UINT component=0;component<4;++component) for(bool negate:{false,true}) {
      const HANDLE controlled=shader(vertex,legacy9_flow_shader(vertex,opcode,component,negate));
      check(a.pfnSetVertexShaderFunc(d,vertex?controlled:plainVs),"flow bind VS");
      check(a.pfnSetPixelShader(d,vertex?bridgePs:controlled),"flow bind PS");
      for(bool flip:{false,true}) {
         FLOAT values[4][4]{{1,0,1,0},{.5f,.5f,.5f,.5f},{1,0,0,1},{0,1,0,1}};
         if(flip) for(auto &v:values[0]) v=1-v;
         if(vertex) {const D3DDDIARG_SETVERTEXSHADERCONST c{0,4};check(a.pfnSetVertexShaderConst(d,&c,values[0]),"flow vertex constants");}
         else {const D3DDDIARG_SETPIXELSHADERCONST c{0,4};check(a.pfnSetPixelShaderConst(d,&c,values[0]),"flow pixel constants");}
         clear();check(a.pfnDrawPrimitive(d,&draw,nullptr),"flow draw");
         const bool taken=((!(component&1))!=flip)!=negate,green=opcode==0x60?!taken:taken;
         const std::string name=std::string(vertex?"predicate-vs-":"predicate-ps-")+std::to_string(opcode)+"-"+
            std::to_string(component)+(negate?"-not":"-plain")+(flip?"-flipped":"-initial");
         r.read(name,green?std::array<BYTE,4>{0,255,0,255}:std::array<BYTE,4>{255,0,0,255},&inside);
      }
   }
   check(a.pfnSetVertexShaderFunc(d,plainVs),"fan VS");check(a.pfnSetPixelShader(d,plainPs),"fan PS");
   const FLOAT green[]{0,1,0,1};const D3DDDIARG_SETPIXELSHADERCONST color{0,1};
   check(a.pfnSetPixelShaderConst(d,&color,green),"fan color");
   using Vertex=std::array<FLOAT,4>;
   const std::array<Vertex,4> quad{{{-1,-1,.5f,1},{-1,1,.5f,1},{1,1,.5f,1},{1,-1,.5f,1}}};
   const auto bind=[&](HANDLE vb) {const D3DDDIARG_SETSTREAMSOURCE s{0,vb,0,16};check(a.pfnSetStreamSource(d,&s),"fan vertices");};
   const auto pixels=[&](const char *name) {r.read(name,{0,255,0,255},&inside);};
   const HANDLE vb=r.resource(D3DDDIFMT_VERTEXDATA,sizeof(quad),1,quad.data());bind(vb);
   const D3DDDIARG_DRAWPRIMITIVE fan{D3DPT_TRIANGLEFAN,0,2};
   clear();check(a.pfnDrawPrimitive(d,&fan,nullptr),"resident fan");pixels("fan-resident");
   const std::array<Vertex,6> shuffled{{{9,9,.5f,1},quad[0],quad[3],quad[1],quad[2],{9,9,.5f,1}}};
   bind(r.resource(D3DDDIFMT_VERTEXDATA,sizeof(shuffled),1,shuffled.data()));
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{};indexed.PrimitiveType=D3DPT_TRIANGLEFAN;
   indexed.PrimitiveCount=2;indexed.MinIndex=1;indexed.NumVertices=4;
   const UINT16 order16[]{1,3,4,2};const UINT order32[]{1,3,4,2};
   for(UINT size:{2u,4u}) {
      const HANDLE ib=r.resource(size==2?D3DDDIFMT_INDEX16:D3DDDIFMT_INDEX32,size*4,1,size==2?static_cast<const void *>(order16):order32,true);
      const D3DDDIARG_SETINDICES b{ib,size};check(a.pfnSetIndices(d,&b),"fan indices");
      clear();check(a.pfnDrawIndexedPrimitive(d,&indexed),"indexed fan");pixels(size==2?"fan-index16":"fan-index32");
   }
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 borrowed{D3DPT_TRIANGLEFAN,0,1,4,0,2};
   clear();check(a.pfnDrawIndexedPrimitive2(d,&borrowed,4,order32,nullptr),"borrowed fan");pixels("fan-borrowed32");
   std::vector<Vertex> high(65536);high[0]=quad[0];high[1]=quad[1];high[2]=quad[2];high[65535]=quad[3];
   bind(r.resource(D3DDDIFMT_VERTEXDATA,UINT(high.size()*sizeof(Vertex)),1,high.data()));
   const UINT16 highIndices[]{0,1,2,65535};const HANDLE highIb=r.resource(D3DDDIFMT_INDEX16,sizeof(highIndices),1,highIndices,true);
   const D3DDDIARG_SETINDICES highBind{highIb,2};check(a.pfnSetIndices(d,&highBind),"fan all-ones index");
   indexed.MinIndex=0;indexed.NumVertices=65536;indexed.PrimitiveType=D3DPT_TRIANGLESTRIP;
   clear();check(a.pfnDrawIndexedPrimitive(d,&indexed),"strip before fan");
   indexed.PrimitiveType=D3DPT_TRIANGLEFAN;clear();check(a.pfnDrawIndexedPrimitive(d,&indexed),"fan after strip");pixels("fan-after-strip-index65535");
   // The existing POSITIONT fixed-function path must preserve the fan too.
   check(a.pfnSetVertexShaderFunc(d,nullptr),"fan fixed VS");check(a.pfnSetPixelShader(d,nullptr),"fan fixed PS");
   const D3DDDIVERTEXELEMENT fixedElements[]{
      {0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITIONT,0},
      {0,16,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_COLOR,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL fixed{};fixed.NumVertexElements=2;
   check(a.pfnCreateVertexShaderDecl(d,&fixed,fixedElements),"fan fixed declaration");r.declarations.push_back(fixed.ShaderHandle);
   check(a.pfnSetVertexShaderDecl(d,fixed.ShaderHandle),"fan fixed bind");
   struct Screen {FLOAT x,y,z,w;UINT color;};
   const Screen screen[]{{0,32,.5f,1,0xff00ff00},{0,0,.5f,1,0xff00ff00},{32,0,.5f,1,0xff00ff00},{32,32,.5f,1,0xff00ff00}};
   const D3DDDIARG_SETSTREAMSOURCEUM fixedStream{0,sizeof(Screen)};check(a.pfnSetStreamSourceUm(d,&fixedStream,screen),"fan fixed stream");
   clear();check(a.pfnDrawPrimitive(d,&fan,nullptr),"fixed fan");pixels("fan-fixed-positiont");
   require(r.images-first==102,"predicate/fan matrix count");
}

static void fixed_fragment_pixels(Run &r) {
   namespace ft=legacy9_fixed_test;
   using ft::Color;
   auto &a=r.api;const HANDLE d=r.device;const UINT first=r.images;
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);
   const D3DDDIARG_SETRENDERTARGET target{0,r.target,0};check(a.pfnSetRenderTarget(d,&target),"fixed target");
   const D3DDDIARG_SETDEPTHSTENCIL noDepth{};check(a.pfnSetDepthStencil(d,&noDepth),"fixed no depth");
   const D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32};check(a.pfnSetViewport(d,&viewport),"fixed viewport");
   const RECT full{0,0,32,32},inside{4,4,28,28};check(a.pfnSetScissorRect(d,&inside),"fixed scissor");
   r.state(D3DDDIRS_SCISSORTESTENABLE,TRUE);r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);
   r.state(D3DDDIRS_ZENABLE,FALSE);r.state(D3DDDIRS_STENCILENABLE,FALSE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);
   r.state(D3DDDIRS_MULTISAMPLEMASK,UINT_MAX);r.state(D3DDDIRS_MULTISAMPLEANTIALIAS,TRUE);r.state(D3DDDIRS_COLORWRITEENABLE,15);
   const auto state=[&](UINT stage,D3DDDITEXTURESTAGESTATETYPE name,UINT value) {
      const D3DDDIARG_TEXTURESTAGESTATE s{stage,name,value};check(a.pfnSetTextureStageState(d,&s),"fixed stage state");
   };
   const auto word=[](float value){UINT out;std::memcpy(&out,&value,4);return out;};
   const auto shader=[&](bool vertex,const std::vector<uint32_t> &code) {
      if(vertex) {D3DDDIARG_CREATEVERTEXSHADERFUNC c{UINT(code.size()*4)};check(a.pfnCreateVertexShaderFunc(d,&c,code.data()),"fixed client VS");r.vertexShaders.push_back(c.ShaderHandle);return c.ShaderHandle;}
      D3DDDIARG_CREATEPIXELSHADER c{UINT(code.size()*4)};check(a.pfnCreatePixelShader(d,&c,code.data()),"fixed client PS");r.pixelShaders.push_back(c.ShaderHandle);return c.ShaderHandle;
   };
   const HANDLE appVs=shader(true,ft::vertex_shader()),appPs=shader(false,ft::constant_pixel_shader(2)),ps3=shader(false,ft::constant_pixel_shader(3));
   HANDLE samplePs[4];for(UINT i=0;i<4;++i)samplePs[i]=shader(false,ft::sample_pixel_shader(i+1));
   const auto setPixel=[&](const Color &color){const D3DDDIARG_SETPIXELSHADERCONST c{0,1};check(a.pfnSetPixelShaderConst(d,&c,color.data()),"fixed client PS constants");};
   const auto setVertex=[&](const Color &coordinate){const D3DDDIARG_SETVERTEXSHADERCONST c{0,1};check(a.pfnSetVertexShaderConst(d,&c,coordinate.data()),"fixed client VS constants");};
   const auto floatTexture=[&](UINT dimension,UINT width,UINT height,const std::vector<Color> &colors) {
      const UINT faces=dimension==1?6:1,depth=dimension==2?2:1,perFace=width*height*depth;
      require(colors.size()==size_t(faces)*perFace,"fixed texture source extent");
      std::array<D3DDDI_SURFACEINFO,6> info{};
      for(UINT i=0;i<faces;++i)info[i]={width,height,depth,colors.data()+i*perFace,width*16,width*height*16};
      D3DDDIARG_CREATERESOURCE2 c{};c.Format=D3DDDIFMT_A32B32G32R32F;c.Pool=D3DDDIPOOL_VIDEOMEMORY;
      c.Flags.Texture=1;c.Flags.CubeMap=dimension==1;c.Flags.Volume=dimension==2;c.MipLevels=1;c.SurfCount=faces;c.pSurfList=info.data();
      check(a.pfnCreateResource2(d,&c),"fixed float texture");r.resources.push_back(c.hResource);return c.hResource;
   };
   const HANDLE solid=floatTexture(0,1,1,{ft::texel});
   const HANDLE checker=floatTexture(0,2,2,{{1,0,0,1},{0,1,0,1},{0,0,1,1},{1,1,1,1}});
   const HANDLE cube=floatTexture(1,1,1,{{1,0,0,1},{0,1,0,1},{0,0,1,1},{1,1,0,1},{0,1,1,1},{1,0,1,1}});
   const HANDLE volume=floatTexture(2,1,1,{{1,0,0,1},{0,1,0,1}});
   const Color clip[3]{{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1}};
   const Color screen[3]{{0,32,.5f,1},{0,-32,.5f,1},{64,32,.5f,1}};
   const HANDLE clipBuffer=r.resource(D3DDDIFMT_VERTEXDATA,sizeof(clip),1,clip),screenBuffer=r.resource(D3DDDIFMT_VERTEXDATA,sizeof(screen),1,screen);
   struct Attributes {Color diffuse,specular;std::array<Color,8> uv;} attributes{};
   HANDLE declarations[2]{};
   for(UINT transformed=0;transformed<2;++transformed) {
      std::vector<D3DDDIVERTEXELEMENT> e{{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,BYTE(transformed?D3DDECLUSAGE_POSITIONT:D3DDECLUSAGE_POSITION),0}};
      e.push_back({1,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_COLOR,0});
      e.push_back({1,16,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_COLOR,1});
      for(UINT i=0;i<8;++i)e.push_back({1,WORD(32+16*i),D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,BYTE(i)});
      D3DDDIARG_CREATEVERTEXSHADERDECL c{};c.NumVertexElements=UINT(e.size());check(a.pfnCreateVertexShaderDecl(d,&c,e.data()),"fixed multistream declaration");
      declarations[transformed]=c.ShaderHandle;r.declarations.push_back(c.ShaderHandle);
   }
   const auto bind=[&](bool vertex,HANDLE pixel) {
      check(a.pfnSetVertexShaderDecl(d,declarations[vertex?0:1]),"fixed declaration");
      check(a.pfnSetVertexShaderFunc(d,vertex?appVs:nullptr),"fixed mixed VS");check(a.pfnSetPixelShader(d,pixel),"fixed mixed PS");
      const D3DDDIARG_SETSTREAMSOURCE position{0,vertex?clipBuffer:screenBuffer,0,16};check(a.pfnSetStreamSource(d,&position),"fixed resident position");
      const D3DDDIARG_SETSTREAMSOURCEUM attr{1,0};check(a.pfnSetStreamSourceUm(d,&attr,&attributes),"fixed constant attributes");
   };
   const auto reset=[&] {
      attributes.diffuse=ft::diffuse;attributes.specular=ft::specular;attributes.uv.fill({.35f,.6f,.8f,2});
      r.state(D3DDDIRS_ALPHATESTENABLE,FALSE);r.state(D3DDDIRS_FOGENABLE,FALSE);r.state(D3DDDIRS_SPECULARENABLE,FALSE);r.state(D3DDDIRS_TEXTUREFACTOR,ft::factorArgb);
      for(UINT i=0;i<8;++i) {
         check(a.pfnSetTexture(d,i,nullptr),"fixed unbind texture");
         state(i,D3DDDITSS_COLOROP,D3DTOP_DISABLE);state(i,D3DDDITSS_ALPHAOP,D3DTOP_DISABLE);
         state(i,D3DDDITSS_COLORARG0,D3DTA_CURRENT);state(i,D3DDDITSS_ALPHAARG0,D3DTA_CURRENT);
         state(i,D3DDDITSS_COLORARG1,D3DTA_TEXTURE);state(i,D3DDDITSS_ALPHAARG1,D3DTA_TEXTURE);
         state(i,D3DDDITSS_COLORARG2,D3DTA_CURRENT);state(i,D3DDDITSS_ALPHAARG2,D3DTA_CURRENT);
         state(i,D3DDDITSS_RESULTARG,D3DTA_CURRENT);state(i,D3DDDITSS_CONSTANT,ft::constantArgb);
         state(i,D3DDDITSS_TEXTURETRANSFORMFLAGS,0);state(i,D3DDDITSS_TEXCOORDINDEX,i);
         for(auto n:{D3DDDITSS_BUMPENVMAT00,D3DDDITSS_BUMPENVMAT01,D3DDDITSS_BUMPENVMAT10,D3DDDITSS_BUMPENVMAT11,D3DDDITSS_BUMPENVLSCALE,D3DDDITSS_BUMPENVLOFFSET})state(i,n,0);
         for(auto n:{D3DDDITSS_ADDRESSU,D3DDDITSS_ADDRESSV,D3DDDITSS_ADDRESSW})state(i,n,D3DTADDRESS_CLAMP);
         state(i,D3DDDITSS_MINFILTER,D3DTEXF_POINT);state(i,D3DDDITSS_MAGFILTER,D3DTEXF_POINT);state(i,D3DDDITSS_MIPFILTER,D3DTEXF_NONE);state(i,D3DDDITSS_SRGBTEXTURE,0);
      }
      bind(false,nullptr);
   };
   const D3DDDIARG_DRAWPRIMITIVE draw{D3DPT_TRIANGLELIST,0,1};
   const auto pixels=[&](const std::string &name,const Color &expected) {
      D3DDDIARG_CLEAR c{};c.Flags=D3DCLEAR_TARGET;check(a.pfnClear(d,&c,1,&full),"fixed clear");
      check(a.pfnDrawPrimitive(d,&draw,nullptr),"fixed draw");check(a.pfnDrawPrimitive(d,&draw,nullptr),"fixed warm draw");r.read(name,ft::rgba(expected),&inside);
   };
   const auto select=[&](UINT stage,UINT argument) {
      state(stage,D3DDDITSS_COLOROP,D3DTOP_SELECTARG1);state(stage,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1);
      state(stage,D3DDDITSS_COLORARG1,argument);state(stage,D3DDDITSS_ALPHAARG1,argument);
   };
   const auto cases=ft::cases();require(cases.size()==ft::combiner_images,"fixed case count");
   for(const auto &c:cases) {
      reset();r.state(D3DDDIRS_SPECULARENABLE,c.specular);
      for(UINT i=0;i<8;++i) {
         const auto &s=c.stages[i];state(i,D3DDDITSS_COLOROP,s.color[0]);state(i,D3DDDITSS_ALPHAOP,s.alpha[0]);
         state(i,D3DDDITSS_COLORARG1,s.color[1]);state(i,D3DDDITSS_COLORARG2,s.color[2]);state(i,D3DDDITSS_COLORARG0,s.color[3]);
         state(i,D3DDDITSS_ALPHAARG1,s.alpha[1]);state(i,D3DDDITSS_ALPHAARG2,s.alpha[2]);state(i,D3DDDITSS_ALPHAARG0,s.alpha[3]);
         state(i,D3DDDITSS_RESULTARG,s.result);state(i,D3DDDITSS_CONSTANT,c.constants[i]);
         check(a.pfnSetTexture(d,i,s.dimension?solid:nullptr),"fixed case texture");
      }
      pixels(c.name,c.expected);
   }
   reset();select(0,D3DTA_TEXTURE);check(a.pfnSetTexture(d,0,cube),"fixed cube");
   attributes.uv[0]={1,0,0,1};pixels("fixed-cube-positive-x",{1,0,0,1});
   attributes.uv[0]={0,1,0,1};pixels("fixed-cube-positive-y",{0,0,1,1});
   check(a.pfnSetTexture(d,0,volume),"fixed volume");attributes.uv[0]={.5f,.5f,.25f,1};pixels("fixed-volume-front",{1,0,0,1});
   attributes.uv[0][2]=.75f;pixels("fixed-volume-back",{0,1,0,1});
   const Color blue{0,0,1,1},white{1,1,1,1},red{1,0,0,1},green{0,1,0,1};
   reset();select(0,D3DTA_TEXTURE);check(a.pfnSetTexture(d,0,checker),"fixed projected texture");
   for(UINT count:{0u,2u,3u,4u}) {
      state(0,D3DDDITSS_TEXTURETRANSFORMFLAGS,count?D3DTTFF_PROJECTED|count:0);
      pixels("fixed-projected-"+std::to_string(count),count==2?white:count==4?red:blue);
   }
   for(UINT minor=1;minor<=3;++minor) {
      bind(false,samplePs[minor-1]);
      for(UINT count:{2u,3u,4u}) {
         state(0,D3DDDITSS_TEXTURETRANSFORMFLAGS,D3DTTFF_PROJECTED|count);
         pixels("fixed-projected-ps1-"+std::to_string(minor)+"-"+std::to_string(count),count==2?white:count==4?red:blue);
      }
   }
   bind(false,samplePs[3]);state(0,D3DDDITSS_TEXTURETRANSFORMFLAGS,D3DTTFF_PROJECTED|D3DTTFF_COUNT4);
   pixels("fixed-ps14-ignores-projection",blue);
   // Application VS constants survive fixed vertex use, including different private c0 data.
   setVertex(attributes.uv[0]);bind(true,nullptr);
   for(UINT count:{0u,3u}) {state(0,D3DDDITSS_TEXTURETRANSFORMFLAGS,D3DTTFF_PROJECTED|count);pixels("fixed-appvs-projected-"+std::to_string(count),red);}
   for(UINT luminance=0;luminance<2;++luminance)for(UINT projected:{0u,4u}) {
      reset();check(a.pfnSetTexture(d,0,solid),"fixed bump source");check(a.pfnSetTexture(d,1,checker),"fixed bump target");
      state(0,D3DDDITSS_COLOROP,luminance?D3DTOP_BUMPENVMAPLUMINANCE:D3DTOP_BUMPENVMAP);
      state(0,D3DDDITSS_BUMPENVMAT00,word(.5f));state(0,D3DDDITSS_BUMPENVLSCALE,word(.5f));state(0,D3DDDITSS_BUMPENVLOFFSET,word(.25f));select(1,D3DTA_TEXTURE);
      state(1,D3DDDITSS_TEXTURETRANSFORMFLAGS,projected?D3DTTFF_PROJECTED|projected:0);
      Color expected=projected?green:white;if(luminance)for(auto &v:expected)v*=.5f;
      pixels("fixed-bump-"+std::to_string(luminance)+"-"+std::to_string(projected),expected);
   }
   reset();select(0,D3DTA_TFACTOR);const Color applicationColor{.8f,.2f,.4f,.6f};setPixel(applicationColor);
   for(UINT i=0;i<6;++i) {const UINT mode=i<4?i:i==4?0:3;bind(mode&1,mode&2?appPs:nullptr);pixels("fixed-mixed-"+std::to_string(i),mode&2?applicationColor:ft::argb(ft::factorArgb));}
   bind(false,nullptr);
   D3DDDIVERTEXELEMENT wide{0,4096,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITIONT,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL wideDecl{};wideDecl.NumVertexElements=1;check(a.pfnCreateVertexShaderDecl(d,&wideDecl,&wide),"fixed wide declaration");r.declarations.push_back(wideDecl.ShaderHandle);
   check(a.pfnSetVertexShaderDecl(d,wideDecl.ShaderHandle),"fixed bind wide declaration");std::vector<BYTE> wideData(8192*3);
   for(UINT i=0;i<3;++i)std::memcpy(wideData.data()+8192*i+4096,screen[i].data(),16);
   const D3DDDIARG_SETSTREAMSOURCEUM wideStream{0,8192};check(a.pfnSetStreamSourceUm(d,&wideStream,wideData.data()),"fixed wide stream");pixels("fixed-wide-offset",ft::argb(ft::factorArgb));
   reset();select(0,D3DTA_DIFFUSE);attributes.diffuse[3]=.5f;r.state(D3DDDIRS_ALPHATESTENABLE,TRUE);
   for(UINT function=1;function<=8;++function)for(UINT reference:{127u,128u,129u}) {
      r.state(D3DDDIRS_ALPHAFUNC,function);r.state(D3DDDIRS_ALPHAREF,reference);
      const bool accepted=function==8 || (function==2 && 128<reference) || (function==3 && 128==reference) ||
         (function==4 && 128<=reference) || (function==5 && 128>reference) || (function==6 && 128!=reference) || (function==7 && 128>=reference);
      pixels("fixed-alpha-test-"+std::to_string(function)+"-"+std::to_string(reference),accepted?attributes.diffuse:Color{});
   }
   reset();select(0,D3DTA_DIFFUSE);attributes.diffuse[3]=.625f;attributes.specular[3]=.375f;setPixel(attributes.diffuse);
   r.state(D3DDDIRS_FOGENABLE,TRUE);r.state(D3DDDIRS_FOGCOLOR,0xff1040c0);r.state(D3DDDIRS_FOGSTART,word(.25f));r.state(D3DDDIRS_FOGEND,word(1.25f));r.state(D3DDDIRS_FOGDENSITY,word(.75f));
   for(UINT stage=0;stage<3;++stage) {
      bind(false,stage==0?nullptr:stage==1?appPs:ps3);
      for(UINT mode=0;mode<4;++mode) {
         r.state(D3DDDIRS_FOGTABLEMODE,mode);Color expected=attributes.diffuse;
         if(stage!=2) {
            const float factor=mode==0?.375f:mode==1?std::exp(-.375f):mode==2?std::exp(-.140625f):.75f;
            const Color fog=ft::argb(0xff1040c0);for(UINT c=0;c<3;++c)expected[c]=fog[c]+factor*(expected[c]-fog[c]);
         }
         pixels("fixed-fog-"+std::to_string(stage)+"-"+std::to_string(mode),expected);
      }
   }
   // The system runtime's private FOGINFVF capability supplies FOG0 apart
   // from COLOR1 alpha. Exercise that route with and without COLOR1 present.
   const HANDLE fogBuffer=r.resource(D3DDDIFMT_VERTEXDATA,sizeof(float)*3,1);
   const D3DDDIARG_SETSTREAMSOURCE fogStream{2,fogBuffer,0,sizeof(float)};
   check(a.pfnSetStreamSource(d,&fogStream),"separate fog resident stream");
   for(UINT hasSpecular=0;hasSpecular<2;++hasSpecular) {
      std::vector<D3DDDIVERTEXELEMENT> e{
         {0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITIONT,0},
         {1,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_COLOR,0},
         {2,0,D3DDECLTYPE_FLOAT1,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_FOG,0}};
      if(hasSpecular)e.push_back({1,16,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_COLOR,1});
      D3DDDIARG_CREATEVERTEXSHADERDECL c{};c.NumVertexElements=UINT(e.size());
      check(a.pfnCreateVertexShaderDecl(d,&c,e.data()),"separate fog declaration");r.declarations.push_back(c.ShaderHandle);
      for(UINT stage=0;stage<3;++stage) {
         bind(false,stage==0?nullptr:stage==1?appPs:ps3);
         check(a.pfnSetVertexShaderDecl(d,c.ShaderHandle),"bind separate fog declaration");
         r.state(D3DDDIRS_FOGTABLEMODE,D3DFOG_NONE);
         for(UINT sample=0;sample<3;++sample) {
            const float fog=sample==0?-.25f:sample==1?.25f:1.25f;
            D3DDDIARG_LOCK lock{};lock.hResource=fogBuffer;check(a.pfnLock(d,&lock),"lock separate fog input");
            const float values[]{fog,fog,fog};std::memcpy(lock.pSurfData,values,sizeof(values));
            const D3DDDIARG_UNLOCK unlock{fogBuffer,0};check(a.pfnUnlock(d,&unlock),"unlock separate fog input");
            Color expected=attributes.diffuse;
            if(stage!=2) {const Color color=ft::argb(0xff1040c0);const float factor=std::clamp(fog,0.f,1.f);
               for(UINT channel=0;channel<3;++channel)expected[channel]=color[channel]+factor*(expected[channel]-color[channel]);}
            pixels("fixed-separate-fog-"+std::to_string(hasSpecular)+"-"+std::to_string(stage)+"-"+std::to_string(sample),expected);
         }
      }
   }
   r.state(D3DDDIRS_ALPHATESTENABLE,FALSE);r.state(D3DDDIRS_FOGENABLE,FALSE);
   require(r.images-first==ft::images,"fixed/fragment image count");
}

static void point_pixels(Run &r) {
   namespace pt=legacy9_point_test;
   auto &a=r.api;const HANDLE d=r.device;const UINT first=r.images;
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);const D3DDDIARG_SETRENDERTARGET target{0,r.target,0};check(a.pfnSetRenderTarget(d,&target),"point target");
   const D3DDDIARG_SETDEPTHSTENCIL noDepth{};check(a.pfnSetDepthStencil(d,&noDepth),"point no depth");
   const RECT full{0,0,32,32};check(a.pfnSetScissorRect(d,&full),"point scissor");
   r.state(D3DDDIRS_SCISSORTESTENABLE,TRUE);r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);r.state(D3DDDIRS_ZENABLE,FALSE);
   r.state(D3DDDIRS_STENCILENABLE,FALSE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_ALPHATESTENABLE,FALSE);r.state(D3DDDIRS_FOGENABLE,FALSE);
   r.state(D3DDDIRS_SPECULARENABLE,FALSE);r.state(D3DDDIRS_COLORWRITEENABLE,15);r.state(D3DDDIRS_MULTISAMPLEMASK,UINT_MAX);
   const HANDLE checker=texture(r,0,false,1,false,true);
   const auto state=[&](UINT stage,D3DDDITEXTURESTAGESTATETYPE name,UINT value){const D3DDDIARG_TEXTURESTAGESTATE s{stage,name,value};check(a.pfnSetTextureStageState(d,&s),"point texture state");};
   for(UINT i=0;i<8;++i) {
      check(a.pfnSetTexture(d,i,nullptr),"point unbind texture");state(i,D3DDDITSS_COLOROP,D3DTOP_DISABLE);state(i,D3DDDITSS_ALPHAOP,D3DTOP_DISABLE);
      state(i,D3DDDITSS_RESULTARG,D3DTA_CURRENT);state(i,D3DDDITSS_TEXTURETRANSFORMFLAGS,0);state(i,D3DDDITSS_TEXCOORDINDEX,i);
      state(i,D3DDDITSS_ADDRESSU,D3DTADDRESS_CLAMP);state(i,D3DDDITSS_ADDRESSV,D3DTADDRESS_CLAMP);state(i,D3DDDITSS_MINFILTER,D3DTEXF_POINT);
      state(i,D3DDDITSS_MAGFILTER,D3DTEXF_POINT);state(i,D3DDDITSS_MIPFILTER,D3DTEXF_NONE);state(i,D3DDDITSS_SRGBTEXTURE,0);
   }
   struct Cached {std::vector<uint32_t> code;HANDLE handle;};std::vector<Cached> vertexShaders,pixelShaders;
   const auto shader=[&](bool vertex,const std::vector<uint32_t> &code)->HANDLE {
      if(code.empty())return nullptr;auto &cache=vertex?vertexShaders:pixelShaders;
      for(const auto &item:cache)if(item.code==code)return item.handle;
      HANDLE handle;
      if(vertex){D3DDDIARG_CREATEVERTEXSHADERFUNC c{UINT(code.size()*4)};check(a.pfnCreateVertexShaderFunc(d,&c,code.data()),"point VS");handle=c.ShaderHandle;r.vertexShaders.push_back(handle);}
      else{D3DDDIARG_CREATEPIXELSHADER c{UINT(code.size()*4)};check(a.pfnCreatePixelShader(d,&c,code.data()),"point PS");handle=c.ShaderHandle;r.pixelShaders.push_back(handle);}
      cache.push_back({code,handle});return handle;
   };
   HANDLE declarations[2][2]{};
   const auto bind=[&](const pt::Case &c) {
      const UINT transformed=c.vertex==pt::VertexMode::Transformed;
      auto &decl=declarations[transformed][c.attribute];
      if(!decl) {
         std::vector<D3DDDIVERTEXELEMENT> elements{{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,BYTE(transformed?D3DDECLUSAGE_POSITIONT:D3DDECLUSAGE_POSITION),0},
            {0,20,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_COLOR,0},{0,36,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0}};
         if(c.attribute)elements.push_back({0,16,D3DDECLTYPE_FLOAT1,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_PSIZE,0});
         D3DDDIARG_CREATEVERTEXSHADERDECL create{};create.NumVertexElements=UINT(elements.size());check(a.pfnCreateVertexShaderDecl(d,&create,elements.data()),"point declaration");decl=create.ShaderHandle;r.declarations.push_back(decl);
      }
      check(a.pfnSetVertexShaderDecl(d,decl),"point bind declaration");check(a.pfnSetVertexShaderFunc(d,shader(true,pt::vertex_shader(c.vertex,c.attribute))),"point bind VS");
      check(a.pfnSetPixelShader(d,shader(false,pt::pixel_shader(c.pixel,c.twoTextures))),"point bind PS");
      const D3DDDIARG_VIEWPORTINFO viewport{c.viewport[0],c.viewport[1],c.viewport[2],c.viewport[3]};check(a.pfnSetViewport(d,&viewport),"point viewport");
      const auto bits=[](float f){UINT u;std::memcpy(&u,&f,4);return u;};
      r.state(D3DDDIRS_POINTSIZE_MIN,bits(0));r.state(D3DDDIRS_POINTSIZE_MAX,bits(c.maximum));r.state(D3DDDIRS_POINTSIZE_MIN,bits(c.minimum));
      r.state(D3DDDIRS_POINTSIZE,bits(c.size));r.state(D3DDDIRS_POINTSPRITEENABLE,c.sprite);
      check(a.pfnSetTexture(d,0,c.texture?checker:nullptr),"point texture0");check(a.pfnSetTexture(d,1,c.twoTextures?checker:nullptr),"point texture1");
      state(0,D3DDDITSS_COLOROP,D3DTOP_SELECTARG1);state(0,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1);
      state(0,D3DDDITSS_COLORARG1,c.texture?D3DTA_TEXTURE:D3DTA_DIFFUSE);state(0,D3DDDITSS_ALPHAARG1,c.texture?D3DTA_TEXTURE:D3DTA_DIFFUSE);
      state(1,D3DDDITSS_COLOROP,c.twoTextures?D3DTOP_MODULATE:D3DTOP_DISABLE);state(1,D3DDDITSS_ALPHAOP,c.twoTextures?D3DTOP_MODULATE:D3DTOP_DISABLE);
      state(1,D3DDDITSS_COLORARG1,D3DTA_CURRENT);state(1,D3DDDITSS_ALPHAARG1,D3DTA_CURRENT);state(1,D3DDDITSS_COLORARG2,D3DTA_TEXTURE);state(1,D3DDDITSS_ALPHAARG2,D3DTA_TEXTURE);
      std::vector<pt::Vertex> vertices;for(const auto &point:c.points)vertices.push_back(pt::pack(c,point));
      const HANDLE vb=r.resource(D3DDDIFMT_VERTEXDATA,UINT(vertices.size()*sizeof(pt::Vertex)),1,vertices.data());
      const D3DDDIARG_SETSTREAMSOURCE stream{0,vb,0,sizeof(pt::Vertex)};check(a.pfnSetStreamSource(d,&stream),"point vertex buffer");
   };
   const auto draw=[&](const std::string &name,D3DPRIMITIVETYPE type,UINT primitives,const pt::Grid &grid) {
      D3DDDIARG_CLEAR c{};c.Flags=D3DCLEAR_TARGET;check(a.pfnClear(d,&c,1,&full),"point clear");const D3DDDIARG_DRAWPRIMITIVE p{type,0,primitives};
      check(a.pfnDrawPrimitive(d,&p,nullptr),"point draw");check(a.pfnDrawPrimitive(d,&p,nullptr),"point warm draw");r.read_grid(name,grid);
   };
   const auto cases=pt::cases();require(cases.size()==pt::case_count,"point case count");
   for(const auto &c:cases){bind(c);draw(c.name,D3DPT_POINTLIST,UINT(c.points.size()),pt::reference(c));}
   pt::Case transition;transition.vertex=pt::VertexMode::Shader2;transition.pixel=pt::PixelMode::Texture2;transition.texture=transition.sprite=true;transition.size=16;transition.minimum=0;
   bind(transition);draw("point-transition-before",D3DPT_POINTLIST,1,pt::reference(transition));
   auto triangle=transition;triangle.size=0;triangle.points={{0,32,.5f,1},{0,-32,.5f,1},{64,32,.5f,1}};
   bind(triangle);draw("point-transition-zero-size-triangle",D3DPT_TRIANGLELIST,1,pt::Grid(32*32,{0,255,0,255}));
   bind(transition);draw("point-transition-after",D3DPT_POINTLIST,1,pt::reference(transition));
   r.state(D3DDDIRS_POINTSPRITEENABLE,FALSE);require(r.images-first==pt::images,"point image matrix");
}

static void line_pixels(Run &r) {
   namespace lt=legacy9_line_test;namespace pt=legacy9_point_test;
   auto &a=r.api;const HANDLE d=r.device;const UINT first=r.images;
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);const D3DDDIARG_SETRENDERTARGET target{0,r.target,0};check(a.pfnSetRenderTarget(d,&target),"line target");
   const D3DDDIARG_SETDEPTHSTENCIL noDepth{};check(a.pfnSetDepthStencil(d,&noDepth),"line no depth");
   const D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32};check(a.pfnSetViewport(d,&viewport),"line viewport");
   const RECT full{0,0,32,32};check(a.pfnSetScissorRect(d,&full),"line scissor");
   r.state(D3DDDIRS_SCISSORTESTENABLE,TRUE);r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);r.state(D3DDDIRS_ZENABLE,FALSE);
   r.state(D3DDDIRS_STENCILENABLE,FALSE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_ALPHATESTENABLE,FALSE);
   r.state(D3DDDIRS_FOGENABLE,FALSE);r.state(D3DDDIRS_SPECULARENABLE,FALSE);r.state(D3DDDIRS_COLORWRITEENABLE,15);
   r.state(D3DDDIRS_LASTPIXEL,FALSE);r.state(D3DDDIRS_ANTIALIASEDLINEENABLE,FALSE);
   r.state(D3DDDIRS_SRGBWRITEENABLE,FALSE);
   r.state(D3DDDIRS_SEPARATEALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_SRCBLEND,D3DBLEND_ONE);
   r.state(D3DDDIRS_DESTBLEND,D3DBLEND_ONE);r.state(D3DDDIRS_BLENDOP,D3DBLENDOP_ADD);
   check(a.pfnSetPixelShader(d,nullptr),"line fixed pixel shader");
   const auto state=[&](UINT stage,D3DDDITEXTURESTAGESTATETYPE name,UINT value){const D3DDDIARG_TEXTURESTAGESTATE s{stage,name,value};check(a.pfnSetTextureStageState(d,&s),"line texture state");};
   for(UINT i=0;i<8;++i){check(a.pfnSetTexture(d,i,nullptr),"line unbind texture");state(i,D3DDDITSS_COLOROP,D3DTOP_DISABLE);state(i,D3DDDITSS_ALPHAOP,D3DTOP_DISABLE);}
   state(0,D3DDDITSS_COLOROP,D3DTOP_SELECTARG1);state(0,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1);
   state(0,D3DDDITSS_COLORARG1,D3DTA_DIFFUSE);state(0,D3DDDITSS_ALPHAARG1,D3DTA_DIFFUSE);
   HANDLE declarations[2]{};
   for(UINT shader=0;shader<2;++shader) {
      const D3DDDIVERTEXELEMENT e[]{{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,BYTE(shader?D3DDECLUSAGE_POSITION:D3DDECLUSAGE_POSITIONT),0},
         {0,20,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_COLOR,0},{0,36,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0}};
      D3DDDIARG_CREATEVERTEXSHADERDECL c{};c.NumVertexElements=3;check(a.pfnCreateVertexShaderDecl(d,&c,e),"line declaration");declarations[shader]=c.ShaderHandle;r.declarations.push_back(c.ShaderHandle);
   }
   const auto code=pt::vertex_shader(pt::VertexMode::Shader2,false);D3DDDIARG_CREATEVERTEXSHADERFUNC create{UINT(code.size()*4)};
   check(a.pfnCreateVertexShaderFunc(d,&create,code.data()),"line VS");r.vertexShaders.push_back(create.ShaderHandle);
   const auto bind=[&](bool shader,const std::vector<pt::Point> &points) {
      check(a.pfnSetVertexShaderDecl(d,declarations[shader]),"line bind declaration");check(a.pfnSetVertexShaderFunc(d,shader?create.ShaderHandle:nullptr),"line bind VS");
      pt::Case pack;pack.vertex=shader?pt::VertexMode::Shader2:pt::VertexMode::Transformed;std::vector<pt::Vertex> vertices;
      for(const auto &point:points)vertices.push_back(pt::pack(pack,point));
      const HANDLE vb=r.resource(D3DDDIFMT_VERTEXDATA,UINT(vertices.size()*sizeof(pt::Vertex)),1,vertices.data());
      const D3DDDIARG_SETSTREAMSOURCE stream{0,vb,0,sizeof(pt::Vertex)};check(a.pfnSetStreamSource(d,&stream),"line vertices");
   };
   for(const auto &c:lt::cases()) {
      r.state(D3DDDIRS_LASTPIXEL,c.inclusive);
      r.state(D3DDDIRS_ALPHABLENDENABLE,c.additive);
      bind(c.shader,c.points);const D3DPRIMITIVETYPE type=c.strip?D3DPT_LINESTRIP:D3DPT_LINELIST;
      const UINT count=UINT(c.order.empty()?c.points.size():c.order.size()),primitives=c.strip?count-1:count/2;
      D3DDDIARG_CLEAR clear{};clear.Flags=D3DCLEAR_TARGET;check(a.pfnClear(d,&clear,1,&full),"line clear");
      if(c.indices==lt::Indices::None) {
         const D3DDDIARG_DRAWPRIMITIVE draw{type,0,primitives};check(a.pfnDrawPrimitive(d,&draw,nullptr),"line draw");check(a.pfnDrawPrimitive(d,&draw,nullptr),"line warm draw");
      } else if(c.indices==lt::Indices::Borrowed32) {
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 draw{type,0,0,UINT(c.points.size()),0,primitives};
         check(a.pfnDrawIndexedPrimitive2(d,&draw,4,c.order.data(),nullptr),"line borrowed draw");
      } else {
         const bool high=c.indices==lt::Indices::Resident16High;std::vector<UINT16> indices;
         if(high)for(UINT value:c.order)indices.push_back(UINT16(65532+value));
         const UINT size=high?2:4;const HANDLE ib=r.resource(high?D3DDDIFMT_INDEX16:D3DDDIFMT_INDEX32,count*size,1,high?static_cast<const void *>(indices.data()):c.order.data(),true);
         const D3DDDIARG_SETINDICES index{ib,size};check(a.pfnSetIndices(d,&index),"line index buffer");
         D3DDDIARG_DRAWINDEXEDPRIMITIVE draw{};draw.PrimitiveType=type;draw.PrimitiveCount=primitives;draw.NumVertices=UINT(c.points.size());
         if(high){draw.BaseVertexIndex=-65532;draw.MinIndex=65532;}
         check(a.pfnDrawIndexedPrimitive(d,&draw),"line indexed draw");check(a.pfnDrawIndexedPrimitive(d,&draw),"line indexed warm draw");
      }
      r.read_grid(c.name,lt::reference(c));
   }
   r.state(D3DDDIRS_ANTIALIASEDLINEENABLE,TRUE);r.state(D3DDDIRS_ALPHABLENDENABLE,TRUE);
   r.state(D3DDDIRS_SRCBLEND,D3DBLEND_SRCALPHA);r.state(D3DDDIRS_DESTBLEND,D3DBLEND_ZERO);
   r.state(D3DDDIRS_SEPARATEALPHABLENDENABLE,TRUE);r.state(D3DDDIRS_SRCBLENDALPHA,D3DBLEND_ONE);
   r.state(D3DDDIRS_DESTBLENDALPHA,D3DBLEND_ZERO);r.state(D3DDDIRS_BLENDOPALPHA,D3DBLENDOP_ADD);
   for(bool shader:{false,true})for(bool vertical:{false,true}) {
      std::vector<pt::Point> points{{4,12.5f,.5f,1,8,{.5f,1,.25f,.5f}},{28,12.5f,.5f,1,8,{.5f,1,.25f,.5f}}};
      if(vertical)for(auto &p:points)std::swap(p.x,p.y);
      bind(shader,points);pt::Grid preceding;
      for(bool last:{false,true}) {
         const std::string name=std::string(shader?"line-vs2-":"line-tl-")+"smooth-"+(vertical?"v":"h")+"-last"+(last?"1":"0");
         r.state(D3DDDIRS_LASTPIXEL,last);
         D3DDDIARG_CLEAR clear{};clear.Flags=D3DCLEAR_TARGET;check(a.pfnClear(d,&clear,1,&full),"smooth line clear");
         const D3DDDIARG_DRAWPRIMITIVE line{D3DPT_LINELIST,0,1};
         check(a.pfnDrawPrimitive(d,&line,nullptr),"smooth line draw");check(a.pfnDrawPrimitive(d,&line,nullptr),"smooth line warm draw");
         const auto grid=r.capture_line_grid(name);unsigned mismatches=lt::smooth_mismatches(grid,vertical);
         if(last)mismatches+=grid!=preceding;else preceding=grid;
         std::printf("pixels\t%s\t32x32\tRGBA=smooth-bounds\tcompare-mask=15\tmismatches=%u\n",name.c_str(),mismatches);
         require(!mismatches,"smooth line coverage/alpha or LASTPIXEL mismatch");++r.images;
      }
   }
   r.state(D3DDDIRS_ANTIALIASEDLINEENABLE,FALSE);r.state(D3DDDIRS_ALPHABLENDENABLE,FALSE);r.state(D3DDDIRS_SEPARATEALPHABLENDENABLE,FALSE);
   r.state(D3DDDIRS_LASTPIXEL,TRUE);bind(true,{{0,32},{0,-32},{64,32}});
   D3DDDIARG_CLEAR clear{};clear.Flags=D3DCLEAR_TARGET;check(a.pfnClear(d,&clear,1,&full),"line transition clear");
   const D3DDDIARG_DRAWPRIMITIVE triangle{D3DPT_TRIANGLELIST,0,1};check(a.pfnDrawPrimitive(d,&triangle,nullptr),"line to triangle");
   r.read_grid("line-transition-triangle",lt::Grid(32*32,{255,255,255,255}));
   require(r.images-first==lt::images,"line image count");
}

static void semantic_pixels(Run &r) {
   namespace st=legacy9_semantic_test;auto &a=r.api;const HANDLE d=r.device;const UINT first=r.images;
   r.target=r.resource(D3DDDIFMT_A8R8G8B8,32,32);const D3DDDIARG_SETRENDERTARGET target{0,r.target,0};check(a.pfnSetRenderTarget(d,&target),"semantic target");
   const D3DDDIARG_SETDEPTHSTENCIL noDepth{};check(a.pfnSetDepthStencil(d,&noDepth),"semantic no depth");
   const D3DDDIARG_VIEWPORTINFO viewport{0,0,32,32};check(a.pfnSetViewport(d,&viewport),"semantic viewport");
   const RECT full{0,0,32,32},inside{4,4,28,28};check(a.pfnSetScissorRect(d,&inside),"semantic scissor");
   r.state(D3DDDIRS_SCISSORTESTENABLE,TRUE);r.state(D3DDDIRS_CULLMODE,D3DCULL_NONE);r.state(D3DDDIRS_COLORWRITEENABLE,15);
   for(auto state:{D3DDDIRS_ZENABLE,D3DDDIRS_STENCILENABLE,D3DDDIRS_ALPHABLENDENABLE,D3DDDIRS_ALPHATESTENABLE,D3DDDIRS_FOGENABLE,D3DDDIRS_SPECULARENABLE,D3DDDIRS_SRGBWRITEENABLE,D3DDDIRS_CLIPPLANEENABLE})r.state(state,0);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;check(a.pfnCreateVertexShaderDecl(d,&decl,&element),"semantic declaration");r.declarations.push_back(decl.ShaderHandle);
   check(a.pfnSetVertexShaderDecl(d,decl.ShaderHandle),"semantic bind declaration");
   const FLOAT triangle[][4]{{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1}};
   const D3DDDIARG_SETSTREAMSOURCEUM um{0,16};check(a.pfnSetStreamSourceUm(d,&um,triangle),"semantic triangle");
   const auto shader=[&](bool vertex,const std::vector<uint32_t> &code){
      if(vertex){D3DDDIARG_CREATEVERTEXSHADERFUNC c{UINT(code.size()*4)};check(a.pfnCreateVertexShaderFunc(d,&c,code.data()),"semantic VS");r.vertexShaders.push_back(c.ShaderHandle);return c.ShaderHandle;}
      D3DDDIARG_CREATEPIXELSHADER c{UINT(code.size()*4)};check(a.pfnCreatePixelShader(d,&c,code.data()),"semantic PS");r.pixelShaders.push_back(c.ShaderHandle);return c.ShaderHandle;
   };
   const auto draw=[&]{D3DDDIARG_CLEAR c{};c.Flags=D3DCLEAR_TARGET;check(a.pfnClear(d,&c,1,&full),"semantic clear");const D3DDDIARG_DRAWPRIMITIVE p{D3DPT_TRIANGLELIST,0,1};check(a.pfnDrawPrimitive(d,&p,nullptr),"semantic draw");check(a.pfnDrawPrimitive(d,&p,nullptr),"semantic warm draw");};
   for(bool reverse:{false,true})for(bool dynamic:{false,true})for(UINT mode=0;mode<3;++mode){
      check(a.pfnSetVertexShaderFunc(d,shader(true,st::vertex(reverse,dynamic))),"packed VS");check(a.pfnSetPixelShader(d,shader(false,st::pixel(mode))),"packed PS");
      draw();const std::string name="components-"+std::to_string(reverse)+"-"+std::to_string(dynamic)+"-"+std::to_string(mode);
      r.read(name,mode==1?std::array<BYTE,4>{0,0,96,0}:dynamic?std::array<BYTE,4>{64,128,191,255}:std::array<BYTE,4>{48,96,143,191},&inside);
   }
   const HANDLE plainVs=shader(true,{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff});
   const HANDLE plainPs=shader(false,{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff});
   check(a.pfnSetVertexShaderFunc(d,plainVs),"clip VS");check(a.pfnSetPixelShader(d,plainPs),"clip PS");
   check(a.pfnSetScissorRect(d,&full),"clip full scissor");const FLOAT blue[]{0,0,1,1};const D3DDDIARG_SETPIXELSHADERCONST color{0,1};check(a.pfnSetPixelShaderConst(d,&color,blue),"clip color");
   const auto grid=[&](const std::string &name,UINT left,UINT top,bool empty=false){
      draw();legacy9_point_test::Grid expected(32*32,{0,0,0,0});
      if(!empty)for(UINT y=top;y<32;++y)for(UINT x=left;x<32;++x)expected[y*32+x]={0,0,255,255};r.read_grid(name,expected);
   };
   for(UINT i=0;i<6;++i){D3DDDIARG_SETCLIPPLANE plane{i,{1,0,0,-.03125f}};check(a.pfnSetClipPlane(d,&plane),"individual clip plane");r.state(D3DDDIRS_CLIPPLANEENABLE,1u<<i);grid("clip-plane-"+std::to_string(i),17,0);}
   for(UINT i=0;i<6;++i){D3DDDIARG_SETCLIPPLANE plane{i,{0,0,0,1}};if(i==0){plane.Plane[0]=1;plane.Plane[3]=-.03125f;}if(i==5){plane.Plane[1]=-1;plane.Plane[3]=-.03125f;}check(a.pfnSetClipPlane(d,&plane),"six-plane composition");}
   r.state(D3DDDIRS_CLIPPLANEENABLE,63);grid("clip-six-quadrant",17,17);
   D3DDDIARG_SETCLIPPLANE reject{3,{0,0,0,-1}};check(a.pfnSetClipPlane(d,&reject),"rejecting clip plane");grid("clip-six-rejected",0,0,true);
   r.state(D3DDDIRS_CLIPPLANEENABLE,0);grid("clip-disabled-again",0,0);
   check(a.pfnSetScissorRect(d,&inside),"SM2 scissor");
   const HANDLE bridge=shader(false,{0xffff0300,0x0200001f,0x80000005,0x900f0000,0x02000001,0x800f0800,0x90e40000,0xffff});
   for(bool vertex:{false,true})for(UINT component=0;component<4;++component)for(bool negate:{false,true}){
      const HANDLE controlled=shader(vertex,st::sm2(vertex,component,negate));
      check(a.pfnSetVertexShaderFunc(d,vertex?controlled:plainVs),"SM2 VS");check(a.pfnSetPixelShader(d,vertex?bridge:controlled),"SM2 PS");
      for(bool flip:{false,true}){
         FLOAT values[4][4]{{1,0,1,0},{.5f,.5f,.5f,.5f},{1,0,0,1},{0,1,0,1}};if(flip)for(auto &v:values[0])v=1-v;
         if(vertex){const D3DDDIARG_SETVERTEXSHADERCONST c{0,4};check(a.pfnSetVertexShaderConst(d,&c,values[0]),"SM2 vertex constants");}
         else{const D3DDDIARG_SETPIXELSHADERCONST c{0,4};check(a.pfnSetPixelShaderConst(d,&c,values[0]),"SM2 pixel constants");}
         draw();const bool green=((!(component&1))!=flip)!=negate;
         r.read("sm2-r31-"+std::to_string(vertex)+"-"+std::to_string(component)+"-"+std::to_string(negate)+"-"+std::to_string(flip),green?std::array<BYTE,4>{0,255,0,255}:std::array<BYTE,4>{255,0,0,255},&inside);
      }
   }
   require(r.images-first==st::images,"semantic image count");
}

int wmain(int argc, wchar_t **argv) {
   if(argc==4 && !lstrcmpW(argv[3],L"caps")) {
      std::setvbuf(stdout,nullptr,_IONBF,0);Run run;run.output=argv[2];
      try {
         run.open(argv[1],true);module_hash(run.umd);
         for(const wchar_t *name:{L"libvulkan_nouveau.dll",L"tg_nvk_arm64.dll",L"tg_nvk_x64.dll"})if(HMODULE m=GetModuleHandleW(name))module_hash(m);
         D3DCAPS9 caps{};D3DDDIARG_GETCAPS q{};q.Type=D3DDDICAPS_GETD3D9CAPS;q.pData=&caps;q.DataSize=sizeof(caps);check(run.adapters.pfnGetCaps(run.driverAdapter,&q),"raw native caps");
         run.save("caps.bin",reinterpret_cast<const BYTE *>(&caps),sizeof(caps));
         std::printf("native-caps\tvs=%08lx\tps=%08lx\tdev=%08lx\tvertex=%08lx\ttexture=%lu\tstreams=%lu\tlights=%lu\tclip=%lu\tpoint=%g\n",caps.VertexShaderVersion,caps.PixelShaderVersion,caps.DevCaps,caps.VertexProcessingCaps,caps.MaxTextureWidth,caps.MaxStreams,caps.MaxActiveLights,caps.MaxUserClipPlanes,double(caps.MaxPointSize));
         UINT count=0;q.Type=D3DDDICAPS_GETFORMATCOUNT;q.pData=&count;q.DataSize=sizeof(count);check(run.adapters.pfnGetCaps(run.driverAdapter,&q),"raw native format count");require(count && count<256,"format count bound");
         std::vector<FORMATOP> formats(count);q.Type=D3DDDICAPS_GETFORMATDATA;q.pData=formats.data();q.DataSize=count*sizeof(FORMATOP);check(run.adapters.pfnGetCaps(run.driverAdapter,&q),"raw native formats");run.save("formats.bin",reinterpret_cast<const BYTE *>(formats.data()),q.DataSize);
         run.close();require(!run.cleanupErrors && !run.contexts && !run.queues,"caps query cleanup and no UMD graphics device");std::printf("PASS\tnative caps only\tformats=%u\tno UMD device or GPU submissions\n",count);return 0;
      }catch(const std::exception &e){std::fprintf(stderr,"FAIL: %s\n",e.what());return 1;}
   }
   if (argc < 3 || argc > 4 || (argc == 4 && lstrcmpW(argv[3],L"samplers") && lstrcmpW(argv[3],L"streams") && lstrcmpW(argv[3],L"instancing") && lstrcmpW(argv[3],L"depth") && lstrcmpW(argv[3],L"bias") && lstrcmpW(argv[3],L"mrt") && lstrcmpW(argv[3],L"rttex") && lstrcmpW(argv[3],L"resources") && lstrcmpW(argv[3],L"msaa-queries") && lstrcmpW(argv[3],L"render-flow") && lstrcmpW(argv[3],L"fixed-fragment") && lstrcmpW(argv[3],L"lines-semantics"))) {
      std::fprintf(stderr,"usage: legacy9-pixels.exe ABSOLUTE_UMD_DLL EXISTING_NEW_OUTPUT_DIRECTORY [samplers|streams|instancing|depth|bias|mrt|rttex|resources|msaa-queries|render-flow|fixed-fragment|lines-semantics]\n");return 2;
   }
   const bool samplers=argc==4 && !lstrcmpW(argv[3],L"samplers");
   const bool streams=argc==4 && !lstrcmpW(argv[3],L"streams");
   const bool instancing=argc==4 && !lstrcmpW(argv[3],L"instancing");
   std::setvbuf(stdout,nullptr,_IONBF,0); SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX);
   const bool depth=argc==4 && !lstrcmpW(argv[3],L"depth");
   const bool bias=argc==4 && !lstrcmpW(argv[3],L"bias");
   const bool resources=argc==4 && !lstrcmpW(argv[3],L"resources");
   const bool rttex=argc==4 && !lstrcmpW(argv[3],L"rttex");
   const bool mrt=argc==4 && !lstrcmpW(argv[3],L"mrt");
   const bool msaaQueries=argc==4 && !lstrcmpW(argv[3],L"msaa-queries");
   const bool renderFlow=argc==4 && !lstrcmpW(argv[3],L"render-flow");
   const bool fixedFragment=argc==4 && !lstrcmpW(argv[3],L"fixed-fragment");
   const bool linesSemantics=argc==4 && !lstrcmpW(argv[3],L"lines-semantics");
   Run run; run.output=argv[2];
   try {
      run.open(argv[1]); module_hash(run.umd);
      for (const wchar_t *name : {L"libvulkan_nouveau.dll",L"tg_nvk_arm64.dll",L"tg_nvk_x64.dll"})
         if (HMODULE module=GetModuleHandleW(name)) module_hash(module);
      if (fixedFragment) {msaa_query_pixels(run);flow_pixels(run);fixed_fragment_pixels(run);point_pixels(run);line_pixels(run);semantic_pixels(run);}
      else if (linesSemantics) {line_pixels(run);semantic_pixels(run);}
      else if (renderFlow) {msaa_query_pixels(run);flow_pixels(run);}
      else if (msaaQueries) msaa_query_pixels(run);
      else if (resources) {render_texture_pixels(run);resource_format_pixels(run);mrt_pixels(run);}
      else if (rttex) {render_texture_pixels(run);mrt_pixels(run);}
      else if (mrt) {mrt_pixels(run);depth_pixels(run);}
      else if (bias) {bias_pixels(run);depth_pixels(run);}
      else if (samplers) sampler_pixels(run); else {
         pixels(run);if(streams || instancing || depth) stream_pixels(run);if(instancing || depth) instance_pixels(run);if(depth) depth_pixels(run);
      }
      require(run.images==(fixedFragment?142u+legacy9_fixed_test::images+legacy9_point_test::images+legacy9_line_test::images+legacy9_semantic_test::images:linesSemantics?legacy9_line_test::images+legacy9_semantic_test::images:renderFlow?142u:msaaQueries?40u:resources?552u:rttex?299u:mrt?237u:bias?178u:samplers?126u:depth?220u:instancing?94u:streams?77u:48u),"complete image matrix");
      run.close();
      require(run.contexts && run.contexts==run.contextsClosed && run.queues && run.queues==run.queuesClosed &&
         run.fences==2 && run.fencesClosed==2 && !run.cleanupErrors,"KMT/DDI cleanup");
      std::printf("PASS\tnative legacy9 pixels\tcontexts=%u/%u\tqueues=%u/%u\tfences=%u/%u\timages=%u\tsuite=%s\n",
         run.contexts,run.contextsClosed,run.queues,run.queuesClosed,run.fences,run.fencesClosed,run.images,fixedFragment?"fixed-fragment":linesSemantics?"lines-semantics":renderFlow?"render-flow":msaaQueries?"msaa-queries":resources?"resources":rttex?"rttex":mrt?"mrt":bias?"bias":samplers?"samplers":depth?"depth":instancing?"instancing":streams?"streams":"vertices");
      return 0;
   } catch (const std::exception &error) { std::fprintf(stderr,"FAIL: %s\n",error.what()); return 1; }
}
