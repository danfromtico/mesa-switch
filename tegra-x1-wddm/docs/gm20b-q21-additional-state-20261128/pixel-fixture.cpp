// SPDX-License-Identifier: MIT
#include <array>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include "gm20b_adapter.h"
using Microsoft::WRL::ComPtr;
static void hr(HRESULT v,const char *where){if(FAILED(v)){std::printf("api-error %s %08lx\n",where,(unsigned long)v);throw std::runtime_error(where);}}
#define OK(expr) hr((expr),#expr)
static void require(bool v,const char *where){if(!v)throw std::runtime_error(where);}

static const char hlsl[]=R"(
cbuffer C:register(b0){float4 color;};
float4 VS(float3 p:POSITION):SV_Position{return float4(p,1);}
float4 PS():SV_Target0{return color;}
uint PSI():SV_Target0{return 0x5a;}
)";
struct Scene {
    Gm20bAdapter gpu;
    ComPtr<ID3D11Device> dev;ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs;ComPtr<ID3D11PixelShader> ps,psi;
    ComPtr<ID3D11InputLayout> layout;ComPtr<ID3D11Buffer> vertices,constants;
    ComPtr<ID3D11Texture2D> target,readback,depth;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv[4];
    ComPtr<ID3D11DepthStencilState> less,off,replace,equal,maskedReplace,maskedEqual,faces;
    ComPtr<ID3D11BlendState> alpha,factor,writeRed;
    ComPtr<ID3D11RasterizerState> raster;
    D3D11_VIEWPORT viewport{0,0,4,4,0,1};
    void create(){
        OK(gpu.open());
        auto dll=LoadLibraryExW(L"d3d11.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto entry=dll?(PFN_D3D11_CREATE_DEVICE)GetProcAddress(dll,"D3D11CreateDevice"):nullptr;require(entry,"D3D11CreateDevice");
        D3D_FEATURE_LEVEL ask=D3D_FEATURE_LEVEL_11_1,actual{};
        OK(entry(gpu.adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,&ask,1,D3D11_SDK_VERSION,&dev,&actual,&ctx));
        require(actual==ask&&gpu.gpu.chipset==0x12e,"GM20B FL11_1");
        auto compiler=LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto compile=compiler?(decltype(&D3DCompile))GetProcAddress(compiler,"D3DCompile"):nullptr;require(compile,"FXC");
        ComPtr<ID3DBlob> v,p,pi;
        OK(compile(hlsl,sizeof(hlsl)-1,"q21-depth-blend",nullptr,nullptr,"VS","vs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&v,nullptr));
        OK(compile(hlsl,sizeof(hlsl)-1,"q21-depth-blend",nullptr,nullptr,"PS","ps_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&p,nullptr));
        OK(compile(hlsl,sizeof(hlsl)-1,"q21-depth-blend",nullptr,nullptr,"PSI","ps_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&pi,nullptr));
        OK(dev->CreateVertexShader(v->GetBufferPointer(),v->GetBufferSize(),nullptr,&vs));
        OK(dev->CreatePixelShader(p->GetBufferPointer(),p->GetBufferSize(),nullptr,&ps));
        OK(dev->CreatePixelShader(pi->GetBufferPointer(),pi->GetBufferSize(),nullptr,&psi));
        D3D11_INPUT_ELEMENT_DESC element{"POSITION",0,DXGI_FORMAT_R32G32B32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0};
        OK(dev->CreateInputLayout(&element,1,v->GetBufferPointer(),v->GetBufferSize(),&layout));
        v.Reset();p.Reset();pi.Reset();FreeLibrary(compiler);
        D3D11_BUFFER_DESC bd{};bd.ByteWidth=36;bd.BindFlags=D3D11_BIND_VERTEX_BUFFER;
        OK(dev->CreateBuffer(&bd,nullptr,&vertices));bd.ByteWidth=16;bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        OK(dev->CreateBuffer(&bd,nullptr,&constants));
        D3D11_TEXTURE2D_DESC td{};td.Width=td.Height=4;td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
        td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;td.BindFlags=D3D11_BIND_RENDER_TARGET;
        OK(dev->CreateTexture2D(&td,nullptr,&target));OK(dev->CreateRenderTargetView(target.Get(),nullptr,&rtv));
        td.BindFlags=0;td.Usage=D3D11_USAGE_STAGING;td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;OK(dev->CreateTexture2D(&td,nullptr,&readback));
        td.Usage=D3D11_USAGE_DEFAULT;td.CPUAccessFlags=0;td.Format=DXGI_FORMAT_D24_UNORM_S8_UINT;td.BindFlags=D3D11_BIND_DEPTH_STENCIL;
        OK(dev->CreateTexture2D(&td,nullptr,&depth));
        for(unsigned flags=0;flags<4;flags++){
            D3D11_DEPTH_STENCIL_VIEW_DESC vd{};vd.Format=td.Format;vd.ViewDimension=D3D11_DSV_DIMENSION_TEXTURE2D;vd.Flags=flags;
            OK(dev->CreateDepthStencilView(depth.Get(),&vd,&dsv[flags]));
        }
        D3D11_DEPTH_STENCIL_DESC ds{};ds.DepthEnable=TRUE;ds.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ALL;ds.DepthFunc=D3D11_COMPARISON_LESS;
        ds.StencilReadMask=ds.StencilWriteMask=0xff;
        ds.FrontFace=ds.BackFace={D3D11_STENCIL_OP_KEEP,D3D11_STENCIL_OP_KEEP,D3D11_STENCIL_OP_KEEP,D3D11_COMPARISON_ALWAYS};
        OK(dev->CreateDepthStencilState(&ds,&less));ds.DepthEnable=FALSE;OK(dev->CreateDepthStencilState(&ds,&off));
        ds.StencilEnable=TRUE;ds.FrontFace.StencilPassOp=ds.BackFace.StencilPassOp=D3D11_STENCIL_OP_REPLACE;
        OK(dev->CreateDepthStencilState(&ds,&replace));
        ds.BackFace.StencilPassOp=D3D11_STENCIL_OP_ZERO;OK(dev->CreateDepthStencilState(&ds,&faces));
        ds.BackFace.StencilPassOp=D3D11_STENCIL_OP_REPLACE;ds.StencilWriteMask=0x0f;OK(dev->CreateDepthStencilState(&ds,&maskedReplace));
        ds.StencilWriteMask=0;ds.FrontFace.StencilPassOp=ds.BackFace.StencilPassOp=D3D11_STENCIL_OP_KEEP;
        ds.FrontFace.StencilFunc=ds.BackFace.StencilFunc=D3D11_COMPARISON_EQUAL;OK(dev->CreateDepthStencilState(&ds,&equal));
        ds.StencilReadMask=0xf0;OK(dev->CreateDepthStencilState(&ds,&maskedEqual));
        D3D11_BLEND_DESC blend{};auto &rt=blend.RenderTarget[0];rt.BlendEnable=TRUE;
        rt.SrcBlend=D3D11_BLEND_SRC_ALPHA;rt.DestBlend=D3D11_BLEND_INV_SRC_ALPHA;rt.BlendOp=D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha=D3D11_BLEND_ONE;rt.DestBlendAlpha=D3D11_BLEND_ZERO;rt.BlendOpAlpha=D3D11_BLEND_OP_ADD;rt.RenderTargetWriteMask=15;
        OK(dev->CreateBlendState(&blend,&alpha));rt.SrcBlend=D3D11_BLEND_BLEND_FACTOR;rt.DestBlend=D3D11_BLEND_INV_BLEND_FACTOR;
        OK(dev->CreateBlendState(&blend,&factor));rt.BlendEnable=FALSE;rt.RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_RED;
        OK(dev->CreateBlendState(&blend,&writeRed));
        D3D11_RASTERIZER_DESC rd{};rd.FillMode=D3D11_FILL_SOLID;rd.CullMode=D3D11_CULL_NONE;rd.DepthClipEnable=TRUE;
        OK(dev->CreateRasterizerState(&rd,&raster));
    }
    void bind(unsigned flags=0){
        ctx->OMSetRenderTargets(1,rtv.GetAddressOf(),dsv[flags].Get());ctx->OMSetBlendState(nullptr,nullptr,~0u);
        ctx->VSSetShader(vs.Get(),nullptr,0);ctx->PSSetShader(ps.Get(),nullptr,0);ctx->PSSetConstantBuffers(0,1,constants.GetAddressOf());
        ctx->IASetInputLayout(layout.Get());ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        UINT stride=12,offset=0;ctx->IASetVertexBuffers(0,1,vertices.GetAddressOf(),&stride,&offset);
        ctx->RSSetState(raster.Get());ctx->RSSetViewports(1,&viewport);
    }
    void draw(float z,std::array<float,4> color,bool reverse=false){
        float v[]={-1,-1,z,-1,3,z,3,-1,z};
        if(reverse)for(unsigned i=0;i<3;i++)std::swap(v[3+i],v[6+i]);
        ctx->UpdateSubresource(vertices.Get(),0,nullptr,v,0,0);ctx->UpdateSubresource(constants.Get(),0,nullptr,color.data(),0,0);
        ctx->Draw(3,0);
    }
    void clear(unsigned stencil=0,std::array<float,4> color={0,0,0,1}){
        ctx->OMSetRenderTargets(0,nullptr,nullptr);ctx->ClearRenderTargetView(rtv.Get(),color.data());
        ctx->ClearDepthStencilView(dsv[0].Get(),D3D11_CLEAR_DEPTH|D3D11_CLEAR_STENCIL,1.0f,(UINT8)stencil);
    }
    void pixels(const char *label,std::array<unsigned,4> expected,unsigned tolerance=0){
        ctx->OMSetRenderTargets(0,nullptr,nullptr);ctx->CopyResource(readback.Get(),target.Get());
        D3D11_MAPPED_SUBRESOURCE m{};OK(ctx->Map(readback.Get(),0,D3D11_MAP_READ,0,&m));unsigned match=0;
        for(unsigned y=0;y<4;y++)for(unsigned x=0;x<4;x++){
            auto p=static_cast<const BYTE*>(m.pData)+m.RowPitch*y+4*x;bool same=true;
            for(unsigned c=0;c<4;c++)same&=p[c]+tolerance>=expected[c]&&p[c]<=expected[c]+tolerance;
            match+=same;
        }
        ctx->Unmap(readback.Get(),0);std::printf("pixels %s %u/16\n",label,match);require(match==16,label);
    }
    void verify();
};

void Scene::verify(){
    clear();bind();ctx->OMSetDepthStencilState(less.Get(),0);
    draw(.4f,{1,0,0,1});draw(.8f,{0,1,0,1});draw(.2f,{0,0,1,1});pixels("depth-less",{0,0,255,255});
    clear();bind(D3D11_DSV_READ_ONLY_DEPTH);ctx->OMSetDepthStencilState(less.Get(),0);draw(.25f,{1,0,0,1});
    bind();ctx->OMSetDepthStencilState(less.Get(),0);draw(.5f,{0,1,0,1});pixels("readonly-depth",{0,255,0,255});
    clear();bind();ctx->OMSetDepthStencilState(replace.Get(),3);draw(.25f,{1,0,0,1});
    ctx->OMSetDepthStencilState(equal.Get(),3);draw(.25f,{0,1,0,1});
    ctx->OMSetDepthStencilState(equal.Get(),4);draw(.25f,{0,0,1,1});pixels("stencil-reference",{0,255,0,255});
    clear();bind(D3D11_DSV_READ_ONLY_STENCIL);ctx->OMSetDepthStencilState(replace.Get(),3);draw(.25f,{1,0,0,1});
    bind();ctx->OMSetDepthStencilState(equal.Get(),0);draw(.25f,{0,1,0,1});pixels("readonly-stencil",{0,255,0,255});
    clear(0xa0);bind();ctx->OMSetDepthStencilState(maskedReplace.Get(),5);draw(.25f,{1,0,0,1});
    ctx->OMSetDepthStencilState(maskedEqual.Get(),0x123400a0);draw(.25f,{0,1,0,1});
    ctx->OMSetDepthStencilState(maskedEqual.Get(),0xb0);draw(.25f,{0,0,1,1});pixels("stencil-masks",{0,255,0,255});
    clear();bind();ctx->OMSetDepthStencilState(faces.Get(),7);draw(.25f,{1,0,0,1});
    ctx->OMSetDepthStencilState(equal.Get(),7);draw(.25f,{0,1,0,1});pixels("front-stencil",{0,255,0,255});
    bind();ctx->OMSetDepthStencilState(faces.Get(),7);draw(.25f,{0,0,1,1},true);
    ctx->OMSetDepthStencilState(equal.Get(),0);draw(.25f,{1,1,1,1});pixels("back-stencil",{255,255,255,255});
    clear(0,{0,0,1,1});bind();ctx->OMSetDepthStencilState(off.Get(),0);ctx->OMSetBlendState(alpha.Get(),nullptr,~0u);
    draw(.25f,{1,0,0,.5f});pixels("alpha-blend",{128,0,128,128},1);
    clear(0,{0,0,1,1});bind();ctx->OMSetDepthStencilState(off.Get(),0);const float bf[]={.25f,.75f,.5f,1};
    ctx->OMSetBlendState(factor.Get(),bf,~0u);draw(.25f,{1,1,0,1});pixels("blend-factor",{64,191,128,255},1);
    clear(0,{0,0,1,1});bind();ctx->OMSetDepthStencilState(off.Get(),0);ctx->OMSetBlendState(writeRed.Get(),nullptr,~0u);
    draw(.25f,{1,1,0,1});pixels("write-mask",{255,0,255,255});


    clear(0,{0,0,1,1});bind();ctx->OMSetDepthStencilState(off.Get(),0);
    D3D11_TEXTURE2D_DESC secondDesc{};target->GetDesc(&secondDesc);
    ComPtr<ID3D11Texture2D> second;ComPtr<ID3D11RenderTargetView> secondRtv;
    OK(dev->CreateTexture2D(&secondDesc,nullptr,&second));OK(dev->CreateRenderTargetView(second.Get(),nullptr,&secondRtv));
    const float secondClear[4]={};ctx->ClearRenderTargetView(secondRtv.Get(),secondClear);
    ID3D11RenderTargetView *multiple[]={rtv.Get(),secondRtv.Get()};ctx->OMSetRenderTargets(2,multiple,nullptr);
    ctx->OMSetBlendState(alpha.Get(),nullptr,~0u);draw(.25f,{1,0,0,.5f});pixels("mrt-fallback",{128,0,128,128},1);
    ComPtr<ID3D11Device1> dev1;OK(dev.As(&dev1));
    D3D11_BLEND_DESC1 logicDesc{};auto &lr=logicDesc.RenderTarget[0];lr.LogicOpEnable=TRUE;lr.LogicOp=D3D11_LOGIC_OP_XOR;
    lr.SrcBlend=lr.SrcBlendAlpha=D3D11_BLEND_ONE;lr.DestBlend=lr.DestBlendAlpha=D3D11_BLEND_ZERO;
    lr.BlendOp=lr.BlendOpAlpha=D3D11_BLEND_OP_ADD;lr.RenderTargetWriteMask=15;
    ComPtr<ID3D11BlendState1> logic;OK(dev1->CreateBlendState1(&logicDesc,&logic));
    D3D11_TEXTURE2D_DESC integerDesc{};integerDesc.Width=integerDesc.Height=4;
    integerDesc.MipLevels=integerDesc.ArraySize=integerDesc.SampleDesc.Count=1;integerDesc.Format=DXGI_FORMAT_R32_UINT;
    integerDesc.BindFlags=D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> integer,integerRead;ComPtr<ID3D11RenderTargetView> integerRtv;
    OK(dev->CreateTexture2D(&integerDesc,nullptr,&integer));OK(dev->CreateRenderTargetView(integer.Get(),nullptr,&integerRtv));
    integerDesc.BindFlags=0;integerDesc.Usage=D3D11_USAGE_STAGING;integerDesc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    OK(dev->CreateTexture2D(&integerDesc,nullptr,&integerRead));const float zero[4]={};ctx->ClearRenderTargetView(integerRtv.Get(),zero);
    ctx->PSSetShader(psi.Get(),nullptr,0);ctx->OMSetDepthStencilState(off.Get(),0);ctx->OMSetBlendState(logic.Get(),nullptr,~0u);
    for(unsigned pass=0;pass<2;pass++){
        ctx->OMSetRenderTargets(1,integerRtv.GetAddressOf(),nullptr);ctx->Draw(3,0);
        ctx->OMSetRenderTargets(0,nullptr,nullptr);ctx->CopyResource(integerRead.Get(),integer.Get());
        D3D11_MAPPED_SUBRESOURCE m{};OK(ctx->Map(integerRead.Get(),0,D3D11_MAP_READ,0,&m));unsigned match=0;
        for(unsigned y=0;y<4;y++)for(unsigned x=0;x<4;x++){
            uint32_t value;std::memcpy(&value,static_cast<const BYTE*>(m.pData)+m.RowPitch*y+x*4,4);match+=value==(pass?0u:0x5au);
        }
        ctx->Unmap(integerRead.Get(),0);std::printf("pixels logic-xor-%u %u/16\n",pass,match);require(match==16,"integer logic XOR");
    }
    ctx->ClearState();clear();bind();ctx->OMSetDepthStencilState(off.Get(),0);draw(.25f,{0,1,0,1});pixels("clear-state",{0,255,0,255});
    OK(dev->GetDeviceRemovedReason());ctx->ClearState();ctx->Flush();
    const wchar_t *leaves[]={L"TegraGpuD3DVk.dll",L"libvulkan_nouveau.dll",
#ifdef Q20_EC_SLOT
        L"tg_d3d_x64.dll",L"tg_nvk_x64.dll"
#elif defined(__aarch64__) || defined(_M_ARM64)
        L"tg_d3d_arm64.dll",L"tg_nvk_arm64.dll"
#else
        L"tg_d3d_x64.dll",L"tg_nvk_x64.dll"
#endif
    };
    for(auto leaf:leaves){wchar_t path[1024];auto h=GetModuleHandleW(leaf);require(h&&GetModuleFileNameW(h,path,1024),"loaded module");std::printf("loaded %ls\n",path);}
    std::puts("depth-stencil blend 14 pixel oracles normal cleanup");
}
int main(){try{Scene s;s.create();s.verify();return 0;}catch(const std::exception &e){std::fprintf(stderr,"depth/blend fixture: %s\n",e.what());return 1;}}
