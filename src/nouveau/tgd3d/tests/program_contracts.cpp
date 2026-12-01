/* SPDX-License-Identifier: MIT
 * Production interning/creation/retirement with a counting Vulkan backend.
 * No GPU execution; native image acceptance is a separate hardware fixture.
 */
#include "tgd3d_shader_shortcut.h"
#include "gallium/targets/d3d10umd/tests/tri_vs_4_0.h"
#include <atomic>
#include <thread>
#include <cstdio>
#include <cstdlib>

using namespace tgd3d;
void program_fail_new_after(int count);
static std::atomic<unsigned> checks, creates, imports, destroys;
static VkResult backendResult = VK_SUCCESS, exportResult = VK_SUCCESS;
static uint64_t completed;
static const uint32_t spv[] = {0x07230203, 0x10000, 0, 8, 0};
static const uint32_t binary[] = {0x12345678, 1, 2, 3, 4, 5, 6, 7};
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

struct Fixture {
   Adapter adapter;
   Device dev;
   Shader source;
   VkShaderCreateInfoEXT info{VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT};
   Fixture() {
      dev.adapter = &adapter; dev.caps = &adapter.vk.caps;
      dev.vkdev = (VkDevice)(uintptr_t)1;
      dev.fence = (VkSemaphore)(uintptr_t)1;
      adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
      adapter.vk.shaderProgramInterning = true;
      source.dev = &dev; source.reflected = true;
      info.stage = VK_SHADER_STAGE_VERTEX_BIT; info.nextStage = VK_SHADER_STAGE_FRAGMENT_BIT;
      info.codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT; info.codeSize = sizeof(spv); info.pCode = spv;
      info.setLayoutCount = SET_COUNT; info.pSetLayouts = dev.setLayouts; info.pName = "main";
      dev.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info,
                                  const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
         CHECK(count == 1); *out = VK_NULL_HANDLE;
         if (backendResult != VK_SUCCESS) return backendResult;
         if (info->codeType == VK_SHADER_CODE_TYPE_BINARY_EXT) {
            ++imports; CHECK(!((uintptr_t)info->pCode & 15));
            CHECK(info->codeSize == sizeof(binary) && !memcmp(info->pCode, binary, sizeof(binary)));
         }
         *out = (VkShaderEXT)(uintptr_t)(++creates);
         return VK_SUCCESS;
      };
      dev.vk.GetShaderBinaryDataEXT = [](VkDevice, VkShaderEXT, size_t *size, void *data) VKAPI_CALL {
         if (exportResult != VK_SUCCESS) return exportResult;
         if (data) { CHECK(*size >= sizeof(binary)); memcpy(data, binary, sizeof(binary)); }
         *size = sizeof(binary); return VK_SUCCESS;
      };
      dev.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT h, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(h); ++destroys;
      };
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
         *out = completed; return VK_SUCCESS;
      };
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY { CHECK(false); };
   }
   ~Fixture() { CHECK(dev.shaderPrograms.empty() && !dev.retiredShaderPrograms); adapter.vk.close(); }
   VkResult create(ShaderProgram **program, VkShaderEXT *handle, uint64_t variant = 0,
                   const StreamOutput *so = nullptr) {
      ShaderProgramRequest request{&source, variant, so, program};
      return create_shader_cached(&dev, info, handle, source.stage == STAGE_CS ? &source : nullptr,
                                  nullptr, &request);
   }
   void release(ShaderProgram *p, uint64_t seq = 0) { release_shader_program(&dev, p, seq); }
   void drain() { retire(&dev, true); }
};

