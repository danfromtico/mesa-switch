/* SPDX-License-Identifier: MIT
 * Verbatim runtime ownership/error functions with deterministic allocator,
 * object table and Vulkan dispatch substitutes. No rendering is simulated. */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vulkan/vulkan_core.h"
static int fail_realloc;
static void *controlled_realloc(void *p, size_t size) {
   return fail_realloc ? NULL : realloc(p, size);
}
#define realloc controlled_realloc
#include "util/u_dynarray.h"
#undef realloc
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
#define VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA ((VkImageViewCreateFlagBits)0x80000000)
#define vk_find_struct_const(start, sType) ((void)(start), (const void *)1)
size_t u_printf_length(const char *fmt, va_list args) { (void)fmt; (void)args; abort(); }
static int fail_key, fail_table, fail_insert, destroyed, created, draws, maps;
static VkResult create_result, map_result;
struct vk_object_base { VkObjectType type; bool dead; };
struct vk_device;
struct vk_command_buffer;
struct vk_meta_device;
struct vk_meta_rect { int x0,y0,x1,y1; float z; uint32_t layer; };
struct cache_key { VkObjectType obj_type; uint32_t key_size; const void *key_data; };
struct hash_entry { const void *key; void *data; };
struct hash_table { struct hash_entry entries[32]; unsigned count; };
struct vk_device_dispatch_table {
   PFN_vkCreateSampler CreateSampler;
   PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
   PFN_vkCreatePipelineLayout CreatePipelineLayout;
   PFN_vkCreateBuffer CreateBuffer;
   PFN_vkCreateImageView CreateImageView;
   PFN_vkCreateBufferView CreateBufferView;
   PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers;
   PFN_vkCmdDraw CmdDraw;
};
struct vk_device { struct vk_device_dispatch_table dispatch_table; };
struct vk_meta_device {
   struct hash_table *cache; int cache_mtx;
   void (*cmd_draw_rects)(struct vk_command_buffer *, struct vk_meta_device *, uint32_t, const struct vk_meta_rect *);
   void (*cmd_draw_volume)(struct vk_command_buffer *, struct vk_meta_device *, const struct vk_meta_rect *, uint32_t);
   VkResult (*cmd_bind_map_buffer)(struct vk_command_buffer *, struct vk_meta_device *, VkBuffer, void **);
   uint32_t max_bind_map_buffer_size_B;
};
struct vk_meta_object_list { struct util_dynarray arr; };
struct pool { uint32_t queue_family_index; };
struct vk_command_buffer { struct { struct vk_device *device; } base;
   struct pool *pool; struct vk_meta_object_list meta_objects; VkResult error; };
