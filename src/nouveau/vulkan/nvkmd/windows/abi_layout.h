/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_ABI_LAYOUT_H
#define TG_GPU_ABI_LAYOUT_H
#include <stddef.h>

#if defined(__cplusplus)
#define TG_GPU_ABI_ASSERT(expr, message) static_assert(expr, message)
#elif defined(C_ASSERT)
#define TG_GPU_ABI_ASSERT(expr, message) C_ASSERT(expr)
#else
#define TG_GPU_ABI_ASSERT(expr, message) _Static_assert(expr, message)
#endif
#define TG_GPU_ABI_OFFSET(type, member, offset) \
    TG_GPU_ABI_ASSERT(offsetof(struct type, member) == (offset), #type "." #member)
#endif