static void program_keys_and_lifetime()
{
   Fixture f;
   ShaderProgram *a, *b; VkShaderEXT ha, hb;
   const unsigned before = creates;
   CHECK(f.create(&a, &ha) == VK_SUCCESS);
   CHECK(f.create(&b, &hb) == VK_SUCCESS && a == b && ha == hb && creates == before + 1);
   // Releasing the earlier user does not enqueue or destroy a live program.
   f.release(a, 10); CHECK(!f.dev.retiredShaderPrograms);
   f.release(b, 7); CHECK(f.dev.shaderPrograms.empty());
   const unsigned oldDestroyed = destroys;
   completed = 9; retire(&f.dev); CHECK(destroys == oldDestroyed);
   // A zero-ref program cannot be resurrected while its old commands retire.
   CHECK(f.create(&a, &ha) == VK_SUCCESS && creates == before + 2);
   completed = 10; retire(&f.dev); CHECK(destroys == oldDestroyed + 1);
   auto separate = [&](uint64_t variant = 0, const StreamOutput *so = nullptr) {
      CHECK(f.create(&b, &hb, variant, so) == VK_SUCCESS && b != a && hb != ha);
      f.release(b); f.drain();
   };
   separate(1);
   separate(UINT64_C(3) << 32); // PS four-sample storage must not alias single-sample identity
   separate(UINT64_C(7) << 32);
   StreamOutput so; so.stride = 4; so.fields = {{0, 1, 0}}; separate(0, &so);
   ++f.adapter.vk.shaderBinaryUUID[0]; separate(); --f.adapter.vk.shaderBinaryUUID[0];
   ++f.adapter.vk.shaderBinaryVersion; separate(); --f.adapter.vk.shaderBinaryVersion;
   ++f.adapter.vk.caps.driverUUID[0]; separate(); --f.adapter.vk.caps.driverUUID[0];
   f.adapter.vk.caps.roundRTZ = true; separate(); f.adapter.vk.caps.roundRTZ = false;
   ++f.adapter.vk.caps.cbSlots; separate(); --f.adapter.vk.caps.cbSlots;
   f.source.cbMask = 1; separate(); f.source.cbMask = 0;
   f.source.srvKind[0] = 5; separate(); f.source.srvKind[0] = 0;
   f.info.nextStage |= VK_SHADER_STAGE_GEOMETRY_BIT; separate(); f.info.nextStage = VK_SHADER_STAGE_FRAGMENT_BIT;
   f.info.flags = VK_SHADER_CREATE_LINK_STAGE_BIT_EXT; separate(); f.info.flags = 0;
   f.source.bindings = {{1, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0}}; separate(); f.source.bindings.clear();
   uint32_t changed[5]; memcpy(changed, spv, sizeof(spv)); ++changed[3];
   f.info.pCode = changed; separate(); f.info.pCode = spv;
   CHECK(f.create(&b, &hb) == VK_SUCCESS && a == b); f.release(b);
   // Simulate a digest collision by placing a different complete key in the
   // same bucket. Production lookup must still compare metadata and bytes.
   uint64_t hashA = f.dev.shaderPrograms.begin()->first;
   f.info.pCode = changed; CHECK(f.create(&b, &hb) == VK_SUCCESS);
   for (auto it = f.dev.shaderPrograms.begin(); it != f.dev.shaderPrograms.end();)
      if (it->second == a) it = f.dev.shaderPrograms.erase(it); else ++it;
   f.dev.shaderPrograms.emplace(hashA, b);
   f.info.pCode = spv; ShaderProgram *c; VkShaderEXT hc;
   CHECK(f.create(&c, &hc) == VK_SUCCESS && c != b && hc != hb);
   // emplace can rehash; find the injected pair again instead of retaining its iterator.
   auto range = f.dev.shaderPrograms.equal_range(hashA);
   for (auto it = range.first; it != range.second;) {
      if (it->second == b) it = f.dev.shaderPrograms.erase(it); else ++it;
   }
   f.release(a); f.release(b); f.release(c); f.drain();
   Fixture other; ShaderProgram *p; VkShaderEXT h;
   CHECK(f.create(&a, &ha) == VK_SUCCESS && other.create(&p, &h) == VK_SUCCESS && p != a && h != ha);
   other.release(p); other.drain(); f.release(a); f.drain();
}