enum vk_meta_object_key_type { VK_META_OBJECT_KEY_TYPE_INVALID, FIXTURE_KEY };
static struct vk_object_base objects[128];
static VkDevice vk_device_to_handle(struct vk_device *d) { return (VkDevice)d; }
static VkCommandBuffer vk_command_buffer_to_handle(struct vk_command_buffer *c) { return (VkCommandBuffer)c; }
static struct vk_object_base *vk_object_base_from_u64_handle(uint64_t h, VkObjectType type) {
   struct vk_object_base *o = (void *)(uintptr_t)h; CHECK(o->type == type && !o->dead); return o;
}
static void vk_meta_destroy_object(struct vk_device *d, struct vk_object_base *o) {
   CHECK(!o->dead); o->dead = true; ++destroyed;
}
static void simple_mtx_init(int *m, int ignored) { *m = 0; }
static void simple_mtx_lock(int *m) { CHECK(!*m); *m = 1; }
static void simple_mtx_unlock(int *m) { CHECK(*m); *m = 0; }
enum { mtx_plain };
static uint32_t _mesa_hash_u32(const void *p) { return *(const uint32_t *)p; }
static uint32_t _mesa_hash_data_with_seed(const void *p, size_t n, uint32_t seed) { return seed; }
static struct hash_table *_mesa_hash_table_create(void *ctx, void *hash, void *equal) {
   return fail_table ? NULL : calloc(1, sizeof(struct hash_table));
}
static struct hash_entry *_mesa_hash_table_search_pre_hashed(struct hash_table *t, uint32_t hash, const struct cache_key *key) {
   for (unsigned i = 0; i < t->count; ++i) {
      const struct cache_key *k = t->entries[i].key;
      if (k->obj_type == key->obj_type && k->key_size == key->key_size &&
          !memcmp(k->key_data, key->key_data, k->key_size)) return &t->entries[i];
   }
   return NULL;
}
static struct hash_entry *_mesa_hash_table_insert_pre_hashed(struct hash_table *t, uint32_t hash, void *key, void *data) {
   if (fail_insert) return NULL;
   CHECK(t->count < 32); struct hash_entry *e = &t->entries[t->count++];
   *e = (struct hash_entry){key, data}; return e;
}
static void *key_malloc(size_t n) { return fail_key ? NULL : malloc(n); }
static void vk_meta_draw_rects(struct vk_command_buffer *, struct vk_meta_device *, uint32_t, const struct vk_meta_rect *);
static void vk_meta_draw_volume(struct vk_command_buffer *, struct vk_meta_device *, const struct vk_meta_rect *, uint32_t);
#define malloc key_malloc
/* @source src/vulkan/runtime/vk_meta.c:cache_key_create */
#undef malloc
/* @source src/vulkan/runtime/vk_meta.c:cache_key_hash */
/* @source src/vulkan/runtime/vk_meta.c:cache_key_equal */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_device_init */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_lookup_object */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_cache_object */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_create_sampler */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_create_descriptor_set_layout */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_create_pipeline_layout */

static uint64_t new_object(VkObjectType type) {
   CHECK(created < 128); objects[created] = (struct vk_object_base){type, false};
   return (uint64_t)(uintptr_t)&objects[created++];
}
static VkResult make_sampler(VkDevice d, const VkSamplerCreateInfo *i, const VkAllocationCallbacks *a, VkSampler *out) {
   if (create_result) return create_result;
   *out = (VkSampler)new_object(VK_OBJECT_TYPE_SAMPLER); return VK_SUCCESS;
}
static VkResult make_layout(VkDevice d, const VkDescriptorSetLayoutCreateInfo *i, const VkAllocationCallbacks *a, VkDescriptorSetLayout *out) {
   if (create_result) return create_result;
   *out = (VkDescriptorSetLayout)new_object(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT); return VK_SUCCESS;
}
static VkResult make_pipeline_layout(VkDevice d, const VkPipelineLayoutCreateInfo *i, const VkAllocationCallbacks *a, VkPipelineLayout *out) {
   if (create_result) return create_result;
   *out = (VkPipelineLayout)new_object(VK_OBJECT_TYPE_PIPELINE_LAYOUT); return VK_SUCCESS;
}
static VkResult make_buffer(VkDevice d, const VkBufferCreateInfo *i, const VkAllocationCallbacks *a, VkBuffer *out) {
   if (create_result) return create_result;
   *out = (VkBuffer)new_object(VK_OBJECT_TYPE_BUFFER); return VK_SUCCESS;
}
static VkResult make_image_view(VkDevice d, const VkImageViewCreateInfo *i, const VkAllocationCallbacks *a, VkImageView *out) {
   if (create_result) return create_result;
   *out = (VkImageView)new_object(VK_OBJECT_TYPE_IMAGE_VIEW); return VK_SUCCESS;
}
static VkResult make_buffer_view(VkDevice d, const VkBufferViewCreateInfo *i, const VkAllocationCallbacks *a, VkBufferView *out) {
   if (create_result) return create_result;
   *out = (VkBufferView)new_object(VK_OBJECT_TYPE_BUFFER_VIEW); return VK_SUCCESS;
}
/* @source src/vulkan/runtime/vk_meta_object_list.h:vk_meta_object_list_add_obj */
/* @source src/vulkan/runtime/vk_meta_object_list.h:vk_meta_object_list_add_handle */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_create_buffer */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_create_image_view */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_create_buffer_view */
static void vk_command_buffer_set_error(struct vk_command_buffer *cmd, VkResult result) {
   if (cmd->error == VK_SUCCESS) cmd->error = result;
}
static void setup_viewport_scissor(struct vk_command_buffer *c, uint32_t n, const struct vk_meta_rect *r, float *x, float *y) { *x = *y = 1; }
static VkResult bind_map(struct vk_command_buffer *c, struct vk_meta_device *m, VkBuffer b, void **out) {
   ++maps; static char storage[4096]; *out = storage; return map_result;
}
static void bind_vertex(VkCommandBuffer c, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o) {}
static void draw(VkCommandBuffer c, uint32_t v, uint32_t layers, uint32_t first, uint32_t inst) { CHECK(v && layers); ++draws; }
struct vertex { float x, y, z; uint32_t layer; };
static const uint32_t rect_vb_size_B = 6 * 4 * sizeof(float);
/* @source src/vulkan/runtime/vk_meta_draw_rects.c:create_vertex_buffer */
/* @source src/vulkan/runtime/vk_meta_draw_rects.c:vk_meta_draw_volume */
/* @source src/vulkan/runtime/vk_meta_draw_rects.c:vk_meta_draw_rects */

