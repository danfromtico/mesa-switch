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

static void borrowed_strip_snapshots(NativeFixture &f)
{
   const HANDLE d = &f.legacy;
   // The IB Map callback changes the borrowed array. A short strip submits
   // its already validated stack copy, including the original first index.
   UINT16 stripIndices[]{2,0,1};
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 up{D3DPT_TRIANGLESTRIP,0,0,3,0,1};
   windowDraw.record = false; windowDraw.instances = 1;
   windowDraw.indexed = true; windowDraw.base = 0; windowDraw.count = 3;
   f.io.changeIndexOnMap = stripIndices;
   CHECK(f.table.pfnDrawIndexedPrimitive2(d,&up,2,stripIndices,nullptr) == S_OK && stripIndices[0] == UINT16_MAX);
   UINT16 first;
   std::memcpy(&first, f.io.memory.at(f.device.indexBuffer).data() + f.device.indexOffset, sizeof(first));
   CHECK(first == 2);

   std::array<UINT16,257> large{};
   up.PrimitiveCount = 255;
   f.io.changeIndexOnMap = &large.back();
   const UINT before = windowDraw.draws;
   CHECK(f.table.pfnDrawIndexedPrimitive2(d,&up,2,large.data(),nullptr) == E_INVALIDARG);
   CHECK(large.back() == UINT16_MAX && windowDraw.draws == before);
   // A legal cut in the second block can still gather if IB mapping fails.
   up.MinIndex = 65533; up.BaseVertexOffset = -65533 * 12;
   large.fill(65533); large.back() = UINT16_MAX;
   windowDraw.indexed = false; windowDraw.count = UINT(large.size());
   f.io.failIndexMap = true;
   CHECK(f.table.pfnDrawIndexedPrimitive2(d,&up,2,large.data(),nullptr) == S_OK && windowDraw.draws == before + 1);
   CHECK(f.table.pfnDrawIndexedPrimitive2(d,&up,2,large.data(),nullptr) == S_OK && windowDraw.draws == before + 2);
}

static void sparse_index_windows(NativeFixture &f, HANDLE positionShader, HANDLE twoInputShader, HANDLE decl)
{
   auto &t = f.table;
   const HANDLE d = &f.legacy;
   const D3DDDIARG_SETSTREAMSOURCEFREQ regular0{0,1}, regular1{1,1};
   CHECK(t.pfnSetStreamSourceFreq(d,&regular0) == S_OK && t.pfnSetStreamSourceFreq(d,&regular1) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(d,positionShader) == S_OK && t.pfnSetVertexShaderDecl(d,decl) == S_OK);
   borrowed_strip_snapshots(f);
   const UINT16 indices[]{2,0,1};
   CHECK(t.pfnSetIndicesUm(d,2,indices) == S_OK);
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h,UINT n,UINT first) APIENTRY {
      CHECK(n == 3 && !first && !D(h)->indexBuffer); ++nativeIo->draws;
   };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE,UINT,UINT,INT) APIENTRY { CHECK(false); };
   const UINT indexMaps = f.io.indexAppends + f.io.indexDiscards;
   D3DDDIARG_DRAWINDEXEDPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST; draw.PrimitiveCount = 1;
   const auto gather = [&](UINT slots, UINT packedStride) {
      // Count changed bytes in the actual IA backing, including any ring padding.
      for (auto &[resource, bytes] : f.io.memory)
         if (resource->bind == D3D10_DDI_BIND_VERTEX_BUFFER && resource->usage == D3D10_DDI_USAGE_DYNAMIC)
            std::fill(bytes.begin(), bytes.end(), 0xcd);
      const UINT before = f.io.draws;
      CHECK(t.pfnDrawIndexedPrimitive(d,&draw) == S_OK && f.io.draws == before + 1);
      CHECK(indexMaps == f.io.indexAppends + f.io.indexDiscards);
      const auto &buf = f.io.memory.at(f.device.vb[0].buffer);
      for (UINT i = 0; i < slots; ++i) {
         const auto &vb = f.device.vb[i];
         CHECK(vb.buffer == f.device.vb[0].buffer && vb.stride == packedStride);
         CHECK(vb.offset + 3 * packedStride <= buf.size());
         CHECK(std::all_of(buf.begin() + vb.offset, buf.begin() + vb.offset + 3 * packedStride,
                           [](BYTE b){ return b == 0x5a; }));
      }
      const size_t written = size_t(std::count(buf.begin(), buf.end(), BYTE(0x5a)));
      CHECK(written == size_t(slots) * 3 * packedStride);
      std::printf("PASS: sparse DIP vertices=%u streams=%u Draw(3) VB payload=%zu bytes, no IB map\n",
                  draw.NumVertices, slots, written);
   };
   draw.NumVertices = 65536;
   std::vector<BYTE> borrowed(size_t(draw.NumVertices) * 12, 0x5a);
   D3DDDIARG_SETSTREAMSOURCEUM stream{0,12};
   CHECK(t.pfnSetStreamSourceUm(d,&stream,borrowed.data()) == S_OK);
   gather(1,12);

   draw.NumVertices = 1u << 20;
