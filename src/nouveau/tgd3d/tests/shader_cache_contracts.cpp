/* SPDX-License-Identifier: MIT
 * Real Windows cache files and separate processes; Vulkan is substituted.
 */
#include "tgd3d_shader_shortcut.h"
#include <thread>
#include "util/disk_cache.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static unsigned spvCalls, binaryCalls, destroyed;
static VkResult binaryResult = VK_SUCCESS, exportResult = VK_SUCCESS;
static const uint32_t opaque[] = {0x54475348, 1, 2, 3, 4, 5, 6, 7};

static Shader fresh_shader(Device &dev)
{
   Shader shader;
   shader.dev = &dev;
   shader.stage = STAGE_VS;
   return shader;
}

/* A small synthetic container distinguishes source keys. The Vulkan mock
 * receives the real frontend SPIR-V from the main test. */
static const std::vector<uint8_t> vertexSource = {'D', 'X', 'B', 'C', 9};

static void sample_reflection(Shader &shader)
{
   shader.reflected = true;
   shader.cbMask = 1u << 13;
   shader.samplerMask = 1u << 3;
   shader.inputRegisters = 3;
   shader.srvMask[2] = 3;
   shader.srvBufferMask[2] = 1; // typed buffer in slot 64
   shader.srvKind[65] = 5;      // 2D image
   shader.usesTexelBuffers = true;
}

static void shortcut_child(Device &dev, const VkShaderCreateInfoEXT &info, VkShaderEXT first)
{
   auto probe = [&]() {
      Shader shader = fresh_shader(dev);
      GraphicsShaderShortcut key;
      CHECK(lookup_graphics_shader(&shader, 0, nullptr, vertexSource, key));
      CHECK(key.source == &shader && !shader.reflected);
   };
   std::thread reader(probe);
   probe();
   reader.join();
   Shader shader = fresh_shader(dev);
   GraphicsShaderShortcut key;
   CHECK(lookup_graphics_shader(&shader, 0, nullptr, vertexSource, key));
   VkShaderEXT next = VK_NULL_HANDLE;
   CHECK(import_graphics_shader(key, info, &next) == VK_SUCCESS && next && next != first);
   CHECK(shader.reflected && shader.cbMask == (1u << 13) && shader.samplerMask == (1u << 3));
   CHECK(shader.srvMask[2] == 3 && shader.srvBufferMask[2] == 1 && shader.srvKind[65] == 5);
   CHECK(shader.inputRegisters == 3 && !shader.outputRegisters && shader.usesTexelBuffers);
   CHECK(binaryCalls == 2 && !spvCalls);
}

