# Vulkan headers

Unmodified copies of the Khronos Vulkan headers, copied from the dmrecomp
project (`runtime/vulkan`, fetched there 2026-11-20). The GS back end opens the
Vulkan loader at run time (vulkan-1.dll), so these headers are the only Vulkan
thing the build needs.

- Source: https://github.com/KhronosGroup/Vulkan-Headers, tag `v1.4.369`
  (`VK_HEADER_VERSION` 369), folder `include/vulkan` (only vulkan.h,
  vulkan_core.h, vk_platform.h, vulkan_win32.h are kept) plus `include/vk_video`
  and `LICENSE.md`.
- Licence: Apache-2.0 OR MIT (see `LICENSE.md` and the SPDX line in each header).
