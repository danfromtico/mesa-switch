/* SPDX-License-Identifier: MIT
 * Actual specialization allocation/conversion and vk_spirv_to_nir boundary.
 * NIR passes and the compiler are spies: these controls prove that allocation
 * failures never enter the compiler with absent/default specialization. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vulkan/vulkan_core.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
static unsigned allocation, fail_at, live, compiler_calls, observed_value;
static void *controlled_calloc(size_t n, size_t size) {
   if (++allocation == fail_at) return NULL;
   void *p = calloc(n, size); CHECK(p); ++live; return p;
}
static void *controlled_malloc(size_t size) {
   if (++allocation == fail_at) return NULL;
   void *p = malloc(size); CHECK(p); ++live; return p;
}
static void controlled_free(void *p) { if (p) { CHECK(live); --live; free(p); } }
struct nir_spirv_specialization_entry { uint32_t id, size; bool defined_on_module; void *data; };
struct nir_spirv_specialization { uint32_t num_entries; struct nir_spirv_specialization_entry *entries; };
#define calloc controlled_calloc
#define malloc controlled_malloc
#define free controlled_free
/* @source src/compiler/spirv/spirv_to_nir.c:vtn_alloc_specialization */
/* @source src/compiler/spirv/spirv_to_nir.c:vtn_add_specialization_entry */
/* @source src/compiler/spirv/spirv_to_nir.c:vtn_free_specialization */
/* @source src/vulkan/util/vk_util.c:vk_spec_info_to_nir_spirv */
#undef calloc
#undef malloc
#undef free

typedef int mesa_shader_stage;
enum { MESA_SHADER_VERTEX, MESA_SHADER_TESS_EVAL, MESA_SHADER_GEOMETRY, nir_var_function_temp,
       nir_var_shader_in = 1, nir_var_shader_out = 2, nir_var_system_value = 4,
       nir_var_shader_call_data = 8, nir_var_ray_hit_attrib = 16 };
typedef struct nir_shader { struct { int stage; bool internal; } info; } nir_shader;
struct nir_shader_compiler_options { int unused; };
struct spirv_capabilities { int unused; };
struct spirv_to_nir_options {
   const struct spirv_capabilities *capabilities;
   struct { void (*func)(void); void *private_data; } debug;
   uint32_t sampler_descriptor_size, sampler_descriptor_alignment;
   uint32_t image_descriptor_size, image_descriptor_alignment;
   uint32_t buffer_descriptor_size, buffer_descriptor_alignment;
};
struct vk_physical_device { struct {
   uint32_t samplerDescriptorSize, samplerDescriptorAlignment;
   uint32_t imageDescriptorSize, imageDescriptorAlignment;
   uint32_t bufferDescriptorSize, bufferDescriptorAlignment;
} properties; };
struct vk_device { struct vk_physical_device *physical; };
static struct spirv_capabilities vk_physical_device_get_spirv_capabilities(void *p) { return (struct spirv_capabilities){0}; }
static void spirv_nir_debug(void) {}
static nir_shader shader;
static bool invalid_spirv;
static nir_shader *spirv_to_nir(const uint32_t *words, size_t count, struct nir_spirv_specialization *spec,
                               int stage, const char *entry, const void *a, const void *b) {
   ++compiler_calls; observed_value = spec ? *(uint32_t *)spec->entries[0].data : 0;
   shader.info.stage = stage; return invalid_spirv ? NULL : &shader;
}
static void nir_validate_shader(void *p, const char *why) {}
static void ralloc_steal(void *ctx, void *p) {}
static void nir_remove_non_cmat_call_entrypoints(void *p) {}
static void nir_gather_clip_cull_distance_sizes_from_vars(void *p) {}
static void nir_shader_gather_xfb_info(void *p) {}
static bool nir_vk_is_not_xfb_output(void *p, void *data) { return true; }
typedef struct { bool (*can_remove_var)(void *, void *); } nir_remove_dead_variables_options;
static void fixture_nir_pass(void *nir, int unused, ...) {}
#define NIR_PASS(progress, nir, pass, ...) fixture_nir_pass(nir, 0, ##__VA_ARGS__)
#define SPIR_V_MAGIC_NUMBER 0x07230203
/* @source src/vulkan/runtime/vk_nir.c:vk_spirv_to_nir_with_result */

int main(void) {
   uint32_t words[] = {SPIR_V_MAGIC_NUMBER}, value = 3;
   VkSpecializationMapEntry entry = {0, 0, sizeof(value)};
   VkSpecializationInfo spec = {1, &entry, sizeof(value), &value};
   struct vk_physical_device physical = {0}; struct vk_device device = {&physical};
   struct spirv_to_nir_options options = {0}; struct nir_shader_compiler_options nir_options = {0};
   for (unsigned failure = 0; failure <= 3; ++failure) {
      allocation = compiler_calls = 0; fail_at = failure;
      nir_shader *out = (void *)(uintptr_t)1;
      VkResult result = vk_spirv_to_nir_with_result(&device, words, sizeof(words), MESA_SHADER_VERTEX,
         "main", &spec, &options, &nir_options, false, NULL, &out);
      CHECK(!live);
      if (failure) CHECK(result == VK_ERROR_OUT_OF_HOST_MEMORY && !out && !compiler_calls);
      else CHECK(result == VK_SUCCESS && out == &shader && compiler_calls == 1 && observed_value == 3);
   }
   fail_at = 0; compiler_calls = 0; nir_shader *out = NULL;
   CHECK(vk_spirv_to_nir_with_result(&device, words, sizeof(words), 0, "main", NULL,
      &options, &nir_options, false, NULL, &out) == VK_SUCCESS && observed_value == 0);
   spec.mapEntryCount = 0;
   CHECK(vk_spirv_to_nir_with_result(&device, words, sizeof(words), 0, "main", &spec,
      &options, &nir_options, false, NULL, &out) == VK_SUCCESS);
   invalid_spirv = true;
   CHECK(vk_spirv_to_nir_with_result(&device, words, sizeof(words), 0, "main", NULL,
      &options, &nir_options, false, NULL, &out) == VK_ERROR_UNKNOWN && !out && !live);
   puts("PASS specialization: all 3 allocation failures stop before compile; absent/empty/value/invalid controls");
}
