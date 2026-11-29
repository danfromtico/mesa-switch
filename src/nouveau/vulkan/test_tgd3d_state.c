/* SPDX-License-Identifier: MIT
 * Compare the shipped receiver with all seven original Vulkan entrypoints.
 * No real device is opened by this executable. */
#include "nvk_tgd3d_state.h"
#include "vk_command_buffer.h"
#include "vk_device.h"
#include "vk_common_entrypoints.h"
#include "vk_graphics_state.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)

static void
reference(VkCommandBuffer cmd, const struct nvk_tgd3d_raster_state *s)
{
   vk_common_CmdSetCullMode(cmd, s->cull_mode);
   vk_common_CmdSetFrontFace(cmd, s->front_face);
   vk_common_CmdSetPolygonModeEXT(cmd, s->polygon_mode);
   vk_common_CmdSetDepthBiasEnable(cmd, s->depth_bias_enable);
   vk_common_CmdSetDepthBias(cmd, s->depth_bias, s->depth_bias_clamp, s->slope_bias);
   vk_common_CmdSetDepthClampEnableEXT(cmd, s->depth_clamp_enable);
   vk_common_CmdSetDepthClipEnableEXT(cmd, s->depth_clip_enable);
}

static void
reject(struct vk_device *dev, struct vk_command_buffer *cmd, uint32_t length, const void *s)
{
   const struct vk_dynamic_graphics_state before = cmd->dynamic_graphics_state;
   CHECK(!nvk_tgd3d_set_raster_state(vk_device_to_handle(dev),
                                    vk_command_buffer_to_handle(cmd), length, s));
   CHECK(!memcmp(&before, &cmd->dynamic_graphics_state, sizeof(before)));
}

static void
reference_depth(VkCommandBuffer c, const struct nvk_tgd3d_depth_stencil_state *s)
{
   vk_common_CmdSetDepthTestEnable(c, s->depth_test);
   vk_common_CmdSetDepthWriteEnable(c, s->depth_write);
   vk_common_CmdSetDepthCompareOp(c, s->depth_compare);
   vk_common_CmdSetStencilTestEnable(c, s->stencil_test);
   vk_common_CmdSetStencilOp(c, VK_STENCIL_FACE_FRONT_BIT, s->front[0], s->front[1], s->front[2], s->front[3]);
   vk_common_CmdSetStencilOp(c, VK_STENCIL_FACE_BACK_BIT, s->back[0], s->back[1], s->back[2], s->back[3]);
   vk_common_CmdSetStencilCompareMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, s->read_mask);
   vk_common_CmdSetStencilWriteMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, s->write_mask);
   vk_common_CmdSetStencilReference(c, VK_STENCIL_FACE_FRONT_AND_BACK, s->reference);
}

static void
reference_blend(VkCommandBuffer c, const struct nvk_tgd3d_single_blend_state *s)
{
   const VkColorBlendEquationEXT eq = {s->equation[0], s->equation[1], s->equation[2],
                                     s->equation[3], s->equation[4], s->equation[5]};
   vk_common_CmdSetLogicOpEnableEXT(c, s->logic_enable);
   if (s->logic_enable) vk_common_CmdSetLogicOpEXT(c, s->logic_op);
   vk_common_CmdSetColorBlendEnableEXT(c, 0, 1, &s->blend_enable);
   vk_common_CmdSetColorBlendEquationEXT(c, 0, 1, &eq);
   vk_common_CmdSetColorWriteMaskEXT(c, 0, 1, &s->write_mask);
   vk_common_CmdSetBlendConstants(c, s->constants);
   vk_common_CmdSetAlphaToCoverageEnableEXT(c, s->coverage_enable);
}

static void
reject_additional(PFN_nvk_tgd3d_set_state fn, struct vk_device *dev,
                  struct vk_command_buffer *cmd, uint32_t size, const void *packet)
{
   const struct vk_dynamic_graphics_state before = cmd->dynamic_graphics_state;
   CHECK(!fn(vk_device_to_handle(dev), vk_command_buffer_to_handle(cmd), size, packet));
   CHECK(!memcmp(&before, &cmd->dynamic_graphics_state, sizeof(before)));
}

