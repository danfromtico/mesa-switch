/* SPDX-License-Identifier: MIT
 * Included in the DDI counting fixture. Optionally export the actual IA
 * bindings and draw arguments for independent Vulkan pixel replay.
 */
struct WindowDraw {
   FILE *capture = nullptr;
   bool record = false;
   UINT count = 0, instances = 1, draws = 0;
   bool indexed = false;
   INT base = 0;
};
static WindowDraw windowDraw;

static void window_dispatch(D3D10DDI_HDEVICE h, UINT count, UINT instances, UINT start, INT base, bool indexed)
{
   const auto *d = D(h);
   CHECK(d->ddiMutex.depth == 1 && !start && count == windowDraw.count && instances == windowDraw.instances);
   CHECK(indexed == windowDraw.indexed && bool(d->indexBuffer) == indexed && base == windowDraw.base);
   ++windowDraw.draws;
   const UINT size = !indexed ? 0 : d->indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2;
   const BYTE *indices = nullptr;
   UINT vertices = count;
   if (indexed) {
      const auto &buffer = nativeIo->memory.at(d->indexBuffer);
      CHECK(!(d->indexOffset & 15) && uint64_t(d->indexOffset) + uint64_t(count) * size <= buffer.size());
      indices = buffer.data() + d->indexOffset;
      vertices = 0;
      for (UINT i = 0; i < count; ++i) {
         UINT value = 0;
         std::memcpy(&value, indices + size_t(i) * size, size);
         const int64_t row = int64_t(value) + base;
         CHECK(row >= 0 && row < 4);
         vertices = std::max(vertices, UINT(row + 1));
      }
   }
   const auto &vb = d->vb[0];
   CHECK(vb.buffer && vb.stride == 12 && d->inputLayout->elements[0].AlignedByteOffset == 0);
   const auto &bytes = nativeIo->memory.at(vb.buffer);
   CHECK(uint64_t(vb.offset) + vertices * 12 <= bytes.size());
   if (!windowDraw.record || !windowDraw.capture) return;
   const uint32_t header[]{count, instances, size, uint32_t(base), vertices, d->topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP};
   FILE *out = windowDraw.capture;
   CHECK(std::fwrite(header, sizeof(header), 1, out) == 1);
   CHECK(std::fwrite(bytes.data() + vb.offset, 12, vertices, out) == vertices);
   if (indexed) CHECK(std::fwrite(indices, size, count, out) == count);
   for (UINT i = 0; i < instances; ++i) {
      float shift[2]{};
      if (instances > 1) {
         const auto &inst = d->vb[1];
         CHECK(inst.buffer && d->inputLayout->elements[1].InstanceDataStepRate == 1);
         const auto &data = nativeIo->memory.at(inst.buffer);
         CHECK(inst.offset + i * inst.stride + sizeof(shift) <= data.size());
         std::memcpy(shift, data.data() + inst.offset + i * inst.stride, sizeof(shift));
      }
      CHECK(std::fwrite(shift, sizeof(shift), 1, out) == 1);
   }
}

