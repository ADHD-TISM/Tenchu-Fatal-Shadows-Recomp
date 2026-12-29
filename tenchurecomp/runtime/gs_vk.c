/* GS back end on Vulkan: in progress (NOTES.md "Vulkan"). Step 1, this file
 * now: the device. GS_RENDERER=vulkan (or wrc.ini renderer = vulkan) makes
 * the instance, picks the GPU, makes a device, queue and command pool, and
 * runs a self-test: a triangle drawn with the SPIR-V shaders from
 * runtime/shaders (tools/shaders.py) into a 64x64 image that is copied back
 * and checked. OpenGL still draws everything; the window, targets and the
 * batch drawing move here in the next steps. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk_ctx.h"
#include "vulkan/vulkan_win32.h"
#include "rt.h"
#include "config.h"
#include "gs_vk_spv.h"
extern volatile LONG g_shot_request;
void screenshot_save(uint32_t *pix, int w, int h, int bgra, int flip); int gsgl_extra_row(void);

#define X(n) PFN_##n n;
VK_FUNCS(X)
#undef X
VkCtx vkc;
static PFN_vkGetInstanceProcAddr gipa;

static int load_funcs(VkInstance i) {
#define X(n) if (!(n = (PFN_##n)gipa(i, #n))) { LOG("vk: %s is missing\n", #n); return 0; }
    VK_FUNCS(X)
#undef X
    return 1;
}
int vk_find_mem(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < vkc.mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (vkc.mem.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}
int vk_make_buffer(size_t size, VkBufferUsageFlags use, VkBuffer *b, VkDeviceMemory *m, void **map) {
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = use, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (vkCreateBuffer(vkc.dev, &bi, NULL, b) != VK_SUCCESS) return 0;
    VkMemoryRequirements r; vkGetBufferMemoryRequirements(vkc.dev, *b, &r);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int t = (use & VK_BUFFER_USAGE_TRANSFER_DST_BIT) ? vk_find_mem(r.memoryTypeBits, hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT) : -1;
    if (t < 0) t = vk_find_mem(r.memoryTypeBits, hv);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = (uint32_t)t };
    if (t < 0 || vkAllocateMemory(vkc.dev, &ai, NULL, m) != VK_SUCCESS) { vkDestroyBuffer(vkc.dev, *b, NULL); *b = VK_NULL_HANDLE; return 0; }
    vkBindBufferMemory(vkc.dev, *b, *m, 0);
    if (map && vkMapMemory(vkc.dev, *m, 0, VK_WHOLE_SIZE, 0, map) != VK_SUCCESS) return 0;
    return 1;
}
void vk_free_buffer(VkBuffer *b, VkDeviceMemory *m, void **map) {
    if (map && *map) { vkUnmapMemory(vkc.dev, *m); *map = NULL; }
    if (*b) vkDestroyBuffer(vkc.dev, *b, NULL);
    if (*m) vkFreeMemory(vkc.dev, *m, NULL);
    *b = VK_NULL_HANDLE; *m = VK_NULL_HANDLE;
}
VkShaderModule vk_make_module(const uint32_t *code, size_t words) {
    VkShaderModuleCreateInfo mi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = words * 4, .pCode = code };
    VkShaderModule m = VK_NULL_HANDLE;
    return vkCreateShaderModule(vkc.dev, &mi, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}
void vk_image_barrier(VkCommandBuffer c, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da,
                      VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da, .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(c, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}

/* the discrete GPU if there is one, with a graphics queue (presenting is checked when the window moves here) */
static int pick_device(void) {
    uint32_t n = 0; VkPhysicalDevice pd[16];
    vkEnumeratePhysicalDevices(vkc.inst, &n, NULL);
    if (n > 16) n = 16;
    if (!n || vkEnumeratePhysicalDevices(vkc.inst, &n, pd) < 0) { LOG("vk: no graphics device\n"); return 0; }
    int best = -1;
    for (uint32_t d = 0; d < n; d++) {
        VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(pd[d], &pr);
        uint32_t nq = 0; VkQueueFamilyProperties qp[16];
        vkGetPhysicalDeviceQueueFamilyProperties(pd[d], &nq, NULL);
        if (nq > 16) nq = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(pd[d], &nq, qp);
        int fam = -1;
        for (uint32_t q = 0; q < nq && fam < 0; q++) if (qp[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) fam = (int)q;
        if (fam < 0) continue;
        int score = pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if (score > best) {
            best = score; vkc.phys = pd[d]; vkc.qfam = (uint32_t)fam;
            LOG("vk: %s (Vulkan %u.%u.%u, driver %08x)\n", pr.deviceName, VK_API_VERSION_MAJOR(pr.apiVersion), VK_API_VERSION_MINOR(pr.apiVersion),
                VK_API_VERSION_PATCH(pr.apiVersion), pr.driverVersion);
        }
    }
    return best >= 0;
}

/* draw one triangle covering a 64x64 RGBA8 image in the push-constant colour, copy it back, check every pixel */
static int self_test(void) {
    int ok = 0;
    VkImage img = 0; VkDeviceMemory im = 0; VkImageView view = 0; VkRenderPass rp = 0; VkFramebuffer fb = 0;
    VkPipelineLayout pl = 0; VkPipeline pipe = 0; VkShaderModule vs = 0, fs = 0; VkBuffer rb = 0; VkDeviceMemory rm = 0; void *rmap = 0;
    VkCommandBuffer cb = 0; VkFence fence = 0;
    const uint32_t W = 64, H = 64;
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (vkCreateImage(vkc.dev, &ii, NULL, &img) != VK_SUCCESS) goto out;
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(vkc.dev, img, &mr);
    int mt = vk_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || vkAllocateMemory(vkc.dev, &ai, NULL, &im) != VK_SUCCESS) goto out;
    vkBindImageMemory(vkc.dev, img, im, 0);
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ii.format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    if (vkCreateImageView(vkc.dev, &vi, NULL, &view) != VK_SUCCESS) goto out;
    VkAttachmentDescription ad = { .format = ii.format, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    VkAttachmentReference ar = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sd = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ar };
    VkRenderPassCreateInfo rpi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ad, .subpassCount = 1, .pSubpasses = &sd };
    if (vkCreateRenderPass(vkc.dev, &rpi, NULL, &rp) != VK_SUCCESS) goto out;
    VkFramebufferCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp, .attachmentCount = 1, .pAttachments = &view, .width = W, .height = H, .layers = 1 };
    if (vkCreateFramebuffer(vkc.dev, &fi, NULL, &fb) != VK_SUCCESS) goto out;
    vs = vk_make_module(spv_selftest_vert, sizeof spv_selftest_vert / 4); fs = vk_make_module(spv_selftest_frag, sizeof spv_selftest_frag / 4);
    if (!vs || !fs) { LOG("vk: self-test shaders rejected\n"); goto out; }
    VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    if (vkCreatePipelineLayout(vkc.dev, &pli, NULL, &pl) != VK_SUCCESS) goto out;
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vin = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport vp = { 0, 0, (float)W, (float)H, 0, 1 }; VkRect2D sc = { { 0, 0 }, { W, H } };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState ba = { .colorWriteMask = 15 };
    VkPipelineColorBlendStateCreateInfo cbs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba };
    VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st, .pVertexInputState = &vin,
        .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = pl, .renderPass = rp };
    if (vkCreateGraphicsPipelines(vkc.dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe) != VK_SUCCESS) goto out;
    if (!vk_make_buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rb, &rm, &rmap)) goto out;
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vkc.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (vkAllocateCommandBuffers(vkc.dev, &cai, &cb) != VK_SUCCESS || vkCreateFence(vkc.dev, &fci, NULL, &fence) != VK_SUCCESS) goto out;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer(cb, &bi);
    VkClearValue cv = { .color = { { 0, 0, 0, 0 } } };
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb, .renderArea = sc, .clearValueCount = 1, .pClearValues = &cv };
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    const float col[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, col);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    VkBufferImageCopy bc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &bc);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    if (vkQueueSubmit(vkc.queue, 1, &si, fence) != VK_SUCCESS || vkWaitForFences(vkc.dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS) goto out;
    {   /* 1, 0.5, 0.25, 1 in UNORM8: 255, 128 or 127, 64 or 63, 255. Vulkan leaves the rounding of a value between
           two steps to the card: 0.5 * 255 = 127.5 is 127 on NVIDIA, which failed the test and lost Vulkan */
        const uint32_t want = 0xff4080ffu, *p = rmap; uint32_t bad = 0;
        for (uint32_t i = 0; i < W * H; i++) {
            uint32_t g = p[i] >> 8 & 0xff, b = p[i] >> 16 & 0xff;
            if ((p[i] & 0xff0000ffu) != 0xff0000ffu || (g != 128 && g != 127) || (b != 64 && b != 63)) bad++;
        }
        if (bad) LOG("vk: self-test: %u of %u pixels wrong (first %08x, want %08x)\n", bad, W * H, p[0], want);
        else ok = 1;
    }
out:
    if (fence) vkDestroyFence(vkc.dev, fence, NULL);
    vk_free_buffer(&rb, &rm, &rmap);
    if (pipe) vkDestroyPipeline(vkc.dev, pipe, NULL);
    if (pl) vkDestroyPipelineLayout(vkc.dev, pl, NULL);
    if (vs) vkDestroyShaderModule(vkc.dev, vs, NULL);
    if (fs) vkDestroyShaderModule(vkc.dev, fs, NULL);
    if (fb) vkDestroyFramebuffer(vkc.dev, fb, NULL);
    if (rp) vkDestroyRenderPass(vkc.dev, rp, NULL);
    if (view) vkDestroyImageView(vkc.dev, view, NULL);
    if (img) vkDestroyImage(vkc.dev, img, NULL);
    if (im) vkFreeMemory(vkc.dev, im, NULL);
    return ok;
}

/* ---- the window: surface, swapchain, present ------------------------------------
 * Step 2 bridge: OpenGL still draws, into its own hidden window; the finished
 * picture of the window's client size (RGBA, rows bottom-up as glReadPixels
 * gives them) comes in through gsvk_present_pixels, is copied into an R8G8B8A8
 * image and blitted (flipped, format converted) into the swapchain image.
 * FIFO when paced by vsync (the picture is presented `repeat` times for an
 * interval of refresh/60, as wglSwapInterval did), IMMEDIATE otherwise. */
static HWND vk_wnd;
static VkSurfaceKHR surf; static VkSwapchainKHR swap; static VkImage simg[16]; static uint32_t nimg;
static VkFormat sfmt; static VkExtent2D sext; static VkPresentModeKHR pmode_now; static int want_fifo;   /* 0 until choose_vsync (gs_gl.c) asks for vsync pacing */
static VkCommandBuffer pcb; static VkSemaphore acq_sem, rel_sem[16]; static VkFence pfence;
static VkImage pic; static VkDeviceMemory pic_mem; static int pic_w, pic_h;
static VkBuffer stg; static VkDeviceMemory stg_mem; static void *stg_map; static size_t stg_size;
static int sc_broken;
static VkSemaphore old_sem[256]; static int n_old_sem;   /* present semaphores of earlier swapchains */
/* the in-game menu is drawn into the swapchain image after the picture is blitted (vkd_present) */
static VkRenderPass menu_rp; static VkPipeline menu_pipe, area_pipe, sharp_pipe, easu_pipe, rcas_pipe; static VkPipelineLayout menu_pl; static VkDescriptorSetLayout menu_dsl;
static VkImageView sview[16]; static VkFramebuffer sfb[16];
static void destroy_menu_fbs(void) {
    for (int i = 0; i < 16; i++) {
        if (sfb[i]) { vkDestroyFramebuffer(vkc.dev, sfb[i], NULL); sfb[i] = VK_NULL_HANDLE; }
        if (sview[i]) { vkDestroyImageView(vkc.dev, sview[i], NULL); sview[i] = VK_NULL_HANDLE; }
    }
}