static void
additional_contract(struct vk_device *dev, struct vk_device *other,
                    struct vk_command_buffer *a, struct vk_command_buffer *b)
{
   PFN_nvk_tgd3d_set_state depth = vk_cmd_set_tgd3d_depth_stencil_state;
   PFN_nvk_tgd3d_set_state blend = vk_cmd_set_tgd3d_single_blend_state;
   VkDevice owner = vk_device_to_handle(dev);
   VkCommandBuffer ca = vk_command_buffer_to_handle(a), cb = vk_command_buffer_to_handle(b);
   dev->enabled_features.logicOp = dev->enabled_features.dualSrcBlend = true;
   a->state = b->state = MESA_VK_COMMAND_BUFFER_STATE_RECORDING;
   struct nvk_tgd3d_additional_state_api api = {.version=1,.size=sizeof(api)};
   struct nvk_tgd3d_additional_state_query query = {
      .sType=VK_STRUCTURE_TYPE_NVK_TGD3D_ADDITIONAL_STATE_QUERY_MESA,.api=&api};
   nvk_tgd3d_negotiate_additional_state(dev, &query);
#ifdef _WIN64
   CHECK(api.owner == owner && api.set_depth_stencil == depth);
#if defined(__arm64ec__) || defined(_M_ARM64EC)
   CHECK(api.groups == 6 && api.set_single_blend == blend);
#else
   CHECK(api.groups == 2 && !api.set_single_blend);
#endif
#else
   CHECK(!api.groups && !api.owner && !api.set_depth_stencil && !api.set_single_blend);
#endif
   struct nvk_tgd3d_depth_stencil_state ds = {.version=1,.size=sizeof(ds),.groups=2};
   struct nvk_tgd3d_single_blend_state bs = {.version=1,.size=sizeof(bs),.groups=4};
   for (unsigned flags=0; flags<256; flags++) {
      ds.depth_test=flags&1; ds.depth_write=(flags>>1)&1;
      ds.depth_compare=(flags>>2)&7; ds.stencil_test=(flags>>5)&1;
      for (unsigned i=0;i<4;i++) {ds.front[i]=(flags+i)&7; ds.back[i]=(flags+7-i)&7;}
      ds.read_mask=0x100|flags; ds.write_mask=0x12340000|flags; ds.reference=0xffffff00|flags;
      bs.logic_enable=flags&1;bs.logic_op=(flags>>1)&15;bs.coverage_enable=(flags>>5)&1;
      bs.blend_enable=(flags>>6)&1;bs.write_mask=flags&15;
      for (unsigned i=0;i<6;i++) bs.equation[i]=(i==2||i==5)?(flags+i)%5:(flags+i)%19;
      bs.constants[0]=(float)flags-128;bs.constants[1]=-0.0f;bs.constants[2]=0.25f;bs.constants[3]=2.0f;
      memset(&a->dynamic_graphics_state,0,sizeof(a->dynamic_graphics_state));
      a->dynamic_graphics_state.cb.attachments[1].write_mask=5;
      a->dynamic_graphics_state.ds.depth.bounds_test.min=0.25f;
      BITSET_SET(a->dynamic_graphics_state.dirty,MESA_VK_DYNAMIC_RS_CULL_MODE);
      b->dynamic_graphics_state=a->dynamic_graphics_state;
      for (unsigned replay=0;replay<3;replay++) {
         reference_depth(ca,&ds); CHECK(depth(owner,cb,sizeof(ds),&ds));
         CHECK(!memcmp(&a->dynamic_graphics_state,&b->dynamic_graphics_state,sizeof(a->dynamic_graphics_state)));
         reference_blend(ca,&bs); CHECK(blend(owner,cb,sizeof(bs),&bs));
         CHECK(!memcmp(&a->dynamic_graphics_state,&b->dynamic_graphics_state,sizeof(a->dynamic_graphics_state)));
         memset(a->dynamic_graphics_state.dirty,0,sizeof(a->dynamic_graphics_state.dirty));
         memset(b->dynamic_graphics_state.dirty,0,sizeof(b->dynamic_graphics_state.dirty));
         if (replay==1) {
            BITSET_CLEAR(a->dynamic_graphics_state.set,MESA_VK_DYNAMIC_DS_STENCIL_OP);
            BITSET_CLEAR(b->dynamic_graphics_state.set,MESA_VK_DYNAMIC_DS_STENCIL_OP);
            BITSET_CLEAR(a->dynamic_graphics_state.set,MESA_VK_DYNAMIC_CB_BLEND_EQUATIONS);
            BITSET_CLEAR(b->dynamic_graphics_state.set,MESA_VK_DYNAMIC_CB_BLEND_EQUATIONS);
         }
      }
   }
#define BAD_D(field,value) do {struct nvk_tgd3d_depth_stencil_state bad=ds;bad.field=value;reject_additional(depth,dev,b,sizeof(bad),&bad);}while(0)
#define BAD_B(field,value) do {struct nvk_tgd3d_single_blend_state bad=bs;bad.field=value;reject_additional(blend,dev,b,sizeof(bad),&bad);}while(0)
   BAD_D(version,2);BAD_D(size,0);BAD_D(groups,6);BAD_D(depth_test,2);BAD_D(depth_write,2);
   BAD_D(depth_compare,~0u);BAD_D(stencil_test,2);
   for (unsigned i=0;i<4;i++) {BAD_D(front[i],8);BAD_D(back[i],8);}
   BAD_B(version,2);BAD_B(size,0);BAD_B(groups,6);BAD_B(logic_enable,2);BAD_B(logic_op,~0u);
   BAD_B(coverage_enable,2);BAD_B(blend_enable,2);BAD_B(write_mask,16);
   for (unsigned i=0;i<6;i++) BAD_B(equation[i],~0u);
   for (unsigned i=0;i<4;i++) {BAD_B(constants[i],NAN);BAD_B(constants[i],INFINITY);}
   for (unsigned i=0;i<2;i++) {
      PFN_nvk_tgd3d_set_state fn=i?blend:depth;const void *packet=i?(void*)&bs:(void*)&ds;
      reject_additional(fn,dev,b,71,packet);reject_additional(fn,dev,b,73,packet);
      reject_additional(fn,dev,b,72,NULL);reject_additional(fn,other,b,72,packet);
      CHECK(!fn(VK_NULL_HANDLE,cb,72,packet));CHECK(!fn(owner,VK_NULL_HANDLE,72,packet));
      for (unsigned state=0;state<5;state++) {
         if (state==MESA_VK_COMMAND_BUFFER_STATE_RECORDING)continue;
         b->state=state;reject_additional(fn,dev,b,72,packet);
      }
      b->state=MESA_VK_COMMAND_BUFFER_STATE_RECORDING;
      unsigned char unaligned[73];memcpy(unaligned+1,packet,72);CHECK(fn(owner,cb,72,unaligned+1));
   }
   dev->enabled_features.logicOp=false;BAD_B(logic_enable,1);dev->enabled_features.logicOp=true;
   dev->enabled_features.dualSrcBlend=false;BAD_B(equation[0],VK_BLEND_FACTOR_SRC1_COLOR);
   dev->enabled_features.dualSrcBlend=true;
   api=(struct nvk_tgd3d_additional_state_api){.version=2,.size=sizeof(api)};
   nvk_tgd3d_negotiate_additional_state(dev,&query);CHECK(!api.groups && !api.set_depth_stencil && !api.set_single_blend);
   api.version=1;api.size--;nvk_tgd3d_negotiate_additional_state(dev,&query);CHECK(!api.groups && !api.set_depth_stencil && !api.set_single_blend);
#undef BAD_D
#undef BAD_B
   puts("PASS: 1536 depth/single-blend whole-state comparisons, pending dirty, replay/meta, masks, rejection, unaligned snapshots and ABI admission");
}