#ifdef _WIN64
   // Reserve the actual 4 GiB address range. Only the three selected records
   // are accessible, so a speculative window read would hit an unmapped page.
   const size_t wideSize = size_t(draw.NumVertices) * 4096;
   CHECK(wideSize > UINT_MAX);
   auto *wide = static_cast<BYTE *>(VirtualAlloc(nullptr,wideSize,MEM_RESERVE,PAGE_NOACCESS));
   CHECK(wide && VirtualAlloc(wide,3 * 4096,MEM_COMMIT,PAGE_READWRITE) == wide);
   std::memset(wide,0x5a,3 * 4096);
   stream.Stride = 4096;
   CHECK(t.pfnSetStreamSourceUm(d,&stream,wide) == S_OK);
   gather(1,12);
   CHECK(t.pfnSetStreamSourceUm(d,&stream,nullptr) == S_OK && VirtualFree(wide,0,MEM_RELEASE));
#endif
   // Zero-stride inputs keep the source addressable on x86 as well. The two
   // 2048-byte upload extents sum to exactly 4 GiB over the declared window.
   const D3DDDIVERTEXELEMENT wideDecl[]{
      {0,2036,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
      {1,2040,D3DDECLTYPE_FLOAT2,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0},
   };
   D3DDDIARG_CREATEVERTEXSHADERDECL layout{}; layout.NumVertexElements = 2;
   CHECK(t.pfnCreateVertexShaderDecl(d,&layout,wideDecl) == S_OK && t.pfnSetVertexShaderDecl(d,layout.ShaderHandle) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(d,twoInputShader) == S_OK);
   std::array<BYTE,2048> constant; constant.fill(0x5a);
   for (UINT slot = 0; slot < 2; ++slot) {
      stream = {slot,0};
      CHECK(t.pfnSetStreamSourceUm(d,&stream,constant.data()) == S_OK);
   }
   CHECK(uint64_t(draw.NumVertices) * (2 * constant.size()) == uint64_t(UINT_MAX) + 1);
   gather(2,2048);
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
   const D3DDDIARG_SETSTREAMSOURCEFREQ geom{0,D3DSTREAMSOURCE_INDEXEDDATA | 2}, rate{1,D3DSTREAMSOURCE_INSTANCEDATA | 1u};
   CHECK(t.pfnSetStreamSourceFreq(d,&geom) == S_OK && t.pfnSetStreamSourceFreq(d,&rate) == S_OK);
   indexed.PrimitiveType = D3DPT_TRIANGLELIST; windowDraw.instances = 2;
   CHECK(t.pfnSetIndicesUm(d,4,list32) == S_OK && t.pfnDrawIndexedPrimitive(d,&indexed) == S_OK);
   if (windowDraw.capture) { CHECK(!std::fclose(windowDraw.capture)); windowDraw.capture = nullptr; }
   CHECK(windowDraw.draws == 9);
   if (optimized) sparse_index_windows(f, v.ShaderHandle, inst.ShaderHandle, decl.ShaderHandle);
}