static void destroy_swapchain(void) {
    if (!swap) return;
    vkDeviceWaitIdle(vkc.dev);
    destroy_menu_fbs();
    /* rel_sem[] may still be held by presentation after vkDeviceWaitIdle: they go to old_sem (freed at exit) and the
       new swapchain gets new ones, so no semaphore is signalled while an old present may still wait on it */
    for (uint32_t i = 0; i < 16; i++) if (rel_sem[i]) { if (n_old_sem < 256) old_sem[n_old_sem++] = rel_sem[i]; rel_sem[i] = VK_NULL_HANDLE; }
    vkDestroySwapchainKHR(vkc.dev, swap, NULL); swap = 0; nimg = 0;
}
static int shot_ok;
static int make_swapchain(int cw, int ch) {
    destroy_swapchain();
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vkc.phys, surf, &caps) != VK_SUCCESS) return 0;
    VkExtent2D e = caps.currentExtent;
    if (e.width == 0xffffffffu) { e.width = (uint32_t)cw; e.height = (uint32_t)ch; }
    if (!e.width || !e.height) return 0;   /* minimised */
    uint32_t np = 0; VkPresentModeKHR pm[8]; VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    vkGetPhysicalDeviceSurfacePresentModesKHR(vkc.phys, surf, &np, NULL); if (np > 8) np = 8;
    vkGetPhysicalDeviceSurfacePresentModesKHR(vkc.phys, surf, &np, pm);
    if (!want_fifo) for (uint32_t k = 0; k < np; k++) if (pm[k] == VK_PRESENT_MODE_IMMEDIATE_KHR || (pm[k] == VK_PRESENT_MODE_MAILBOX_KHR && mode == VK_PRESENT_MODE_FIFO_KHR)) mode = pm[k];
    uint32_t n = caps.minImageCount + 1; if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
    VkSwapchainCreateInfoKHR si = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surf, .minImageCount = n, .imageFormat = sfmt,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = e, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT), .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = mode, .clipped = VK_TRUE };
    shot_ok = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;   /* the screenshot key copies the image */
    VkResult r = vkCreateSwapchainKHR(vkc.dev, &si, NULL, &swap);
    if (r != VK_SUCCESS) { LOG("vk: cannot make a swapchain (%d)\n", (int)r); swap = 0; return 0; }
    nimg = 16; vkGetSwapchainImagesKHR(vkc.dev, swap, &nimg, simg);
    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (uint32_t i = 0; i < nimg; i++) if (!rel_sem[i]) vkCreateSemaphore(vkc.dev, &sci, NULL, &rel_sem[i]);
    sext = e; pmode_now = mode;
    static int told; if (told++ < 6) LOG("vk: swapchain %ux%u, %u images, %s\n", e.width, e.height, nimg,
        mode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO (vsync)" : mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : "mailbox");
    return 1;
}
static int ensure_pic(int w, int h) {
    if (pic && w == pic_w && h == pic_h) return 1;
    if (pic) { vkDeviceWaitIdle(vkc.dev); vkDestroyImage(vkc.dev, pic, NULL); vkFreeMemory(vkc.dev, pic_mem, NULL); pic = 0; }
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { (uint32_t)w, (uint32_t)h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (vkCreateImage(vkc.dev, &ii, NULL, &pic) != VK_SUCCESS) { pic = 0; return 0; }
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(vkc.dev, pic, &mr);
    int mt = vk_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || vkAllocateMemory(vkc.dev, &ai, NULL, &pic_mem) != VK_SUCCESS) { vkDestroyImage(vkc.dev, pic, NULL); pic = 0; return 0; }
    vkBindImageMemory(vkc.dev, pic, pic_mem, 0);
    pic_w = w; pic_h = h;
    size_t need = (size_t)w * h * 4;
    if (need > stg_size) {
        vkDeviceWaitIdle(vkc.dev); vk_free_buffer(&stg, &stg_mem, &stg_map);
        if (!vk_make_buffer(need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &stg, &stg_mem, &stg_map)) { stg_size = 0; return 0; }
        stg_size = need;
    }
    return 1;
}

/* the window is ready: make its surface and swapchain (1 on success) */
static int menu_setup(void);
int gsvk_attach(HWND w) {
    if (!vkc.dev) return 0;
    vk_wnd = w;
    PFN_vkCreateWin32SurfaceKHR mk = (PFN_vkCreateWin32SurfaceKHR)gipa(vkc.inst, "vkCreateWin32SurfaceKHR");
    VkWin32SurfaceCreateInfoKHR si = { .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance = GetModuleHandleA(NULL), .hwnd = w };
    if (!mk || mk(vkc.inst, &si, NULL, &surf) != VK_SUCCESS) { LOG("vk: cannot make a surface for the window\n"); return 0; }
    VkBool32 ok = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(vkc.phys, vkc.qfam, surf, &ok) != VK_SUCCESS || !ok) { LOG("vk: the queue cannot present to the window\n"); return 0; }
    uint32_t nf = 0; VkSurfaceFormatKHR sf[64]; sfmt = VK_FORMAT_UNDEFINED;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vkc.phys, surf, &nf, NULL); if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vkc.phys, surf, &nf, sf);
    for (uint32_t k = 0; k < nf; k++) if (sf[k].format == VK_FORMAT_B8G8R8A8_UNORM && sf[k].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) sfmt = sf[k].format;
    for (uint32_t k = 0; k < nf && sfmt == VK_FORMAT_UNDEFINED; k++) if (sf[k].format == VK_FORMAT_R8G8B8A8_UNORM && sf[k].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) sfmt = sf[k].format;
    if (sfmt == VK_FORMAT_UNDEFINED) { LOG("vk: no plain 8-bit surface format\n"); return 0; }
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vkc.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    if (vkAllocateCommandBuffers(vkc.dev, &cai, &pcb) != VK_SUCCESS || vkCreateSemaphore(vkc.dev, &sci, NULL, &acq_sem) != VK_SUCCESS ||
        vkCreateFence(vkc.dev, &fci, NULL, &pfence) != VK_SUCCESS) return 0;
    RECT cr; GetClientRect(w, &cr);
    if (!make_swapchain(cr.right, cr.bottom)) LOG("vk: no swapchain yet (window %ldx%ld)\n", cr.right, cr.bottom);
    {   /* the present pipelines now, not at the first picture (that frame took 124 ms) */
        extern int g_vkdev;
        if (g_vkdev) {
            LARGE_INTEGER q0, q1, f; QueryPerformanceCounter(&q0); int ok = menu_setup(); QueryPerformanceCounter(&q1); QueryPerformanceFrequency(&f);
            LOG("vk: present pipelines %s (%.0f ms)\n", ok ? "made" : "not made", (q1.QuadPart - q0.QuadPart) * 1000.0 / f.QuadPart);
        }
    }
    LOG("vk: presenting to the window\n");
    return 1;
}
void gsvk_set_vsync(int on) { if (want_fifo != on) { want_fifo = on; sc_broken = 1; } }

/* present an RGBA picture of the client size, rows bottom-up; repeat >= 1 presents (vsync interval) */
void gsvk_present_pixels(const uint32_t *rgba, int w, int h, int repeat) {
    if (!surf || w <= 0 || h <= 0) return;
    if (!swap || sc_broken || (int)sext.width != w || (int)sext.height != h) { sc_broken = 0; if (!make_swapchain(w, h)) return; }
    if (!ensure_pic(w, h)) return;
    if (repeat < 1) repeat = 1;
    for (int rep = 0; rep < repeat; rep++) {
        vkWaitForFences(vkc.dev, 1, &pfence, VK_TRUE, UINT64_MAX);
        uint32_t idx;
        VkResult r = vkAcquireNextImageKHR(vkc.dev, swap, UINT64_MAX, acq_sem, VK_NULL_HANDLE, &idx);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { sc_broken = 1; return; }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("vk: acquire failed (%d)\n", (int)r); sc_broken = 1; return; }
        vkResetFences(vkc.dev, 1, &pfence);
        if (rep == 0) memcpy(stg_map, rgba, (size_t)w * h * 4);
        vkResetCommandBuffer(pcb, 0);
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        vkBeginCommandBuffer(pcb, &bi);
        if (rep == 0) {
            vk_image_barrier(pcb, pic, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy bc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
            vkCmdCopyBufferToImage(pcb, stg, pic, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
            vk_image_barrier(pcb, pic, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        vk_image_barrier(pcb, simg[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, h, 0 }, { w, 0, 1 } },   /* bottom-up rows: flipped */
                           .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)sext.width, (int)sext.height, 1 } } };
        vkCmdBlitImage(pcb, pic, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
        vk_image_barrier(pcb, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        vkEndCommandBuffer(pcb);
        VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acq_sem, .pWaitDstStageMask = &ws,
                            .commandBufferCount = 1, .pCommandBuffers = &pcb, .signalSemaphoreCount = 1, .pSignalSemaphores = &rel_sem[idx] };
        if (vkQueueSubmit(vkc.queue, 1, &si, pfence) != VK_SUCCESS) { LOG("vk: submit failed\n"); sc_broken = 1; return; }
        VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &rel_sem[idx],
                                .swapchainCount = 1, .pSwapchains = &swap, .pImageIndices = &idx };
        r = vkQueuePresentKHR(vkc.queue, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) sc_broken = 1;
        else if (r != VK_SUCCESS) { LOG("vk: present failed (%d)\n", (int)r); sc_broken = 1; return; }
    }
}


/* ==== the Vulkan device (gsdev.h), step 4 ===========================================
 * dtex = index + 1 into img[]. Commands go into the current frame slot's
 * command buffer; it is submitted at a present, when a read-back must wait,
 * or when the slot's staging/vertex space runs out. Three slots: a slot is
 * reused only after its fence, so its staging, vertex buffer, descriptor pool
 * and the objects freed while it was recording can go then. Every image
 * keeps its current layout; a change records a full barrier (all commands,
 * all memory: simple and safe; the draws inside one render pass need none).
 * Batches with the same target, depth and sampled images stay in one render
 * pass. */
#include "gsdev.h"
#define NSLOT 3
#define STAGE_BYTES (64u << 20)
#define VBUF_BYTES (32u << 20)
#define NIMG 4096
typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; int w, h, fmt, used; VkImageLayout layout; VkDescriptorSet set0; VkDeviceSize bytes; int pack; } vimg;   /* set0: its own texture set, made at first use; pack: a texture pack's picture (counted in pack_retiring) */
static vimg img[NIMG];
typedef struct {
    VkCommandPool pool; VkCommandBuffer cb; VkFence fence; int recording, pending; u64 serial;   /* a pool per slot: reset keeps its memory */
    VkBuffer sb; VkDeviceMemory sm; u8 *smap; u32 soff;
    VkBuffer vb; VkDeviceMemory vm; u8 *vmap; u32 voff;
    VkDescriptorPool dpool; u32 nsets;
    VkBuffer db; VkDeviceMemory dm; u8 *dmap; u32 ndd; VkDescriptorSet dset;   /* this slot's draw records (gs_draw DD) */
    VkBuffer ib; VkDeviceMemory im; VkDrawIndirectCommand *imap;   /* one indirect command per draw record (same index) */
    struct { int kind, idx; u64 h0, h1, h2, pack; } trash[512]; int ntrash;   /* kind 0 image (img, mem, view), 1 framebuffer, 2 texture set */
} vslot;
static vslot slot[NSLOT]; static int cs; static u64 serial_next = 1, serial_done; static int last_submit_ok = 1;
static u64 pack_retiring;   /* bytes of pack pictures in the slots' trash: freed by the game, not yet by Vulkan */
static u64 n_sub_late, t_sub_late, n_slotwait_late, t_slotwait_late, t_rec_late;
static u64 n_submits, n_waits, n_sets, n_sets_reused, n_passes, n_barriers, n_draws;   /* exit line "vk: ..." */
int g_vkdev;   /* the Vulkan device draws (GS_RENDERER=vulkan) */
static int g_vk_indirect;   /* runs of draws go out as one vkCmdDrawIndirect (VK_INDIRECT=0: one vkCmdDraw each) */
static VkSampler nearest_samp, linear_samp;
static VkDescriptorSetLayout dsl1, dsl6, dsl2; static VkPipelineLayout pl_draw, pl_res;
static VkDescriptorPool tpool; static VkDescriptorSet mip_dummy_set;   /* (unused since the image array) */
static VkDescriptorSetLayout dsl_arr, dsl_dd; static VkDescriptorPool arr_pool; static VkDescriptorSet tex_array;   /* every image, by index */
#define DD_MAX 32768   /* draw records per slot */
static VkDescriptorSet bound0, bound1;   /* what the current command buffer has bound for the draw layout */
/* the rest of the command buffer's state, so a draw records only what changed (5500 draws a stage frame) */
static VkPipeline bound_pipe; static int bound_vb, have_vp, have_sc, have_pc; static VkViewport cur_vp; static VkRect2D cur_sc;

static void state_forget(void) { bound0 = bound1 = VK_NULL_HANDLE; bound_pipe = VK_NULL_HANDLE; bound_vb = have_vp = have_sc = have_pc = 0; }
static VkShaderModule m_vs, m_fs, m_fsv, m_rfs;
static dtex dummy_img;
static uint32_t max_push; static VkSemaphore acq_slot[NSLOT];

static VkFormat vfmt(int f) { return f == DF_D32F ? VK_FORMAT_D32_SFLOAT : f == DF_RGBA32F ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM; }
static VkImageAspectFlags vasp(int f) { return f == DF_D32F ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }
static vimg *IM(dtex t) { return t && t <= NIMG && img[t - 1].used == 1 ? &img[t - 1] : NULL; }

/* ---- render pass state ---- */
static VkRenderPass rp_cache[2][2];   /* [colour fmt RGBA8 / RGBA32F][depth] */
static struct { dtex c, z; VkFramebuffer fb; } fbc[128]; static int nfbc;
static int pass_on; static dtex pass_c, pass_z;
/* draws with the same pass, pipeline and scissor collect into a run of indirect commands */
static u32 run_first, run_n; static u64 n_runs, brk_vp, brk_sc, brk_pipe, brk_pass, brk_gap;
static void flush_run(void) {
    if (!run_n) return;
    vslot *s = &slot[cs];
    vkCmdDrawIndirect(s->cb, s->ib, (VkDeviceSize)run_first * sizeof(VkDrawIndirectCommand), run_n, sizeof(VkDrawIndirectCommand));
    run_n = 0; n_runs++;
}
static void end_pass(void) { brk_pass += run_n != 0; flush_run(); if (pass_on) { vkCmdEndRenderPass(slot[cs].cb); pass_on = 0; } }
static VkCommandBuffer cmd(void);
/* All earlier GPU work is made available and visible to what follows. barrier_to only fires on a layout
   change: two copies into one image, or two passes on one target, in the same layout need this too. */
static u64 n_membar;
static void mem_barrier(void) {
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT };
    vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL); n_membar++;
}
static VkCommandBuffer xfer(void) { end_pass(); mem_barrier(); return cmd(); }   /* transfers run outside render passes */

