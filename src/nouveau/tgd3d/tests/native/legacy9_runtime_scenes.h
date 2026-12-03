/* SPDX-License-Identifier: MIT
 * Included by system_d3d9_identity.cpp for the ordinary-runtime client.
 * Rendering uses only public IDirect3D9/9Ex methods, never private DDIs.
 */
#pragma once
#include <ddraw.h>
#include <tlhelp32.h>
#include <wincrypt.h>
#include <minidumpapiset.h>
#include <array>
#include <vector>
#include <stdexcept>
#include <cwctype>
#include <climits>
#include <cstdlib>

namespace legacy9_runtime {
static void require(bool ok,const char *what) {
   if(!ok){row("failure\t%s",what);throw std::runtime_error(what);}
}
static void check(HRESULT hr,const char *what) {
   if(FAILED(hr)){row("failure\t%s\t%08lx",what,(ULONG)hr);throw std::runtime_error(what);}
}
template<typename T> struct Com {
   T *p=nullptr;
   Com()=default;Com(const Com&)=delete;Com& operator=(const Com&)=delete;
   ~Com(){reset();}
   ULONG reset(){if(!p)return 0;auto *old=p;p=nullptr;return old->Release();}
   T **put(){reset();return &p;}
   T *operator->()const{return p;}
};
struct Handle {
   HANDLE h=INVALID_HANDLE_VALUE;
   explicit Handle(HANDLE value):h(value){}
   Handle(const Handle&)=delete;
   ~Handle(){if(h!=INVALID_HANDLE_VALUE && h)CloseHandle(h);}
};
// Keep the actual exception context when system CreateDevice fails before it
// returns. The already-created worker uses inbox DbgHelp; normal runs only wake
// it for shutdown. No registry/WER policy, debugger attachment or full heap dump.
struct ExceptionCapture {
   inline static ExceptionCapture *active=nullptr;
   Handle event{nullptr},worker{nullptr};HMODULE library=nullptr;
   decltype(&MiniDumpWriteDump) writeDump=nullptr;
   LPTOP_LEVEL_EXCEPTION_FILTER previous=nullptr;
   EXCEPTION_POINTERS *exception=nullptr;DWORD thread=0;LONG claimed=0;
   std::wstring contextPath,recordPath,dumpPath,pendingPath;
   HANDLE file=INVALID_HANDLE_VALUE;ULONGLONG started=0;
   static void save(const wchar_t *path,const void *data,DWORD bytes) {
      HANDLE h=CreateFileW(path,GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
      if(h==INVALID_HANDLE_VALUE)return;DWORD written=0;WriteFile(h,data,bytes,&written,nullptr);FlushFileBuffers(h);CloseHandle(h);
   }
   static BOOL CALLBACK callback(void *value,const PMINIDUMP_CALLBACK_INPUT in,MINIDUMP_CALLBACK_OUTPUT *out) {
      auto *self=static_cast<ExceptionCapture *>(value);
      switch(in->CallbackType) {
      case CancelCallback:out->CheckCancel=TRUE;out->Cancel=GetTickCount64()-self->started>=20000;break;
      case IoStartCallback:out->Status=S_FALSE;break;
      case IoWriteAllCallback: {
         constexpr ULONGLONG limit=32ull*1024*1024;
         if(in->Io.Offset>limit || in->Io.BufferBytes>limit-in->Io.Offset){out->Status=HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);return FALSE;}
         LARGE_INTEGER offset{};offset.QuadPart=in->Io.Offset;DWORD written=0;
         if(!SetFilePointerEx(self->file,offset,nullptr,FILE_BEGIN) || !WriteFile(self->file,in->Io.Buffer,in->Io.BufferBytes,&written,nullptr))out->Status=HRESULT_FROM_WIN32(GetLastError());
         else out->Status=written==in->Io.BufferBytes?S_OK:E_FAIL;
         return SUCCEEDED(out->Status);
      }
      case IoFinishCallback:out->Status=S_OK;break;
      default:break;
      }
      return TRUE;
   }
   static DWORD WINAPI collect(void *value) {
      auto *self=static_cast<ExceptionCapture *>(value);
      if(WaitForSingleObject(self->event.h,INFINITE)!=WAIT_OBJECT_0 || !self->exception)return 0;
      self->file=CreateFileW(self->pendingPath.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
      if(self->file==INVALID_HANDLE_VALUE){row("exception-dump\tcreate-error=%lu",GetLastError());return 1;}
      self->started=GetTickCount64();MINIDUMP_EXCEPTION_INFORMATION info{self->thread,self->exception,FALSE};
      MINIDUMP_CALLBACK_INFORMATION cb{callback,self};
      const BOOL ok=self->writeDump(GetCurrentProcess(),GetCurrentProcessId(),self->file,
         MINIDUMP_TYPE(MiniDumpNormal|MiniDumpWithThreadInfo|MiniDumpWithUnloadedModules),&info,nullptr,&cb);
      const DWORD error=ok?ERROR_SUCCESS:GetLastError();FlushFileBuffers(self->file);CloseHandle(self->file);self->file=INVALID_HANDLE_VALUE;
      const BOOL saved=ok && MoveFileW(self->pendingPath.c_str(),self->dumpPath.c_str());
      row("exception-dump\tcomplete=%u\terror=%lu\telapsed-ms=%llu",unsigned(saved),saved?0:error?error:GetLastError(),GetTickCount64()-self->started);
      return saved?0:1;
   }
   static LONG WINAPI caught(EXCEPTION_POINTERS *info) {
      auto *self=active;if(!self || InterlockedCompareExchange(&self->claimed,1,0))return EXCEPTION_CONTINUE_SEARCH;
      self->exception=info;self->thread=GetCurrentThreadId();
      save(self->contextPath.c_str(),info->ContextRecord,sizeof(*info->ContextRecord));
      save(self->recordPath.c_str(),info->ExceptionRecord,sizeof(*info->ExceptionRecord));
      row("exception\tcode=%08lx\taddress=%p\tthread=%lu",info->ExceptionRecord->ExceptionCode,info->ExceptionRecord->ExceptionAddress,self->thread);
      SetEvent(self->event.h);const DWORD wait=WaitForSingleObject(self->worker.h,25000);
      row("exception-worker\twait=%lu",wait);return EXCEPTION_EXECUTE_HANDLER;
   }
   bool begin(const std::wstring &directory) {
      contextPath=directory+L"\\exception-context.bin";recordPath=directory+L"\\exception-record.bin";
      dumpPath=directory+L"\\exception.dmp";pendingPath=dumpPath+L".pending";
      library=LoadLibraryExW(L"dbghelp.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
      if(!library)return false;
      writeDump=reinterpret_cast<decltype(writeDump)>(reinterpret_cast<void *>(GetProcAddress(library,"MiniDumpWriteDump")));
      event.h=CreateEventW(nullptr,TRUE,FALSE,nullptr);if(!writeDump || !event.h)return false;
      worker.h=CreateThread(nullptr,0,collect,this,0,nullptr);if(!worker.h)return false;
      active=this;previous=SetUnhandledExceptionFilter(caught);return true;
   }
   ~ExceptionCapture(){
      if(active==this){SetUnhandledExceptionFilter(previous);active=nullptr;}
      if(worker.h){SetEvent(event.h);WaitForSingleObject(worker.h,INFINITE);}
      if(library)FreeLibrary(library);
   }
};
static std::string hash_file(const wchar_t *path,std::wstring &final) {
   struct Hash {
      HCRYPTPROV provider=0;HCRYPTHASH hash=0;
      ~Hash(){if(hash)CryptDestroyHash(hash);if(provider)CryptReleaseContext(provider,0);}
   } h;
   require(CryptAcquireContextW(&h.provider,nullptr,nullptr,PROV_RSA_AES,CRYPT_VERIFYCONTEXT),"SHA256 provider");
   require(CryptCreateHash(h.provider,CALG_SHA_256,0,0,&h.hash),"SHA256 object");
   Handle file(CreateFileW(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr));
   require(file.h!=INVALID_HANDLE_VALUE,"loaded module file");
   wchar_t name[32768]{};const DWORD length=GetFinalPathNameByHandleW(file.h,name,32768,VOLUME_NAME_DOS|FILE_NAME_NORMALIZED);
   require(length && length<32768,"loaded module final path");final.assign(name,length);
   std::array<BYTE,65536> buffer{};DWORD bytes=0;
   for(;;){require(ReadFile(file.h,buffer.data(),DWORD(buffer.size()),&bytes,nullptr),"module read");if(!bytes)break;require(CryptHashData(h.hash,buffer.data(),bytes,0),"module hash update");}
   std::array<BYTE,32> hash{};bytes=DWORD(hash.size());require(CryptGetHashParam(h.hash,HP_HASHVAL,hash.data(),&bytes,0) && bytes==32,"module SHA256 result");
   const char hex[]="0123456789abcdef";std::string result;for(BYTE b:hash){result+=hex[b>>4];result+=hex[b&15];}return result;
}
static void loaded_modules(const char *phase,HMODULE runtime,const std::string &umd,const std::string &nvk) {
   Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE|TH32CS_SNAPMODULE32,GetCurrentProcessId()));
   require(snapshot.h!=INVALID_HANDLE_VALUE,"module snapshot");MODULEENTRY32W entry{};entry.dwSize=sizeof(entry);
   require(Module32FirstW(snapshot.h,&entry),"module enumeration");bool foundRuntime=false,foundUmd=false,foundNvk=false;
   do {
      std::wstring name=entry.szModule;for(auto &c:name)c=wchar_t(std::towlower(c));
      const bool isUmd=name.rfind(L"tegragpud3dvk",0)==0 || name.rfind(L"tg_d3d",0)==0;
      const bool isNvk=name.rfind(L"tg_nvk",0)==0 || name==L"libvulkan_nouveau.dll";
      const bool graphics=isUmd || isNvk || name==L"d3d9.dll" || name==L"d3d9on12.dll" || name==L"d3d12.dll" ||
         name==L"d3d12core.dll" || name==L"d3d10warp.dll" || name==L"dxgi.dll" || name==L"vulkan-1.dll";
      if(!graphics)continue;
      std::wstring final;const auto hash=hash_file(entry.szExePath,final);
      require(row("module-sha256\t%s\t%s\t%s\t%s",phase,utf8(entry.szModule).c_str(),utf8(final.c_str()).c_str(),hash.c_str()),"module journal");
      foundRuntime|=entry.hModule==runtime;foundUmd|=isUmd && hash==umd;foundNvk|=isNvk && hash==nvk;
   }while(Module32NextW(snapshot.h,&entry));
   require(GetLastError()==ERROR_NO_MORE_FILES,"complete module enumeration");
   require(foundRuntime && foundUmd && foundNvk,"system runtime and expected native UMD/NVK actually loaded");
}
struct Window {
   HWND hwnd=nullptr;
   Window(){
      WNDCLASSW type{};type.lpfnWndProc=DefWindowProcW;type.hInstance=GetModuleHandleW(nullptr);type.lpszClassName=L"Tgd3dNative9Acceptance";
      require(RegisterClassW(&type)!=0,"runtime window class");
      hwnd=CreateWindowExW(0,type.lpszClassName,L"Native D3D9 acceptance",WS_OVERLAPPEDWINDOW,32,32,96,96,nullptr,nullptr,type.hInstance,nullptr);
      require(hwnd!=nullptr,"runtime window");size(32,32);ShowWindow(hwnd,SW_SHOW);UpdateWindow(hwnd);pump();
   }
   ~Window(){if(hwnd)DestroyWindow(hwnd);UnregisterClassW(L"Tgd3dNative9Acceptance",GetModuleHandleW(nullptr));}
   void pump(){MSG message{};while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){TranslateMessage(&message);DispatchMessageW(&message);}require(IsWindow(hwnd),"runtime window remains open");}
   void size(UINT width,UINT height){RECT rect{0,0,LONG(width),LONG(height)};require(AdjustWindowRect(&rect,WS_OVERLAPPEDWINDOW,FALSE),"window rectangle");require(SetWindowPos(hwnd,nullptr,0,0,rect.right-rect.left,rect.bottom-rect.top,SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE),"window size");}
};
static D3DMATRIX identity(){D3DMATRIX m{};m._11=m._22=m._33=m._44=1;return m;}
struct Vertex {float x,y,z,nx,ny,nz;DWORD color;float u,v;};
static constexpr DWORD fvf=D3DFVF_XYZ|D3DFVF_NORMAL|D3DFVF_DIFFUSE|D3DFVF_TEX1;
struct Scene {
   Com<IDirect3DDevice9> device;IDirect3DDevice9Ex *ex=nullptr;
   Com<IDirect3DVertexShader9> vertexShader;
   Com<IDirect3DPixelShader9> colorShader,textureShader;
   Com<IDirect3DVertexDeclaration9> declaration;
   Com<IDirect3DTexture9> texture;
   Com<IDirect3DStateBlock9> block;
   Window &window;std::wstring directory;const char *api;UINT width=32,height=32,images=0;
   Scene(Window &win,const wchar_t *out,bool extended):window(win),directory(out),api(extended?"ex":"classic"){}
   D3DPRESENT_PARAMETERS parameters(){D3DPRESENT_PARAMETERS p{};p.BackBufferWidth=width;p.BackBufferHeight=height;p.BackBufferFormat=D3DFMT_X8R8G8B8;p.BackBufferCount=1;p.SwapEffect=D3DSWAPEFFECT_DISCARD;p.hDeviceWindow=window.hwnd;p.Windowed=TRUE;p.PresentationInterval=D3DPRESENT_INTERVAL_IMMEDIATE;return p;}
   void viewport(){const D3DVIEWPORT9 v{0,0,width,height,0,1};check(device->SetViewport(&v),"SetViewport");}
   void state(D3DRENDERSTATETYPE key,DWORD value){check(device->SetRenderState(key,value),"SetRenderState");}
   void stage(D3DTEXTURESTAGESTATETYPE key,DWORD value){check(device->SetTextureStageState(0,key,value),"SetTextureStageState");}
   void defaults(){
      viewport();state(D3DRS_ZENABLE,FALSE);state(D3DRS_ZWRITEENABLE,FALSE);state(D3DRS_STENCILENABLE,FALSE);
      state(D3DRS_CULLMODE,D3DCULL_NONE);state(D3DRS_ALPHABLENDENABLE,FALSE);state(D3DRS_ALPHATESTENABLE,FALSE);
      state(D3DRS_FOGENABLE,FALSE);state(D3DRS_SPECULARENABLE,FALSE);state(D3DRS_SRGBWRITEENABLE,FALSE);
      state(D3DRS_COLORWRITEENABLE,15);state(D3DRS_CLIPPLANEENABLE,0);
   }
   void fixed(){
      defaults();check(device->SetVertexShader(nullptr),"fixed VS");check(device->SetPixelShader(nullptr),"fixed PS");check(device->SetFVF(fvf),"fixed FVF");
      const auto m=identity();check(device->SetTransform(D3DTS_WORLD,&m),"world identity");check(device->SetTransform(D3DTS_VIEW,&m),"view identity");check(device->SetTransform(D3DTS_PROJECTION,&m),"projection identity");check(device->SetTransform(D3DTS_TEXTURE0,&m),"texture identity");
      state(D3DRS_LIGHTING,FALSE);state(D3DRS_NORMALIZENORMALS,FALSE);check(device->SetTexture(0,nullptr),"fixed no texture");
      stage(D3DTSS_COLOROP,D3DTOP_SELECTARG1);stage(D3DTSS_COLORARG1,D3DTA_DIFFUSE);stage(D3DTSS_ALPHAOP,D3DTOP_SELECTARG1);stage(D3DTSS_ALPHAARG1,D3DTA_DIFFUSE);
      stage(D3DTSS_TEXCOORDINDEX,0);stage(D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_DISABLE);
      check(device->SetTextureStageState(1,D3DTSS_COLOROP,D3DTOP_DISABLE),"disable texture tail");
   }
   template<typename Draw> void paint(const char *name,Draw draw){
      require(row("enter\t%s\t%s",api,name),"scene journal");window.pump();check(device->Clear(0,nullptr,D3DCLEAR_TARGET,0,1,0),"Clear");check(device->BeginScene(),"BeginScene");
      try{draw();}catch(...){device->EndScene();throw;}check(device->EndScene(),"EndScene");
   }
   void fixed_triangle(DWORD color){const Vertex v[]{{-1,-1,.5f,0,0,1,color,.25f,.75f},{-1,3,.5f,0,0,1,color,.25f,.75f},{3,-1,.5f,0,0,1,color,.25f,.75f}};check(device->DrawPrimitiveUP(D3DPT_TRIANGLELIST,1,v,sizeof(Vertex)),"fixed DrawPrimitiveUP");}
   void shader_triangle(){const float v[][4]{{-1,-1,.5f,1},{-1,3,.5f,1},{3,-1,.5f,1}};check(device->DrawPrimitiveUP(D3DPT_TRIANGLELIST,1,v,sizeof(v[0])),"shader DrawPrimitiveUP");}
   void save(const std::string &name,const std::vector<BYTE> &data){
      const std::wstring file=directory+L"\\"+std::wstring(name.begin(),name.end());Handle h(CreateFileW(file.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
      require(h.h!=INVALID_HANDLE_VALUE,"new image artifact");DWORD done=0;require(WriteFile(h.h,data.data(),DWORD(data.size()),&done,nullptr) && done==data.size(),"image artifact write");
   }
   void read(const char *name,DWORD color,UINT left=0){
      Com<IDirect3DSurface9> back,copy;check(device->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,back.put()),"GetBackBuffer");D3DSURFACE_DESC d{};check(back->GetDesc(&d),"backbuffer description");
      require(d.Width==width && d.Height==height && d.Format==D3DFMT_X8R8G8B8 && d.MultiSampleType==D3DMULTISAMPLE_NONE,"backbuffer identity");
      check(device->CreateOffscreenPlainSurface(width,height,d.Format,D3DPOOL_SYSTEMMEM,copy.put(),nullptr),"readback surface");check(device->GetRenderTargetData(back.p,copy.p),"GetRenderTargetData");
      std::vector<BYTE> actual(size_t(width)*height*4),expected(actual.size());D3DLOCKED_RECT lock{};check(copy->LockRect(&lock,nullptr,D3DLOCK_READONLY),"readback LockRect");
      require(lock.pBits && lock.Pitch>=INT(width*4),"readback pitch");UINT mismatches=0;
      for(UINT y=0;y<height;++y){const auto *rowBytes=static_cast<const BYTE *>(lock.pBits)+size_t(y)*lock.Pitch;std::memcpy(actual.data()+size_t(y)*width*4,rowBytes,width*4);
         for(UINT x=0;x<width;++x){const DWORD wanted=x<left?0:color;for(UINT c=0;c<4;++c){const BYTE v=c==3?255:BYTE(wanted>>(c*8));expected[(size_t(y)*width+x)*4+c]=v;if(c<3)mismatches+=std::abs(int(rowBytes[x*4+c])-int(v))>1;}}}
      check(copy->UnlockRect(),"readback UnlockRect");const std::string prefix=std::string(api)+"-"+name;save(prefix+".bgra",actual);save(prefix+".expected.bgra",expected);
      require(row("pixels\t%s\t%ux%u\tcompare-mask=7\tmismatches=%u",prefix.c_str(),width,height,mismatches),"pixel journal");require(!mismatches,"ordinary-runtime pixel mismatch");++images;
      require(row("enter\t%s\tPresent",api),"present journal");const HRESULT hr=ex?ex->PresentEx(nullptr,nullptr,nullptr,nullptr,0):device->Present(nullptr,nullptr,nullptr,nullptr);
      require(row("present\t%s\t%08lx",api,(ULONG)hr),"present result journal");check(hr,"Present");require(hr==D3D_OK,"visible successful Present");window.pump();
   }
   void xrgb_blt(IDirect3D9 *d3d){
      const HRESULT conversion = d3d->CheckDeviceFormatConversion(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                                                   D3DFMT_X8R8G8B8, D3DFMT_A8R8G8B8);
      require(row("xrgb-conversion\t%s\t%08lx",api,(ULONG)conversion),"format conversion journal");
      if (conversion == D3DERR_NOTAVAILABLE) {
         require(row("xrgb-blt\t%s\txrgb_blt=runtime-gated",api),"runtime-gated journal");
         return;
      }
      require(conversion == S_OK,"XRGB to ARGB conversion capability");
      constexpr UINT w = 16, h = 8;
      constexpr DWORD untouched = 0x394c2715;
      const auto rgb = [](UINT x, UINT y) {
         return ((0x90u + 2*y + x) << 16) | ((0x50u + y) << 8) | (0x11u + x);
      };
      Com<IDirect3DSurface9> src, dst, readback;
      Com<IDirect3DTexture9> target;
      HANDLE shared = nullptr;
      check(device->CreateRenderTarget(w,h,D3DFMT_X8R8G8B8,D3DMULTISAMPLE_NONE,0,TRUE,src.put(),nullptr),
            "create lockable XRGB render target");
      check(device->CreateTexture(w,h,1,D3DUSAGE_RENDERTARGET,D3DFMT_A8R8G8B8,D3DPOOL_DEFAULT,
                                  target.put(),ex ? &shared : nullptr),"create ARGB target texture");
      require(!ex || shared,"shared Ex target handle");
      check(target->GetSurfaceLevel(0,dst.put()),"ARGB target level");
      check(device->CreateOffscreenPlainSurface(w,h,D3DFMT_A8R8G8B8,D3DPOOL_SYSTEMMEM,readback.put(),nullptr),
            "create ARGB readback");
      D3DLOCKED_RECT lock{};
      check(src->LockRect(&lock,nullptr,0),"lock XRGB for writing");
      require(lock.pBits && lock.Pitch >= INT(4*w),"XRGB write pitch");
      for (UINT y=0; y<h; ++y) for (UINT x=0; x<w; ++x) {
         const DWORD pixel = rgb(x,y) | (((x^y)&1) ? 0x7f000000u : 0u);
         std::memcpy(static_cast<BYTE *>(lock.pBits) + size_t(y)*lock.Pitch + 4*x,&pixel,4);
      }
      check(src->UnlockRect(),"unlock XRGB");
      const RECT a{2,1,10,5}, b{5,3,13,7};
      for (bool partial : {false,true}) {
         check(device->ColorFill(dst.p,nullptr,untouched),"initialize ARGB target");
         const HRESULT hr = device->StretchRect(src.p,partial ? &a : nullptr,dst.p,partial ? &b : nullptr,D3DTEXF_NONE);
         check(hr,"XRGB to ARGB StretchRect");
         require(hr == D3D_OK,"XRGB blit completed");
         check(device->GetRenderTargetData(dst.p,readback.p),"ARGB target readback");
         check(readback->LockRect(&lock,nullptr,D3DLOCK_READONLY),"lock ARGB readback");
         require(lock.pBits && lock.Pitch >= INT(4*w),"ARGB readback pitch");
         std::vector<BYTE> actual(4*w*h), expected(actual.size());
         for (LONG y=0; y<LONG(h); ++y) {
            std::memcpy(actual.data()+4*w*y,static_cast<const BYTE *>(lock.pBits)+size_t(y)*lock.Pitch,4*w);
            for (LONG x=0; x<LONG(w); ++x) {
               DWORD pixel = untouched;
               if (!partial) pixel = 0xff000000u | rgb(x,y);
               else if (x>=b.left && x<b.right && y>=b.top && y<b.bottom)
                  pixel = 0xff000000u | rgb(a.left+x-b.left,a.top+y-b.top);
               std::memcpy(expected.data()+4*(w*y+x),&pixel,4);
            }
         }
         check(readback->UnlockRect(),"unlock ARGB readback");
         const std::string name = std::string(api) + (partial ? "-xrgb-rect" : "-xrgb-full");
         save(name+".actual.bin",actual);
         save(name+".expected.bin",expected);
         require(row("xrgb-blt\t%s\tStretchRect=%08lx\tBGRA-exact=%u",name.c_str(),(ULONG)hr,
                     UINT(actual==expected)),"XRGB blit journal");
         require(actual==expected,"XRGB blit BGRA bytes");
      }
   }
   void make_texture(){
      check(device->CreateTexture(2,2,1,D3DUSAGE_DYNAMIC,D3DFMT_A8R8G8B8,D3DPOOL_DEFAULT,texture.put(),nullptr),"CreateTexture");
      D3DLOCKED_RECT lock{};check(texture->LockRect(0,&lock,nullptr,D3DLOCK_DISCARD),"texture LockRect");const DWORD pixels[]{0xffff0000,0xff00ff00,0xff0000ff,0xffffff00};
      require(lock.pBits && lock.Pitch>=8,"texture upload layout");
      for(UINT y=0;y<2;++y)std::memcpy(static_cast<BYTE *>(lock.pBits)+size_t(y)*lock.Pitch,pixels+2*y,8);check(texture->UnlockRect(0),"texture UnlockRect");
      check(device->SetSamplerState(0,D3DSAMP_MINFILTER,D3DTEXF_POINT),"MINFILTER");check(device->SetSamplerState(0,D3DSAMP_MAGFILTER,D3DTEXF_POINT),"MAGFILTER");check(device->SetSamplerState(0,D3DSAMP_MIPFILTER,D3DTEXF_NONE),"MIPFILTER");
      check(device->SetSamplerState(0,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP),"ADDRESSU");check(device->SetSamplerState(0,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP),"ADDRESSV");
   }
   void programs(){
      const DWORD vs[]{0xfffe0300,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000000,0xe00f0000,0x02000001,0xe00f0000,0x90e40000,0xffff};
      const DWORD ps[]{0xffff0300,0x02000001,0x800f0800,0xa0e40000,0xffff};
      const DWORD tex[]{0xffff0300,0x0200001f,0x90000000,0xa00f0800,0x03000042,0x800f0000,0xa0e40001,0xa0e40800,0x02000001,0x800f0800,0x80e40000,0xffff};
      check(device->CreateVertexShader(vs,vertexShader.put()),"CreateVertexShader3");check(device->CreatePixelShader(ps,colorShader.put()),"CreatePixelShader3");check(device->CreatePixelShader(tex,textureShader.put()),"CreateTextureShader3");
      const D3DVERTEXELEMENT9 elements[]{{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},D3DDECL_END()};
      check(device->CreateVertexDeclaration(elements,declaration.put()),"CreateVertexDeclaration");
      check(device->SetVertexDeclaration(declaration.p),"SetVertexDeclaration");check(device->SetVertexShader(vertexShader.p),"SetVertexShader3");check(device->SetPixelShader(colorShader.p),"SetPixelShader3");check(device->SetTexture(0,nullptr),"shader no texture");
      const float blue[]{0,0,1,1};check(device->SetPixelShaderConstantF(0,blue,1),"shader blue constant");
   }
   void run(){
      D3DCAPS9 caps{};check(device->GetDeviceCaps(&caps),"GetDeviceCaps");require(caps.VertexShaderVersion>=D3DVS_VERSION(3,0) && caps.PixelShaderVersion>=D3DPS_VERSION(3,0) &&
         (caps.DevCaps&D3DDEVCAPS_HWTRANSFORMANDLIGHT) && caps.MaxStreams>=16 && caps.MaxTextureBlendStages>=8 && caps.MaxUserClipPlanes>=6,"native SM3 hardware caps");
      require(row("caps\t%s\tvs=%08lx\tps=%08lx\tdev=%08lx\tstreams=%u\tstages=%lu\tclip=%lu",api,caps.VertexShaderVersion,caps.PixelShaderVersion,caps.DevCaps,caps.MaxStreams,caps.MaxTextureBlendStages,caps.MaxUserClipPlanes),"caps journal");
      require(!(caps.Caps & DDCAPS_BLT), "device GetDeviceCaps filters the driver BLT bit");
      fixed();DWORD passes=0;check(device->ValidateDevice(&passes),"ValidateDevice fixed");require(passes==1,"one fixed-function hardware pass");
      require(row("validation\t%s\tfixed\tpasses=%lu",api,passes),"fixed validation journal");
      paint("fixed-red",[&]{fixed_triangle(0xffff0000);});read("fixed-red",0xffff0000);
      auto world=identity();world._41=.5f;check(device->SetTransform(D3DTS_WORLD,&world),"translated world");paint("world-shift",[&]{fixed_triangle(0xffff0000);});read("world-shift",0xffff0000,width/4);
      fixed();D3DMATERIAL9 material{};material.Diffuse={0,1,0,1};check(device->SetMaterial(&material),"SetMaterial");D3DLIGHT9 light{};light.Type=D3DLIGHT_DIRECTIONAL;light.Diffuse={1,1,1,1};light.Direction={0,0,-1};
      check(device->SetLight(0,&light),"SetLight");check(device->LightEnable(0,TRUE),"LightEnable");state(D3DRS_AMBIENT,0);state(D3DRS_COLORVERTEX,FALSE);state(D3DRS_LIGHTING,TRUE);
      paint("lighting-green",[&]{fixed_triangle(0xffff0000);});read("lighting-green",0xff00ff00);
      fixed();make_texture();check(device->SetTexture(0,texture.p),"texgen texture");stage(D3DTSS_COLORARG1,D3DTA_TEXTURE);stage(D3DTSS_ALPHAARG1,D3DTA_TEXTURE);
      auto matrix=identity();matrix._31=.75f;matrix._32=.25f;check(device->SetTransform(D3DTS_TEXTURE0,&matrix),"texture matrix");stage(D3DTSS_TEXCOORDINDEX,D3DTSS_TCI_CAMERASPACENORMAL);stage(D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_COUNT2);
      paint("texgen-matrix",[&]{fixed_triangle(0xffff0000);});read("texgen-matrix",0xff00ff00);
      stage(D3DTSS_TEXCOORDINDEX,0);stage(D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_DISABLE);paint("texgen-passthrough",[&]{fixed_triangle(0xffff0000);});read("texgen-passthrough",0xff0000ff);
      defaults();programs();passes=0;check(device->ValidateDevice(&passes),"ValidateDevice shader");require(passes==1,"one programmable hardware pass");
      require(row("validation\t%s\tshader\tpasses=%lu",api,passes),"shader validation journal");
      paint("shader-blue",[&]{shader_triangle();});read("shader-blue",0xff0000ff);
      check(device->CreateStateBlock(D3DSBT_ALL,block.put()),"CreateStateBlock");const float red[]{1,0,0,1};check(device->SetPixelShaderConstantF(0,red,1),"mutate shader constant");check(block->Apply(),"Apply state block");
      paint("stateblock-blue",[&]{shader_triangle();});read("stateblock-blue",0xff0000ff);
      const float plane[]{1,0,0,0};check(device->SetClipPlane(5,plane),"SetClipPlane5");state(D3DRS_CLIPPLANEENABLE,32);paint("clip-half",[&]{shader_triangle();});read("clip-half",0xff0000ff,width/2);
      state(D3DRS_CLIPPLANEENABLE,0);paint("clip-disabled",[&]{shader_triangle();});read("clip-disabled",0xff0000ff);
      if(ex){
         check(device->SetTexture(0,texture.p),"persistent texture");check(device->SetPixelShader(textureShader.p),"texture shader");const float uv[]{.75f,.25f,0,1};check(device->SetPixelShaderConstantF(1,uv,1),"texture coordinates");
         paint("texture-before-reset",[&]{shader_triangle();});read("texture-before-reset",0xff00ff00);
         width=48;window.size(width,height);auto p=parameters();require(row("enter\t%s\tResetEx",api),"reset journal");check(ex->ResetEx(&p,nullptr),"ResetEx");viewport();
         {Com<IDirect3DBaseTexture9> saved;check(device->GetTexture(0,saved.put()),"GetTexture after ResetEx");require(saved.p==static_cast<IDirect3DBaseTexture9 *>(texture.p),"ResetEx preserves texture binding");}
         paint("texture-after-reset",[&]{shader_triangle();});read("texture-after-reset",0xff00ff00);
         check(block->Apply(),"state block after ResetEx");viewport();paint("stateblock-after-reset",[&]{shader_triangle();});read("stateblock-after-reset",0xff0000ff);
         check(ex->CheckDeviceState(window.hwnd),"CheckDeviceState");require(images==12,"complete Ex image matrix");
      }else{
         release_resources();width=48;window.size(width,height);auto p=parameters();require(row("enter\t%s\tReset",api),"reset journal");check(device->Reset(&p),"Reset");fixed();paint("reset-fixed",[&]{fixed_triangle(0xffff0000);});read("reset-fixed",0xffff0000);
         check(device->TestCooperativeLevel(),"TestCooperativeLevel");require(images==10,"complete classic image matrix");
      }
   }
   void lockable_fullscreen(D3DDISPLAYMODEEX &desktop){
      auto p = parameters();
      p.Windowed = FALSE;
      p.Flags = D3DPRESENTFLAG_LOCKABLE_BACKBUFFER;
      p.FullScreen_RefreshRateInHz = desktop.RefreshRate;
      check(ex ? ex->ResetEx(&p,&desktop) : device->Reset(&p),"Reset to lockable XRGB fullscreen");
      Com<IDirect3DSwapChain9> chain;
      check(device->GetSwapChain(0,chain.put()),"lockable swap chain");
      D3DPRESENT_PARAMETERS actual{};
      check(chain->GetPresentParameters(&actual),"lockable presentation parameters");
      require(!actual.Windowed && actual.BackBufferFormat == D3DFMT_X8R8G8B8 &&
              actual.BackBufferCount == 1 && actual.BackBufferWidth == width && actual.BackBufferHeight == height &&
              (actual.Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER),"actual fullscreen lockable XRGB backbuffer");
      constexpr DWORD color = 0xff2468ac;
      fixed();paint("fullscreen-lockable-xrgb",[&]{fixed_triangle(color);});
      Com<IDirect3DSurface9> back;
      check(device->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,back.put()),"lockable GetBackBuffer");
      std::vector<BYTE> pixels(size_t(width)*height*4);
      D3DLOCKED_RECT lock{};
      check(back->LockRect(&lock,nullptr,D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK),"lock fullscreen backbuffer");
      const bool valid = lock.pBits && lock.Pitch >= INT(width*4);
      if (valid) for (UINT y=0; y<height; ++y)
         std::memcpy(pixels.data()+size_t(y)*width*4,static_cast<const BYTE *>(lock.pBits)+size_t(y)*lock.Pitch,width*4);
      check(back->UnlockRect(),"unlock fullscreen backbuffer");
      require(valid,"lockable fullscreen pitch");
      save(std::string(api)+"-fullscreen-xrgb.locked.bin",pixels);
      for (size_t i=0; i<pixels.size(); i+=4)
         require(pixels[i]==BYTE(color) && pixels[i+1]==BYTE(color>>8) && pixels[i+2]==BYTE(color>>16),
                 "lockable fullscreen RGB");
      back.reset();
      const auto now = [] {
         LARGE_INTEGER ticks;
         QueryPerformanceCounter(&ticks);
         return UINT64(ticks.QuadPart);
      };
      const auto begin = now();
      const HRESULT hr = ex ? ex->PresentEx(nullptr,nullptr,nullptr,nullptr,0) :
                              device->Present(nullptr,nullptr,nullptr,nullptr);
      const auto end = now();
      require(row("fullscreen-lockable\t%s\t%ux%u\tformat=%u\tflags=%08lx\tPresent=%08lx\ttid=%lu\tbegin=%llu\tend=%llu",
                  api,width,height,UINT(actual.BackBufferFormat),actual.Flags,(ULONG)hr,GetCurrentThreadId(),begin,end),
              "lockable fullscreen present journal");
      require(hr == S_OK,"lockable fullscreen Present");
   }
   void fullscreen_cycle(IDirect3D9Ex *factory,UINT adapter,bool &extraOK){
      D3DDISPLAYMODEEX desktop{};desktop.Size=sizeof(desktop);D3DDISPLAYROTATION rotation{};
      check(factory->GetAdapterDisplayModeEx(adapter,&desktop,&rotation),"desktop display mode before fullscreen");
      require(desktop.Width && desktop.Height && desktop.Format==D3DFMT_X8R8G8B8,"native fullscreen desktop format");
      require(row("fullscreen-mode\t%s\t%ux%u\trefresh=%u\tformat=%u\trotation=%u",api,desktop.Width,desktop.Height,desktop.RefreshRate,unsigned(desktop.Format),unsigned(rotation)),"fullscreen mode journal");
      release_resources();width=desktop.Width;height=desktop.Height;
      ShowWindow(window.hwnd,SW_RESTORE);SetForegroundWindow(window.hwnd);window.pump();
      require(GetForegroundWindow()==window.hwnd,"fullscreen owns focus");
      auto p=parameters();p.Windowed=FALSE;p.BackBufferCount=2;p.FullScreen_RefreshRateInHz=desktop.RefreshRate;
      require(row("enter\t%s\tReset-fullscreen-two-backbuffers",api),"fullscreen reset journal");
      check(ex?ex->ResetEx(&p,&desktop):device->Reset(&p),"Reset to fullscreen");
      {
         Com<IDirect3DSwapChain9> chain;check(device->GetSwapChain(0,chain.put()),"fullscreen swap chain");
         D3DPRESENT_PARAMETERS actual{};check(chain->GetPresentParameters(&actual),"fullscreen presentation parameters");
         require(!actual.Windowed && actual.BackBufferCount==2 && actual.BackBufferWidth==width && actual.BackBufferHeight==height,"actual fullscreen swap chain");
         Com<IDirect3DSurface9> second;check(chain->GetBackBuffer(1,D3DBACKBUFFER_TYPE_MONO,second.put()),"second fullscreen backbuffer");
         D3DSURFACE_DESC description{};check(second->GetDesc(&description),"second backbuffer description");
         require(description.Width==width && description.Height==height,"second backbuffer extent");
      }
      fixed();paint("fullscreen-red",[&]{fixed_triangle(0xffff0000);});read("fullscreen-red",0xffff0000);
      paint("fullscreen-green",[&]{fixed_triangle(0xff00ff00);});read("fullscreen-green",0xff00ff00);
      // The original windowed reset and desktop check must run on either outcome.
      try { lockable_fullscreen(desktop); } catch (const std::runtime_error &) { extraOK=false; }
      release_resources();width=48;height=32;p=parameters();
      require(row("enter\t%s\tReset-return-windowed",api),"windowed reset journal");
      check(ex?ex->ResetEx(&p,nullptr):device->Reset(&p),"Reset to windowed");window.size(width,height);
      fixed();paint("windowed-after-fullscreen",[&]{fixed_triangle(0xff0000ff);});read("windowed-after-fullscreen",0xff0000ff);
      D3DDISPLAYMODEEX restored{};restored.Size=sizeof(restored);D3DDISPLAYROTATION restoredRotation{};
      check(factory->GetAdapterDisplayModeEx(adapter,&restored,&restoredRotation),"desktop display mode after fullscreen");
      require(restored.Width==desktop.Width && restored.Height==desktop.Height && restored.Format==desktop.Format &&
         restored.RefreshRate==desktop.RefreshRate && restoredRotation==rotation,"desktop mode and rotation restored");
      check(ex?ex->CheckDeviceState(window.hwnd):device->TestCooperativeLevel(),"device after fullscreen cycle");
      require(row("fullscreen-restored\t%s\t%ux%u\trotation=%u",api,restored.Width,restored.Height,unsigned(restoredRotation)),"fullscreen restoration journal");
   }
   UINT shared_scenes(IDirect3D9Ex *factory,UINT adapter){
      require(ex!=nullptr,"shared Ex producer");Scene consumer(window,directory.c_str(),true);
      consumer.api="ex-shared";consumer.width=width;consumer.height=height;auto params=consumer.parameters();
      IDirect3DDevice9Ex *created=nullptr;
      check(factory->CreateDeviceEx(adapter,D3DDEVTYPE_HAL,window.hwnd,D3DCREATE_HARDWARE_VERTEXPROCESSING|D3DCREATE_FPU_PRESERVE,&params,nullptr,&created),"shared consumer CreateDeviceEx");
      consumer.device.p=created;consumer.ex=created;consumer.defaults();consumer.programs();
      check(consumer.device->SetPixelShader(consumer.textureShader.p),"shared texture shader");
      const float uv[]{.5f,.5f,0,1};check(consumer.device->SetPixelShaderConstantF(1,uv,1),"shared sample coordinates");
      for(auto state:{D3DSAMP_MINFILTER,D3DSAMP_MAGFILTER})check(consumer.device->SetSamplerState(0,state,D3DTEXF_POINT),"shared point filtering");
      check(consumer.device->SetSamplerState(0,D3DSAMP_MIPFILTER,D3DTEXF_NONE),"shared no mip filtering");
      Com<IDirect3DQuery9> completion;check(device->CreateQuery(D3DQUERYTYPE_EVENT,completion.put()),"shared completion query");
      const auto completed=[&]{
         check(completion->Issue(D3DISSUE_END),"shared producer completion issue");const ULONGLONG end=GetTickCount64()+10000;BOOL done=FALSE;HRESULT hr=S_FALSE;
         while((hr=completion->GetData(&done,sizeof(done),D3DGETDATA_FLUSH))==S_FALSE && GetTickCount64()<end){window.pump();Sleep(1);}
         check(hr,"shared producer completion");require(hr==S_OK && done,"shared producer completed before consumer use");
      };
      const auto resident=[&](IDirect3DDevice9Ex *d,IDirect3DTexture9 *t,const char *phase){
         IDirect3DResource9 *resources[]{t};const HRESULT hr=d->CheckResourceResidency(resources,1);
         require(row("residency\t%s\t%08lx",phase,(ULONG)hr),"residency journal");
         require(hr==S_OK || hr==S_RESIDENT_IN_SHARED_MEMORY || hr==S_NOT_RESIDENT,"valid resource residency result");
      };
      for(D3DFORMAT format:{D3DFMT_X8R8G8B8,D3DFMT_A8R8G8B8,D3DFMT_A8B8G8R8,D3DFMT_A2B10G10R10,D3DFMT_A16B16G16R16F}){
         Com<IDirect3DTexture9> source;Com<IDirect3DSurface9> surface;HANDLE shared=nullptr;
         check(device->CreateTexture(4,4,1,D3DUSAGE_RENDERTARGET,format,D3DPOOL_DEFAULT,source.put(),&shared),"shared producer CreateTexture");require(shared!=nullptr,"shared resource handle");
         check(source->GetSurfaceLevel(0,surface.put()),"shared producer surface");
         source->SetPriority(0x78000000);require(source->GetPriority()==0x78000000,"shared priority roundtrip");resident(ex,source.p,"producer");
         check(consumer.device->SetTexture(0,nullptr),"release previous shared binding");
         check(consumer.device->CreateTexture(4,4,1,D3DUSAGE_RENDERTARGET,format,D3DPOOL_DEFAULT,consumer.texture.put(),&shared),"shared consumer open");
         check(consumer.device->SetTexture(0,consumer.texture.p),"shared consumer texture");resident(consumer.ex,consumer.texture.p,"consumer");
         const std::string prefix="format-"+std::to_string(UINT(format));
         for(bool green:{false,true}){
            const DWORD color=green?0xff00ff00:0xffff0000;check(device->ColorFill(surface.p,nullptr,color),"shared producer fill");completed();
            const auto name=prefix+(green?"-green":"-red");consumer.paint(name.c_str(),[&]{consumer.shader_triangle();});consumer.read(name.c_str(),color);
         }
         surface.reset();source.reset();
         const auto name=prefix+"-producer-released";consumer.paint(name.c_str(),[&]{consumer.shader_triangle();});consumer.read(name.c_str(),0xff00ff00);
      }
      const UINT count=consumer.images;require(count==15,"shared five-format matrix");consumer.close();return count;
   }
   void release_resources(){check(device->SetTexture(0,nullptr),"unbind texture");check(device->SetPixelShader(nullptr),"unbind pixel shader");check(device->SetVertexShader(nullptr),"unbind vertex shader");block.reset();texture.reset();declaration.reset();textureShader.reset();colorShader.reset();vertexShader.reset();}
   void close(){release_resources();const ULONG remaining=device.reset();ex=nullptr;require(row("closed\t%s\tdevice-references=%lu\timages=%u",api,remaining,images),"close journal");require(!remaining,"device released completely");}
};
static void run(HMODULE dll,unsigned long long native,const wchar_t *directory,const wchar_t *expectedUmd,const wchar_t *expectedNvk){
   const auto umd=utf8(expectedUmd),nvk=utf8(expectedNvk);const auto hash=[](const std::string &s){if(s.size()!=64)return false;for(char c:s)if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;return true;};require(hash(umd)&&hash(nvk),"expected full lowercase SHA256 arguments");
   using Create=IDirect3D9 *(WINAPI *)(UINT);using CreateEx=HRESULT(WINAPI *)(UINT,IDirect3D9Ex **);
   const auto create=reinterpret_cast<Create>(reinterpret_cast<void *>(GetProcAddress(dll,"Direct3DCreate9")));
   const auto createEx=reinterpret_cast<CreateEx>(reinterpret_cast<void *>(GetProcAddress(dll,"Direct3DCreate9Ex")));require(create&&createEx,"system factories");
   Com<IDirect3D9> classic;classic.p=create(D3D_SDK_VERSION);require(classic.p!=nullptr,"system classic factory");Com<IDirect3D9Ex> extended;check(createEx(D3D_SDK_VERSION,extended.put()),"system Ex factory");
   UINT adapter=UINT_MAX,matches=0;for(UINT i=0;i<extended->GetAdapterCount();++i){LUID id{};check(extended->GetAdapterLUID(i,&id),"GetAdapterLUID");if(luid(id)==native){adapter=i;++matches;}}
   require(matches==1,"one native runtime adapter");D3DADAPTER_IDENTIFIER9 expected{};check(extended->GetAdapterIdentifier(adapter,0,&expected),"native adapter identity");
   // The ACPI display adapter exposes the project's SWOA identifier here.
   // Its exact KMT LUID, not a fabricated PCI vendor ID, selects the GM20B.
   require(row("adapter-identity\tLUID=%016llx\tvendor=%08lx\tdevice=%08lx",native,expected.VendorId,expected.DeviceId),"native adapter identity journal");
   UINT classicAdapter=UINT_MAX;matches=0;for(UINT i=0;i<classic->GetAdapterCount();++i){D3DADAPTER_IDENTIFIER9 id{};check(classic->GetAdapterIdentifier(i,0,&id),"classic adapter identity");if(id.VendorId==expected.VendorId && id.DeviceId==expected.DeviceId && !std::strcmp(id.DeviceName,expected.DeviceName)){classicAdapter=i;++matches;}}
   require(matches==1,"classic adapter matches native Ex LUID");
   loaded_modules("before-create",dll,umd,nvk);Window window;UINT total=0;bool extraOK=true;
   for(bool pure:{false,true})for(bool isEx:{false,true}){
      window.size(32,32);Scene scene(window,directory,isEx);
      if(pure)scene.api=isEx?"pure-ex":"pure-classic";
      auto p=scene.parameters();require(row("enter\t%s\tCreateDevice-HWVP",scene.api),"create journal");
      D3DCAPS9 caps{};
      check(isEx?extended->GetDeviceCaps(adapter,D3DDEVTYPE_HAL,&caps):classic->GetDeviceCaps(classicAdapter,D3DDEVTYPE_HAL,&caps),"factory hardware caps");
      require(!(caps.Caps & DDCAPS_BLT), "factory GetDeviceCaps filters the driver BLT bit");
      // Match the pinned FTE renderer's capability-based HW/SW selection.
      const DWORD vertex=(caps.DevCaps&D3DDEVCAPS_HWTRANSFORMANDLIGHT) && (caps.DevCaps&D3DDEVCAPS_PUREDEVICE)?
         D3DCREATE_HARDWARE_VERTEXPROCESSING:D3DCREATE_SOFTWARE_VERTEXPROCESSING;
      const DWORD flags=vertex|D3DCREATE_FPU_PRESERVE|(pure?D3DCREATE_PUREDEVICE:0);
      require(row("creation-selection\t%s\tadapter-devcaps=%08lx\trequested=%08lx",scene.api,caps.DevCaps,flags),"creation selection journal");
      require(vertex==D3DCREATE_HARDWARE_VERTEXPROCESSING,"FTE caps select hardware vertex processing");
      if(isEx){IDirect3DDevice9Ex *created=nullptr;check(extended->CreateDeviceEx(adapter,D3DDEVTYPE_HAL,window.hwnd,flags,&p,nullptr,&created),"CreateDeviceEx HWVP");scene.ex=created;scene.device.p=created;}
      else check(classic->CreateDevice(classicAdapter,D3DDEVTYPE_HAL,window.hwnd,flags,&p,scene.device.put()),"CreateDevice HWVP");
      D3DDEVICE_CREATION_PARAMETERS created{};check(scene.device->GetCreationParameters(&created),"actual device creation parameters");
      const BOOL software=scene.device->GetSoftwareVertexProcessing();
      require(row("creation-actual\t%s\tflags=%08lx\tsoftware-vp=%u",scene.api,created.BehaviorFlags,unsigned(software)),"actual vertex processing journal");
      require(created.DeviceType==D3DDEVTYPE_HAL && (created.BehaviorFlags&D3DCREATE_HARDWARE_VERTEXPROCESSING) &&
         !(created.BehaviorFlags&(D3DCREATE_SOFTWARE_VERTEXPROCESSING|D3DCREATE_MIXED_VERTEXPROCESSING)) && !software,"actual hardware vertex processing");
      // With its fixed-function converter enabled, the system runtime may
      // service a PURE request as HAL. Verify drawing, state and Reset through
      // that documented route; do not invent a Get* rejection requirement.
      loaded_modules(scene.api,dll,umd,nvk);
      scene.run();if(isEx && !pure)total+=scene.shared_scenes(extended.p,adapter);
      if(!pure){
         try { scene.xrgb_blt(isEx ? extended.p : classic.p); } catch (const std::runtime_error &) { extraOK=false; }
         scene.fullscreen_cycle(extended.p,adapter,extraOK);
      }
      loaded_modules(scene.api,dll,umd,nvk);total+=scene.images;scene.close();
   }
   require(total==65,"ordinary-runtime complete matrix");
   require(extraOK,"public XRGB scenarios completed");
   require(row("PASS\tordinary system D3D9/D3D9Ex\timages=%u\tno private DDI rendering",total),"completion journal");
}
} // namespace legacy9_runtime