static void program_concurrency_and_failures()
{
   Fixture f;
   constexpr unsigned n = 8;
   ShaderProgram *programs[n]{}; VkShaderEXT handles[n]{};
   const unsigned before = creates;
   std::thread workers[n];
   for (unsigned i = 0; i < n; i++)
      workers[i] = std::thread([&, i]() { CHECK(f.create(&programs[i], &handles[i]) == VK_SUCCESS); });
   for (auto &t : workers) t.join();
   CHECK(creates == before + 1);
   for (unsigned i = 0; i < n; i++) { CHECK(programs[i] == programs[0]); f.release(programs[i], i); }
   completed = n - 2; const unsigned prior = destroys; retire(&f.dev); CHECK(destroys == prior);
   completed = n - 1; retire(&f.dev); CHECK(destroys == prior + 1);
   for (auto result : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_DEVICE_LOST}) {
      backendResult = result; ShaderProgram *p; VkShaderEXT h;
      CHECK(f.create(&p, &h) == result && !p && !h && f.dev.shaderPrograms.empty());
   }
   backendResult = VK_SUCCESS;
   unsigned oomPoints = 0;
   for (int i = 0; i < 64; i++) {
      Fixture fresh; ShaderProgram *p; VkShaderEXT h;
      const unsigned c = creates, d = destroys;
      program_fail_new_after(i);
      VkResult result = fresh.create(&p, &h);
      program_fail_new_after(-1);
      if (result == VK_SUCCESS) {
         // Last release needs no heap allocation, even when the next new fails.
         program_fail_new_after(0); fresh.release(p); program_fail_new_after(-1);
         fresh.drain(); break;
      }
      ++oomPoints;
      CHECK(result == VK_ERROR_OUT_OF_HOST_MEMORY && !p && !h && fresh.dev.shaderPrograms.empty());
      CHECK(creates - c == destroys - d);
   }
   CHECK(oomPoints >= 4 && oomPoints < 64);
   ShaderProgram *p; VkShaderEXT h;
   CHECK(f.create(&p, &h) == VK_SUCCESS);
   f.release(p, 2); f.dev.lost = DXGI_ERROR_DEVICE_REMOVED;
   completed = 100; retire(&f.dev); CHECK(f.dev.retiredShaderPrograms);
   f.drain(); f.dev.lost = S_OK;
   CHECK(f.create(&p, &h) == VK_SUCCESS);
   seal_shader_programs(&f.dev);
   ShaderProgram *rejected; VkShaderEXT rejectedHandle;
   CHECK(f.create(&rejected, &rejectedHandle) == VK_ERROR_DEVICE_LOST && !rejected && !rejectedHandle);
   f.release(p); f.drain(); destroy_shader_programs(&f.dev);
   // Reuse the same storage for a new device lifetime: the old index is gone.
   alignas(Fixture) uint8_t storage[sizeof(Fixture)];
   auto *one = new (storage) Fixture;
   CHECK(one->create(&p, &h) == VK_SUCCESS); VkShaderEXT old = h;
   one->release(p); one->drain(); one->~Fixture();
   auto *two = new (storage) Fixture;
   CHECK(two->create(&p, &h) == VK_SUCCESS && h != old);
   two->release(p); two->drain(); two->~Fixture();
   std::printf("PASS: program concurrency, %u allocation-failure points, device loss/seal/generation and fence retirement\n", oomPoints);
}

static void program_binary_alias(bool directImport)
{
   Fixture f;
   f.adapter.vk.nativeShaderImport = directImport;
   VkPhysicalDeviceShaderObjectPropertiesEXT props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_PROPERTIES_EXT};
   const uint64_t unique = (uint64_t(GetCurrentProcessId()) << 32) | GetTickCount();
   memcpy(props.shaderBinaryUUID, &unique, sizeof(unique)); props.shaderBinaryVersion = 22 + directImport;
   f.adapter.vk.shaderCache = create_shader_cache(props); CHECK(f.adapter.vk.shaderCache);
   f.adapter.vk.graphicsShaderShortcut = true;
   const std::vector<uint8_t> source = {'D', 'X', 'B', 'C', 22};
   GraphicsShaderShortcut shortcut;
   CHECK(!lookup_graphics_shader(&f.source, 0, nullptr, source, shortcut));
   ShaderProgram *a, *b; VkShaderEXT ha, hb;
   ShaderProgramRequest request{&f.source, 0, nullptr, &a};
   const unsigned oldImports = imports, oldCreates = creates;
   CHECK(create_shader_cached(&f.dev, f.info, &ha, nullptr, &shortcut, &request) == VK_SUCCESS);
   disk_cache_wait_for_idle(f.adapter.vk.shaderCache);
   Shader second; second.dev = &f.dev;
   request.source = &second; request.program = &b;
   CHECK(lookup_graphics_shader(&second, 0, nullptr, source, shortcut));
   CHECK(import_graphics_shader(shortcut, f.info, &hb, &request) == VK_SUCCESS);
   CHECK(a == b && ha == hb && second.reflected && imports == oldImports && creates == oldCreates + 1);
   f.release(a); f.release(b); f.drain();
   second.reflected = false;
   CHECK(lookup_graphics_shader(&second, 0, nullptr, source, shortcut));
   CHECK(import_graphics_shader(shortcut, f.info, &hb, &request) == VK_SUCCESS && imports == oldImports + 1);
   f.release(b); f.drain();
   // The integrated import must unwind both its temporary input and the
   // program publication transaction, including the extra-copy reference.
   unsigned oomPoints = 0;
   for (int i = 0; i < 64; i++) {
      second.reflected = false;
      CHECK(lookup_graphics_shader(&second, 0, nullptr, source, shortcut));
      const unsigned c = creates, d = destroys;
      program_fail_new_after(i);
      VkResult result = import_graphics_shader(shortcut, f.info, &hb, &request);
      program_fail_new_after(-1);
      if (result == VK_SUCCESS) { f.release(b); f.drain(); break; }
      ++oomPoints;
      CHECK(result == VK_ERROR_OUT_OF_HOST_MEMORY && !b && !hb && f.dev.shaderPrograms.empty());
      CHECK(creates - c == destroys - d);
   }
   CHECK(oomPoints >= 4 && oomPoints < 64);
   std::printf("PASS: interned binary %s input, %u allocation-failure points and exact cleanup\n",
               directImport ? "direct" : "copied", oomPoints);
   // An export failure must never publish a half-created program.
   disk_cache_remove(f.adapter.vk.shaderCache, shortcut.record.binaryKey);
   exportResult = VK_ERROR_DEVICE_LOST;
   request.source = &f.source;
   CHECK(create_shader_cached(&f.dev, f.info, &hb, nullptr, nullptr, &request) == VK_ERROR_DEVICE_LOST);
   CHECK(!hb && !b && f.dev.shaderPrograms.empty()); exportResult = VK_SUCCESS;
}