static void shortcut_failures(Device &dev, const VkShaderCreateInfoEXT &info)
{
   auto cache = dev.adapter->vk.shaderCache;
   Shader shader = fresh_shader(dev);
   GraphicsShaderShortcut alias;
   auto lookup = [&]() { return lookup_graphics_shader(&shader, 0, nullptr, vertexSource, alias); };
   CHECK(lookup());
   for (auto error : {VK_ERROR_DEVICE_LOST, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
      VkShaderEXT handle = VK_NULL_HANDLE;
      const auto prior = spvCalls;
      binaryResult = error;
      CHECK(import_graphics_shader(alias, info, &handle) == error && !handle);
      CHECK(!shader.reflected && !shader.cbMask && spvCalls == prior);
   }
   binaryResult = VK_SUCCESS;
   CHECK(!lookup_graphics_shader(&shader, 1, nullptr, vertexSource, alias) && !alias.source);
   StreamOutput so;
   CHECK(!lookup_graphics_shader(&shader, 0, &so, vertexSource, alias) && !alias.source);
   shader.stage = STAGE_CS;
   CHECK(!lookup() && !alias.source);
   shader.stage = STAGE_PS;
   CHECK(!lookup() && alias.source);
   shader.stage = STAGE_VS;
   CHECK(!lookup_graphics_shader(&shader, 0, nullptr, {'z'}, alias));
   ++dev.adapter->vk.caps.cbSlots;
   CHECK(!lookup());
   --dev.adapter->vk.caps.cbSlots;
   shader.reflected = true;
   CHECK(!lookup() && !alias.source);
   shader.reflected = false;
   dev.adapter->vk.graphicsShaderShortcut = false;
   CHECK(!lookup() && !alias.source);
   dev.adapter->vk.graphicsShaderShortcut = true;
   CHECK(lookup());
   auto original = alias.record;
   auto replace = [&](const void *data, size_t bytes) {
      disk_cache_remove(cache, alias.key);
      disk_cache_put(cache, alias.key, data, bytes, nullptr);
      disk_cache_wait_for_idle(cache);
   };
   replace(&original, sizeof(original) - 1);
   CHECK(!lookup() && !shader.reflected);
   auto bad = original;
   bad.srvBufferMask[3] = 4;
   replace(&bad, sizeof(bad));
   CHECK(!lookup());
   disk_cache_remove(cache, alias.key);
   CHECK(!lookup());
   sample_reflection(shader);
   shader.uavMask = 1;
   VkShaderEXT handle = VK_NULL_HANDLE;
   CHECK(create_shader_cached(&dev, info, &handle, nullptr, &alias) == VK_SUCCESS);
   disk_cache_wait_for_idle(cache);
   shader = fresh_shader(dev);
   CHECK(!lookup());
   replace(&original, sizeof(original));
   CHECK(lookup());
   binaryResult = VK_INCOMPATIBLE_SHADER_BINARY_EXT;
   CHECK(import_graphics_shader(alias, info, &handle) == VK_INCOMPATIBLE_SHADER_BINARY_EXT);
   binaryResult = VK_SUCCESS;
   CHECK(!shader.reflected && !shader.cbMask);
   CHECK(import_graphics_shader(alias, info, &handle) == VK_INCOMPATIBLE_SHADER_BINARY_EXT);
   sample_reflection(shader);
   CHECK(create_shader_cached(&dev, info, &handle, nullptr, &alias) == VK_SUCCESS && handle);
   disk_cache_wait_for_idle(cache);
   shader = fresh_shader(dev);
   CHECK(lookup() && import_graphics_shader(alias, info, &handle) == VK_SUCCESS && shader.reflected);
   std::puts("PASS: graphics shader alias scope, key inputs, corruption, eviction and Vulkan errors");
}

void shader_cache_contracts(bool child)
{
   wchar_t root[MAX_PATH], temp[MAX_PATH];
   if (!child) {
      CHECK(GetTempPathW(MAX_PATH, temp));
      CHECK(swprintf(root, MAX_PATH, L"%lstgd3d-cache-%lu-%llu", temp,
         GetCurrentProcessId(), (unsigned long long)GetTickCount64()) > 0);
      CHECK(CreateDirectoryW(root, nullptr));
      CHECK(SetEnvironmentVariableW(L"MESA_SHADER_CACHE_DIR", root));
      CHECK(SetEnvironmentVariableW(L"MESA_SHADER_CACHE_DISABLE", L"false"));
   }
   VkPhysicalDeviceShaderObjectPropertiesEXT props = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_PROPERTIES_EXT};
   memset(props.shaderBinaryUUID, 0x11, VK_UUID_SIZE);
   Adapter adapter;
   adapter.vk.shaderCache = create_shader_cache(props);
   CHECK(adapter.vk.shaderCache);
   Device dev;
   dev.adapter = &adapter;
   dev.caps = &adapter.vk.caps;
   adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
   dev.vkdev = (VkDevice)(uintptr_t)1;
   dev.vk.CreateShadersEXT = [](VkDevice device, uint32_t count, const VkShaderCreateInfoEXT *info,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1);
      *out = VK_NULL_HANDLE;
      if (info->codeType == VK_SHADER_CODE_TYPE_BINARY_EXT) {
         ++binaryCalls;
         CHECK(!((uintptr_t)info->pCode & 15) && info->codeSize == sizeof(opaque));
         CHECK(!memcmp(info->pCode, opaque, sizeof(opaque)));
         if (binaryResult != VK_SUCCESS)
            return binaryResult;
      } else {
         ++spvCalls;
         CHECK(info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT);
         CHECK(static_cast<const uint32_t *>(info->pCode)[0] == 0x07230203);
      }
      *out = (VkShaderEXT)((uintptr_t)device * 100 + spvCalls + binaryCalls);
      return VK_SUCCESS;
   };
   dev.vk.GetShaderBinaryDataEXT = [](VkDevice, VkShaderEXT, size_t *size, void *data) VKAPI_CALL {
      if (exportResult != VK_SUCCESS)
         return exportResult;
      if (data) {
         CHECK(!((uintptr_t)data & 15) && *size >= sizeof(opaque));
         memcpy(data, opaque, sizeof(opaque));
      }
      *size = sizeof(opaque);
      return VK_SUCCESS;
   };
   dev.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT shader, const VkAllocationCallbacks *) VKAPI_CALL {
      CHECK(shader); ++destroyed;
   };
   /* Use the real frontend's VS emitted earlier in this executable. */
   FILE *file = fopen("tgd3d-vs.spv", "rb"); CHECK(file);
   CHECK(!fseek(file, 0, SEEK_END)); const long length = ftell(file);
   CHECK(length >= 20 && !(length & 3) && !fseek(file, 0, SEEK_SET));
   std::vector<uint32_t> code(length / 4);
   CHECK(fread(code.data(), 1, length, file) == (size_t)length && !fclose(file));
   VkDescriptorSetLayout layouts[SET_COUNT] = {};
   VkShaderCreateInfoEXT info = {VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT};
   info.stage = VK_SHADER_STAGE_VERTEX_BIT;
   info.nextStage = VK_SHADER_STAGE_FRAGMENT_BIT;
   info.codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT;
   info.codeSize = length; info.pCode = code.data(); info.pName = "main";
   info.setLayoutCount = SET_COUNT; info.pSetLayouts = layouts;
   VkShaderEXT first, next;
   adapter.vk.graphicsShaderShortcut = true;
   Shader initial = fresh_shader(dev);
   GraphicsShaderShortcut alias;
   if (!child) {
      CHECK(!lookup_graphics_shader(&initial, 0, nullptr, vertexSource, alias) && alias.source == &initial);
      sample_reflection(initial);
   }
   CHECK(create_shader_cached(&dev, info, &first, nullptr, child ? nullptr : &alias) == VK_SUCCESS);
   if (child) {
      CHECK(binaryCalls == 1 && spvCalls == 0);
      shortcut_child(dev, info, first);
      adapter.vk.close();
      std::puts("PASS: tgd3d binary cache hit in a fresh process (CPU control)");
      return;
   }
   CHECK(spvCalls == 1 && binaryCalls == 0);
   adapter.vk.close(); /* waits for the copied CPU blob, without retaining a Vulkan handle */
   wchar_t exe[MAX_PATH], command[MAX_PATH + 64];
   CHECK(GetModuleFileNameW(nullptr, exe, MAX_PATH));
   CHECK(swprintf(command, MAX_PATH + 64, L"\"%ls\" --shader-cache-child", exe) > 0);
   STARTUPINFOW startup = {}; startup.cb = sizeof(startup);
   PROCESS_INFORMATION process = {};
   CHECK(CreateProcessW(exe, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process));
   CHECK(WaitForSingleObject(process.hProcess, 30000) == WAIT_OBJECT_0);
   DWORD status; CHECK(GetExitCodeProcess(process.hProcess, &status) && !status);
   CloseHandle(process.hThread); CloseHandle(process.hProcess);
   adapter.vk.shaderCache = create_shader_cache(props); CHECK(adapter.vk.shaderCache);
   dev.vkdev = (VkDevice)(uintptr_t)2;
   CHECK(create_shader_cached(&dev, info, &next) == VK_SUCCESS && next != first);
   CHECK(spvCalls == 1 && binaryCalls == 1);
   binaryResult = VK_INCOMPATIBLE_SHADER_BINARY_EXT;
   CHECK(create_shader_cached(&dev, info, &next) == VK_SUCCESS);
   CHECK(spvCalls == 2 && binaryCalls == 2);
   disk_cache_wait_for_idle(adapter.vk.shaderCache);
   for (VkResult error : {VK_ERROR_DEVICE_LOST, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
      binaryResult = error;
      CHECK(create_shader_cached(&dev, info, &next) == error && !next);
      CHECK(spvCalls == 2);
   }
   binaryResult = VK_SUCCESS;
   ++code[3]; /* a distinct SPIR-V bound changes the key */
   CHECK(create_shader_cached(&dev, info, &next) == VK_SUCCESS && spvCalls == 3);
   --code[3];
   info.nextStage |= VK_SHADER_STAGE_GEOMETRY_BIT;
   CHECK(create_shader_cached(&dev, info, &next) == VK_SUCCESS && spvCalls == 4);
   info.nextStage = VK_SHADER_STAGE_FRAGMENT_BIT;
   adapter.vk.close();
   ++props.shaderBinaryVersion;
   adapter.vk.shaderCache = create_shader_cache(props);
   CHECK(create_shader_cached(&dev, info, &next) == VK_SUCCESS && spvCalls == 5);
   adapter.vk.close();
   ++props.shaderBinaryUUID[0];
   adapter.vk.shaderCache = create_shader_cache(props);
   exportResult = VK_ERROR_OUT_OF_HOST_MEMORY;
   CHECK(create_shader_cached(&dev, info, &next) == VK_SUCCESS && spvCalls == 6);
   CHECK(create_shader_cached(&dev, info, &next) == VK_SUCCESS && spvCalls == 7);
   exportResult = VK_ERROR_DEVICE_LOST;
   CHECK(create_shader_cached(&dev, info, &next) == VK_ERROR_DEVICE_LOST && !next);
   CHECK(spvCalls == 8 && destroyed == 1);
   adapter.vk.close();
   CHECK(create_shader_cached(&dev, info, &next) == VK_SUCCESS && spvCalls == 9);
   exportResult = VK_SUCCESS;
   --props.shaderBinaryUUID[0];
   --props.shaderBinaryVersion;
   adapter.vk.shaderCache = create_shader_cache(props);
   CHECK(adapter.vk.shaderCache);
   shortcut_failures(dev, info);
   adapter.vk.close();
   std::puts("PASS: binary cache cold/warm devices, SPIR-V/stage/driver keys, incompatible fallback, OOM/loss propagation and optional export failure (CPU control)");
}
