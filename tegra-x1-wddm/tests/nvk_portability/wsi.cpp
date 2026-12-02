/* SPDX-License-Identifier: MIT
 * Actual Win32 image init/finish with GDI/Vulkan ownership-counting APIs. */
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "vulkan/vulkan_core.h"
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (0)
using HDC = void *; using HGDIOBJ = void *;
constexpr unsigned DIB_RGB_COLORS = 0, BI_RGB = 0;
#define HGDI_ERROR ((HGDIOBJ)(intptr_t)-1)
struct BITMAPINFOHEADER { unsigned biSize; int biWidth, biHeight; unsigned biPlanes, biBitCount, biCompression; };
struct BITMAPINFO { BITMAPINFOHEADER bmiHeader; };
struct BITMAP { int bmWidthBytes; };
struct VkIcdSurfaceWin32 { void *hwnd; };
struct Com { void Release() { CHECK(false); } };
struct wsi_image { bool live; };
struct wsi_win32_swapchain { struct { int image_info; } base; void *wnd; void *dxgi; };
struct wsi_win32_image {
   wsi_image base; wsi_win32_swapchain *chain;
   struct { Com *swapchain_res; } dxgi;
   struct { HDC dc; HGDIOBJ bmp; void *ppvBits; int bmp_row_pitch; } sw;
};
static int fault, window_dc, memory_dc, bitmap, backing, frees;
static int tag[3];
static VkResult wsi_create_image(void *chain, void *info, wsi_image *image) {
   image->live = true; ++backing;
   if (fault == 7) { image->live = false; --backing; ++frees; return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
   return VK_SUCCESS;
}
static void wsi_destroy_image(void *chain, wsi_image *image) {
   CHECK(image->live); image->live = false; --backing; ++frees;
}
static HDC GetDC(void *wnd) { if (fault == 1) return nullptr; ++window_dc; return &tag[0]; }
static int ReleaseDC(void *wnd, HDC dc) { CHECK(dc == &tag[0] && window_dc == 1); --window_dc; return 1; }
static HDC CreateCompatibleDC(HDC dc) { if (fault == 2) return nullptr; ++memory_dc; return &tag[1]; }
static int DeleteDC(HDC dc) { CHECK(dc == &tag[1] && memory_dc == 1); --memory_dc; return 1; }
static HGDIOBJ CreateDIBSection(HDC dc, const BITMAPINFO *info, unsigned colors, void **bits, void *section, unsigned offset) {
   if (fault == 3) return nullptr;
   ++bitmap; *bits = fault == 4 ? nullptr : &tag[2]; return &tag[2];
}
static int DeleteObject(HGDIOBJ obj) { CHECK(obj == &tag[2] && bitmap == 1); --bitmap; return 1; }
static HGDIOBJ SelectObject(HDC dc, HGDIOBJ obj) { return fault == 5 ? HGDI_ERROR : &tag[0]; }
static int GetObject(HGDIOBJ obj, int n, BITMAP *out) { out->bmWidthBytes = 32; return fault == 6 ? 0 : sizeof(*out); }
static void wsi_win32_image_finish(wsi_win32_swapchain *, const VkAllocationCallbacks *, wsi_win32_image *);
/* @source src/vulkan/wsi/wsi_common_win32.cpp:wsi_win32_image_init */
/* @source src/vulkan/wsi/wsi_common_win32.cpp:wsi_win32_image_finish */

int main() {
   for (fault = 0; fault <= 7; ++fault) {
      wsi_win32_swapchain chain{}; wsi_win32_image image{}; VkIcdSurfaceWin32 surface{&tag[0]};
      VkSwapchainCreateInfoKHR info{}; info.surface = reinterpret_cast<VkSurfaceKHR>(&surface); info.imageExtent = {8,8};
      frees = 0;
      VkResult result = wsi_win32_image_init(VK_NULL_HANDLE, &chain, &info, nullptr, &image);
      if (!fault) {
         CHECK(result == VK_SUCCESS && backing == 1 && memory_dc == 1 && bitmap == 1 && !window_dc);
         CHECK(image.sw.bmp_row_pitch == 32);
         wsi_win32_image_finish(&chain, nullptr, &image);
      } else {
         CHECK(result == (fault == 1 ? VK_ERROR_SURFACE_LOST_KHR :
                          fault == 7 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_OUT_OF_HOST_MEMORY));
      }
      CHECK(!backing && !bitmap && !memory_dc && !window_dc && frees == 1);
   }
   std::puts("PASS WSI: every partial GDI initialization boundary, common-image failure, success; exact cleanup");
}
