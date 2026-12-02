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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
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
   std::vector<HANDLE> resources, declarations, vertexShaders, pixelShaders;
   HANDLE target = nullptr;
   bool locked = false;
   unsigned contexts = 0, contextsClosed = 0, queues = 0, queuesClosed = 0, cleanupErrors = 0;
   unsigned fences = 0, fencesClosed = 0;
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
   void open(const wchar_t *dll) {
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
   void read(const std::string &name, const std::array<BYTE,4> &expected) {
      D3DDDIARG_LOCK lock{}; lock.hResource = target; lock.Flags.ReadOnly = 1;
      check(api.pfnLock(device, &lock), "readback lock"); locked = true;
      require(lock.pSurfData && lock.Pitch >= 32 * 4, "readback layout");
      std::array<BYTE,32 * 32 * 4> image{}; unsigned mismatches = 0;
      const unsigned bgra[]{2,1,0,3};
      for (UINT y = 0; y < 32; ++y) {
         const auto *row = static_cast<const BYTE *>(lock.pSurfData) + y * size_t(lock.Pitch);
         std::memcpy(image.data() + y * 128, row, 128);
         for (UINT x = 0; x < 32; ++x) for (UINT c = 0; c < 4; ++c)
            mismatches += std::abs(int(row[4*x+c]) - int(expected[bgra[c]])) > 1;
      }
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource = target;
      check(api.pfnUnlock(device, &unlock), "readback unlock"); locked = false;
      const std::wstring file = output + L"\\" + std::wstring(name.begin(), name.end()) + L".bgra";
      HANDLE f = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      require(f != INVALID_HANDLE_VALUE, "new pixel artifact"); DWORD written = 0;
      const BOOL saved = WriteFile(f, image.data(), DWORD(image.size()), &written, nullptr); CloseHandle(f);
      require(saved && written == image.size(), "save pixel artifact");
      std::printf("pixels\t%s\t32x32\tRGBA=%u,%u,%u,%u\tmismatches=%u\n", name.c_str(),
         expected[0],expected[1],expected[2],expected[3],mismatches);
      require(!mismatches, "GPU pixel mismatch");
   }
   void closed(HRESULT hr) { if (FAILED(hr)) { ++cleanupErrors; std::fprintf(stderr,"cleanup: %08lx\n",(unsigned long)hr); } }
   void close() {
      if (device) {
         if (locked) { D3DDDIARG_UNLOCK a{}; a.hResource = target; closed(api.pfnUnlock(device, &a)); locked = false; }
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

int wmain(int argc, wchar_t **argv) {
   if (argc != 3) { std::fprintf(stderr,"usage: legacy9-pixels.exe ABSOLUTE_UMD_DLL EXISTING_NEW_OUTPUT_DIRECTORY\n"); return 2; }
   std::setvbuf(stdout,nullptr,_IONBF,0); SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX);
   Run run; run.output=argv[2];
   try {
      run.open(argv[1]); module_hash(run.umd);
      for (const wchar_t *name : {L"libvulkan_nouveau.dll",L"tg_nvk_arm64.dll",L"tg_nvk_x64.dll"})
         if (HMODULE module=GetModuleHandleW(name)) module_hash(module);
      pixels(run);
      run.close();
      require(run.contexts && run.contexts==run.contextsClosed && run.queues && run.queues==run.queuesClosed &&
         run.fences==2 && run.fencesClosed==2 && !run.cleanupErrors,"KMT/DDI cleanup");
      std::printf("PASS\tnative legacy9 pixels\tcontexts=%u/%u\tqueues=%u/%u\tfences=%u/%u\n",
         run.contexts,run.contextsClosed,run.queues,run.queuesClosed,run.fences,run.fencesClosed);
      return 0;
   } catch (const std::exception &error) { std::fprintf(stderr,"FAIL: %s\n",error.what()); return 1; }
}