static void slot_retire(vslot *s) {   /* the slot's commands are done: free what was waiting for that */
    for (int i = 0; i < s->ntrash; i++) {
        if (s->trash[i].kind == 0) {
            if (s->trash[i].h2) vkDestroyImageView(vkc.dev, (VkImageView)s->trash[i].h2, NULL);
            vkDestroyImage(vkc.dev, (VkImage)s->trash[i].h0, NULL);
            vkFreeMemory(vkc.dev, (VkDeviceMemory)s->trash[i].h1, NULL);
            pack_retiring -= s->trash[i].pack;
            img[s->trash[i].idx].used = 0;   /* the slot (and its array entry) can be reused now */
        } else if (s->trash[i].kind == 1) vkDestroyFramebuffer(vkc.dev, (VkFramebuffer)s->trash[i].h0, NULL);
        else { VkDescriptorSet d = (VkDescriptorSet)s->trash[i].h0; vkFreeDescriptorSets(vkc.dev, tpool, 1, &d); }
    }
    s->ntrash = 0; s->soff = 0; s->voff = 0; s->nsets = 0; s->ndd = 0;
    vkResetDescriptorPool(vkc.dev, s->dpool, 0);
    if (s->serial > serial_done) serial_done = s->serial;
    s->pending = 0;
}
static int getenv_cached_pool(void) { static int v = -1; if (v < 0) { const char *e = getenv("VK_POOL_RESET"); v = !(e && *e == '0'); } return v; }
static VkCommandBuffer cmd(void) {
    vslot *s = &slot[cs];
    if (!s->recording) {
        if (s->pending) { LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0); vkWaitForFences(vkc.dev, 1, &s->fence, VK_TRUE, UINT64_MAX); slot_retire(s);
            QueryPerformanceCounter(&q1); if (g_frame > 6150) { n_slotwait_late++; t_slotwait_late += (u64)(q1.QuadPart - q0.QuadPart); } }
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        if (getenv_cached_pool()) vkResetCommandPool(vkc.dev, s->pool, 0); else vkResetCommandBuffer(s->cb, 0);
        vkBeginCommandBuffer(s->cb, &bi);
        s->recording = 1; s->serial = serial_next++; state_forget();
    }
    return s->cb;
}
/* submit the current slot (with optional semaphores for a present), move to the next one */
static u64 submit(VkSemaphore wait, VkSemaphore signal) {
    vslot *s = &slot[cs];
    flush_run();
    if (!s->recording) { if (!wait && !signal) return serial_done; cmd(); }
    end_pass();
    vkEndCommandBuffer(s->cb);
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &s->cb,
                        .waitSemaphoreCount = wait ? 1 : 0, .pWaitSemaphores = &wait, .pWaitDstStageMask = &ws,
                        .signalSemaphoreCount = signal ? 1 : 0, .pSignalSemaphores = &signal };
    vkResetFences(vkc.dev, 1, &s->fence);
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    VkResult r = vkQueueSubmit(vkc.queue, 1, &si, s->fence); n_submits++; last_submit_ok = r == VK_SUCCESS;
    QueryPerformanceCounter(&q1); if (g_frame > 6150) { n_sub_late++; t_sub_late += (u64)(q1.QuadPart - q0.QuadPart); }
    if (r != VK_SUCCESS) { static int n; if (n++ < 5) LOG("vk: submit failed (%d)\n", (int)r); }
    s->recording = 0; s->pending = last_submit_ok;   /* a failed submit leaves an unsignalled fence: nothing may wait on it */
    if (!last_submit_ok) { void ab_mark_lost(u64); ab_mark_lost(s->serial); vkDeviceWaitIdle(vkc.dev); slot_retire(s); }   /* idle first: earlier slots may still draw from what this one frees */
    u64 done = s->serial;
    cs = (cs + 1) % NSLOT;
    return done;
}
static void wait_serial(u64 sr) {
    if (sr <= serial_done) return;
    if (slot[cs].recording && slot[cs].serial <= sr) submit(0, 0);
    for (int i = 0; i < NSLOT; i++) if (slot[i].pending && slot[i].serial <= sr) { vkWaitForFences(vkc.dev, 1, &slot[i].fence, VK_TRUE, UINT64_MAX); slot_retire(&slot[i]); }
}
static u64 t_submit, t_wait, t_wait_late, n_wait_late;   /* QPC ticks in submit() and in the read-back waits */
static void finish(void) { LARGE_INTEGER a, b, c; QueryPerformanceCounter(&a); u64 sr = submit(0, 0); QueryPerformanceCounter(&b); wait_serial(sr); QueryPerformanceCounter(&c); n_waits++; t_submit += (u64)(b.QuadPart - a.QuadPart); t_wait += (u64)(c.QuadPart - b.QuadPart); if (g_frame > 6150) { t_wait_late += (u64)(c.QuadPart - b.QuadPart); n_wait_late++; } }

static void barrier_to(dtex t, VkImageLayout to) {
    vimg *m = IM(t); if (!m || m->layout == to) return;
    end_pass();
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, .oldLayout = m->layout, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = m->img,
        .subresourceRange = { vasp(m->fmt), 0, VK_REMAINING_MIP_LEVELS, 0, 1 } };
    vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b); n_barriers++;
    m->layout = to;
}
static u8 *stage_alloc(u32 bytes, VkBuffer *buf, u32 *off) {
    if (bytes > STAGE_BYTES) return NULL;
    if (slot[cs].soff + bytes > STAGE_BYTES) submit(0, 0);
    cmd();
    vslot *s = &slot[cs];
    *buf = s->sb; *off = s->soff; s->soff = (s->soff + bytes + 255) & ~255u;
    return s->smap + *off;
}

