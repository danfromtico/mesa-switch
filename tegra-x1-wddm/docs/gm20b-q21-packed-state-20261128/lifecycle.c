/* SPDX-License-Identifier: MIT
 * Calls the actual NVK lifecycle and private receiver on the owned test device. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "vk_internal_exts.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define PROC(type, name, expr) type name=(type)(expr);CHECK(name)
#define D(name) PROC(PFN_vk##name,name,gipa(instance,"vk" #name))
int wmain(int argc,wchar_t **argv)
{
 CHECK(argc==2);
 HMODULE module=LoadLibraryExW(argv[1],NULL,LOAD_WITH_ALTERED_SEARCH_PATH);CHECK(module);
 PROC(PFN_vkGetInstanceProcAddr,gipa,GetProcAddress(module,"vk_icdGetInstanceProcAddr"));
 PROC(PFN_vkCreateInstance,CreateInstance,gipa(VK_NULL_HANDLE,"vkCreateInstance"));
 VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.pApplicationName="q21-lifecycle",.pEngineName="tgd3d",.apiVersion=VK_API_VERSION_1_3};
 struct nvk_embedded_instance_info embedded={VK_STRUCTURE_TYPE_NVK_EMBEDDED_INSTANCE_INFO_MESA,NULL,true};
 VkInstanceCreateInfo info={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pNext=&embedded,.pApplicationInfo=&app};
 VkInstance instance=VK_NULL_HANDLE;CHECK(CreateInstance(&info,NULL,&instance)==VK_SUCCESS);
 D(DestroyInstance);D(EnumeratePhysicalDevices);D(GetPhysicalDeviceProperties);D(GetPhysicalDeviceQueueFamilyProperties);D(CreateDevice);D(GetDeviceProcAddr);
 uint32_t count=8;VkPhysicalDevice devices[8];CHECK(EnumeratePhysicalDevices(instance,&count,devices)==VK_SUCCESS&&count>0);
 VkPhysicalDevice physical=VK_NULL_HANDLE;
 for(uint32_t i=0;i<count;i++){VkPhysicalDeviceProperties p;GetPhysicalDeviceProperties(devices[i],&p);if(p.vendorID==0x10de)physical=devices[i];}
 CHECK(physical);
 VkQueueFamilyProperties families[16];uint32_t family_count=16;GetPhysicalDeviceQueueFamilyProperties(physical,&family_count,families);
 uint32_t family=~0u;for(uint32_t i=0;i<family_count;i++)if(families[i].queueFlags&VK_QUEUE_GRAPHICS_BIT){family=i;break;}CHECK(family!=~0u);
 float priority=1.0f;VkDeviceQueueCreateInfo qi={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueFamilyIndex=family,.queueCount=1,.pQueuePriorities=&priority};
 struct nvk_tgd3d_state_api api={.version=NVK_TGD3D_STATE_VERSION,.size=sizeof(api)};
 struct nvk_tgd3d_state_query query={VK_STRUCTURE_TYPE_NVK_TGD3D_STATE_QUERY_MESA,NULL,&api};
 VkDeviceCreateInfo di={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.pNext=&query,.queueCreateInfoCount=1,.pQueueCreateInfos=&qi};
 VkDevice device=VK_NULL_HANDLE;CHECK(CreateDevice(physical,&di,NULL,&device)==VK_SUCCESS);
 CHECK(api.owner==device&&api.groups==NVK_TGD3D_STATE_RASTER_BIT&&api.set_raster);
#undef D
#define D(name) PROC(PFN_vk##name,name,GetDeviceProcAddr(device,"vk" #name))
 D(DestroyDevice);D(CreateCommandPool);D(DestroyCommandPool);D(AllocateCommandBuffers);D(BeginCommandBuffer);D(EndCommandBuffer);D(ResetCommandBuffer);D(GetDeviceQueue);D(QueueSubmit);D(CreateFence);D(DestroyFence);D(ResetFences);D(WaitForFences);D(DeviceWaitIdle);
 VkCommandPoolCreateInfo pi={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,.queueFamilyIndex=family};
 VkCommandPool pool;CHECK(CreateCommandPool(device,&pi,NULL,&pool)==VK_SUCCESS);
 VkCommandBufferAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};
 VkCommandBuffer cmd;CHECK(AllocateCommandBuffers(device,&ai,&cmd)==VK_SUCCESS);
 VkFenceCreateInfo fi={.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};VkFence fence;CHECK(CreateFence(device,&fi,NULL,&fence)==VK_SUCCESS);
 VkQueue queue;GetDeviceQueue(device,family,0,&queue);
 struct nvk_tgd3d_raster_state state={.version=NVK_TGD3D_STATE_VERSION,.size=sizeof(state),.groups=NVK_TGD3D_STATE_RASTER_BIT,.depth_clip_enable=1};
 CHECK(!api.set_raster(device,cmd,sizeof(state),&state));
 for(unsigned i=0;i<4;i++){
  VkCommandBufferBeginInfo bi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};CHECK(BeginCommandBuffer(cmd,&bi)==VK_SUCCESS);
  state.cull_mode=i;CHECK(api.set_raster(device,cmd,sizeof(state),&state));
  state.version++;CHECK(!api.set_raster(device,cmd,sizeof(state),&state));state.version--;
  CHECK(api.set_raster(device,cmd,sizeof(state),&state));
  CHECK(EndCommandBuffer(cmd)==VK_SUCCESS);CHECK(!api.set_raster(device,cmd,sizeof(state),&state));
  VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&cmd};
  CHECK(QueueSubmit(queue,1,&si,fence)==VK_SUCCESS);
  CHECK(WaitForFences(device,1,&fence,VK_TRUE,20000000000ull)==VK_SUCCESS);
  CHECK(!api.set_raster(device,cmd,sizeof(state),&state));
  CHECK(ResetFences(device,1,&fence)==VK_SUCCESS);
  CHECK(ResetCommandBuffer(cmd,0)==VK_SUCCESS);CHECK(!api.set_raster(device,cmd,sizeof(state),&state));
 }
 CHECK(DeviceWaitIdle(device)==VK_SUCCESS);
 const char *names[]={"libvulkan_nouveau.dll","tg_nvk_arm64.dll","tg_nvk_x64.dll"};
 for(unsigned i=0;i<3;i++){HMODULE h=GetModuleHandleA(names[i]);if(h){char path[32768];CHECK(GetModuleFileNameA(h,path,sizeof(path)));printf("loaded %s\n",path);}}
 DestroyFence(device,fence,NULL);DestroyCommandPool(device,pool,NULL);DestroyDevice(device,NULL);DestroyInstance(instance,NULL);FreeLibrary(module);
 puts("lifecycle accepted 8 rejected 17 completed submissions 4 reset 4 normal cleanup");
 return 0;
}
