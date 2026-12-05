/* SPDX-License-Identifier: MIT
 * Replay the raw bindings emitted by the two DDI fixtures. The frame comparison
 * includes every RGBA byte. Each draw uses its original index width and base.
 */
#include <vulkan/vulkan.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

#ifdef TGD3D_DIRECT_ICD
extern "C" PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);
#define GET_PROC vk_icdGetInstanceProcAddr
#else
#define GET_PROC vkGetInstanceProcAddr
#endif
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
#define LOAD(n) auto n = reinterpret_cast<PFN_vk##n>(GET_PROC(instance, "vk" #n)); REQUIRE(n)
#define OK(x) REQUIRE((x) == VK_SUCCESS)

namespace {
constexpr unsigned extent = 64;
using Frame = std::array<uint8_t, extent * extent * 4>;
struct Draw {
   uint32_t count, instances, width;
   int32_t base;
   uint32_t vertices, strip;
   std::vector<uint8_t> data;
};
bool read_draw(FILE *in, Draw &draw)
{
   uint32_t h[6];
   const size_t n = std::fread(h, 1, sizeof(h), in);
   if (!n) { REQUIRE(std::feof(in)); return false; }
   REQUIRE(n == sizeof(h) && h[0] && h[0] <= 6 && h[1] && h[1] <= 2);
   REQUIRE((h[2] == 0 || h[2] == 2 || h[2] == 4) && h[4] && h[4] <= 6 && h[5] <= 1);
   draw = {h[0],h[1],h[2],int32_t(h[3]),h[4],h[5],{}};
   draw.data.resize(draw.vertices * 12 + draw.count * draw.width + draw.instances * 8);
   REQUIRE(std::fread(draw.data.data(), 1, draw.data.size(), in) == draw.data.size());
   return true;
}
}