int main(void) {
   struct vk_device d = {.dispatch_table = {make_sampler, make_layout, make_pipeline_layout, make_buffer, make_image_view, make_buffer_view, bind_vertex, draw}};
   struct vk_meta_device m;
   fail_table = 1; CHECK(vk_meta_device_init(&d, &m) == VK_ERROR_OUT_OF_HOST_MEMORY);
   fail_table = 0; CHECK(vk_meta_device_init(&d, &m) == VK_SUCCESS);
   m.cmd_bind_map_buffer = bind_map; m.max_bind_map_buffer_size_B = 512;
   uint32_t key[] = {FIXTURE_KEY, 1};
   for (unsigned mode = 0; mode < 3; ++mode) {
      fail_key = mode == 0; fail_insert = mode == 1;
      VkSampler sampler = VK_NULL_HANDLE;
      int previous = destroyed;
      VkResult r = vk_meta_create_sampler(&d, &m, NULL, key, sizeof(key), &sampler);
      if (mode < 2) CHECK(r == VK_ERROR_OUT_OF_HOST_MEMORY && !sampler && destroyed == previous + 1 && !m.cache->count);
      else {
         CHECK(!r && sampler && m.cache->count == 1);
         VkSampler duplicate;
         CHECK(vk_meta_create_sampler(&d, &m, NULL, key, sizeof(key), &duplicate) == VK_SUCCESS);
         CHECK(duplicate == sampler && destroyed == previous + 1 && m.cache->count == 1);
      }
   }
   fail_key = 1;
   VkDescriptorSetLayout layout; VkPipelineLayout pipeline;
   CHECK(vk_meta_create_descriptor_set_layout(&d, &m, NULL, key, sizeof(key), &layout) == VK_ERROR_OUT_OF_HOST_MEMORY && !layout);
   CHECK(vk_meta_create_pipeline_layout(&d, &m, NULL, key, sizeof(key), &pipeline) == VK_ERROR_OUT_OF_HOST_MEMORY && !pipeline);
   fail_key = 0;
   struct pool pool = {0}; struct vk_meta_rect rects[2] = {{0,0,4,4,0,0}, {0,0,4,4,0,1}};
   struct vk_command_buffer cmd = {.base.device = &d, .pool = &pool};
   for (unsigned mode = 0; mode < 3; ++mode) {
      create_result = mode == 0 ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
      map_result = mode == 1 ? VK_ERROR_MEMORY_MAP_FAILED : VK_SUCCESS;
      for (unsigned multi = 0; multi < 2; ++multi) {
         cmd.error = VK_SUCCESS; int before = draws;
         if (multi) vk_meta_draw_rects(&cmd, &m, 2, rects);
         else vk_meta_draw_volume(&cmd, &m, rects, 2);
         if (mode < 2) CHECK(cmd.error == (create_result ? create_result : map_result) && draws == before);
         else CHECK(cmd.error == VK_SUCCESS && draws > before);
         util_dynarray_foreach(&cmd.meta_objects.arr, struct vk_object_base *, obj)
            vk_meta_destroy_object(&d, *obj);
         util_dynarray_clear(&cmd.meta_objects.arr);
      }
   }
   util_dynarray_fini(&cmd.meta_objects.arr);
   /* Real util_dynarray growth failure: the new object is destroyed exactly
    * once, the output is cleared and an earlier registered object survives. */
   struct vk_command_buffer oom_cmd = {.base.device = &d, .pool = &pool};
   VkBuffer buffer = (VkBuffer)(uintptr_t)0x1;
   int previous = destroyed;
   fail_realloc = 1;
   CHECK(vk_meta_create_buffer(&oom_cmd, &m, NULL, &buffer) == VK_ERROR_OUT_OF_HOST_MEMORY);
   CHECK(buffer == VK_NULL_HANDLE && destroyed == previous + 1 && !oom_cmd.meta_objects.arr.size);
   /* One object in a one-element heap array: the next append must realloc. */
   struct vk_object_base *kept = (void *)(uintptr_t)new_object(VK_OBJECT_TYPE_BUFFER);
   oom_cmd.meta_objects.arr.data = malloc(sizeof(kept));
   CHECK(oom_cmd.meta_objects.arr.data != NULL);
   oom_cmd.meta_objects.arr.size = oom_cmd.meta_objects.arr.capacity = sizeof(kept);
   *(struct vk_object_base **)oom_cmd.meta_objects.arr.data = kept;
   VkImageView image_view = (VkImageView)(uintptr_t)0x2;
   VkImageViewCreateInfo view_info = {
      .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA, .pNext = &m,
   };
   previous = destroyed;
   fail_realloc = 1;
   CHECK(vk_meta_create_image_view(&oom_cmd, &m, &view_info, &image_view) == VK_ERROR_OUT_OF_HOST_MEMORY);
   CHECK(image_view == VK_NULL_HANDLE && destroyed == previous + 1 &&
         oom_cmd.meta_objects.arr.size == sizeof(struct vk_object_base *));
   CHECK(*util_dynarray_element(&oom_cmd.meta_objects.arr, struct vk_object_base *, 0) == kept && !kept->dead);
   VkBufferView buffer_view = (VkBufferView)(uintptr_t)0x3;
   VkBufferViewCreateInfo buffer_view_info = {0};
   previous = destroyed;
   CHECK(vk_meta_create_buffer_view(&oom_cmd, &m, &buffer_view_info, &buffer_view) == VK_ERROR_OUT_OF_HOST_MEMORY);
   CHECK(buffer_view == VK_NULL_HANDLE && destroyed == previous + 1 &&
         oom_cmd.meta_objects.arr.size == sizeof(struct vk_object_base *));
   CHECK(*util_dynarray_element(&oom_cmd.meta_objects.arr, struct vk_object_base *, 0) == kept && !kept->dead);
   /* The draw path records the append OOM instead of crashing after creating
    * its vertex buffer; the earlier object remains registered. */
   oom_cmd.error = VK_SUCCESS;
   int before = draws;
   fail_realloc = 1;
   vk_meta_draw_rects(&oom_cmd, &m, 2, rects);
   CHECK(oom_cmd.error == VK_ERROR_OUT_OF_HOST_MEMORY && draws == before &&
         destroyed == previous + 2 &&
         oom_cmd.meta_objects.arr.size == sizeof(struct vk_object_base *));
   fail_realloc = 0;
   util_dynarray_foreach(&oom_cmd.meta_objects.arr, struct vk_object_base *, obj)
      vk_meta_destroy_object(&d, *obj);
   util_dynarray_fini(&oom_cmd.meta_objects.arr);
   for (unsigned i = 0; i < m.cache->count; ++i) {
      free((void *)m.cache->entries[i].key); vk_meta_destroy_object(&d, m.cache->entries[i].data);
   }
   free(m.cache); CHECK(created == destroyed);
   puts("PASS meta: table/key/insertion faults, duplicate-key ownership, layout failures, draw errors and exact object retirement");
}