static uint32_t u32(const BYTE *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void program_ddi_ownership()
{
   Fixture f;
   std::vector<UINT> tokens;
   std::vector<D3D10DDIARG_SIGNATURE_ENTRY> input, output;
   for (UINT c = 0; c < u32(g_VS + 28); c++) {
      const BYTE *chunk = g_VS + u32(g_VS + 32 + 4 * c), *data = chunk + 8;
      if (!memcmp(chunk, "SHDR", 4) || !memcmp(chunk, "SHEX", 4)) {
         tokens.resize(u32(chunk + 4) / 4); memcpy(tokens.data(), data, u32(chunk + 4));
      } else if (!memcmp(chunk, "ISGN", 4) || !memcmp(chunk, "OSGN", 4)) {
         auto &entries = chunk[0] == 'I' ? input : output;
         for (UINT i = 0; i < u32(data); i++) {
            const BYTE *e = data + 8 + 24 * i;
            entries.push_back({(D3D10_SB_NAME)u32(e + 8), u32(e + 16), e[20]});
         }
      }
   }
   D3D10DDIARG_STAGE_IO_SIGNATURES sig{input.data(), (UINT)input.size(), output.data(), (UINT)output.size()};
   D3D10DDI_DEVICEFUNCS table{}; shader_fill_table(&table);
   alignas(Shader) BYTE first[sizeof(Shader)], second[sizeof(Shader)];
   const unsigned before = creates;
   table.pfnCreateVertexShader({&f.dev}, tokens.data(), {first}, {}, &sig);
   table.pfnCreateVertexShader({&f.dev}, tokens.data(), {second}, {}, &sig);
   auto *a = reinterpret_cast<Shader *>(first), *b = reinterpret_cast<Shader *>(second);
   CHECK(a->variants.size() == 1 && b->variants.size() == 1);
   CHECK(a->variants[0].program && a->variants[0].program == b->variants[0].program && creates == before + 1);
   VkShaderEXT h = a->variants[0].shader;
   table.pfnVsSetShader({&f.dev}, {first});
   table.pfnDestroyShader({&f.dev}, {first});
   CHECK(!f.dev.stage[STAGE_VS].shader && !f.dev.retiredShaderPrograms);
   table.pfnVsSetShader({&f.dev}, {second}); CHECK(shader_variant(b, 0) == h);
   f.dev.submitted = 5; table.pfnDestroyShader({&f.dev}, {second});
   const unsigned oldDestroyed = destroys;
   completed = 4; retire(&f.dev); CHECK(destroys == oldDestroyed);
   completed = 5; retire(&f.dev); CHECK(destroys == oldDestroyed + 1);
   std::puts("PASS: real DXBC/DDI duplicate objects share one backend program and either owner can be destroyed first");
}

void shader_program_contracts()
{
   program_keys_and_lifetime(); program_concurrency_and_failures();
   program_binary_alias(true); program_binary_alias(false); program_ddi_ownership();
   CHECK(creates == destroys);
   std::printf("PASS: shader program interning %u controls; %u creations, %u exact destructions (CPU substitutes only)\n",
               checks.load(), creates.load(), destroys.load());
}
