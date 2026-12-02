/* SPDX-License-Identifier: MIT */
#pragma once
#include "tgd3d.h"

namespace tgd3d::legacy9 {

struct ColorFormat {
   D3DDDIFORMAT legacy;
   DXGI_FORMAT format;
   bool target = true;
   bool opaque = false;
   VkComponentMapping components{}; // Non-identity entries override the common SRV mapping.
};

constexpr VkComponentMapping legacy_red{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE,
   VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
constexpr VkComponentMapping legacy_rg{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
   VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
constexpr VkComponentMapping legacy_luminance{VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
   VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
constexpr VkComponentMapping legacy_luminance_alpha{VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
   VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G};
constexpr VkComponentMapping legacy_alpha_one{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
   VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE};

// Storage bytes retain the D3D9 layout. Missing channels are one except A8,
// whose zero RGB mapping is already supplied by the common native/fallback view.
inline constexpr ColorFormat color_formats[] = {
   {D3DDDIFMT_X8R8G8B8, DXGI_FORMAT_B8G8R8X8_UNORM, true, true},
   {D3DDDIFMT_A8R8G8B8, DXGI_FORMAT_B8G8R8A8_UNORM},
   {D3DDDIFMT_R5G6B5, DXGI_FORMAT_B5G6R5_UNORM},
   {D3DDDIFMT_A1R5G5B5, DXGI_FORMAT_B5G5R5A1_UNORM},
   {D3DDDIFMT_X1R5G5B5, DXGI_FORMAT_B5G5R5A1_UNORM, true, true, legacy_alpha_one},
   {D3DDDIFMT_A4R4G4B4, DXGI_FORMAT_B4G4R4A4_UNORM},
   {D3DDDIFMT_X4R4G4B4, DXGI_FORMAT_B4G4R4A4_UNORM, true, true, legacy_alpha_one},
   {D3DDDIFMT_A8B8G8R8, DXGI_FORMAT_R8G8B8A8_UNORM},
   {D3DDDIFMT_X8B8G8R8, DXGI_FORMAT_R8G8B8A8_UNORM, true, true, legacy_alpha_one},
   {D3DDDIFMT_A2B10G10R10, DXGI_FORMAT_R10G10B10A2_UNORM},
   {D3DDDIFMT_A2R10G10B10, DXGI_FORMAT_R10G10B10A2_UNORM, false, false,
      {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A}},
   {D3DDDIFMT_G16R16, DXGI_FORMAT_R16G16_UNORM, true, false, legacy_rg},
   {D3DDDIFMT_A16B16G16R16, DXGI_FORMAT_R16G16B16A16_UNORM},
   {D3DDDIFMT_A8, DXGI_FORMAT_A8_UNORM},
   {D3DDDIFMT_L8, DXGI_FORMAT_R8_UNORM, false, false, legacy_luminance},
   {D3DDDIFMT_L16, DXGI_FORMAT_R16_UNORM, false, false, legacy_luminance},
   {D3DDDIFMT_A8L8, DXGI_FORMAT_R8G8_UNORM, false, false, legacy_luminance_alpha},
   {D3DDDIFMT_R16F, DXGI_FORMAT_R16_FLOAT, true, false, legacy_red},
   {D3DDDIFMT_G16R16F, DXGI_FORMAT_R16G16_FLOAT, true, false, legacy_rg},
   {D3DDDIFMT_A16B16G16R16F, DXGI_FORMAT_R16G16B16A16_FLOAT},
   {D3DDDIFMT_R32F, DXGI_FORMAT_R32_FLOAT, true, false, legacy_red},
   {D3DDDIFMT_G32R32F, DXGI_FORMAT_R32G32_FLOAT, true, false, legacy_rg},
   {D3DDDIFMT_A32B32G32R32F, DXGI_FORMAT_R32G32B32A32_FLOAT},
   {D3DDDIFMT_V8U8, DXGI_FORMAT_R8G8_SNORM, false, false, legacy_rg},
   {D3DDDIFMT_V16U16, DXGI_FORMAT_R16G16_SNORM, false, false, legacy_rg},
   {D3DDDIFMT_Q8W8V8U8, DXGI_FORMAT_R8G8B8A8_SNORM, false},
   {D3DDDIFMT_Q16W16V16U16, DXGI_FORMAT_R16G16B16A16_SNORM, false},
   {D3DDDIFMT_DXT1, DXGI_FORMAT_BC1_UNORM, false},
   {D3DDDIFMT_DXT2, DXGI_FORMAT_BC2_UNORM, false},
   {D3DDDIFMT_DXT3, DXGI_FORMAT_BC2_UNORM, false},
   {D3DDDIFMT_DXT4, DXGI_FORMAT_BC3_UNORM, false},
   {D3DDDIFMT_DXT5, DXGI_FORMAT_BC3_UNORM, false},
};

inline const ColorFormat *color_format(D3DDDIFORMAT format) {
   for (const auto &entry : color_formats) if (entry.legacy == format) return &entry;
   return nullptr;
}

// Unambiguous native layouts accepted by the common WDDM shared-image ABI.
// Swizzled/opaque aliases must not lose their meaning across OpenResource.
inline const ColorFormat *shared_color_format(DXGI_FORMAT format) {
   switch (format) {
   case DXGI_FORMAT_B8G8R8X8_UNORM: return color_format(D3DDDIFMT_X8R8G8B8);
   case DXGI_FORMAT_B8G8R8A8_UNORM: return color_format(D3DDDIFMT_A8R8G8B8);
   case DXGI_FORMAT_R8G8B8A8_UNORM: return color_format(D3DDDIFMT_A8B8G8R8);
   case DXGI_FORMAT_R10G10B10A2_UNORM: return color_format(D3DDDIFMT_A2B10G10R10);
   case DXGI_FORMAT_R16G16B16A16_FLOAT: return color_format(D3DDDIFMT_A16B16G16R16F);
   default: return nullptr;
   }
}

inline DXGI_FORMAT color_srgb_format(DXGI_FORMAT format) {
   switch (format) {
   case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
   case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
   case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   case DXGI_FORMAT_BC1_UNORM: return DXGI_FORMAT_BC1_UNORM_SRGB;
   case DXGI_FORMAT_BC2_UNORM: return DXGI_FORMAT_BC2_UNORM_SRGB;
   case DXGI_FORMAT_BC3_UNORM: return DXGI_FORMAT_BC3_UNORM_SRGB;
   default: return DXGI_FORMAT_UNKNOWN;
   }
}

inline DXGI_FORMAT color_resource_format(DXGI_FORMAT format) {
   switch (format) {
   case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
   case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_TYPELESS;
   case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
   case DXGI_FORMAT_BC1_UNORM: return DXGI_FORMAT_BC1_TYPELESS;
   case DXGI_FORMAT_BC2_UNORM: return DXGI_FORMAT_BC2_TYPELESS;
   case DXGI_FORMAT_BC3_UNORM: return DXGI_FORMAT_BC3_TYPELESS;
   default: return format;
   }
}

} // namespace tgd3d::legacy9