static VkImageCreateInfo image_info(int w, int h, int fmt, int levels) {
    VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        (fmt == DF_D32F ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    return (VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = vfmt(fmt),
        .extent = { (uint32_t)w, (uint32_t)h, 1 }, .mipLevels = (uint32_t)levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = use, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
}
static dtex tex_new(int w, int h, int fmt, int levels) {
    int k; for (k = 0; k < NIMG && img[k].used; k++) {}
    if (k == NIMG) { LOG("vk: out of image slots\n"); return 0; }
    vimg *m = &img[k];
    VkImageCreateInfo ii = image_info(w, h, fmt, levels);
    if (vkCreateImage(vkc.dev, &ii, NULL, &m->img) != VK_SUCCESS) { LOG("vk: cannot make a %dx%d image\n", w, h); return 0; }
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(vkc.dev, m->img, &mr);
    int mt = vk_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    VkResult ar = mt < 0 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkAllocateMemory(vkc.dev, &ai, NULL, &m->mem);
    if (ar != VK_SUCCESS) {
        int live = 0; for (int i = 0; i < NIMG; i++) live += img[i].used == 1;
        LOG("vk: out of video memory: %dx%d image, format %d, %llu bytes, result %d, %d images live\n",
            w, h, fmt, (unsigned long long)mr.size, (int)ar, live);
        vkDestroyImage(vkc.dev, m->img, NULL); return 0;
    }
    if (vkBindImageMemory(vkc.dev, m->img, m->mem, 0) != VK_SUCCESS) {
        LOG("vk: cannot bind memory to a %dx%d image\n", w, h);
        vkDestroyImage(vkc.dev, m->img, NULL); vkFreeMemory(vkc.dev, m->mem, NULL); memset(m, 0, sizeof *m); return 0;
    }
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = m->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ii.format,
        .subresourceRange = { vasp(fmt), 0, (uint32_t)levels, 0, 1 } };
    if (vkCreateImageView(vkc.dev, &vi, NULL, &m->view) != VK_SUCCESS) {
        LOG("vk: cannot make a view of a %dx%d image\n", w, h);
        vkDestroyImage(vkc.dev, m->img, NULL); vkFreeMemory(vkc.dev, m->mem, NULL); memset(m, 0, sizeof *m); return 0;
    }
    m->w = w; m->h = h; m->fmt = fmt; m->used = 1; m->layout = VK_IMAGE_LAYOUT_UNDEFINED; m->bytes = mr.size;
    if (fmt != DF_D32F && tex_array) {
        VkDescriptorImageInfo ii = { nearest_samp, m->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSet wr = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = tex_array, .dstBinding = 0, .dstArrayElement = (uint32_t)k,
                                    .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii };
        vkUpdateDescriptorSets(vkc.dev, 1, &wr, 0, NULL);
        n_sets++;
    }
    return (dtex)(k + 1);
}
dtex vkd_tex_new(int w, int h, int fmt) { return tex_new(w, h, fmt, 1); }
dtex vkd_tex_new_mips(int w, int h, int levels) { dtex t = tex_new(w, h, DF_RGBA8, levels); if (t) IM(t)->pack = 1; return t; }
size_t vkd_tex_need(int w, int h, int levels) {   /* asked of an image that gets no memory */
    VkImageCreateInfo ii = image_info(w, h, DF_RGBA8, levels); VkImage im; VkMemoryRequirements mr;
    if (vkCreateImage(vkc.dev, &ii, NULL, &im) != VK_SUCCESS) return 0;
    vkGetImageMemoryRequirements(vkc.dev, im, &mr); vkDestroyImage(vkc.dev, im, NULL);
    return (size_t)mr.size;
}
size_t vkd_tex_retiring(void) { return (size_t)pack_retiring; }
void vkd_tex_free(dtex t) {
    vimg *m = IM(t); if (!m) return;
    if (pass_on && (pass_c == t || pass_z == t)) end_pass();
    vslot *s = &slot[cs]; cmd();
    for (int i = 0; i < nfbc; ) if (fbc[i].c == t || fbc[i].z == t) {
        if (s->ntrash < 512) { s->trash[s->ntrash].kind = 1; s->trash[s->ntrash].h0 = (u64)fbc[i].fb; s->ntrash++; }
        fbc[i] = fbc[--nfbc];
    } else i++;
    if (s->ntrash >= 510) { finish(); s = &slot[cs]; cmd(); }
    s->trash[s->ntrash].pack = m->pack ? m->bytes : 0; pack_retiring += s->trash[s->ntrash].pack;
    s->trash[s->ntrash].kind = 0; s->trash[s->ntrash].idx = (int)(m - img); s->trash[s->ntrash].h0 = (u64)m->img; s->trash[s->ntrash].h1 = (u64)m->mem; s->trash[s->ntrash].h2 = (u64)m->view; s->ntrash++;
    memset(m, 0, sizeof *m); m->used = 2;
}
void vkd_tex_upload(dtex t, int x, int y, int w, int h, const u32 *pix) {
    VkBuffer b; u32 off; u8 *p = stage_alloc((u32)w * h * 4, &b, &off); if (!p) return;
    memcpy(p, pix, (size_t)w * h * 4);
    end_pass(); barrier_to(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bc = { .bufferOffset = off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageOffset = { x, y, 0 }, .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
    if (!IM(t)) return;
    vkCmdCopyBufferToImage(xfer(), b, IM(t)->img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
}
int vkd_tex_upload_level(dtex t, int level, int w, int y, int rows, const u32 *pix) {
    if (!IM(t)) return 0;
    VkBuffer b; u32 off; u8 *p = stage_alloc((u32)w * rows * 4, &b, &off); if (!p) return 0;
    memcpy(p, pix, (size_t)w * rows * 4);
    end_pass(); barrier_to(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);   /* all levels */
    VkBufferImageCopy bc = { .bufferOffset = off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)level, 0, 1 },
                             .imageOffset = { 0, y, 0 }, .imageExtent = { (uint32_t)w, (uint32_t)rows, 1 } };
    vkCmdCopyBufferToImage(xfer(), b, IM(t)->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
    return 1;
}
int vkd_max_dim(void) { VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(vkc.phys, &pr); return (int)pr.limits.maxImageDimension2D; }
void vkd_clear_color(dtex t, float r, float g, float b, float a) {
    if (!IM(t)) return;   /* its allocation failed (logged) */
    barrier_to(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue c = { .float32 = { r, g, b, a } }; VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(xfer(), IM(t)->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &rg);
}
void vkd_clear_depth(dtex c, dtex z, float v) {
    (void)c;
    if (!IM(z)) return;
    barrier_to(z, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearDepthStencilValue d = { v, 0 }; VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    vkCmdClearDepthStencilImage(xfer(), IM(z)->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &d, 1, &rg);
}
static dtex scratch_img(dtex *s, int w, int h, int fmt) {   /* a scratch image at least w x h */
    vimg *m = IM(*s);
    if (m && m->w >= w && m->h >= h && m->fmt == fmt) return *s;
    int nw = w, nh = h; if (m) { if (m->w > nw) nw = m->w; if (m->h > nh) nh = m->h; vkd_tex_free(*s); }
    *s = vkd_tex_new(nw, nh, fmt);
    return *s;
}
static dtex upl_img, rd_img;
static void blit(dtex src, int sx, int sy, int sw, int sh, dtex dst, int dx, int dy, int dw, int dh, VkFilter f) {
    if (!IM(src) || !IM(dst)) return;
    barrier_to(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); barrier_to(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vimg *a = IM(src), *b = IM(dst);
    VkImageBlit bl = { .srcSubresource = { vasp(a->fmt), 0, 0, 1 }, .srcOffsets = { { sx, sy, 0 }, { sx + sw, sy + sh, 1 } },
                       .dstSubresource = { vasp(b->fmt), 0, 0, 1 }, .dstOffsets = { { dx, dy, 0 }, { dx + dw, dy + dh, 1 } } };
    vkCmdBlitImage(xfer(), a->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, f);
}
void vkd_put_rgba(dtex t, int tw, int th, int dx, int dy, int dw, int dh, const u32 *pix, int w, int h) {
    (void)tw; (void)th;
    if (!scratch_img(&upl_img, w, h, DF_RGBA8)) return;
    vkd_tex_upload(upl_img, 0, 0, w, h, pix);
    blit(upl_img, 0, 0, w, h, t, dx, dy, dw, dh, VK_FILTER_NEAREST);
}
void vkd_copy_rect(dtex src, int sx, int sy, dtex dst, int dx, int dy, int w, int h) {
    if (w <= 0 || h <= 0) return;
    vimg *a = IM(src), *b = IM(dst); if (!a || !b) return;
    if (a->fmt != b->fmt) { blit(src, sx, sy, w, h, dst, dx, dy, w, h, VK_FILTER_NEAREST); return; }
    barrier_to(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); barrier_to(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy ic = { .srcSubresource = { vasp(a->fmt), 0, 0, 1 }, .srcOffset = { sx, sy, 0 }, .dstSubresource = { vasp(b->fmt), 0, 0, 1 },
                       .dstOffset = { dx, dy, 0 }, .extent = { (uint32_t)w, (uint32_t)h, 1 } };
    vkCmdCopyImage(xfer(), a->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
}
/* read-back buffers: the synchronous one, and two per async owner */
static VkBuffer rbb; static VkDeviceMemory rbm; static void *rbmap; static size_t rbsize;
static int rb_ensure(VkBuffer *b, VkDeviceMemory *m, void **map, size_t *have, size_t need) {
    if (*have >= need) return 1;
    if (*b) { finish(); vk_free_buffer(b, m, map); }
    if (!vk_make_buffer(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, b, m, map)) { *have = 0; return 0; }
    *have = need; return 1;
}
static void copy_to_buffer(dtex t, int x, int y, int w, int h, VkBuffer b) {
    if (!IM(t)) return;
    barrier_to(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vimg *m = IM(t);
    VkBufferImageCopy bc = { .imageSubresource = { vasp(m->fmt), 0, 0, 1 }, .imageOffset = { x, y, 0 }, .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
    vkCmdCopyImageToBuffer(xfer(), m->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &bc);
    VkMemoryBarrier hb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
}
/* record the read of GS pixels (x, y, w, h) into buffer b as w x h RGBA (not exact) */
static void record_read_down(dtex t, int s, int x, int y, int w, int h, VkBuffer b) {
    if (s == 1) { copy_to_buffer(t, x, y, w, h, b); return; }
    if (!scratch_img(&rd_img, w, h, DF_RGBA8)) return;
    blit(t, x * s, y * s, w * s, h * s, rd_img, 0, 0, w, h, VK_FILTER_NEAREST);
    copy_to_buffer(rd_img, 0, 0, w, h, b);
}
void vkd_read_down(dtex t, int s, int x, int y, int w, int h, int exact, u32 *out) {
    if (s > 1 && exact) {
        size_t n = (size_t)w * s * h * s * 4;
        if (!rb_ensure(&rbb, &rbm, &rbmap, &rbsize, n)) return;
        copy_to_buffer(t, x * s, y * s, w * s, h * s, rbb); finish();
        const u32 *full = rbmap;
        for (int yy = 0; yy < h; yy++) for (int xx = 0; xx < w; xx++) out[(size_t)yy * w + xx] = full[(size_t)yy * s * w * s + xx * s];
        return;
    }
    if (!rb_ensure(&rbb, &rbm, &rbmap, &rbsize, (size_t)w * h * 4)) return;
    record_read_down(t, s, x, y, w, h, rbb); finish();
    memcpy(out, rbmap, (size_t)w * h * 4);
}
static struct { void *owner; int k; VkBuffer b; VkDeviceMemory m; void *map; size_t size; u64 serial; int full, lost; } ab[64];
/* the copies recorded under a submit that failed never ran: their buffers hold
   old bytes, which must not be handed out as the new read (Codex) */
void ab_mark_lost(u64 serial) { for (int i = 0; i < 64; i++) if (ab[i].full && ab[i].serial == serial) ab[i].lost = 1; }
int vkd_async_lost(void *owner, int k);
static int ab_find(void *owner, int k, int make) {
    for (int i = 0; i < 64; i++) if (ab[i].owner == owner && ab[i].k == k) return i;
    if (!make) return -1;
    for (int i = 0; i < 64; i++) if (!ab[i].owner) { memset(&ab[i], 0, sizeof ab[i]); ab[i].owner = owner; ab[i].k = k; return i; }
    return -1;
}
void vkd_read_down_async(dtex t, int s, int x, int y, int w, int h, void *owner, int k) {
    int i = ab_find(owner, k, 1); if (i < 0) return;
    if (ab[i].full && ab[i].serial > serial_done) wait_serial(ab[i].serial);   /* still being written: let it land */
    if (!rb_ensure(&ab[i].b, &ab[i].m, &ab[i].map, &ab[i].size, (size_t)w * h * 4)) return;
    record_read_down(t, s, x, y, w, h, ab[i].b);
    ab[i].serial = slot[cs].serial; ab[i].full = 1; ab[i].lost = 0;
}
const u32 *vkd_async_map(void *owner, int k) {
    int i = ab_find(owner, k, 0); if (i < 0 || !ab[i].full) return NULL;
    wait_serial(ab[i].serial);
    return ab[i].lost ? NULL : ab[i].map;
}
int vkd_async_lost(void *owner, int k) { int i = ab_find(owner, k, 0); return i >= 0 && ab[i].full && ab[i].lost; }
void vkd_async_unmap(void *owner, int k) { (void)owner; (void)k; }
void vkd_async_free(void *owner) {
    for (int i = 0; i < 64; i++) if (ab[i].owner == owner) {
        if (ab[i].full && ab[i].serial > serial_done) wait_serial(ab[i].serial);
        vk_free_buffer(&ab[i].b, &ab[i].m, &ab[i].map); memset(&ab[i], 0, sizeof ab[i]);
    }
}
/* Depth read without waiting (the lens-flare row, gs.c gs_rowread): the copy is
   recorded into the frame's commands; vkd_async_peek gives the floats once the
   slot's fence has signalled, checking fences without blocking. 0: the previous
   read into this owner has not landed yet (the caller skips this one). */
int vkd_read_depth_async(dtex z, int x, int y, int w, int h, void *owner, int k) {
    int i = ab_find(owner, k, 1); if (i < 0) return 0;
    if (ab[i].full && ab[i].serial > serial_done) return 0;
    if (!rb_ensure(&ab[i].b, &ab[i].m, &ab[i].map, &ab[i].size, (size_t)w * h * 4)) return 0;
    copy_to_buffer(z, x, y, w, h, ab[i].b);
    ab[i].serial = slot[cs].serial; ab[i].full = 1; ab[i].lost = 0;
    return 1;
}
/* the data if it has landed, else NULL; never waits. Slots retire in serial order
   only, so serial_done never passes a slot that is still running. */
const void *vkd_async_peek(void *owner, int k) {
    int i = ab_find(owner, k, 0); if (i < 0 || !ab[i].full) return NULL;
    while (ab[i].serial > serial_done) {
        vslot *lo = 0;
        for (int j = 0; j < NSLOT; j++) if (slot[j].pending && (!lo || slot[j].serial < lo->serial)) lo = &slot[j];
        if (!lo || vkGetFenceStatus(vkc.dev, lo->fence) != VK_SUCCESS) return NULL;
        slot_retire(lo);
    }
    return ab[i].lost ? NULL : ab[i].map;
}
void vkd_async_release(void *owner, int k) { int i = ab_find(owner, k, 0); if (i >= 0) ab[i].full = 0; }
void vkd_read_depth(dtex c, dtex z, int x, int y, int w, int h, float *out) {
    (void)c;
    if (!rb_ensure(&rbb, &rbm, &rbmap, &rbsize, (size_t)w * h * 4)) return;
    copy_to_buffer(z, x, y, w, h, rbb); finish();
    memcpy(out, rbmap, (size_t)w * h * 4);
}

/* ---- drawing ---- */
static VkRenderPass render_pass(int cfmt, int depth) {
    int ci = cfmt == DF_RGBA32F;
    if (rp_cache[ci][depth]) return rp_cache[ci][depth];
    VkAttachmentDescription ad[2] = {
        { .format = vfmt(cfmt), .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
        { .format = VK_FORMAT_D32_SFLOAT, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL } };
    VkAttachmentReference cr = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, zr = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sd = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cr,
                                .pDepthStencilAttachment = depth ? &zr : NULL };
    VkRenderPassCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = depth ? 2u : 1u, .pAttachments = ad, .subpassCount = 1, .pSubpasses = &sd };
    vkCreateRenderPass(vkc.dev, &ri, NULL, &rp_cache[ci][depth]);
    return rp_cache[ci][depth];
}
static VkFramebuffer framebuffer(dtex c, dtex z) {
    for (int i = 0; i < nfbc; i++) if (fbc[i].c == c && fbc[i].z == z) return fbc[i].fb;
    vimg *cm = IM(c), *zm = IM(z);
    VkImageView v[2] = { cm->view, zm ? zm->view : VK_NULL_HANDLE };
    int w = cm->w, h = cm->h; if (zm) { if (zm->w < w) w = zm->w; if (zm->h < h) h = zm->h; }
    VkFramebufferCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = render_pass(cm->fmt, zm != NULL),
        .attachmentCount = zm ? 2u : 1u, .pAttachments = v, .width = (uint32_t)w, .height = (uint32_t)h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE; vkCreateFramebuffer(vkc.dev, &fi, NULL, &fb);
    if (nfbc == 128) {   /* full: drop the oldest (after the commands using it) */
        vslot *s = &slot[cs]; cmd();
        if (s->ntrash >= 511) { finish(); s = &slot[cs]; cmd(); }
        s->trash[s->ntrash].kind = 1; s->trash[s->ntrash].h0 = (u64)fbc[0].fb; s->ntrash++;
        memmove(fbc, fbc + 1, 127 * sizeof fbc[0]); nfbc = 127;
    }
    fbc[nfbc].c = c; fbc[nfbc].z = z; fbc[nfbc].fb = fb; nfbc++;
    return fb;
}
static double t_pipe_ms;   /* time spent making draw pipelines on the GS thread */
double vkd_pipe_ms(void) { return t_pipe_ms; }   /* kernel.c's slow-frame report (read racily: a hint) */
/* Draw pipelines. The driver needs 30-370 ms for a new one (AMD), and a menu
 * screen needing ten new ones froze for a second. So:
 *  - a VkPipelineCache is loaded from vk_pipelines.bin and saved at exit
 *    (the driver checks its header; ours is checked too);
 *  - the keys used are written to vk_pipelines.keys, and a warm-up thread
 *    builds those keys plus a built-in list (warm_keys) at start-up, before
 *    the game asks for them.
 * VK_PIPE_CACHE=0: no files, no warm-up; VK_PIPE_CACHE=<file>: another file.
 * ptab: one slot per key (keys are 15 bits), set once by compare-exchange, so
 * readers need no lock; pfail marks a key whose pipeline the driver refused
 * (its draws are skipped, and it is not retried every draw). */
#define NKEY (1 << 15)
static VkPipeline volatile ptab[NKEY]; static volatile u8 pfail[NKEY]; static volatile LONG npc;
static VkPipelineCache pipe_cache; static char pipe_file[512]; static int pipe_keys_loaded = -1;
static HANDLE warm_thread; static volatile LONG warm_stop, warm_built;
/* keys seen in the menus and a Monte Carlo stage (VK_PIPE_KEYS_LOG=1 lists new ones) */
static const u16 warm_keys[] = { 0x1c0, 0x1ea, 0x1ee, 0x200, 0x20e, 0x2200, 0x22a, 0x2a, 0x381, 0x3c0, 0x3ea, 0x3ee, 0x3f2, 0x5c0, 0x5ce, 0x5d2, 0x5ea, 0x5ee,
    0x7c0, 0x7c1, 0x7ce, 0x7cf, 0x7d2, 0x7ea, 0x7ee, 0x7ef, 0x7f2, 0x17c0, 0x17ce, 0x4380, 0x43c0 };
static const VkCompareOp zop[4] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_GREATER };
/* key: bit 0 float colour, 1 depth, 2-4 ztest, 5 zwrite, 6-9 colour mask, 10 blend, 11-12 equation, 13 lines, 14 resolve */
static VkPipeline pc_find(u32 key) { return key < NKEY ? (VkPipeline)__atomic_load_n((void *const *)&ptab[key], __ATOMIC_ACQUIRE) : VK_NULL_HANDLE; }
/* pfail: 0 = fine; 255 = refused for good; 1..254 = out of memory that many times
   (retried after 120 frames each, at most 8 times: memory may come back) */
static volatile u64 pfail_until[NKEY];
/* build one pipeline; safe on any thread once vkd_init made the render passes */

static __thread VkResult make_res;
static VkPipeline make_pipeline(u32 key) {
    int fl = key & 1, dep = (key >> 1) & 1, zt = (key >> 2) & 7, zw = (key >> 5) & 1, cmk = (key >> 6) & 15, bl = (key >> 10) & 1, eq = (key >> 11) & 3, ln = (key >> 13) & 1, res = (key >> 14) & 1;
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = res ? m_fsv : m_vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = res ? m_rfs : m_fs, .pName = "main" } };
    VkVertexInputBindingDescription vb = { 0, sizeof(gs_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[4] = {
        { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gs_vertex, x) }, { 1, 0, VK_FORMAT_R8G8B8A8_USCALED, offsetof(gs_vertex, r) },
        { 2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gs_vertex, s) }, { 3, 0, VK_FORMAT_R32_SFLOAT, offsetof(gs_vertex, fog) } };
    VkPipelineVertexInputStateCreateInfo vin = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = res ? 0u : 1u, .pVertexBindingDescriptions = &vb, .vertexAttributeDescriptionCount = res ? 0u : 4u, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = ln ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = zt ? VK_TRUE : VK_FALSE, .depthWriteEnable = zt && zw ? VK_TRUE : VK_FALSE, .depthCompareOp = zt ? zop[(zt - 1) & 3] : VK_COMPARE_OP_ALWAYS };
    VkPipelineColorBlendAttachmentState ba = { .blendEnable = bl ? VK_TRUE : VK_FALSE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_SRC1_COLOR,
        .colorBlendOp = eq == 2 ? VK_BLEND_OP_REVERSE_SUBTRACT : eq == 1 ? VK_BLEND_OP_SUBTRACT : VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = (cmk & 1 ? VK_COLOR_COMPONENT_R_BIT : 0) | (cmk & 2 ? VK_COLOR_COMPONENT_G_BIT : 0) | (cmk & 4 ? VK_COLOR_COMPONENT_B_BIT : 0) | (cmk & 8 ? VK_COLOR_COMPONENT_A_BIT : 0) };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st, .pVertexInputState = &vin,
        .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
        .pColorBlendState = &cb, .pDynamicState = &dy, .layout = res ? pl_res : pl_draw, .renderPass = render_pass(fl ? DF_RGBA32F : DF_RGBA8, dep) };
    VkPipeline p = VK_NULL_HANDLE;
    make_res = vkCreateGraphicsPipelines(vkc.dev, pipe_cache, 1, &gp, NULL, &p);
    if (make_res != VK_SUCCESS) { LOG("vk: cannot make pipeline %x (VkResult %d)\n", key, (int)make_res); p = VK_NULL_HANDLE; }

    return p;
}
/* add a built pipeline; if another thread added the key first, keep theirs */
static VkPipeline pc_insert(u32 key, VkPipeline p) {
    if (key >= NKEY) return p;
    if (!p) {
        int oom = make_res == VK_ERROR_OUT_OF_HOST_MEMORY || make_res == VK_ERROR_OUT_OF_DEVICE_MEMORY;
        /* one compare-exchange per change: a permanent 255 is never overwritten, and two
           threads' out-of-memory failures both count (Codex) */
        u8 n = __atomic_load_n(&pfail[key], __ATOMIC_ACQUIRE);
        for (;;) {
            if (n == 255) break;
            u8 nn = oom && n < 8 ? (u8)(n + 1) : (u8)255;
            if (nn != 255) __atomic_store_n(&pfail_until[key], g_frame + 120, __ATOMIC_RELAXED);
            if (__atomic_compare_exchange_n(&pfail[key], &n, nn, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
        }
        return VK_NULL_HANDLE;
    }
    VkPipeline old = (VkPipeline)InterlockedCompareExchangePointer((void *volatile *)&ptab[key], (void *)p, NULL);
    if (!old) { InterlockedIncrement(&npc); return p; }
    vkDestroyPipeline(vkc.dev, p, NULL);   /* never bound: made by the thread that lost the race */
    return old;
}
/* VK_NULL_HANDLE: the driver cannot make it; the caller skips the draw */
static VkPipeline pipeline(u32 key) {
    VkPipeline p = pc_find(key);
    if (p) return p;
    if (key < NKEY) { u8 f = __atomic_load_n(&pfail[key], __ATOMIC_ACQUIRE);
        if (f == 255 || (f && g_frame < __atomic_load_n(&pfail_until[key], __ATOMIC_RELAXED))) return VK_NULL_HANDLE; }
    LARGE_INTEGER q0, q1, qf; QueryPerformanceCounter(&q0);
    p = pc_insert(key, make_pipeline(key));
    QueryPerformanceCounter(&q1); QueryPerformanceFrequency(&qf);
    double ms = (q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart; t_pipe_ms += ms;
    if (ms > 5) LOG("vk: pipeline %x took %.1f ms to make (frame %llu)\n", key, ms, (unsigned long long)g_frame);
    { static int kl = -1; if (kl < 0) { const char *e = getenv("VK_PIPE_KEYS_LOG"); kl = e && *e == '1'; }
      if (kl) LOG("vk: new pipeline key %#x at frame %llu\n", key, (unsigned long long)g_frame); }
    return p;
}

/* ---- pipeline cache files and warm-up ---------------------------------- */
static u32 file_keys[NKEY]; static int n_file_keys;
static DWORD WINAPI warm_main(void *arg) {
    (void)arg;
    LARGE_INTEGER q0, q1, qf; QueryPerformanceCounter(&q0); QueryPerformanceFrequency(&qf);
    int n = 0;
    for (int pass = 0; pass < 2 && !warm_stop; pass++) {
        int cnt = pass ? (int)(sizeof warm_keys / sizeof warm_keys[0]) : n_file_keys;
        for (int i = 0; i < cnt && !warm_stop; i++) {
            u32 k = pass ? warm_keys[i] : file_keys[i];
            if (k >= NKEY || pc_find(k) || __atomic_load_n(&pfail[k], __ATOMIC_ACQUIRE)) continue;
            pc_insert(k, make_pipeline(k)); n++;
        }
    }
    QueryPerformanceCounter(&q1);
    warm_built = n;
    LOG("vk: warm-up built %d pipelines in %.0f ms (background)\n", n, (q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart);
    return 0;
}
static void pipe_cache_open(const VkPhysicalDeviceProperties *pr) {
    const char *e = getenv("VK_PIPE_CACHE");
    if (e && !strcmp(e, "0")) { pipe_file[0] = 0; }
    else snprintf(pipe_file, sizeof pipe_file, "%s", e && *e ? e : "vk_pipelines.bin");
    void *data = NULL; size_t size = 0;
    if (pipe_file[0]) {
        FILE *f = fopen(pipe_file, "rb");
        if (f) {
            fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
            if (sz > 32 && sz < (64 << 20) && (data = malloc((size_t)sz)) && fread(data, 1, (size_t)sz, f) == (size_t)sz) size = (size_t)sz;
            fclose(f);
            /* header: length, version 1, vendor, device, UUID (Vulkan spec, VkPipelineCacheHeaderVersionOne) */
            const u32 *h = data;
            if (size && (h[0] < 32 || h[1] != 1 || h[2] != pr->vendorID || h[3] != pr->deviceID || memcmp(h + 4, pr->pipelineCacheUUID, 16))) {
                LOG("vk: %s is for another GPU or driver: starting a new one\n", pipe_file); size = 0;
            }
        }
        char kf[530]; snprintf(kf, sizeof kf, "%s.keys", pipe_file);
        f = fopen(kf, "r");
        if (f) { unsigned k; while (n_file_keys < NKEY && fscanf(f, "%x", &k) == 1) if (k < NKEY) file_keys[n_file_keys++] = k; fclose(f); }
    }
    VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = size, .pInitialData = size ? data : NULL };
    if (vkCreatePipelineCache(vkc.dev, &ci, NULL, &pipe_cache) != VK_SUCCESS) {
        ci.initialDataSize = 0; ci.pInitialData = NULL;
        if (vkCreatePipelineCache(vkc.dev, &ci, NULL, &pipe_cache) != VK_SUCCESS) pipe_cache = VK_NULL_HANDLE;
    }
    free(data);
    pipe_keys_loaded = n_file_keys;
    LOG("vk: pipeline cache %s (%zu bytes loaded, %d keys)\n", pipe_file[0] ? pipe_file : "off", size, n_file_keys);
    if (pipe_file[0]) warm_thread = CreateThread(NULL, 0, warm_main, NULL, 0, NULL);
}
/* at exit: stop the warm-up, then write the cache and the key list (each through a temp file) */
static void pipe_cache_save(void) {
    if (warm_thread) { warm_stop = 1; WaitForSingleObject(warm_thread, INFINITE); CloseHandle(warm_thread); warm_thread = NULL; }
    if (!pipe_cache || !pipe_file[0]) return;
    char tmp[560]; snprintf(tmp, sizeof tmp, "%s.%lu.tmp", pipe_file, (unsigned long)GetCurrentProcessId());
    size_t size = 0;
    if (vkGetPipelineCacheData(vkc.dev, pipe_cache, &size, NULL) == VK_SUCCESS && size) {
        void *d = malloc(size);
        if (d && vkGetPipelineCacheData(vkc.dev, pipe_cache, &size, d) == VK_SUCCESS) {
            FILE *f = fopen(tmp, "wb");
            if (f) { int ok = fwrite(d, 1, size, f) == size; ok &= fclose(f) == 0;
                     if (!ok || !MoveFileExA(tmp, pipe_file, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp); }
        }
        free(d);
    }
    int changed = 0;   /* a key not in the file (equal counts can hide one: a saved key failed, a new one worked; Codex) */
    { u8 *inf = calloc(NKEY, 1);
      if (inf) { for (int i = 0; i < n_file_keys; i++) inf[file_keys[i]] = 1;
                 for (u32 k = 0; k < NKEY && !changed; k++) if (ptab[k] && !inf[k]) changed = 1;
                 free(inf); }
      else changed = npc > pipe_keys_loaded; }
    if (changed) {   /* write all of them */
        char kf[530], kt[600]; snprintf(kf, sizeof kf, "%s.keys", pipe_file); snprintf(kt, sizeof kt, "%s.%lu.tmp", kf, (unsigned long)GetCurrentProcessId());
        FILE *f = fopen(kt, "w");
        if (f) {
            for (u32 k = 0; k < NKEY; k++) if (ptab[k]) fprintf(f, "%x\n", k);
            if (fclose(f) != 0 || !MoveFileExA(kt, kf, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(kt);
        }
    }
}
static void begin_pass(dtex c, dtex z) {
    if (pass_on && pass_c == c && pass_z == z) return;
    end_pass();
    barrier_to(c, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (z) barrier_to(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    vimg *cm = IM(c);
    VkFramebuffer fb = framebuffer(c, z);
    VkRenderPassBeginInfo rb = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = render_pass(cm->fmt, z != 0), .framebuffer = fb,
        .renderArea = { { 0, 0 }, { (uint32_t)cm->w, (uint32_t)cm->h } } };
    if (z) { vimg *zm = IM(z); if ((uint32_t)zm->w < rb.renderArea.extent.width) rb.renderArea.extent.width = (uint32_t)zm->w; if ((uint32_t)zm->h < rb.renderArea.extent.height) rb.renderArea.extent.height = (uint32_t)zm->h; }
    mem_barrier();   /* the previous pass on the same images, or a copy into them, may not have changed a layout */
    vkCmdBeginRenderPass(cmd(), &rb, VK_SUBPASS_CONTENTS_INLINE); n_passes++;
    pass_on = 1; pass_c = c; pass_z = z;
}
static VkDescriptorSet tex_set(VkDescriptorSetLayout l, const dtex *t, int n) {
    vslot *s = &slot[cs];
    /* the same images as the last set made in this slot: use it again */
    static VkDescriptorSet last; static dtex lt[7]; static int ln; static u64 lserial; static VkDescriptorSetLayout ll;
    if (last && ll == l && ln == n && lserial == s->serial && !memcmp(lt, t, sizeof(dtex) * (size_t)n)) { n_sets_reused++; return last; }
    if (s->nsets >= 8190) { submit(0, 0); s = &slot[cs]; cmd(); }
    VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->dpool, .descriptorSetCount = 1, .pSetLayouts = &l };
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vkc.dev, &ai, &set) != VK_SUCCESS) { submit(0, 0); s = &slot[cs]; cmd(); ai.descriptorPool = s->dpool; vkAllocateDescriptorSets(vkc.dev, &ai, &set); }
    s->nsets++;
    VkDescriptorImageInfo ii[7]; VkWriteDescriptorSet w[7];
    for (int k = 0; k < n; k++) {
        vimg *m = IM(t[k]); if (!m) m = IM(dummy_img);
        ii[k] = (VkDescriptorImageInfo){ nearest_samp, m->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        w[k] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = (uint32_t)k, .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[k] };
    }
    vkUpdateDescriptorSets(vkc.dev, (uint32_t)n, w, 0, NULL);
    n_sets++;
    last = set; ll = l; ln = n; lserial = slot[cs].serial; memcpy(lt, t, sizeof(dtex) * (size_t)n);
    return set;
}
static VkDescriptorSet set0_of(dtex t) {
    vimg *m = IM(t); if (!m) m = IM(dummy_img);
    if (m->set0) return m->set0;
    VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = tpool, .descriptorSetCount = 1, .pSetLayouts = &dsl1 };
    if (vkAllocateDescriptorSets(vkc.dev, &ai, &m->set0) != VK_SUCCESS) { LOG("vk: out of texture sets\n"); m->set0 = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    VkDescriptorImageInfo ii = { nearest_samp, m->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = m->set0, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii };
    vkUpdateDescriptorSets(vkc.dev, 1, &w, 0, NULL);
    n_sets++;
    return m->set0;
}
typedef struct { float f0[4], f1[4], f2[4], f3[4]; int i0[4], i1[4], i2[4], i3[4], i4[4], i5[4], i6[4], i7[4]; int t0[4], t1[4]; } vpush;   /* gs_draw DD, std430 */
_Static_assert(sizeof(vpush) == 224, "draw record layout");
static void pack(const dev_uniforms *u, int afail_pass, vpush *p) {
    memset(p, 0, sizeof *p);
    p->f0[0] = u->rtsize[0]; p->f0[1] = u->rtsize[1]; p->f0[2] = u->half; p->f0[3] = u->yoff;
    p->f1[0] = u->tsize[0]; p->f1[1] = u->tsize[1]; p->f1[2] = u->ta0; p->f1[3] = u->fix;
    memcpy(p->f2, u->tmap, 16);
    p->f3[0] = u->fogcol[0]; p->f3[1] = u->fogcol[1]; p->f3[2] = u->fogcol[2]; p->f3[3] = u->mipk;
    p->i0[0] = u->tme; p->i0[1] = u->fst; p->i0[2] = u->tfx; p->i0[3] = u->tcc;
    p->i1[0] = u->linear; p->i1[1] = u->rt24; p->i1[2] = u->aem; p->i1[3] = u->atst;
    p->i2[0] = u->aref; p->i2[1] = afail_pass; p->i2[2] = u->fge; p->i2[3] = u->fba;
    p->i3[0] = u->abe; p->i3[1] = u->csel; p->i3[2] = u->pabe; p->i3[3] = u->mxl;
    p->i4[0] = u->wrap[0]; p->i4[1] = u->wrap[1]; p->i4[2] = u->mmin; p->i4[3] = u->lcm;
    p->i5[0] = u->mipl; p->i5[1] = u->sgn[0]; p->i5[2] = u->sgn[1]; p->i5[3] = u->snap;
    memcpy(p->i6, u->region, 16); memcpy(p->i7, u->abd, 16);
}
static void vkd_draw_batch_(const dev_batch *b, const gs_vertex *v, u32 n);
void vkd_draw_batch(const dev_batch *b, const gs_vertex *v, u32 n) {
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0); vkd_draw_batch_(b, v, n); QueryPerformanceCounter(&q1);
    if (g_frame > 6150) t_rec_late += (u64)(q1.QuadPart - q0.QuadPart);
}
static void vkd_draw_batch_(const dev_batch *b, const gs_vertex *v, u32 n) {
    if (!n || !IM(b->color)) return;
    u32 bytes = n * (u32)sizeof(gs_vertex);
    if (bytes > VBUF_BYTES) return;
    int npass = (b->pass0 != 0) + (b->pass1 != 0);
    if (slot[cs].voff + bytes > VBUF_BYTES || slot[cs].ndd + (u32)npass > DD_MAX) submit(0, 0);
    cmd();
    vslot *s = &slot[cs]; u32 voff = s->voff; memcpy(s->vmap + voff, v, bytes); s->voff = voff + bytes;   /* whole vertices: drawn from firstVertex */
    /* sampled images out of any render pass, then the pass */
    int nt = b->u.mxl ? 1 + b->u.mxl : 1;
    for (int k = 0; k < nt; k++) if (IM(b->tex[k]) && b->tex[k] != b->color) {
        if (IM(b->tex[k])->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) barrier_to(b->tex[k], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if (IM(dummy_img)->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) barrier_to(dummy_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (b->dst && IM(b->dst) && b->dst != b->color && IM(b->dst)->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        barrier_to(b->dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);   /* the copy blends with destination alpha read */
    if (b->depth && !IM(b->depth)) return;
    begin_pass(b->color, b->depth);
    VkCommandBuffer c = cmd();
    if (!bound0) {   /* the image array and this slot's draw records: once per command buffer */
        VkDescriptorSet sets[2] = { tex_array, s->dset };
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_draw, 0, 2, sets, 0, NULL);
        bound0 = tex_array;
    }
    VkViewport vp = { 0, 0, (float)b->vw, (float)b->vh, 0, 1 };
    VkRect2D sc = { { b->scissor[0], b->scissor[1] }, { (uint32_t)b->scissor[2], (uint32_t)b->scissor[3] } };
    if (!have_vp || memcmp(&vp, &cur_vp, sizeof vp)) { brk_vp += run_n != 0; flush_run(); vkCmdSetViewport(c, 0, 1, &vp); cur_vp = vp; have_vp = 1; }
    if (!have_sc || memcmp(&sc, &cur_sc, sizeof sc)) { brk_sc += run_n != 0; flush_run(); vkCmdSetScissor(c, 0, 1, &sc); cur_sc = sc; have_sc = 1; }
    if (!bound_vb) { VkDeviceSize off = 0; vkCmdBindVertexBuffers(c, 0, 1, &s->vb, &off); bound_vb = 1; }
    u32 first = voff / (u32)sizeof(gs_vertex);
    u32 base = (IM(b->color)->fmt == DF_RGBA32F) | ((b->depth != 0) << 1) | ((u32)b->ztest << 2) | ((b->zwrite ? 1u : 0u) << 5) |
               ((b->blend ? 1u : 0u) << 10) | ((u32)b->blend_eq << 11) | ((b->lines ? 1u : 0u) << 13);
    u32 cm = (b->cm[0] ? 1u : 0u) | (b->cm[1] ? 2u : 0u) | (b->cm[2] ? 4u : 0u) | (b->cm[3] ? 8u : 0u);
    int ti[7];   /* the images' array indices: missing ones read the dummy */
    for (int k = 0; k < 7; k++) { dtex t = k < nt && IM(b->tex[k]) ? b->tex[k] : dummy_img; ti[k] = (int)t - 1; }
    for (int pass = 0; pass < 2; pass++) {
        if (!(pass ? b->pass1 : b->pass0)) continue;
        u32 k = base, m = cm;
        if (pass) {
            if (b->afail == 1) k &= ~(1u << 5);                    /* FB_ONLY */
            else if (b->afail == 2) m = 0;                         /* ZB_ONLY */
            else if (b->afail == 3) { m &= 7; k &= ~(1u << 5); }   /* RGB_ONLY */
        }
        VkPipeline pp = pipeline(k | m << 6);
        if (!pp) continue;   /* the driver refused this state: nothing sane to draw with */
        u32 di = s->ndd++;
        vpush *d = (vpush *)(s->dmap + (size_t)di * sizeof(vpush));
        pack(&b->u, pass, d);
        d->t0[0] = ti[0]; d->t0[1] = ti[1]; d->t0[2] = ti[2]; d->t0[3] = ti[3]; d->t1[0] = ti[4]; d->t1[1] = ti[5]; d->t1[2] = ti[6];
        d->t1[3] = b->dst && IM(b->dst) && b->dst != b->color ? (int)b->dst : 0;   /* destination copy: array index + 1, 0 none */
        if (pp != bound_pipe) { static u32 lastkey; if (g_frame > 6150) { extern u64 g_keyflip[16]; u32 x = (k | m << 6) ^ lastkey; for (int q = 0; q < 16; q++) if (x >> q & 1) g_keyflip[q]++; } lastkey = k | m << 6; brk_pipe += run_n != 0; flush_run(); vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pp); bound_pipe = pp; }
        n_draws++;
        if (!g_vk_indirect) { vkCmdDraw(c, n, 1, first, di); continue; }
        s->imap[di] = (VkDrawIndirectCommand){ n, 1, first, di };
        if (run_n && run_first + run_n != di) { brk_gap++; flush_run(); }
        if (!run_n) run_first = di;
        run_n++;
    }
}
void vkd_resolve(dtex dst, int vw, int vh, const int *scr, const int *cm, dtex src, dtex old, int wrap, const u32 *mask4) {
    flush_run();
    barrier_to(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (old != src) barrier_to(old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    begin_pass(dst, 0);
    VkCommandBuffer c = cmd();
    dtex t2[2] = { src, old };
    VkDescriptorSet set = tex_set(dsl2, t2, 2);
    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_res, 0, 1, &set, 0, NULL);
    { int vb = bound_vb; state_forget(); bound_vb = vb; }   /* the vertex buffer binding (or its absence) survives */
    VkViewport vp = { 0, 0, (float)vw, (float)vh, 0, 1 }; VkRect2D sc = { { scr[0], scr[1] }, { (uint32_t)scr[2], (uint32_t)scr[3] } };   /* only the batch's scissor */
    vkCmdSetViewport(c, 0, 1, &vp); vkCmdSetScissor(c, 0, 1, &sc); have_vp = have_sc = 0;
    u32 cmk = (cm[0] ? 1u : 0u) | (cm[1] ? 2u : 0u) | (cm[2] ? 4u : 0u) | (cm[3] ? 8u : 0u);
    VkPipeline rp = pipeline((1u << 14) | cmk << 6);
    if (!rp) return;   /* the driver refused the resolve pipeline */
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, rp); bound_pipe = VK_NULL_HANDLE;
    struct { u32 m[4]; int wrap; } pc = { { mask4[0], mask4[1], mask4[2], mask4[3] }, wrap };
    vkCmdPushConstants(c, pl_res, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    vkCmdDraw(c, 3, 1, 0, 0);
}

static int menu_failed;
static void menu_cleanup(void) {
    if (menu_pl) { vkDestroyPipelineLayout(vkc.dev, menu_pl, NULL); menu_pl = VK_NULL_HANDLE; }
    if (menu_dsl) { vkDestroyDescriptorSetLayout(vkc.dev, menu_dsl, NULL); menu_dsl = VK_NULL_HANDLE; }
    if (menu_rp) { vkDestroyRenderPass(vkc.dev, menu_rp, NULL); menu_rp = VK_NULL_HANDLE; }
    menu_failed = 1;
    LOG("vk: the in-game menu cannot be drawn on Vulkan\n");
}
static int menu_setup(void) {
    if (menu_pipe) return 1;
    if (menu_failed) return 0;
    VkAttachmentDescription ad = { .format = sfmt, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference cr = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sd = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cr };
    VkRenderPassCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ad, .subpassCount = 1, .pSubpasses = &sd };
    if (vkCreateRenderPass(vkc.dev, &ri, NULL, &menu_rp) != VK_SUCCESS) { menu_rp = VK_NULL_HANDLE; menu_cleanup(); return 0; }
    VkDescriptorSetLayoutBinding lb = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &lb };
    if (vkCreateDescriptorSetLayout(vkc.dev, &li, NULL, &menu_dsl) != VK_SUCCESS) { menu_dsl = VK_NULL_HANDLE; menu_cleanup(); return 0; }
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32 };   /* quad.vert: dst, src; fsr_easu.frag reads src */
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &menu_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (vkCreatePipelineLayout(vkc.dev, &pli, NULL, &menu_pl) != VK_SUCCESS) { menu_pl = VK_NULL_HANDLE; menu_cleanup(); return 0; }
    VkShaderModule vs = vk_make_module(spv_quad_vert, sizeof spv_quad_vert / 4), fs = vk_make_module(spv_menu_frag, sizeof spv_menu_frag / 4),
                   afs = vk_make_module(spv_area_frag, sizeof spv_area_frag / 4),   /* afs may fail: then no area pipeline */
                   sfs = vk_make_module(spv_sharp_frag, sizeof spv_sharp_frag / 4);
    if (!vs || !fs) { if (vs) vkDestroyShaderModule(vkc.dev, vs, NULL); if (fs) vkDestroyShaderModule(vkc.dev, fs, NULL); if (afs) vkDestroyShaderModule(vkc.dev, afs, NULL); if (sfs) vkDestroyShaderModule(vkc.dev, sfs, NULL); menu_cleanup(); return 0; }
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vin = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState ba = { .blendEnable = VK_TRUE,   /* as the OpenGL overlay: alpha blend, the window's alpha stays opaque */
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 15 };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st, .pVertexInputState = &vin,
        .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = menu_pl, .renderPass = menu_rp };
    VkResult r = vkCreateGraphicsPipelines(vkc.dev, VK_NULL_HANDLE, 1, &gp, NULL, &menu_pipe);
    if (r == VK_SUCCESS && afs) {   /* the picture through the area filter: the same pass, no blending */
        ba.blendEnable = VK_FALSE; st[1].module = afs;
        if (vkCreateGraphicsPipelines(vkc.dev, VK_NULL_HANDLE, 1, &gp, NULL, &area_pipe) != VK_SUCCESS) {
            area_pipe = VK_NULL_HANDLE;   /* optional: Smooth then blits bilinear, the menu still draws */
            LOG("vk: no area-filter present pipeline: Smooth uses a bilinear blit\n");
        }
    }
    if (r == VK_SUCCESS && sfs) {   /* the same, sharp bilinear */
        ba.blendEnable = VK_FALSE; st[1].module = sfs;
        if (vkCreateGraphicsPipelines(vkc.dev, VK_NULL_HANDLE, 1, &gp, NULL, &sharp_pipe) != VK_SUCCESS) {
            sharp_pipe = VK_NULL_HANDLE;
            LOG("vk: no sharp-bilinear present pipeline: a bilinear blit is used\n");
        }
    }
    if (r == VK_SUCCESS) {   /* FSR 1: the upscale into an image of its own, then the sharpening into the window */
        VkShaderModule es = vk_make_module(spv_fsr_easu_frag, sizeof spv_fsr_easu_frag / 4), rs2 = vk_make_module(spv_fsr_rcas_frag, sizeof spv_fsr_rcas_frag / 4);
        ba.blendEnable = VK_FALSE;
        if (es && rs2) {
            st[1].module = rs2;
            if (vkCreateGraphicsPipelines(vkc.dev, VK_NULL_HANDLE, 1, &gp, NULL, &rcas_pipe) != VK_SUCCESS) rcas_pipe = VK_NULL_HANDLE;
            st[1].module = es; gp.renderPass = render_pass(DF_RGBA8, 0);
            if (vkCreateGraphicsPipelines(vkc.dev, VK_NULL_HANDLE, 1, &gp, NULL, &easu_pipe) != VK_SUCCESS) easu_pipe = VK_NULL_HANDLE;
            gp.renderPass = menu_rp;
        }
        if (!easu_pipe || !rcas_pipe) LOG("vk: no FSR 1 present pipelines: its filter draws as Smooth\n");
        if (es) vkDestroyShaderModule(vkc.dev, es, NULL);
        if (rs2) vkDestroyShaderModule(vkc.dev, rs2, NULL);
    }
    vkDestroyShaderModule(vkc.dev, vs, NULL); vkDestroyShaderModule(vkc.dev, fs, NULL); if (afs) vkDestroyShaderModule(vkc.dev, afs, NULL);
    if (sfs) vkDestroyShaderModule(vkc.dev, sfs, NULL);
    if (r != VK_SUCCESS) { LOG("vk: cannot make the present pipelines (%d)\n", (int)r); menu_pipe = VK_NULL_HANDLE; menu_cleanup(); return 0; }
    return 1;
}
static VkFramebuffer menu_fb(uint32_t idx) {
    if (sfb[idx]) return sfb[idx];
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = simg[idx], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sfmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    if (vkCreateImageView(vkc.dev, &vi, NULL, &sview[idx]) != VK_SUCCESS) { sview[idx] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    VkFramebufferCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = menu_rp, .attachmentCount = 1, .pAttachments = &sview[idx],
        .width = sext.width, .height = sext.height, .layers = 1 };
    if (vkCreateFramebuffer(vkc.dev, &fi, NULL, &sfb[idx]) != VK_SUCCESS) { sfb[idx] = VK_NULL_HANDLE; vkDestroyImageView(vkc.dev, sview[idx], NULL); sview[idx] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    return sfb[idx];
}
/* the swapchain pass over image idx (in TRANSFER_DST, left in COLOR_ATTACHMENT): area = the picture's
   rect (src uv u0 v0 u1 v1 into the window viewport vx, y0 from the top, vw, vh) through the area filter,
   then the menu quad (rect: x0, y0 top, x1, y1 in NDC). Returns 0, with nothing recorded, if it cannot. */
static VkDescriptorSet quad_set(dtex t) {
    VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = slot[cs].dpool, .descriptorSetCount = 1, .pSetLayouts = &menu_dsl };
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vkc.dev, &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorImageInfo ii = { linear_samp, IM(t)->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii };
    vkUpdateDescriptorSets(vkc.dev, 1, &w, 0, NULL);
    return set;
}
static int draw_screen(uint32_t idx, dtex area, VkPipeline pipe, const float *uv, const int *vr, dtex menu, const float *rect) {
    if (!IM(area)) area = 0;
    if (!IM(menu)) menu = 0;
    if ((!area && !menu) || !menu_setup()) return 0;
    VkFramebuffer fb = menu_fb(idx); if (!fb) return 0;
    /* everything that can fail before the swapchain image changes layout: the caller's fallback assumes TRANSFER_DST */
    VkDescriptorSet aset = area ? quad_set(area) : VK_NULL_HANDLE, mset = menu ? quad_set(menu) : VK_NULL_HANDLE;
    if ((area && !aset) || (menu && !mset)) return 0;
    if (area) barrier_to(area, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (menu) barrier_to(menu, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkCommandBuffer c = cmd();
    vk_image_barrier(c, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    VkRenderPassBeginInfo rb = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = menu_rp, .framebuffer = fb, .renderArea = { { 0, 0 }, sext } };
    vkCmdBeginRenderPass(c, &rb, VK_SUBPASS_CONTENTS_INLINE);
    if (area) {
        VkViewport vp = { (float)vr[0], (float)vr[1], (float)vr[2], (float)vr[3], 0, 1 }; VkRect2D sc = { { vr[0], vr[1] }, { (uint32_t)vr[2], (uint32_t)vr[3] } };
        vkCmdSetViewport(c, 0, 1, &vp); vkCmdSetScissor(c, 0, 1, &sc);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, menu_pl, 0, 1, &aset, 0, NULL);
        float pc[8] = { -1, -1, 1, 1, uv[0], uv[1], uv[2], uv[3] };   /* GS row 0 at the top */
        vkCmdPushConstants(c, menu_pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
        vkCmdDraw(c, 4, 1, 0, 0);
    }
    if (menu) {
        VkViewport vp = { 0, 0, (float)sext.width, (float)sext.height, 0, 1 }; VkRect2D sc = { { 0, 0 }, sext };
        vkCmdSetViewport(c, 0, 1, &vp); vkCmdSetScissor(c, 0, 1, &sc);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, menu_pipe);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, menu_pl, 0, 1, &mset, 0, NULL);
        float pc[8] = { rect[0], rect[1], rect[2], rect[3], 0, 0, 1, 1 };
        vkCmdPushConstants(c, menu_pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
        vkCmdDraw(c, 4, 1, 0, 0);
    }
    vkCmdEndRenderPass(c);
    { int vb = bound_vb; state_forget(); bound_vb = vb; }   /* another pipeline and layout were bound */
    return 1;
}
/* FSR 1's first pass: src's rectangle uv, upscaled into an image of w x h; 0 if it cannot */
static dtex fsr_upscale(dtex src, const float *uv, int w, int h) {
    static dtex img_; static int iw, ih;
    if (iw != w || ih != h) {   /* a size that could not be made is not tried again every frame */
        if (img_) vkd_tex_free(img_);
        img_ = vkd_tex_new(w, h, DF_RGBA8); iw = w; ih = h;
    }
    if (!img_ || !IM(img_) || !IM(src)) return 0;
    VkFramebuffer fb = framebuffer(img_, 0);
    if (!fb) return 0;
    barrier_to(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier_to(img_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    end_pass();
    VkCommandBuffer c = cmd();
    VkDescriptorSet set = quad_set(src);   /* after cmd(): retiring the slot there resets the pool */
    if (!set) return 0;
    VkRenderPassBeginInfo rb = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = render_pass(DF_RGBA8, 0), .framebuffer = fb,
        .renderArea = { { 0, 0 }, { (uint32_t)w, (uint32_t)h } } };
    vkCmdBeginRenderPass(c, &rb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 }; VkRect2D sc = { { 0, 0 }, { (uint32_t)w, (uint32_t)h } };
    vkCmdSetViewport(c, 0, 1, &vp); vkCmdSetScissor(c, 0, 1, &sc);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, easu_pipe);
    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, menu_pl, 0, 1, &set, 0, NULL);
    float pc[8] = { -1, -1, 1, 1, uv[0], uv[1], uv[2], uv[3] };
    vkCmdPushConstants(c, menu_pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vkCmdDraw(c, 4, 1, 0, 0);
    vkCmdEndRenderPass(c);
    { int vb = bound_vb; state_forget(); bound_vb = vb; }
    return img_;
}
/* present: the picture's rectangle (u, v in 0..1 of src) into the window viewport, then the swapchain */
static int make_swapchain(int cw, int ch);
static int no_area(void) { static int v = -1; if (v < 0) v = getenv("GS_PRESENT_BILINEAR") != 0; return v; }   /* the old filter, for comparison */
void vkd_present(dtex src, float u0, float v0, float u1, float v1, int cw, int ch, int vx, int vy, int vw, int vh, int filter, int repeat, dtex menu, const float *mrect) {
    if (!surf || cw <= 0 || ch <= 0) { submit(0, 0); return; }
    int ex = gsgl_extra_row();   /* once: the screenshot waits for the GPU, and the mode may change meanwhile */
    if (!swap || sc_broken || (int)sext.width != cw || (int)sext.height != ch) { sc_broken = 0; vkDeviceWaitIdle(vkc.dev); if (!make_swapchain(cw, ch)) { submit(0, 0); return; } }
    if ((int)sext.width != cw || (int)sext.height != ch) {
        /* the window changed size after the caller read it (the swapchain follows the
           surface): scale the picture to the images, so no blit or scissor leaves them (Codex) */
        int sw = (int)sext.width, sh = (int)sext.height;
        vx = (int)((long long)vx * sw / cw); vw = (int)((long long)vw * sw / cw);
        vy = (int)((long long)vy * sh / ch); vh = (int)((long long)vh * sh / ch);
        cw = sw; ch = sh;
    }
    if (vx < 0) { vw += vx; vx = 0; }
    if (vy < 0) { vh += vy; vy = 0; }
    if (vx + vw > cw) vw = cw - vx;
    if (vy + vh > ch) vh = ch - vy;
    /* FSR 1's upscale: once, and before the first image is acquired (making its image or framebuffer may submit,
       which must not take recorded swapchain work with it) */
    dtex up = 0;
    if (filter == FILTER_FSR && !no_area() && menu_setup() && easu_pipe && rcas_pipe && vw > 0 && vh > 0) {
        vimg *sm = IM(src);
        const float uv[4] = { u0, v0, u1, v1 };
        if (sm && vh > (v1 - v0) * sm->h && (u1 - u0) * sm->w < 1.5f * vw) up = fsr_upscale(src, uv, vw, vh);
    }
    if (repeat < 1) repeat = 1;
    for (int rep = 0; rep < repeat; rep++) {
        uint32_t idx;
        VkCommandBuffer c = cmd(); end_pass();
        VkSemaphore acq = acq_slot[cs];
        VkResult r = vkAcquireNextImageKHR(vkc.dev, swap, UINT64_MAX, acq, VK_NULL_HANDLE, &idx);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { sc_broken = 1; submit(0, 0); return; }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { sc_broken = 1; submit(0, 0); return; }
        vk_image_barrier(c, simg[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkClearColorValue black = { .float32 = { 0, 0, 0, 1 } }; VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(c, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rg);
        vimg *m = IM(src);
        int y0 = ch - (vy + vh);   /* the viewport is given from the bottom-left (GL) */
        int pic = m && vw > 0 && vh > 0;
        VkPipeline pipe = VK_NULL_HANDLE;   /* Smooth and Sharp bilinear draw through a shader; the others blit */
        if (pic && !no_area() && menu_setup()) pipe = filter == FILTER_SMOOTH ? area_pipe : filter == FILTER_SHARP ? sharp_pipe : VK_NULL_HANDLE;
        dtex area = pipe ? src : 0;
        float auv[4] = { u0, v0, u1, v1 };
        if (pic && !no_area() && filter == FILTER_FSR) {
            if (up) { area = up; pipe = rcas_pipe; auv[0] = auv[1] = 0; auv[2] = auv[3] = 1; }
            else if (menu_setup() && area_pipe) { area = src; pipe = area_pipe; }   /* not enlarged: as Smooth */
        }
        VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { (int)(u0 * (m ? m->w : 0) + 0.5f), (int)(v0 * (m ? m->h : 0) + 0.5f), 0 }, { (int)(u1 * (m ? m->w : 0) + 0.5f), (int)(v1 * (m ? m->h : 0) + 0.5f), 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { vx, y0, 0 }, { vx + vw, y0 + vh, 1 } } };
        if (pic && !area) {   /* Sharp pixels and Bilinear blit; so do the shader filters without their pipeline */
            barrier_to(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); c = cmd();
            vk_image_barrier(c, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            vkCmdBlitImage(c, m->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, filter != FILTER_NEAREST ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        }
        int vr[4] = { vx, y0, vw, vh };
        int passed = (area || menu) && draw_screen(idx, area, pipe, auv, vr, menu, mrect);
        c = cmd();
        if (area && !passed) {   /* no pass (nothing recorded, still TRANSFER_DST): the old bilinear blit */
            barrier_to(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); c = cmd();
            vk_image_barrier(c, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            vkCmdBlitImage(c, m->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        }
        if (passed)
            vk_image_barrier(c, simg[idx], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        else
            vk_image_barrier(c, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        /* the screenshot key: copy this image out before it is shown */
        VkBuffer shot_b = VK_NULL_HANDLE; VkDeviceMemory shot_m = VK_NULL_HANDLE; void *shot_map = NULL;
        if (rep == 0 && !menu && InterlockedExchange(&g_shot_request, 0)) {   /* never with our menu drawn in */
            if (shot_ok && vk_make_buffer((size_t)sext.width * sext.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &shot_b, &shot_m, &shot_map) && shot_map) {
                /* after every earlier write to the image (the blit or draw, then the layout change above) */
                vk_image_barrier(c, simg[idx], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                                 VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy bc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { sext.width, sext.height, 1 } };
                vkCmdCopyImageToBuffer(c, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot_b, 1, &bc);
                VkMemoryBarrier host = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
                vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
                vk_image_barrier(c, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            } else { if (shot_b) vk_free_buffer(&shot_b, &shot_m, &shot_map); shot_b = VK_NULL_HANDLE; LOG("screenshot: this device cannot copy the window's picture\n"); }
        }
        int aslot = cs;
        submit(acq, rel_sem[idx]);
        if (!last_submit_ok) {   /* rel_sem will not be signalled: no present; the acquire semaphore stays signalled: a new one */
            vkDeviceWaitIdle(vkc.dev);
            vkDestroySemaphore(vkc.dev, acq_slot[aslot], NULL);
            VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            vkCreateSemaphore(vkc.dev, &sci, NULL, &acq_slot[aslot]);
            if (shot_b) vk_free_buffer(&shot_b, &shot_m, &shot_map);
            sc_broken = 1; return;
        }
        if (shot_b) {
            vkDeviceWaitIdle(vkc.dev);   /* once per screenshot */
            u32 *pix = malloc((size_t)sext.width * sext.height * 4);
            if (pix) memcpy(pix, shot_map, (size_t)sext.width * sext.height * 4);
            screenshot_save(pix, (int)sext.width, (int)sext.height - ex, sfmt == VK_FORMAT_B8G8R8A8_UNORM, 0);
            vk_free_buffer(&shot_b, &shot_m, &shot_map);
        }
        VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &rel_sem[idx],
                                .swapchainCount = 1, .pSwapchains = &swap, .pImageIndices = &idx };
        r = vkQueuePresentKHR(vkc.queue, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) sc_broken = 1;
    }
}
u64 g_keyflip[16];
void vkd_end_frame(void) { submit(0, 0); }
void vkd_stats(void) {
    if (g_vkdev) { LOG("vk: pipeline key bits flipped after frame 6150:"); for (int q = 0; q < 16; q++) LOG(" %d:%llu", q, (unsigned long long)g_keyflip[q]); LOG("\n"); }
    { LARGE_INTEGER f; QueryPerformanceFrequency(&f); if (g_vkdev) LOG("vk: read-backs: %.0f ms in their submits, %.0f ms waiting for the GPU\n", t_submit * 1000.0 / f.QuadPart, t_wait * 1000.0 / f.QuadPart);
      if (g_vkdev) LOG("vk: after frame 6150: %llu read-back waits, %.0f ms; %llu submits, %.0f ms; %llu slot reuses, %.0f ms (fence wait + retire); %.0f ms recording draws\n", (unsigned long long)n_wait_late, t_wait_late * 1000.0 / f.QuadPart,
          (unsigned long long)n_sub_late, t_sub_late * 1000.0 / f.QuadPart, (unsigned long long)n_slotwait_late, t_slotwait_late * 1000.0 / f.QuadPart, t_rec_late * 1000.0 / f.QuadPart); }
    if (g_vkdev) LOG("vk: %llu render passes, %llu barriers, %llu draws in %llu indirect calls; runs ended by viewport %llu, scissor %llu, pipeline %llu, pass/barrier/copy %llu, gap %llu\n", (unsigned long long)n_passes, (unsigned long long)n_barriers, (unsigned long long)n_draws, (unsigned long long)n_runs, (unsigned long long)brk_vp, (unsigned long long)brk_sc, (unsigned long long)brk_pipe, (unsigned long long)brk_pass, (unsigned long long)brk_gap);
    if (g_vkdev) LOG("vk: %llu submits, %llu waits for read-backs, %llu texture sets made, %llu reused, %d pipelines, %d framebuffers\n",
        (unsigned long long)n_submits, (unsigned long long)n_waits, (unsigned long long)n_sets, (unsigned long long)n_sets_reused, (int)npc, nfbc);
}

/* at exit (any path: frame limit, window closed, menu exit): the graphics threads finish what is queued
   and go idle, then the GPU finishes, before Windows unloads the driver. Once, during an exit with four
   GPU tests at once, a process kept spinning after its last line with its threads stopped mid-driver. */
static void vk_atexit(void) {
    if (!g_vkdev) return;
    extern void gst_sync(void); gst_sync();
    vkDeviceWaitIdle(vkc.dev);
    pipe_cache_save();
    for (int i = 0; i < n_old_sem; i++) vkDestroySemaphore(vkc.dev, old_sem[i], NULL);   /* earlier swapchains' present semaphores */
    n_old_sem = 0;
}
/* make the device objects (after gsvk_init); 1 = ready to draw */
int vkd_init(void) {
    VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(vkc.phys, &pr);
    max_push = pr.limits.maxPushConstantsSize;

    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(vkc.phys, VK_FORMAT_R8G8B8A8_USCALED, &fp);
    if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) { LOG("vk: R8G8B8A8_USCALED vertices not supported\n"); return 0; }
    VkSamplerCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0 };
    if (vkCreateSampler(vkc.dev, &si, NULL, &nearest_samp) != VK_SUCCESS) { LOG("vk: cannot make a sampler\n"); return 0; }
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    if (vkCreateSampler(vkc.dev, &si, NULL, &linear_samp) != VK_SUCCESS) { LOG("vk: cannot make a sampler\n"); return 0; }
    VkDescriptorSetLayoutBinding lb[6];
    for (int k = 0; k < 6; k++) lb[k] = (VkDescriptorSetLayoutBinding){ (uint32_t)k, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = lb };
    vkCreateDescriptorSetLayout(vkc.dev, &li, NULL, &dsl1);
    li.bindingCount = 6; vkCreateDescriptorSetLayout(vkc.dev, &li, NULL, &dsl6);
    li.bindingCount = 2; vkCreateDescriptorSetLayout(vkc.dev, &li, NULL, &dsl2);
    {   /* set 0: every image (partially bound, written while in use); set 1: the slot's draw records */
        VkDescriptorSetLayoutBinding ab = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NIMG, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
        VkDescriptorBindingFlags bf = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo bfi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = 1, .pBindingFlags = &bf };
        VkDescriptorSetLayoutCreateInfo ali = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bfi,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, .bindingCount = 1, .pBindings = &ab };
        if (vkCreateDescriptorSetLayout(vkc.dev, &ali, NULL, &dsl_arr) != VK_SUCCESS) { LOG("vk: no image array layout (descriptor indexing)\n"); return 0; }
        VkDescriptorSetLayoutBinding db = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
        VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &db };
        vkCreateDescriptorSetLayout(vkc.dev, &dli, NULL, &dsl_dd);
        VkDescriptorPoolSize aps[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NIMG }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NSLOT } };
        VkDescriptorPoolCreateInfo api = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
            .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = aps };
        if (vkCreateDescriptorPool(vkc.dev, &api, NULL, &arr_pool) != VK_SUCCESS) { LOG("vk: no image array pool\n"); return 0; }
        VkDescriptorSetAllocateInfo aai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = arr_pool, .descriptorSetCount = 1, .pSetLayouts = &dsl_arr };
        if (vkAllocateDescriptorSets(vkc.dev, &aai, &tex_array) != VK_SUCCESS) { LOG("vk: no image array\n"); return 0; }
    }
    VkDescriptorSetLayout two[2] = { dsl_arr, dsl_dd };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(vpush) };
    (void)pcr;
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = two };
    vkCreatePipelineLayout(vkc.dev, &pli, NULL, &pl_draw);
    VkPushConstantRange pcr2 = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 20 };
    pli.setLayoutCount = 1; pli.pSetLayouts = &dsl2; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr2; vkCreatePipelineLayout(vkc.dev, &pli, NULL, &pl_res);
    m_vs = vk_make_module(spv_gs_draw_vert, sizeof spv_gs_draw_vert / 4); m_fs = vk_make_module(spv_gs_draw_frag, sizeof spv_gs_draw_frag / 4);
    m_fsv = vk_make_module(spv_selftest_vert, sizeof spv_selftest_vert / 4); m_rfs = vk_make_module(spv_gs_resolve_frag, sizeof spv_gs_resolve_frag / 4);
    if (!m_vs || !m_fs || !m_fsv || !m_rfs) { LOG("vk: draw shaders rejected\n"); return 0; }
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192 * 7 };
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192, .poolSizeCount = 1, .pPoolSizes = &ps };
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vkc.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    for (int i = 0; i < NSLOT; i++) {
        vslot *s = &slot[i];
        VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vkc.qfam };
        if (vkCreateCommandPool(vkc.dev, &cpi, NULL, &s->pool) != VK_SUCCESS) return 0;
        cai.commandPool = s->pool;
        if (vkAllocateCommandBuffers(vkc.dev, &cai, &s->cb) != VK_SUCCESS || vkCreateFence(vkc.dev, &fci, NULL, &s->fence) != VK_SUCCESS ||
            vkCreateDescriptorPool(vkc.dev, &dpi, NULL, &s->dpool) != VK_SUCCESS ||
            !vk_make_buffer(STAGE_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &s->sb, &s->sm, (void **)&s->smap) ||
            !vk_make_buffer(VBUF_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &s->vb, &s->vm, (void **)&s->vmap) ||
            !vk_make_buffer((size_t)DD_MAX * sizeof(vpush), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &s->db, &s->dm, (void **)&s->dmap) ||
            !vk_make_buffer((size_t)DD_MAX * sizeof(VkDrawIndirectCommand), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, &s->ib, &s->im, (void **)&s->imap)) { LOG("vk: cannot make frame slot %d\n", i); return 0; }
        static VkDescriptorPool ddpool;
        if (!ddpool) {
            VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NSLOT };
            VkDescriptorPoolCreateInfo ddi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = NSLOT, .poolSizeCount = 1, .pPoolSizes = &dps };
            vkCreateDescriptorPool(vkc.dev, &ddi, NULL, &ddpool);
        }
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = ddpool, .descriptorSetCount = 1, .pSetLayouts = &dsl_dd };
        if (vkAllocateDescriptorSets(vkc.dev, &dai, &s->dset) != VK_SUCCESS) { LOG("vk: no draw-record set\n"); return 0; }
        VkDescriptorBufferInfo bi = { s->db, 0, VK_WHOLE_SIZE };
        VkWriteDescriptorSet wr = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dset, .dstBinding = 0, .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi };
        vkUpdateDescriptorSets(vkc.dev, 1, &wr, 0, NULL);
    }
    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (int i = 0; i < NSLOT; i++) vkCreateSemaphore(vkc.dev, &sci, NULL, &acq_slot[i]);
    VkDescriptorPoolSize tps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NIMG + 64 };
    VkDescriptorPoolCreateInfo tpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
                                       .maxSets = NIMG + 16, .poolSizeCount = 1, .pPoolSizes = &tps };
    if (vkCreateDescriptorPool(vkc.dev, &tpi, NULL, &tpool) != VK_SUCCESS) { LOG("vk: cannot make the texture set pool\n"); return 0; }
    dummy_img = vkd_tex_new(1, 1, DF_RGBA8); { u32 z = 0; vkd_tex_upload(dummy_img, 0, 0, 1, 1, &z); }
    {   /* the mip set of batches without mipmaps: all dummies, made once */
        VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = tpool, .descriptorSetCount = 1, .pSetLayouts = &dsl6 };
        if (vkAllocateDescriptorSets(vkc.dev, &ai, &mip_dummy_set) != VK_SUCCESS) return 0;
        VkDescriptorImageInfo ii[6]; VkWriteDescriptorSet w[6];
        for (int k = 0; k < 6; k++) {
            ii[k] = (VkDescriptorImageInfo){ nearest_samp, IM(dummy_img)->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            w[k] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = mip_dummy_set, .dstBinding = (uint32_t)k, .descriptorCount = 1,
                                           .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[k] };
        }
        vkUpdateDescriptorSets(vkc.dev, 6, w, 0, NULL);
    }
    { const char *e = getenv("VK_INDIRECT"); if (e && *e == '0') g_vk_indirect = 0; }
    for (int ci = 0; ci < 2; ci++) for (int d = 0; d < 2; d++) render_pass(ci ? DF_RGBA32F : DF_RGBA8, d);   /* before the warm-up thread uses them */
    pipe_cache_open(&pr);
    g_vkdev = 1;
    atexit(vk_atexit);
    LOG("vk: device ready: Vulkan draws the GS%s\n", g_vk_indirect ? " (runs of draws as indirect calls)" : "");
    return 1;
}