int main(void)
{
   struct vk_device *dev = calloc(1, sizeof(*dev));
   struct vk_device *other = calloc(1, sizeof(*other));
   struct vk_command_buffer *a = calloc(1, sizeof(*a)), *b = calloc(1, sizeof(*b));
   CHECK(dev && other && a && b);
   vk_object_base_init(dev, &dev->base, VK_OBJECT_TYPE_DEVICE);
   vk_object_base_init(other, &other->base, VK_OBJECT_TYPE_DEVICE);
   vk_object_base_init(dev, &a->base, VK_OBJECT_TYPE_COMMAND_BUFFER);
   vk_object_base_init(dev, &b->base, VK_OBJECT_TYPE_COMMAND_BUFFER);
   dev->dispatch_table.CmdSetDepthBias2EXT = vk_common_CmdSetDepthBias2EXT;
   dev->enabled_features.depthClamp = true;
   dev->enabled_features.depthBiasClamp = true;
   dev->enabled_features.fillModeNonSolid = true;
   a->state = b->state = MESA_VK_COMMAND_BUFFER_STATE_RECORDING;
   struct nvk_tgd3d_state_api api = {.version = NVK_TGD3D_STATE_VERSION, .size = sizeof(api)};
   struct nvk_tgd3d_state_query q = {.sType = VK_STRUCTURE_TYPE_NVK_TGD3D_STATE_QUERY_MESA, .api = &api};
   nvk_tgd3d_negotiate_state(dev, &q);
   CHECK(api.set_raster && api.groups == NVK_TGD3D_STATE_RASTER_BIT && api.owner == vk_device_to_handle(dev));
   VkCommandBuffer ca = vk_command_buffer_to_handle(a), cb = vk_command_buffer_to_handle(b);
   unsigned cases = 0;
   for (unsigned flags = 0; flags < 128; flags++) {
      struct nvk_tgd3d_raster_state s = {
         .version = NVK_TGD3D_STATE_VERSION, .size = sizeof(s), .groups = NVK_TGD3D_STATE_RASTER_BIT,
         .cull_mode = flags & 3, .front_face = (flags >> 2) & 1, .polygon_mode = (flags >> 3) & 1,
         .depth_bias_enable = (flags >> 4) & 1, .depth_clamp_enable = (flags >> 5) & 1,
         .depth_clip_enable = (flags >> 6) & 1,
         .depth_bias = (float)(flags % 5) - 2, .depth_bias_clamp = 1.25f, .slope_bias = -.5f,
      };
      memset(&a->dynamic_graphics_state, 0, sizeof(a->dynamic_graphics_state));
      a->dynamic_graphics_state.cb.logic_op = VK_LOGIC_OP_XOR;
      BITSET_SET(a->dynamic_graphics_state.dirty, MESA_VK_DYNAMIC_CB_LOGIC_OP);
      b->dynamic_graphics_state = a->dynamic_graphics_state;
      reference(ca, &s);
      CHECK(api.set_raster(api.owner, cb, sizeof(s), &s));
      CHECK(!memcmp(&a->dynamic_graphics_state, &b->dynamic_graphics_state, sizeof(a->dynamic_graphics_state)));
      memset(a->dynamic_graphics_state.dirty, 0, sizeof(a->dynamic_graphics_state.dirty));
      memset(b->dynamic_graphics_state.dirty, 0, sizeof(b->dynamic_graphics_state.dirty));
      reference(ca, &s);
      CHECK(api.set_raster(api.owner, cb, sizeof(s), &s));
      CHECK(!memcmp(&a->dynamic_graphics_state, &b->dynamic_graphics_state, sizeof(a->dynamic_graphics_state)));
      /* Meta can invalidate a field without changing its stored value. */
      BITSET_CLEAR(a->dynamic_graphics_state.set, MESA_VK_DYNAMIC_RS_DEPTH_BIAS_FACTORS);
      BITSET_CLEAR(b->dynamic_graphics_state.set, MESA_VK_DYNAMIC_RS_DEPTH_BIAS_FACTORS);
      reference(ca, &s);
      CHECK(api.set_raster(api.owner, cb, sizeof(s), &s));
      CHECK(!memcmp(&a->dynamic_graphics_state, &b->dynamic_graphics_state, sizeof(a->dynamic_graphics_state)));
      cases++;
   }
   struct nvk_tgd3d_raster_state good = {
      .version = NVK_TGD3D_STATE_VERSION, .size = sizeof(good), .groups = NVK_TGD3D_STATE_RASTER_BIT,
      .cull_mode = VK_CULL_MODE_BACK_BIT, .front_face = VK_FRONT_FACE_CLOCKWISE,
      .polygon_mode = VK_POLYGON_MODE_FILL, .depth_clip_enable = 1,
   };
   struct nvk_tgd3d_raster_state bad = good;
   bad.version++; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.size--; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.groups|=2; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.cull_mode=4; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.front_face=2; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.polygon_mode=2; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.depth_clip_enable=2; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.depth_bias_enable=2; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.depth_clamp_enable=2; reject(dev,b,sizeof(bad),&bad);
   bad=good; bad.depth_bias=NAN; reject(dev,b,sizeof(bad),&bad);
   reject(dev,b,sizeof(good)-1,&good);
   reject(dev,b,sizeof(good),NULL);
   reject(other,b,sizeof(good),&good);
   b->state=MESA_VK_COMMAND_BUFFER_STATE_EXECUTABLE; reject(dev,b,sizeof(good),&good);
   b->state=MESA_VK_COMMAND_BUFFER_STATE_RECORDING;
   dev->enabled_features.depthClamp=false;
   bad=good; bad.depth_clamp_enable=1; reject(dev,b,sizeof(bad),&bad);
   dev->enabled_features.fillModeNonSolid=false;
   bad=good; bad.polygon_mode=VK_POLYGON_MODE_LINE; reject(dev,b,sizeof(bad),&bad);
   dev->enabled_features.depthBiasClamp=false;
   bad=good; bad.depth_bias_clamp=1; reject(dev,b,sizeof(bad),&bad);
   CHECK(api.set_raster(api.owner,cb,sizeof(good),&good));
   struct nvk_tgd3d_state_api unavailable = {.version=2,.size=sizeof(unavailable)};
   q.api=&unavailable; nvk_tgd3d_negotiate_state(dev,&q); CHECK(!unavailable.set_raster);
   unavailable.version=1; unavailable.size--; nvk_tgd3d_negotiate_state(dev,&q); CHECK(!unavailable.set_raster);
   printf("PASS: %u raster packets match seven public calls, replay and meta invalidation; invalid packets and wrong owners preserve state\n",cases);
   printf("packet_bytes=%zu dynamic_state_bytes=%zu public_calls=%u packed_calls=%u\n",
          sizeof(good),sizeof(a->dynamic_graphics_state),cases*3*7,cases*3);
   additional_contract(dev,other,a,b);
   free(a);free(b);free(dev);free(other);
   return 0;
}