int main(int argc, char **argv)
{
   if (argc != 5) return 2;
   FILE *baseline = std::fopen(argv[1],"rb"), *candidate = std::fopen(argv[2],"rb");
   REQUIRE(baseline && candidate);
   VkInstance instance{};
   LOAD(CreateInstance);
   VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_1;
   VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
   OK(CreateInstance(&ici,nullptr,&instance));
   LOAD(EnumeratePhysicalDevices); LOAD(GetPhysicalDeviceQueueFamilyProperties); LOAD(GetPhysicalDeviceProperties);
   LOAD(GetPhysicalDeviceMemoryProperties); LOAD(CreateDevice); LOAD(GetDeviceQueue); LOAD(CreateCommandPool);
   LOAD(AllocateCommandBuffers); LOAD(CreateImage); LOAD(GetImageMemoryRequirements); LOAD(AllocateMemory);
   LOAD(BindImageMemory); LOAD(CreateImageView); LOAD(CreateRenderPass); LOAD(CreateFramebuffer);
   LOAD(CreateBuffer); LOAD(GetBufferMemoryRequirements); LOAD(BindBufferMemory); LOAD(MapMemory);
   LOAD(CreatePipelineLayout); LOAD(CreateShaderModule); LOAD(CreateGraphicsPipelines);
   LOAD(ResetCommandBuffer); LOAD(BeginCommandBuffer); LOAD(CmdBeginRenderPass); LOAD(CmdBindPipeline);
   LOAD(CmdBindVertexBuffers); LOAD(CmdBindIndexBuffer); LOAD(CmdDrawIndexed); LOAD(CmdDraw);
   LOAD(CmdEndRenderPass); LOAD(CmdCopyImageToBuffer); LOAD(CmdPipelineBarrier); LOAD(EndCommandBuffer);
   LOAD(QueueSubmit); LOAD(QueueWaitIdle); LOAD(DestroyPipeline); LOAD(DestroyShaderModule); LOAD(DestroyPipelineLayout);
   LOAD(UnmapMemory); LOAD(DestroyBuffer); LOAD(DestroyFramebuffer); LOAD(DestroyRenderPass); LOAD(DestroyImageView);
   LOAD(DestroyImage); LOAD(FreeMemory); LOAD(DestroyCommandPool); LOAD(DestroyDevice); LOAD(DestroyInstance);

   uint32_t n = 0; OK(EnumeratePhysicalDevices(instance,&n,nullptr)); REQUIRE(n);
   std::vector<VkPhysicalDevice> available(n); OK(EnumeratePhysicalDevices(instance,&n,available.data()));
   const auto phys = available.front();
   VkPhysicalDeviceProperties props{}; GetPhysicalDeviceProperties(phys,&props);
   std::printf("Vulkan device %s\n",props.deviceName);
   GetPhysicalDeviceQueueFamilyProperties(phys,&n,nullptr);
   std::vector<VkQueueFamilyProperties> queues(n); GetPhysicalDeviceQueueFamilyProperties(phys,&n,queues.data());
   uint32_t family = 0; while (family < n && !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
   REQUIRE(family < n);
   float priority = 1;
   VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
   qi.queueFamilyIndex=family; qi.queueCount=1; qi.pQueuePriorities=&priority;
   VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; di.queueCreateInfoCount=1; di.pQueueCreateInfos=&qi;
   VkDevice dev{}; OK(CreateDevice(phys,&di,nullptr,&dev));
   VkQueue queue{}; GetDeviceQueue(dev,family,0,&queue);
   VkPhysicalDeviceMemoryProperties memory{}; GetPhysicalDeviceMemoryProperties(phys,&memory);
   auto allocate = [&](VkMemoryRequirements req, VkMemoryPropertyFlags flags) {
      uint32_t type=0;
      while(type<memory.memoryTypeCount && (!(req.memoryTypeBits & (1u<<type)) ||
            (memory.memoryTypes[type].propertyFlags & flags) != flags)) ++type;
      REQUIRE(type<memory.memoryTypeCount);
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize=req.size; ai.memoryTypeIndex=type;
      VkDeviceMemory mem{}; OK(AllocateMemory(dev,&ai,nullptr,&mem)); return mem;
   };
   VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   cp.queueFamilyIndex=family; cp.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
   VkCommandPool pool{}; OK(CreateCommandPool(dev,&cp,nullptr,&pool));
   VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; ca.commandPool=pool; ca.commandBufferCount=1;
   VkCommandBuffer cmd{}; OK(AllocateCommandBuffers(dev,&ca,&cmd));

   VkImageCreateInfo im{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; im.imageType=VK_IMAGE_TYPE_2D;
   im.format=VK_FORMAT_R8G8B8A8_UNORM; im.extent={extent,extent,1}; im.mipLevels=im.arrayLayers=1;
   im.samples=VK_SAMPLE_COUNT_1_BIT; im.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   VkImage image{}; OK(CreateImage(dev,&im,nullptr,&image));
   VkMemoryRequirements req{}; GetImageMemoryRequirements(dev,image,&req);
   auto imageMemory=allocate(req,0); OK(BindImageMemory(dev,image,imageMemory,0));
   VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; vi.image=image; vi.viewType=VK_IMAGE_VIEW_TYPE_2D;
   vi.format=im.format; vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
   VkImageView view{}; OK(CreateImageView(dev,&vi,nullptr,&view));
   VkAttachmentDescription attachment{}; attachment.format=im.format; attachment.samples=im.samples;
   attachment.loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR; attachment.storeOp=VK_ATTACHMENT_STORE_OP_STORE;
   attachment.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE; attachment.stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
   attachment.finalLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   VkAttachmentReference ref{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription sp{}; sp.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount=1; sp.pColorAttachments=&ref;
   VkSubpassDependency dep{0,VK_SUBPASS_EXTERNAL,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,0};
   VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
   rp.attachmentCount=rp.subpassCount=rp.dependencyCount=1; rp.pAttachments=&attachment; rp.pSubpasses=&sp; rp.pDependencies=&dep;
   VkRenderPass pass{}; OK(CreateRenderPass(dev,&rp,nullptr,&pass));
   VkFramebufferCreateInfo fb{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fb.renderPass=pass; fb.attachmentCount=1; fb.pAttachments=&view;
   fb.width=fb.height=extent; fb.layers=1;
   VkFramebuffer framebuffer{}; OK(CreateFramebuffer(dev,&fb,nullptr,&framebuffer));

   constexpr VkDeviceSize readOffset=256;
   VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size=readOffset+sizeof(Frame);
   bi.usage=VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_INDEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   VkBuffer buffer{}; OK(CreateBuffer(dev,&bi,nullptr,&buffer)); GetBufferMemoryRequirements(dev,buffer,&req);
   auto mem=allocate(req,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   OK(BindBufferMemory(dev,buffer,mem,0)); void *mapped{}; OK(MapMemory(dev,mem,0,VK_WHOLE_SIZE,0,&mapped));
   VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   VkPipelineLayout layout{}; OK(CreatePipelineLayout(dev,&li,nullptr,&layout));
   VkPipelineShaderStageCreateInfo stages[2]{};
   for (unsigned i=0;i<2;++i) {
      std::ifstream file(argv[3+i],std::ios::binary|std::ios::ate); auto bytes=file.tellg(); REQUIRE(bytes>0 && bytes%4==0);
      std::vector<uint32_t> code(size_t(bytes)/4); file.seekg(0); REQUIRE(file.read(reinterpret_cast<char*>(code.data()),bytes));
      VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; sm.codeSize=size_t(bytes); sm.pCode=code.data();
      stages[i].sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; stages[i].pName="main";
      stages[i].stage=i?VK_SHADER_STAGE_FRAGMENT_BIT:VK_SHADER_STAGE_VERTEX_BIT; OK(CreateShaderModule(dev,&sm,nullptr,&stages[i].module));
   }
   const VkVertexInputBindingDescription binds[]{{0,12,VK_VERTEX_INPUT_RATE_VERTEX},{1,8,VK_VERTEX_INPUT_RATE_INSTANCE}};
   const VkVertexInputAttributeDescription attrs[]{{0,0,VK_FORMAT_R32G32B32_SFLOAT,0},{1,1,VK_FORMAT_R32G32_SFLOAT,0}};
   VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   input.vertexBindingDescriptionCount=input.vertexAttributeDescriptionCount=2; input.pVertexBindingDescriptions=binds; input.pVertexAttributeDescriptions=attrs;
   VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
   VkViewport viewport{0,0,extent,extent,0,1}; VkRect2D area{{0,0},{extent,extent}};
   VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount=vp.scissorCount=1;
   vp.pViewports=&viewport; vp.pScissors=&area;
   VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; raster.lineWidth=1;
   VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples=im.samples;
   VkPipelineColorBlendAttachmentState color{}; color.colorWriteMask=15;
   VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; blend.attachmentCount=1; blend.pAttachments=&color;
   VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
   gp.stageCount=2; gp.pStages=stages; gp.pVertexInputState=&input; gp.pInputAssemblyState=&ia;
   gp.pViewportState=&vp; gp.pRasterizationState=&raster; gp.pMultisampleState=&ms; gp.pColorBlendState=&blend; gp.layout=layout; gp.renderPass=pass;
   VkPipeline pipes[2]{};
   for(unsigned i=0;i<2;++i) {
      ia.topology=i?VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      ia.primitiveRestartEnable=i; OK(CreateGraphicsPipelines(dev,VK_NULL_HANDLE,1,&gp,nullptr,&pipes[i]));
   }
   auto render = [&](const Draw &d) {
      REQUIRE(d.data.size()<=readOffset);
      std::memcpy(mapped,d.data.data(),d.data.size());
      VkCommandBufferBeginInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      OK(ResetCommandBuffer(cmd,0)); OK(BeginCommandBuffer(cmd,&cb));
      VkClearValue clear{};
      VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; begin.renderPass=pass; begin.framebuffer=framebuffer;
      begin.renderArea=area; begin.clearValueCount=1; begin.pClearValues=&clear;
      CmdBeginRenderPass(cmd,&begin,VK_SUBPASS_CONTENTS_INLINE); CmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,pipes[d.strip]);
      const VkDeviceSize indexAt=d.vertices*12, offsets[]{0,indexAt+d.count*d.width};
      const VkBuffer buffers[]{buffer,buffer}; CmdBindVertexBuffers(cmd,0,2,buffers,offsets);
      if (d.width) {
         CmdBindIndexBuffer(cmd,buffer,indexAt,d.width==2?VK_INDEX_TYPE_UINT16:VK_INDEX_TYPE_UINT32);
         CmdDrawIndexed(cmd,d.count,d.instances,0,d.base,0);
      } else CmdDraw(cmd,d.count,d.instances,0,0);
      CmdEndRenderPass(cmd);
      VkBufferImageCopy copy{}; copy.bufferOffset=readOffset; copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}; copy.imageExtent=im.extent;
      CmdCopyImageToBuffer(cmd,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,buffer,1,&copy);
      VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER}; host.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; host.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
      CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&host,0,nullptr,0,nullptr);
      OK(EndCommandBuffer(cmd)); VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO}; submit.commandBufferCount=1; submit.pCommandBuffers=&cmd;
      OK(QueueSubmit(queue,1,&submit,VK_NULL_HANDLE)); OK(QueueWaitIdle(queue));
      Frame frame; std::memcpy(frame.data(),static_cast<uint8_t*>(mapped)+readOffset,frame.size()); return frame;
   };
   unsigned cases=0;
   Draw a,b;
   while(read_draw(baseline,a)) {
      REQUIRE(read_draw(candidate,b) && a.count==b.count && a.instances==b.instances && a.strip==b.strip);
      REQUIRE(!a.width && (b.strip ? !b.width : b.width != 0));
      auto original=render(a), updated=render(b);
      unsigned covered=0, mismatches=0;
      for(unsigned i=0;i<extent*extent;++i) {
         covered += original[4*i+3] != 0;
         mismatches += std::memcmp(original.data()+4*i,updated.data()+4*i,4)!=0;
      }
      std::printf("case %u indexBytes %u base %d instances %u covered %u of %u mismatches %u\n",
                  ++cases,b.width,b.base,b.instances,covered,extent*extent,mismatches);
      REQUIRE(covered>100 && covered<extent*extent && mismatches==0);
   }
   REQUIRE(cases==6 && !read_draw(candidate,b));
   std::fclose(baseline); std::fclose(candidate);
   for(auto p:pipes) DestroyPipeline(dev,p,nullptr);
   for(auto stage:stages) DestroyShaderModule(dev,stage.module,nullptr);
   DestroyPipelineLayout(dev,layout,nullptr); UnmapMemory(dev,mem); DestroyBuffer(dev,buffer,nullptr); FreeMemory(dev,mem,nullptr);
   DestroyFramebuffer(dev,framebuffer,nullptr); DestroyRenderPass(dev,pass,nullptr); DestroyImageView(dev,view,nullptr);
   DestroyImage(dev,image,nullptr); FreeMemory(dev,imageMemory,nullptr); DestroyCommandPool(dev,pool,nullptr);
   DestroyDevice(dev,nullptr); DestroyInstance(instance,nullptr);
}