/* returns 1 when the device is up and the self-test passed */
int gsvk_init(void) {
    HMODULE lib = LoadLibraryA("vulkan-1.dll");
    if (!lib || !(gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, "vkGetInstanceProcAddr"))) { LOG("vk: no Vulkan loader (vulkan-1.dll)\n"); return 0; }
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    const char *ext[2] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
    VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "tenchurecomp", .apiVersion = VK_API_VERSION_1_2 };
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai, .enabledExtensionCount = 2, .ppEnabledExtensionNames = ext };
    VkResult r = create ? create(&ci, NULL, &vkc.inst) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) { LOG("vk: cannot make an instance (%d)\n", (int)r); return 0; }
    if (!load_funcs(vkc.inst) || !pick_device()) return 0;
    vkGetPhysicalDeviceMemoryProperties(vkc.phys, &vkc.mem);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = vkc.qfam, .queueCount = 1, .pQueuePriorities = &prio };
    const char *dext[1] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkPhysicalDeviceFeatures have, want = { 0 }; vkGetPhysicalDeviceFeatures(vkc.phys, &have);
    if (!have.dualSrcBlend) LOG("vk: the device has no dual-source blending: the GS blend cannot be drawn\n");
    want.dualSrcBlend = have.dualSrcBlend;
    want.shaderSampledImageArrayDynamicIndexing = have.shaderSampledImageArrayDynamicIndexing;   /* u_texs[index from the draw record] */
    if (!have.shaderSampledImageArrayDynamicIndexing) LOG("vk: no dynamic indexing of sampler arrays: the draw shader may not run\n");
    want.multiDrawIndirect = have.multiDrawIndirect; want.drawIndirectFirstInstance = have.drawIndirectFirstInstance;
    g_vk_indirect = have.multiDrawIndirect && have.drawIndirectFirstInstance;
    /* one array of every image, indexed per draw (gs_draw.frag), written while frames are in flight */
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .descriptorIndexing = VK_TRUE,
        .runtimeDescriptorArray = VK_TRUE, .descriptorBindingPartiallyBound = VK_TRUE, .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE };
    VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = dext, .pEnabledFeatures = &want, .pNext = &f12 };
    if ((r = vkCreateDevice(vkc.phys, &di, NULL, &vkc.dev)) != VK_SUCCESS) { LOG("vk: cannot make a device (%d)\n", (int)r); return 0; }
    vkGetDeviceQueue(vkc.dev, vkc.qfam, 0, &vkc.queue);
    VkCommandPoolCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vkc.qfam };
    if (vkCreateCommandPool(vkc.dev, &pi, NULL, &vkc.pool) != VK_SUCCESS) return 0;
    LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    int ok = self_test();
    QueryPerformanceCounter(&t1);
    LOG("vk: self-test %s (%.1f ms)\n", ok ? "passed: triangle drawn and read back" : "FAILED", (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
    return ok;
}
