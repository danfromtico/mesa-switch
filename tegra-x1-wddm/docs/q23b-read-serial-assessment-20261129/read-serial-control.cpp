// CPU-only control of the unchanged production command objects at8a1b363.
// Reuse the existing fake Vulkan/WDDM fixture; no hardware API is opened.
#include "baseline-fixture.inc"

static unsigned memoryEdges, imageEdges, hostEdges;
static void watch(Device &dev)
{
   memoryEdges = imageEdges = hostEdges = 0;
   dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer cmd, const VkDependencyInfo *info) VKAPI_CALL {
      CHECK(cmd && (info->memoryBarrierCount || info->imageMemoryBarrierCount));
      imageEdges += info->imageMemoryBarrierCount;
      for (UINT i=0;i<info->memoryBarrierCount;++i) {
         const auto &b=info->pMemoryBarriers[i];
         if(b.dstStageMask==VK_PIPELINE_STAGE_2_HOST_BIT){
            CHECK(b.srcStageMask==VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT && b.srcAccessMask==VK_ACCESS_2_MEMORY_WRITE_BIT && b.dstAccessMask==VK_ACCESS_2_HOST_READ_BIT);
            ++hostEdges;continue;
         }
         ++memoryEdges;
         CHECK(b.srcStageMask==VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT && b.dstStageMask==b.srcStageMask);
         CHECK(b.srcAccessMask==VK_ACCESS_2_MEMORY_WRITE_BIT && b.dstAccessMask==(VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT));
      }
   };
}
static void read_image(Device &dev, ImageStorage &s)
{
   image_use(&dev,s,false);
   barrier_for_read(&dev,s.writeSerial);
   CHECK(s.lastUse==dev.recordingSeq());
}
int main()
{
   {
      reset(); Adapter adapter; Device dev; init_device(dev,&adapter); watch(dev);
      CHECK(cmd_draw(&dev));
      Resource a,b; a.dev=b.dev=&dev; a.kind=b.kind=ResKind::Image;
      a.storage.image=handle<VkImage>(0x410); b.storage.image=handle<VkImage>(0x420);
      a.storage.layoutReady=b.storage.layoutReady=true;
      image_use(&dev,a.storage,true); image_use(&dev,b.storage,true);
      const auto allWrites=dev.writeSerial;
      read_image(dev,a.storage); CHECK(memoryEdges==1 && dev.barrierSerial==allWrites);
      View aliases[2];aliases[0].res=aliases[1].res=&a;
      for(unsigned i=0;i<128;++i)read_image(dev,aliases[i&1].res->storage);
      read_image(dev,b.storage);
      CHECK(memoryEdges==1 && imageEdges==0);
      std::puts("PASS: existing serial: first read after two writes=1 memory edge;128 repeated reads/two views/second resource=0 additional; lastUse preserved");
      dev.dirty=0; image_use(&dev,a.storage,true);
      CHECK(a.storage.writeSerial>dev.barrierSerial);read_image(dev,a.storage);
      CHECK(memoryEdges==2);
      std::puts("PASS: intervening write with unchanged descriptors adds1 required read edge");
      CHECK(cmd_begin(&dev,&a.storage));image_use(&dev,a.storage,true);CHECK(memoryEdges==3);
      CHECK(cmd_begin(&dev,&a.storage));image_use(&dev,a.storage,true);CHECK(memoryEdges==4);
      std::puts("PASS: read-to-write and write-to-write retain1 broad operation barrier each");
      ImageStorage moved=a.storage;
      a.storage={};a.storage.image=handle<VkImage>(0x430);
      read_image(dev,a.storage);CHECK(imageEdges==1 && memoryEdges==4 && a.storage.layoutReady);
      image_use(&dev,a.storage,true);read_image(dev,a.storage);CHECK(memoryEdges==5);
      read_image(dev,moved);CHECK(memoryEdges==5 && moved.lastUse==dev.recordingSeq());
      std::puts("PASS: same Resource address with new backing still initializes layout and orders new writes; moved storage carries serial/lifetime");
      CHECK(flush(&dev,false)==S_OK && dev.submitted==1 && !dev.completed());
      CHECK(cmd_draw(&dev));CHECK(dev.barrierSerial==dev.writeSerial);
      read_image(dev,a.storage);CHECK(memoryEdges==5 && a.storage.lastUse==2);
      CHECK(flush(&dev,false)==S_OK && dev.submitted==2 && signals==2 && gates==2 && !dev.completed() && !cpuWaits && !cpuSignals && hostEdges==2);
      std::puts("PASS: new command buffer preserves prior-completion GPU wait; repeated read adds0 edges and updates lastUse to2; 2 host visibility barriers retained; no fabricated CPU completion");
      completedValue=dev.submitted;retire(&dev);cmd_destroy(&dev);CHECK(!setErrorCalls);
   }
   {
      reset();Adapter adapter;Device dev;init_device(dev,&adapter);watch(dev);
      adapter.vk.caps.queueFamily=2;
      ImageStorage s;s.image=handle<VkImage>(0x440);s.externalShared=s.layoutReady=true;
      read_image(dev,s);for(unsigned i=0;i<128;++i)read_image(dev,s);
      CHECK(imageEdges==1 && memoryEdges==0 && s.acquireSeq==1);
      CHECK(flush(&dev,false)==S_OK && imageEdges==2);
      read_image(dev,s);CHECK(imageEdges==3 && s.acquireSeq==2 && s.lastUse==2);
      CHECK(flush(&dev,false)==S_OK && imageEdges==4 && !dev.completed() && !cpuWaits && hostEdges==2);
      std::puts("PASS: shared backing acquires once per sequence;128 repeats add0 ownership barriers, both releases, next acquire and2 host visibility barriers remain");
      completedValue=dev.submitted;retire(&dev);cmd_destroy(&dev);CHECK(!setErrorCalls);
   }
   std::puts("PASS: Q23b unchanged production serial control complete; CPU substitutes only, no new optimization or FPS claim");
   return 0;
}