static void native_index_windows(bool optimized)
{
   NativeFixture f;
   auto &t = f.table;
   const HANDLE d = &f.legacy;
   windowDraw = {};
   if (const char *path = std::getenv("TGD3D_INDEX_PIXEL_CAPTURE")) {
      windowDraw.capture = std::fopen(path, "wb");
      CHECK(windowDraw.capture);
   }
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE d, UINT c, UINT s) APIENTRY { window_dispatch(d,c,1,s,0,false); };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE d, UINT c, UINT s, INT b) APIENTRY { window_dispatch(d,c,1,s,b,true); };
   f.legacy.graphics.pfnDrawInstanced = [](D3D10DDI_HDEVICE d, UINT c, UINT n, UINT s, UINT first) APIENTRY {
      CHECK(!first); window_dispatch(d,c,n,s,0,false);
   };
   f.legacy.graphics.pfnDrawIndexedInstanced = [](D3D10DDI_HDEVICE d, UINT c, UINT n, UINT s, INT b, UINT first) APIENTRY {
      CHECK(!first); window_dispatch(d,c,n,s,b,true);
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(d,&v,vs) == S_OK && t.pfnSetVertexShaderFunc(d,v.ShaderHandle) == S_OK);
   CHECK(t.pfnCreatePixelShader(d,&p,ps) == S_OK && t.pfnSetPixelShader(d,p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT el[]{
      {0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
      {1,0,D3DDECLTYPE_FLOAT2,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0},
   };
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements = 2;
   CHECK(t.pfnCreateVertexShaderDecl(d,&decl,el) == S_OK && t.pfnSetVertexShaderDecl(d,decl.ShaderHandle) == S_OK);
   const float positions[][3]{{-.8f,-.6f,.1f},{.35f,-.7f,.7f},{.55f,.65f,.9f},{-.65f,.4f,.3f}};
   D3DDDIARG_SETSTREAMSOURCEUM stream{0,12};
   CHECK(t.pfnSetStreamSourceUm(d,&stream,positions) == S_OK);
   const UINT16 list16[]{2,3,4,2,4,5};
   const UINT list32[]{5,2,4,5,3,2};
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 up{D3DPT_TRIANGLELIST,-24,2,4,0,2};
   windowDraw.record = true; windowDraw.count = 6; windowDraw.indexed = optimized;
   windowDraw.base = optimized ? -2 : 0;
   if (optimized) {
      f.io.failIndexMap = true;
      CHECK(t.pfnDrawIndexedPrimitive2(d,&up,2,list16,nullptr) == E_OUTOFMEMORY && !windowDraw.draws);
   }
   CHECK(t.pfnDrawIndexedPrimitive2(d,&up,2,list16,nullptr) == S_OK);
   if (optimized) CHECK(f.io.indexDiscards == 2 && !f.io.indexAppends && !f.device.indexOffset);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{};
   indexed.PrimitiveType = D3DPT_TRIANGLELIST; indexed.PrimitiveCount = 2;
   indexed.MinIndex = 2; indexed.NumVertices = 4; indexed.BaseVertexIndex = -2;
   CHECK(t.pfnSetIndicesUm(d,4,list32) == S_OK && t.pfnDrawIndexedPrimitive(d,&indexed) == S_OK);
   if (optimized) CHECK(f.io.indexAppends == 1 && f.device.indexOffset == 16);
   const UINT16 strip[]{65532,65533,65535,65534};
   indexed.PrimitiveType = D3DPT_TRIANGLESTRIP; indexed.MinIndex = 65532; indexed.BaseVertexIndex = -65532;
   windowDraw.count = 4; windowDraw.indexed = false; windowDraw.base = 0;
   CHECK(t.pfnSetIndicesUm(d,2,strip) == S_OK && t.pfnDrawIndexedPrimitive(d,&indexed) == S_OK);
   if (optimized) CHECK(f.io.indexAppends == 1 && f.io.indexDiscards == 2);
   const UINT badStrip[]{2,3,UINT32_MAX,5};
   indexed.MinIndex = 2; indexed.BaseVertexIndex = -2;
   const UINT before = windowDraw.draws;
   CHECK(t.pfnSetIndicesUm(d,4,badStrip) == S_OK && t.pfnDrawIndexedPrimitive(d,&indexed) == E_INVALIDARG);
   indexed.MinIndex = UINT32_MAX - 3;
   CHECK(t.pfnDrawIndexedPrimitive(d,&indexed) == E_INVALIDARG);
   indexed.MinIndex = 2;
   CHECK(windowDraw.draws == before); // UINT32_MAX is outside the advertised 20-bit vertex range.
   windowDraw.record = false; windowDraw.indexed = optimized; windowDraw.base = optimized ? -2 : 0;
   // Two just-under-half allocations cross the ring end after the small draws.
   // The over-half upload uses a separate backing and leaves its cursor intact.
   std::vector<UINT> repeated(262146);
   for (UINT i = 0; i < repeated.size(); ++i) repeated[i] = list32[i % 6];
   auto pressure = [&](UINT count) {
      up.PrimitiveCount = count / 3; windowDraw.count = count;
      CHECK(t.pfnDrawIndexedPrimitive2(d,&up,4,repeated.data(),nullptr) == S_OK);
   };
   pressure(262140);
   Resource *ring = f.device.indexBuffer;
   pressure(262140);
   if (optimized) CHECK(f.device.indexBuffer == ring && f.io.indexDiscards == 3 && !f.device.indexOffset);
   pressure(262146);
   if (optimized) CHECK(f.device.indexBuffer != ring && !f.device.indexOffset);
   up.PrimitiveCount = 2; windowDraw.count = 6; windowDraw.record = true;
   CHECK(t.pfnDrawIndexedPrimitive2(d,&up,4,list32,nullptr) == S_OK);
   if (optimized) CHECK(f.device.indexBuffer == ring && f.device.indexOffset == 1048560);
   // A large declaration offset forces the per-element packing path.
   auto packedElement = el[0];
   packedElement.Offset = 2052;
   D3DDDIARG_CREATEVERTEXSHADERDECL packed{};
   packed.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(d,&packed,&packedElement) == S_OK && t.pfnSetVertexShaderDecl(d,packed.ShaderHandle) == S_OK);
   std::vector<BYTE> padded(4 * 2064, 0xcd);
   for (UINT i = 0; i < 4; ++i) std::memcpy(padded.data() + i * 2064 + 2052, positions[i], 12);
   stream = {0,2064}; CHECK(t.pfnSetStreamSourceUm(d,&stream,padded.data()) == S_OK);
   up.BaseVertexOffset = -2 * 2064;
   CHECK(t.pfnDrawIndexedPrimitive2(d,&up,2,list16,nullptr) == S_OK);
   stream = {0,12}; CHECK(t.pfnSetStreamSourceUm(d,&stream,positions) == S_OK && t.pfnSetVertexShaderDecl(d,decl.ShaderHandle) == S_OK);
   const UINT instVS[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0x90e40000,0x02000001,0xe00f0000,0x90e40001,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC inst{sizeof(instVS)};
   CHECK(t.pfnCreateVertexShaderFunc(d,&inst,instVS) == S_OK && t.pfnSetVertexShaderFunc(d,inst.ShaderHandle) == S_OK);
   const float shifts[][2]{{-.32f,.1f},{.36f,-.1f}};
   stream = {1,8}; CHECK(t.pfnSetStreamSourceUm(d,&stream,shifts) == S_OK);
   const D3DDDIARG_SETSTREAMSOURCEFREQ geom{0,D3DSTREAMSOURCE_INDEXEDDATA | 2}, rate{1,D3DSTREAMSOURCE_INSTANCEDATA | 1};
   CHECK(t.pfnSetStreamSourceFreq(d,&geom) == S_OK && t.pfnSetStreamSourceFreq(d,&rate) == S_OK);
   indexed.PrimitiveType = D3DPT_TRIANGLELIST; windowDraw.instances = 2;
   CHECK(t.pfnSetIndicesUm(d,4,list32) == S_OK && t.pfnDrawIndexedPrimitive(d,&indexed) == S_OK);
   if (windowDraw.capture) CHECK(!std::fclose(windowDraw.capture));
   CHECK(windowDraw.draws == 9);
}
