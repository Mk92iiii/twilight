/* vk.c - Vulkan backend for the Maxwell 3D engine.
 *
 * The GPU command processor (gpu.c) keeps the 3D register file; on DRAW_END it calls vk_draw(), on CLEAR_BUFFERS
 * vk_clear(), and the display (vi.c) calls vk_present() for the buffer the game queued.
 *
 * Model:
 *  - Render targets (colour + depth) live in Vulkan images ("surfaces") keyed by guest address. They are not
 *    written back to guest memory; textures whose address matches a surface sample that image directly, and the
 *    presented buffer is read back from its surface.
 *  - Everything a draw reads from guest memory (vertices, indices, constant buffers, texture data) is copied into
 *    a host-visible stream buffer when the draw is recorded, so the game may reuse its memory right away.
 *  - Shaders come from the offline recompiler (work/shader_out/<hash>.{vert,frag}.spv + .meta).
 *  - One command buffer is recorded; it is submitted and waited for at present time or when the stream buffer
 *    fills up. All images stay in VK_IMAGE_LAYOUT_GENERAL; ordering uses global memory barriers. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <math.h>
#include "kernel.h"
#include "regs3d.h"
#include "texformats.h"
#include "gpu.h"

/* ---------------------------------------------------------------- function table */
#define VK_GLOBAL_FUNCS(X) X(vkCreateInstance) X(vkEnumerateInstanceVersion)
#define VK_INSTANCE_FUNCS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceProperties2)
#define VK_DEVICE_FUNCS(X) X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkWaitForFences) X(vkResetFences) X(vkCreateFence) X(vkResetCommandBuffer) \
    X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkBindBufferMemory) X(vkMapMemory) \
    X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImage) \
    X(vkDestroyImageView) X(vkFreeMemory) X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCreateShaderModule) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateGraphicsPipelines) \
    X(vkCreateSampler) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdSetViewport) \
    X(vkCmdSetScissor) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdPushDescriptorSetKHR) X(vkCmdDraw) \
    X(vkCmdDrawIndexed) X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkDeviceWaitIdle) X(vkCmdSetBlendConstants) X(vkCmdSetStencilReference) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) \
    X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) \
    X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) \
    X(vkCreatePipelineCache) X(vkGetPipelineCacheData) \
    X(vkCreateComputePipelines) X(vkCmdDispatch) X(vkCmdCopyBuffer)     X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkResetDescriptorPool) X(vkCmdBindDescriptorSets)
#define DECL(n) static PFN_##n n;
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
VK_GLOBAL_FUNCS(DECL) VK_INSTANCE_FUNCS(DECL) VK_DEVICE_FUNCS(DECL)

/* ---------------------------------------------------------------- device state */
static int g_vk_ok = -1;                 /* -1 not initialised, 0 failed, 1 ready */
static VkInstance g_inst;
static VkPhysicalDevice g_phys;
static VkDevice g_dev;
static VkQueue g_queue;
static uint32_t g_qfam;
static VkPhysicalDeviceMemoryProperties g_memprops;
static VkCommandPool g_pool;
static VkCommandBuffer g_cmds[2];
static VkFence g_fences[2];
static int g_slot, g_inflight[2];       /* slot being recorded; slots submitted and not yet waited for */
#define g_cmd g_cmds[g_slot]
#define g_fence g_fences[g_slot]
static int g_recording, g_rendering, g_has_clip_control;
static int g_cb_robust; static uint64_t g_cb_robust_align = 256;   /* robustness2: bind constant buffers over the supplied bytes only */
static CRITICAL_SECTION g_vk_cs;
static volatile LONG g_dbg_req, g_surf_req;   /* SSBU_CTL "DEBUG <n>" / "SURF" */
void vk_debug_request(int n) { InterlockedExchange(&g_dbg_req, n); }
static uint64_t g_skip_fs[16]; static volatile LONG g_nskip_fs;   /* SSBU_CTL "SKIPFS <hash>" / "SKIPFS 0" (clear) */
static volatile LONG g_no_stencil;   /* SSBU_CTL "STENCIL 0|1" */
void vk_stencil_enable(int on) { g_no_stencil = !on; }
void vk_skip_fs(uint64_t h) { if (!h) { g_nskip_fs = 0; return; } if (g_nskip_fs < 16) g_skip_fs[g_nskip_fs++] = h; }
void vk_surf_request(void) { InterlockedExchange(&g_surf_req, 1); }
static volatile LONG64 g_vk_draws, g_vk_draws_skipped, g_skip_shader, g_skip_stage, g_skip_rt, g_skip_pipe, g_vk_clears, g_vk_submits;

#define VKCHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { klog("vk: %s failed (%d) at %s:%d", #x, r_, __FILE__, __LINE__); } } while (0)

static uint32_t find_memtype(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_memprops.memoryTypeCount; i++)
        if ((bits >> i & 1) && (g_memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

/* ---------------------------------------------------------------- fragment-stage descriptor sets
 * Vulkan allows a single push-descriptor set per pipeline layout: the vertex stage keeps push descriptors (set 0), the
 * fragment stage uses ordinary descriptor sets (set 1), allocated from the pools of the slot being recorded and recycled
 * when that slot's fence has been waited for. (Two push sets happened to work on AMD; on NVIDIA the two stages read
 * each other's constant buffers and textures, and every frame came out as garbage.) */
#define DPOOLS 64
static VkDescriptorPool g_dpool[2][DPOOLS]; static int g_ndpool[2], g_dpcur[2];
static VkDescriptorPool dpool_new(void) {
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2048 * 8}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048 * 16},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048 * 4}};
    VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    ci.maxSets = 2048; ci.poolSizeCount = 3; ci.pPoolSizes = ps;
    VkDescriptorPool p = VK_NULL_HANDLE;
    VKCHECK(vkCreateDescriptorPool(g_dev, &ci, NULL, &p));
    return p;
}
static VkDescriptorSet dset_alloc(VkDescriptorSetLayout dsl) {
    int s = g_slot;
    for (;;) {
        if (g_dpcur[s] >= g_ndpool[s]) {
            if (g_ndpool[s] >= DPOOLS) { static int n; if (++n <= 4) klog("vk: descriptor pools full"); return VK_NULL_HANDLE; }
            if (!(g_dpool[s][g_ndpool[s]] = dpool_new())) return VK_NULL_HANDLE;
            g_ndpool[s]++;
        }
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_dpool[s][g_dpcur[s]]; ai.descriptorSetCount = 1; ai.pSetLayouts = &dsl;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkResult r = vkAllocateDescriptorSets(g_dev, &ai, &set);
        if (r == VK_SUCCESS) return set;
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) { klog("vk: vkAllocateDescriptorSets failed (%d)", r); return VK_NULL_HANDLE; }
        g_dpcur[s]++;
    }
}
static void dpool_reset(int s) {
    for (int i = 0; i < g_ndpool[s]; i++) vkResetDescriptorPool(g_dev, g_dpool[s][i], 0);
    g_dpcur[s] = 0;
}

/* ---------------------------------------------------------------- stream buffer (host visible ring, reset on wait) */
#define STREAM_SIZE (512ull << 20)
static VkBuffer g_sbuf; static VkDeviceMemory g_smem; static uint8_t *g_smap; static uint64_t g_spos;
static void vk_submit_wait(void);

static uint32_t g_stream_epoch = 1;     /* bumped each time the stream buffer is recycled */
#define SLOT_SIZE (STREAM_SIZE / 2)    /* each command buffer slot owns half of the stream buffer */
static uint64_t stream_alloc(uint64_t size, uint64_t align) {
    uint64_t p = (g_spos + align - 1) & ~(align - 1);
    if (p + size > SLOT_SIZE) { vk_submit_wait(); p = 0; g_stream_epoch++; }
    g_spos = p + size;
    return (uint64_t)g_slot * SLOT_SIZE + p;
}

/* ---------------------------------------------------------------- deferred destruction */
typedef struct Dead { VkImage img; VkImageView view; VkDeviceMemory mem; } Dead;
static Dead g_dead[1024]; static int g_ndead;
static void free_dead(void) {
    for (int i = 0; i < g_ndead; i++) {
        if (g_dead[i].view) vkDestroyImageView(g_dev, g_dead[i].view, NULL);
        if (g_dead[i].img) vkDestroyImage(g_dev, g_dead[i].img, NULL);
        if (g_dead[i].mem) vkFreeMemory(g_dev, g_dead[i].mem, NULL);
    }
    g_ndead = 0;
}

/* ---------------------------------------------------------------- command buffer */
/* last state sent into the command buffer being recorded: a draw skips the vkCmdSet / vkCmdBind calls that change nothing.
 * Every graphics pipeline declares the same dynamic states, so binding one keeps them; a new command buffer starts empty.
 * SSBU_VK_NODEDUP=1 sends everything (A/B check). */
static struct {
    int valid; VkPipeline pipe; int cull, front, dt, dw, dop, st; uint32_t sop[2][4];
    VkViewport vp; VkRect2D sc; float bc[4]; uint32_t sref[2], scmp[2], swm[2];
    VkBuffer ib; VkBuffer vb[17]; VkDeviceSize vo[17];
} g_dsh;
static int vk_nodedup(void) { static int v = -1; if (v < 0) { const char *e = getenv("SSBU_VK_NODEDUP"); v = e && *e == '1'; } return v; }
static void cmd_begin(void) {
    if (g_recording) return;
    memset(&g_dsh, 0, sizeof g_dsh);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKCHECK(vkBeginCommandBuffer(g_cmd, &bi));
    g_recording = 1;
    /* order against the other slot's commands, which may still be running on the GPU */
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
static void global_barrier(void) {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
static void end_rendering(void);
/* frame-time profile (logged every 300 presents): GPU fence waits, draw recording, present readback */
volatile LONG64 g_prof_draw, g_prof_wait, g_prof_present, g_prof_ndraw, g_prof_vb, g_prof_cb, g_prof_sb, g_prof_tex;
static inline int64_t prof_now(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
/* submit the slot being recorded (if any) without waiting */
static void slot_submit(void) {
    if (!g_recording) return;
    end_rendering();
    VKCHECK(vkEndCommandBuffer(g_cmd));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &g_cmd;
    VKCHECK(vkQueueSubmit(g_queue, 1, &si, g_fence));
    g_inflight[g_slot] = 1; g_recording = 0;
    InterlockedIncrement64(&g_vk_submits);
}
static void slot_wait(int k) {
    if (!g_inflight[k]) return;
    int64_t t0_ = prof_now();
    VKCHECK(vkWaitForFences(g_dev, 1, &g_fences[k], VK_TRUE, UINT64_MAX));
    g_prof_wait += prof_now() - t0_;
    VKCHECK(vkResetFences(g_dev, 1, &g_fences[k]));
    VKCHECK(vkResetCommandBuffer(g_cmds[k], 0));
    dpool_reset(k);
    g_inflight[k] = 0;
}
/* everything submitted and finished: the stream buffer and dead resources can be reused */
static void vk_submit_wait(void) {
    slot_submit();
    slot_wait(0); slot_wait(1);
    g_spos = 0; g_stream_epoch++;
    free_dead();
}
/* end of frame: submit this slot, continue recording in the other one once the GPU is done with it.
   The previous frame's readback, in the slot now waited for, stays readable until that slot allocates again. */
static void vk_submit_flip(void) {
    slot_submit();
    g_slot ^= 1;
    slot_wait(g_slot);
    g_spos = 0; g_stream_epoch++;
    if (g_ndead >= 768) { vk_submit_wait(); }
}

/* ---------------------------------------------------------------- formats */
static VkFormat color_format(uint32_t f) {
    switch (f) {
    case 0xC0: return VK_FORMAT_R32G32B32A32_SFLOAT; case 0xC1: return VK_FORMAT_R32G32B32A32_SINT;
    case 0xC2: return VK_FORMAT_R32G32B32A32_UINT;   case 0xC3: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0xC6: return VK_FORMAT_R16G16B16A16_UNORM;  case 0xC7: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0xC8: return VK_FORMAT_R16G16B16A16_SINT;   case 0xC9: return VK_FORMAT_R16G16B16A16_UINT;
    case 0xCA: return VK_FORMAT_R16G16B16A16_SFLOAT; case 0xCB: return VK_FORMAT_R32G32_SFLOAT;
    case 0xCC: return VK_FORMAT_R32G32_SINT;         case 0xCD: return VK_FORMAT_R32G32_UINT;
    case 0xCE: return VK_FORMAT_R16G16B16A16_SFLOAT; case 0xCF: return VK_FORMAT_B8G8R8A8_UNORM;
    case 0xD0: return VK_FORMAT_B8G8R8A8_SRGB;       case 0xD1: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0xD2: return VK_FORMAT_A2B10G10R10_UINT_PACK32; case 0xD5: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0xD6: return VK_FORMAT_R8G8B8A8_SRGB;       case 0xD7: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0xD8: return VK_FORMAT_R8G8B8A8_SINT;       case 0xD9: return VK_FORMAT_R8G8B8A8_UINT;
    case 0xDA: return VK_FORMAT_R16G16_UNORM;        case 0xDB: return VK_FORMAT_R16G16_SNORM;
    case 0xDC: return VK_FORMAT_R16G16_SINT;         case 0xDD: return VK_FORMAT_R16G16_UINT;
    case 0xDE: return VK_FORMAT_R16G16_SFLOAT;       case 0xDF: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case 0xE0: return VK_FORMAT_B10G11R11_UFLOAT_PACK32; case 0xE3: return VK_FORMAT_R32_SINT;
    case 0xE4: return VK_FORMAT_R32_UINT;            case 0xE5: return VK_FORMAT_R32_SFLOAT;
    case 0xE6: return VK_FORMAT_B8G8R8A8_UNORM;      case 0xE7: return VK_FORMAT_B8G8R8A8_SRGB;
    case 0xE8: return VK_FORMAT_R5G6B5_UNORM_PACK16; case 0xE9: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 0xEA: return VK_FORMAT_R8G8_UNORM;          case 0xEB: return VK_FORMAT_R8G8_SNORM;
    case 0xEC: return VK_FORMAT_R8G8_SINT;           case 0xED: return VK_FORMAT_R8G8_UINT;
    case 0xEE: return VK_FORMAT_R16_UNORM;           case 0xEF: return VK_FORMAT_R16_SNORM;
    case 0xF0: return VK_FORMAT_R16_SINT;            case 0xF1: return VK_FORMAT_R16_UINT;
    case 0xF2: return VK_FORMAT_R16_SFLOAT;          case 0xF3: return VK_FORMAT_R8_UNORM;
    case 0xF4: return VK_FORMAT_R8_SNORM;            case 0xF5: return VK_FORMAT_R8_SINT;
    case 0xF6: return VK_FORMAT_R8_UINT;             case 0xF9: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0xFA: return VK_FORMAT_R8G8B8A8_SRGB;
    default: return VK_FORMAT_UNDEFINED;
    }
}
static VkFormat zeta_format(uint32_t f) {
    switch (f) {
    case 0x0A: return VK_FORMAT_D32_SFLOAT;
    case 0x13: return VK_FORMAT_D16_UNORM;
    case 0x14: case 0x15: case 0x16: case 0x19: return VK_FORMAT_D32_SFLOAT_S8_UINT;   /* no D24S8 on AMD */
    case 0x17: return VK_FORMAT_S8_UINT;
    default: return VK_FORMAT_UNDEFINED;
    }
}
static int format_has_stencil(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT; }

/* ---------------------------------------------------------------- images */
typedef struct Image { VkImage img; VkImageView view; VkDeviceMemory mem;
                       int kind; uint32_t layers; VkImageViewType vtype; } Image;   /* kind: 0 2D (layers), 1 cube (layers = 6n), 2 3D (layers = depth) */

static Image image_create_ex(uint32_t w, uint32_t h, VkFormat fmt, int depth, int sampled_only, int kind, uint32_t n) {
    Image im = {0};
    if (!n) n = 1;
    uint32_t layers = kind == 2 ? 1 : n;
    im.kind = kind; im.layers = n;
    im.vtype = kind == 2 ? VK_IMAGE_VIEW_TYPE_3D : kind == 1 ? (n == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
             : n > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = kind == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent.width = w ? w : 1; ci.extent.height = h ? h : 1;
    ci.extent.depth = kind == 2 ? n : 1; ci.mipLevels = 1; ci.arrayLayers = layers; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    if (kind == 1) ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!sampled_only) ci.usage |= depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g_dev, &ci, NULL, &im.img) != VK_SUCCESS) { klog("vk: image %ux%u fmt %d failed", w, h, fmt); return im; }
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(g_dev, im.img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size; ai.memoryTypeIndex = find_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VKCHECK(vkAllocateMemory(g_dev, &ai, NULL, &im.mem));
    VKCHECK(vkBindImageMemory(g_dev, im.img, im.mem, 0));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.img; vi.viewType = im.vtype; vi.format = fmt;
    vi.subresourceRange.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = layers;
    VKCHECK(vkCreateImageView(g_dev, &vi, NULL, &im.view));
    /* to GENERAL, contents cleared to 0 */
    cmd_begin();
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = im.img;
    b.subresourceRange.aspectMask = depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | (format_has_stencil(fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) : VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = layers;
    b.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    int was_rendering = g_rendering;
    if (was_rendering) end_rendering();
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    if (depth) {
        VkClearDepthStencilValue z = {1.0f, 0};
        vkCmdClearDepthStencilImage(g_cmd, im.img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &b.subresourceRange);
    } else {
        VkClearColorValue c = {{0, 0, 0, 0}};
        vkCmdClearColorImage(g_cmd, im.img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &b.subresourceRange);
    }
    global_barrier();
    return im;
}
static Image image_create(uint32_t w, uint32_t h, VkFormat fmt, int depth, int sampled_only) {
    return image_create_ex(w, h, fmt, depth, sampled_only, 0, 1);
}

/* ---- texture component swizzle (TIC word 0 bits 19..30: x/y/z/w source). UI textures rely on it, e.g. an R8 glyph
   atlas sampled as (1,1,1,R): without it alpha reads as 1 and transparent texels show up as black boxes. */
#define SWZ_IDENTITY (2u | 3u << 3 | 4u << 6 | 5u << 9)
static uint32_t tic_swizzle(const uint32_t *tic) { return (tic[0] >> 19) & 0xFFF; }
static VkComponentSwizzle swz_comp(uint32_t s) {
    switch (s & 7) {
    case 0: return VK_COMPONENT_SWIZZLE_ZERO;
    case 2: return VK_COMPONENT_SWIZZLE_R;
    case 3: return VK_COMPONENT_SWIZZLE_G;
    case 4: return VK_COMPONENT_SWIZZLE_B;
    case 5: return VK_COMPONENT_SWIZZLE_A;
    default: return VK_COMPONENT_SWIZZLE_ONE;   /* 6 OneInt, 7 OneFloat */
    }
}
typedef struct SwzView { VkImage img; uint32_t swz; VkImageViewType vt; VkImageView view; } SwzView;
static SwzView g_swz[1024]; static int g_nswz;
/* view of im as the shader declares it (vt); VK_NULL_HANDLE when the image cannot be seen that way */
/* profile (QPC ticks) of the texture part of a draw: surface lookup, texture cache lookup, content check, views, samplers */
static int64_t g_tp[5];
static VkImageView swz_view_(Image *im, VkFormat fmt, int depth, uint32_t swz, VkImageViewType vt);
static VkImageView swz_view(Image *im, VkFormat fmt, int depth, uint32_t swz, VkImageViewType vt) {
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a); VkImageView v = swz_view_(im, fmt, depth, swz, vt);
    QueryPerformanceCounter(&b); g_tp[3] += b.QuadPart - a.QuadPart; return v;
}
static VkImageView swz_view_(Image *im, VkFormat fmt, int depth, uint32_t swz, VkImageViewType vt) {
    if (!im->img) return VK_NULL_HANDLE;
    int cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, is3d = vt == VK_IMAGE_VIEW_TYPE_3D;
    if ((cube && im->kind != 1) || (is3d && im->kind != 2) || (!cube && !is3d && im->kind == 2)) return VK_NULL_HANDLE;
    if (vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && im->layers < 12) vt = VK_IMAGE_VIEW_TYPE_CUBE;
    if (swz == SWZ_IDENTITY && vt == im->vtype) return im->view;
    for (int i = 0; i < g_nswz; i++) if (g_swz[i].img == im->img && g_swz[i].swz == swz && g_swz[i].vt == vt) return g_swz[i].view;
    if (g_nswz >= 1024) { static int n; if (++n == 1) klog("vk: swizzled view table full"); return vt == im->vtype ? im->view : VK_NULL_HANDLE; }
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im->img; vi.viewType = vt; vi.format = fmt;
    vi.components.r = swz_comp(swz); vi.components.g = swz_comp(swz >> 3);
    vi.components.b = swz_comp(swz >> 6); vi.components.a = swz_comp(swz >> 9);
    vi.subresourceRange.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = vt == VK_IMAGE_VIEW_TYPE_2D || is3d ? 1 : vt == VK_IMAGE_VIEW_TYPE_CUBE ? 6
                                   : vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? im->layers / 6 * 6 : im->layers;
    VkImageView v;
    if (vkCreateImageView(g_dev, &vi, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    g_swz[g_nswz++] = (SwzView){im->img, swz, vt, v};
    return v;
}

static void image_destroy_later(Image *im) {
    for (int i = 0; i < g_nswz; i++)
        if (g_swz[i].img == im->img) {
            if (g_ndead >= 1024) vk_submit_wait();
            g_dead[g_ndead++] = (Dead){VK_NULL_HANDLE, g_swz[i].view, VK_NULL_HANDLE};
            g_swz[i--] = g_swz[--g_nswz];
        }
    if (g_ndead >= 1024) vk_submit_wait();
    g_dead[g_ndead++] = (Dead){im->img, im->view, im->mem};
    memset(im, 0, sizeof *im);
}

/* ---------------------------------------------------------------- surfaces (render targets) */
typedef struct Surface {
    uint64_t addr; uint32_t w, h, mfmt; VkFormat fmt; int depth;
    Image im; uint64_t last_use;
    uint64_t draws, clears, presents;   /* diagnostics (vk_dump_stats) */
} Surface;
#define MAX_SURF 512
static Surface g_surf[MAX_SURF]; static int g_nsurf;
static uint64_t g_use_counter;

static Surface *surface_find(uint64_t addr) {
    for (int i = 0; i < g_nsurf; i++) if (g_surf[i].addr == addr && g_surf[i].im.img) return &g_surf[i];
    return NULL;
}
static Surface *surface_get(uint64_t addr, uint32_t w, uint32_t h, uint32_t mfmt, int depth) {
    VkFormat fmt = depth ? zeta_format(mfmt) : color_format(mfmt);
    if (fmt == VK_FORMAT_UNDEFINED || !w || !h) return NULL;
    Surface *s = surface_find(addr);
    if (s && (s->w != w || s->h != h || s->fmt != fmt || s->depth != depth)) image_destroy_later(&s->im);
    if (!s) {
        int i; for (i = 0; i < g_nsurf; i++) if (!g_surf[i].im.img) break;
        if (i == g_nsurf) { if (g_nsurf == MAX_SURF) { klog("vk: surface table full"); return NULL; } g_nsurf++; }
        s = &g_surf[i]; memset(s, 0, sizeof *s);
    }
    if (!s->im.img) {
        s->addr = addr; s->w = w; s->h = h; s->mfmt = mfmt; s->fmt = fmt; s->depth = depth;
        s->im = image_create(w, h, fmt, depth, 0);
        static int n; if (++n <= 40) klog("vk: surface %#llx %ux%u %s fmt %#x", (unsigned long long)addr, w, h, depth ? "depth" : "colour", mfmt);
    }
    s->last_use = ++g_use_counter;
    return s;
}

/* ---------------------------------------------------------------- rendering scope (dynamic rendering) */
typedef struct RtSet { VkImageView color[8]; VkFormat cfmt[8]; uint32_t ncolor; VkImageView depth; VkFormat dfmt; int has_stencil; uint32_t w, h; } RtSet;
static RtSet g_cur_rt;
static void end_rendering(void) {
    if (!g_rendering) return;
    vkCmdEndRendering(g_cmd);
    g_rendering = 0;
    global_barrier();
}
static void begin_rendering(const RtSet *rt) {
    if (g_rendering && !memcmp(rt, &g_cur_rt, sizeof *rt)) return;
    end_rendering();
    cmd_begin();
    VkRenderingAttachmentInfo ca[8]; memset(ca, 0, sizeof ca);
    for (uint32_t i = 0; i < rt->ncolor; i++) {
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[i].imageView = rt->color[i]; ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingAttachmentInfo da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    da.imageView = rt->depth; da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent.width = rt->w; ri.renderArea.extent.height = rt->h; ri.layerCount = 1;
    ri.colorAttachmentCount = rt->ncolor; ri.pColorAttachments = ca;
    if (rt->depth) { ri.pDepthAttachment = &da; if (rt->has_stencil) ri.pStencilAttachment = &da; }
    vkCmdBeginRendering(g_cmd, &ri);
    g_rendering = 1;
    g_cur_rt = *rt;
}

/* ---------------------------------------------------------------- shaders / programs */
typedef struct ShaderBin {
    uint64_t hash; int stage; VkShaderModule mod; int ok;
    int queued; ULONGLONG next_try;   /* not translated yet: background job queued, retry loading after next_try */
    int ncb; struct { int slot, size; } cb[18];
    int ntex; struct { int binding, handle; char type[24]; } tex[32];
    int nsb; struct { int binding, c0off, written; } sb[16];
    uint32_t in_mask, out_mask, omap; int unsupported;
    uint32_t lmem;                    /* compute: local memory bytes per thread the translation was sized for */
    VkDescriptorSetLayout dsl;
} ShaderBin;
#define MAX_SHADERS 8192
static ShaderBin g_shaders[MAX_SHADERS]; static int g_nshaders;
static char g_shader_dir[MAX_PATH];

/* ---- background shader translation: a shader first seen while playing (captured by gpu.c into work/shaders) is
   translated by tools/maxwell2glsl.py + glslang in a worker thread; its draws are skipped until the SPIR-V exists. */
static uint64_t g_sjob[MAX_SHADERS]; static volatile LONG g_sjob_head, g_sjob_tail; static HANDLE g_sjob_sem;
static int run_tool(const char *cmd) {
    STARTUPINFOA si = {sizeof si}; PROCESS_INFORMATION pi;
    char buf[2048]; snprintf(buf, sizeof buf, "%s", cmd);
    if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return (int)code;
}
/* SHADER_WORKERS translation workers (SSBU_SHADER_WORKERS=n overrides; each job = one python + glslang process, per-hash outputs) */
#define SHADER_WORKERS 4
static volatile LONG g_sjob_done, g_sjob_failed;
static DWORD WINAPI shader_worker(LPVOID arg) {
    char root[MAX_PATH]; snprintf(root, sizeof root, "%s\\..\\..", g_shader_dir);   /* work/shader_out -> project root */
    for (;;) {
        WaitForSingleObject(g_sjob_sem, INFINITE);
        LONG slot = InterlockedIncrement(&g_sjob_tail) - 1;   /* each worker takes its own job */
        uint64_t h = g_sjob[slot % MAX_SHADERS];
        ULONGLONG t0 = GetTickCount64();
        char pat[MAX_PATH + 64], bin[MAX_PATH + 64], cmd[2048]; WIN32_FIND_DATAA fd;
        snprintf(pat, sizeof pat, "%s\\work\\shaders\\%016llx.s*.bin", root, (unsigned long long)h);
        HANDLE ff = FindFirstFileA(pat, &fd);
        if (ff == INVALID_HANDLE_VALUE) { klog("vk: shader %016llx: no capture to translate", (unsigned long long)h); continue; }
        FindClose(ff);
        snprintf(bin, sizeof bin, "%s\\work\\shaders\\%s", root, fd.cFileName);
        snprintf(cmd, sizeof cmd, "py -3 -I \"%s\\tools\\maxwell2glsl.py\" \"%s\" -o \"%s\"", root, bin, g_shader_dir);
        int ok = 0;
        if (run_tool(cmd) == 0) {
            for (int k = 0; k < 3 && !ok; k++) {
                char src[MAX_PATH + 64];
                snprintf(src, sizeof src, "%s\\%016llx.%s", g_shader_dir, (unsigned long long)h, k == 2 ? "comp" : k ? "frag" : "vert");
                if (GetFileAttributesA(src) == INVALID_FILE_ATTRIBUTES) continue;
                snprintf(cmd, sizeof cmd, "\"%s\\tools\\vulkan\\glslang\\bin\\glslang.exe\" -V --target-env vulkan1.1 -o \"%s.spv\" \"%s\"", root, src, src);
                ok = run_tool(cmd) == 0;
            }
        }
        LONG done = ok ? InterlockedIncrement(&g_sjob_done) : g_sjob_done, failed = ok ? g_sjob_failed : InterlockedIncrement(&g_sjob_failed);
        klog("vk: shader %016llx translated in background: %s in %llu ms (%ld ok, %ld failed so far, %ld queued)", (unsigned long long)h,
             ok ? "ok" : "FAILED", (unsigned long long)(GetTickCount64() - t0), (long)done, (long)failed, (long)(g_sjob_head - g_sjob_tail));
    }
    return 0;
}
static void shader_queue(uint64_t h) {
    if (!g_sjob_sem) { g_sjob_sem = CreateSemaphoreA(NULL, 0, MAX_SHADERS, NULL);
                       const char *e = getenv("SSBU_SHADER_WORKERS"); int nw = e && *e ? atoi(e) : SHADER_WORKERS;
                       if (nw < 1 || nw > 16) nw = SHADER_WORKERS;
                       klog("vk: background shader translation: %d workers", nw);
                       for (int i = 0; i < nw; i++) CloseHandle(CreateThread(NULL, 0, shader_worker, NULL, 0, NULL)); }
    g_sjob[g_sjob_head % MAX_SHADERS] = h; InterlockedIncrement(&g_sjob_head);
    ReleaseSemaphore(g_sjob_sem, 1, NULL);
}

#define SHIDX 65536
static uint16_t g_shidx[SHIDX];
static ShaderBin *shader_get(uint64_t hash, int stage) {
    ShaderBin *s = NULL;
    uint32_t hs = (uint32_t)((hash * 0x9E3779B97F4A7C15ULL) >> 48) & (SHIDX - 1);   /* open-addressing table: hash -> index+1 */
    while (g_shidx[hs]) { if (g_shaders[g_shidx[hs] - 1].hash == hash) { s = &g_shaders[g_shidx[hs] - 1]; break; } hs = (hs + 1) & (SHIDX - 1); }
    if (s && (s->ok || !s->queued || GetTickCount64() < s->next_try)) return s->ok ? s : NULL;
    if (!s) {
        if (g_nshaders >= MAX_SHADERS) return NULL;
        s = &g_shaders[g_nshaders++]; memset(s, 0, sizeof *s); s->hash = hash; s->stage = stage;
        g_shidx[hs] = g_nshaders;
    }
    char path[MAX_PATH + 64];
    snprintf(path, sizeof path, "%s\\%016llx.%s.spv", g_shader_dir, (unsigned long long)hash, stage == 6 ? "comp" : stage == 5 ? "frag" : "vert");
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (!s->queued) { klog("vk: shader %016llx not translated yet: queued for background translation", (unsigned long long)hash); s->queued = 1; shader_queue(hash); }
        s->next_try = GetTickCount64() + 500;
        return NULL;
    }
    s->queued = 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t *code = malloc(n); fread(code, 1, n, f); fclose(f);
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = n; mi.pCode = code;
    VkResult r = vkCreateShaderModule(g_dev, &mi, NULL, &s->mod);
    free(code);
    if (r != VK_SUCCESS) { klog("vk: shader module %016llx failed", (unsigned long long)hash); return NULL; }
    snprintf(path, sizeof path, "%s\\%016llx.meta", g_shader_dir, (unsigned long long)hash);
    f = fopen(path, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof line, f)) {
            int a, b, c3; char t[24];
            if (sscanf(line, "cbuf %d %d", &a, &b) == 2 && s->ncb < 18) { s->cb[s->ncb].slot = a; s->cb[s->ncb].size = b; s->ncb++; }
            else if (sscanf(line, "tex %d %d %23s", &a, &b, t) == 3 && s->ntex < 32) { s->tex[s->ntex].binding = a; s->tex[s->ntex].handle = b; strcpy(s->tex[s->ntex].type, t); s->ntex++; }
            else if (sscanf(line, "sbuf %d %d %d", &a, &b, &c3) == 3 && s->nsb < 16) { s->sb[s->nsb].binding = a; s->sb[s->nsb].c0off = b; s->sb[s->nsb].written = c3; s->nsb++; }
            else if (sscanf(line, "in %d", &a) == 1) s->in_mask |= 1u << a;
            else if (sscanf(line, "out %d", &a) == 1) s->out_mask |= 1u << a;
            else if (sscanf(line, "omap %u", (unsigned *)&a) == 1) s->omap = (uint32_t)a;
            else if (sscanf(line, "unsupported %d", &a) == 1) s->unsupported = a;
            else if (sscanf(line, "lmem %d", &a) == 1) s->lmem = (uint32_t)a;
        }
        fclose(f);
    }
    /* descriptor set layout (push descriptors) */
    VkDescriptorSetLayoutBinding b[64]; int nb = 0;
    VkShaderStageFlags st = stage == 6 ? VK_SHADER_STAGE_COMPUTE_BIT : stage == 5 ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
    for (int i = 0; i < s->ncb; i++) b[nb++] = (VkDescriptorSetLayoutBinding){(uint32_t)s->cb[i].slot, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, st, NULL};
    for (int i = 0; i < s->ntex; i++) b[nb++] = (VkDescriptorSetLayoutBinding){(uint32_t)s->tex[i].binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, st, NULL};
    for (int i = 0; i < s->nsb; i++) b[nb++] = (VkDescriptorSetLayoutBinding){(uint32_t)s->sb[i].binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st, NULL};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.flags = stage == 5 ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;   /* fragment: ordinary set (see dset_alloc) */
    li.bindingCount = nb; li.pBindings = b;
    VKCHECK(vkCreateDescriptorSetLayout(g_dev, &li, NULL, &s->dsl));
    s->ok = 1;
    return s;
}

/* "no fragment shader" (pixel program disabled, shader[5] == 0: depth-only draws such as shadow maps): hash 0, no
   resources, an empty push-descriptor layout and no module; pipeline_build then creates a vertex-only pipeline */
static ShaderBin g_null_fs;
static ShaderBin *fs_get(uint64_t hash) {
    if (hash) return shader_get(hash, 5);
    if (!g_null_fs.ok) {
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        VKCHECK(vkCreateDescriptorSetLayout(g_dev, &li, NULL, &g_null_fs.dsl));
        g_null_fs.stage = 5; g_null_fs.ok = 1;
    }
    return &g_null_fs;
}

typedef struct Program { uint64_t vs, fs; VkPipelineLayout layout; } Program;
static Program g_progs[8192]; static int g_nprogs;
#define PRIDX 32768
static uint16_t g_pridx[PRIDX];
static VkDescriptorSetLayout g_empty_dsl;
static Program *program_get(ShaderBin *vs, ShaderBin *fs) {
    uint32_t hp = (uint32_t)(((vs->hash ^ (fs->hash * 0xC2B2AE3D27D4EB4FULL)) * 0x9E3779B97F4A7C15ULL) >> 48) & (PRIDX - 1);
    while (g_pridx[hp]) { Program *q = &g_progs[g_pridx[hp] - 1]; if (q->vs == vs->hash && q->fs == fs->hash) return q; hp = (hp + 1) & (PRIDX - 1); }
    if (g_nprogs >= 8192) return NULL;
    Program *p = &g_progs[g_nprogs++]; p->vs = vs->hash; p->fs = fs->hash; g_pridx[hp] = (uint16_t)g_nprogs;
    VkDescriptorSetLayout sets[2] = {vs->dsl, fs->dsl};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2; pl.pSetLayouts = sets;
    VKCHECK(vkCreatePipelineLayout(g_dev, &pl, NULL, &p->layout));
    return p;
}

/* ---------------------------------------------------------------- pipelines */
typedef struct PipeKey {
    uint64_t vs, fs;
    uint32_t topo;
    uint32_t nattr; struct { uint32_t loc, binding, offset, fmt; } attr[32];
    uint32_t nbind; struct { uint32_t binding, stride, instanced; } bind[16];
    uint32_t ncolor; uint32_t cfmt[8]; uint32_t dfmt, sfmt;
    uint32_t blend_en[8], blend[8][6], wmask[8];
    uint32_t depth_test, depth_write, depth_op;
    uint32_t st_en, st_front[4], st_back[4];   /* stencil: fail, depth fail, pass ops, compare op */
    uint32_t cull_mode, front_ccw;
    uint32_t neg_one_to_one;
} PipeKey;
typedef struct Pipe { PipeKey key; uint64_t h; VkPipeline pipe; volatile LONG state; int prewarm; } Pipe;   /* state: 0 free, 1 compiling, 2 ready, 3 failed; prewarm: built from pipeline_keys.bin */
#define MAX_PIPES 8192
static Pipe *g_pipes; static int g_npipes;

/* hash of a pipeline key (in-memory table only; pipeline_keys.bin stores the keys themselves). Four independent
   64-bit lanes, 32 bytes per step: the byte-wise FNV it replaces cost ~1 us per draw on the ~1.1 KB key. */
static uint64_t pkey_hash(const PipeKey *k) {
    const uint8_t *b = (const uint8_t *)k; size_t n = sizeof *k, i = 0;
    uint64_t h0 = 0x9E3779B97F4A7C15ULL, h1 = 0xC2B2AE3D27D4EB4FULL, h2 = 0x165667B19E3779F9ULL, h3 = 0x27D4EB2F165667C5ULL;
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4]; memcpy(w, b + i, 32);
        h0 = (h0 ^ w[0]) * 0x100000001B3ULL; h1 = (h1 ^ w[1]) * 0x100000001B3ULL;
        h2 = (h2 ^ w[2]) * 0x100000001B3ULL; h3 = (h3 ^ w[3]) * 0x100000001B3ULL;
        h0 ^= h0 >> 29; h1 ^= h1 >> 29; h2 ^= h2 >> 29; h3 ^= h3 >> 29;
    }
    for (; i < n; i++) h0 = (h0 ^ b[i]) * 0x100000001B3ULL;
    uint64_t h = h0 ^ (h1 * 0x9E3779B97F4A7C15ULL) ^ (h2 * 0xC2B2AE3D27D4EB4FULL) ^ (h3 * 0x165667B19E3779F9ULL);
    h ^= h >> 31; h *= 0xBF58476D1CE4E5B9ULL; h ^= h >> 27;
    return h;
}

static VkBlendFactor blend_factor(uint32_t f) {
    switch (f) {
    case 1: case 0x4000: return VK_BLEND_FACTOR_ZERO;
    case 2: case 0x4001: return VK_BLEND_FACTOR_ONE;
    case 3: case 0x4300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: case 0x4301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: case 0x4302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: case 0x4303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: case 0x4304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: case 0x4305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: case 0x4306: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: case 0x4307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: case 0x4308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: case 0xC900: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: case 0xC901: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: case 0xC902: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: case 0xC903: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0xC001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0xC002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0xC003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0xC004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp blend_op(uint32_t o) {
    switch (o) {
    case 1: case 0x8006: return VK_BLEND_OP_ADD;
    case 2: case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 3: case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: case 0x8007: return VK_BLEND_OP_MIN;
    case 5: case 0x8008: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}
static VkCompareOp compare_op(uint32_t c) {
    if (c >= 0x200 && c <= 0x207) return (VkCompareOp)(c - 0x200);
    if (c >= 1 && c <= 8) return (VkCompareOp)(c - 1);
    return VK_COMPARE_OP_ALWAYS;
}
static VkStencilOp stencil_op(uint32_t o) {
    switch (o) {
    case 1: case 0x1E00: return VK_STENCIL_OP_KEEP;
    case 2: case 0: return VK_STENCIL_OP_ZERO;
    case 3: case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 4: case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: case 0x150A: return VK_STENCIL_OP_INVERT;
    case 7: case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}
static VkPrimitiveTopology topology(uint32_t t) {
    switch (t) {
    case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case 4: case 7: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;   /* quads are expanded to triangles */
    case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    case 10: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
    case 11: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
    case 12: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
    case 13: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
/* vertex attribute (size, type) -> VkFormat */
static VkFormat attr_format(uint32_t size, uint32_t type) {
    #define T7(a, b, c, d, e, f, g) switch (type) { case 1: return a; case 2: return b; case 3: return c; case 4: return d; case 5: return e; case 6: return f; case 7: return g; } break;
    switch (size) {
    case 0x01: T7(VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT)
    case 0x02: T7(VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT)
    case 0x04: T7(VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_SFLOAT)
    case 0x12: T7(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SINT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SFLOAT)
    case 0x03: T7(VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_USCALED, VK_FORMAT_R16G16B16A16_SSCALED, VK_FORMAT_R16G16B16A16_SFLOAT)
    case 0x05: T7(VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16_USCALED, VK_FORMAT_R16G16B16_SSCALED, VK_FORMAT_R16G16B16_SFLOAT)
    case 0x0F: T7(VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16_SFLOAT)
    case 0x1B: T7(VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SINT, VK_FORMAT_R16_UINT, VK_FORMAT_R16_USCALED, VK_FORMAT_R16_SSCALED, VK_FORMAT_R16_SFLOAT)
    case 0x0A: T7(VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R8G8B8A8_SSCALED, VK_FORMAT_UNDEFINED)
    case 0x13: T7(VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8_SSCALED, VK_FORMAT_UNDEFINED)
    case 0x18: T7(VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8_SSCALED, VK_FORMAT_UNDEFINED)
    case 0x1D: T7(VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SINT, VK_FORMAT_R8_UINT, VK_FORMAT_R8_USCALED, VK_FORMAT_R8_SSCALED, VK_FORMAT_UNDEFINED)
    case 0x30: T7(VK_FORMAT_A2B10G10R10_SNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_SINT_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32, VK_FORMAT_A2B10G10R10_USCALED_PACK32, VK_FORMAT_A2B10G10R10_SSCALED_PACK32, VK_FORMAT_UNDEFINED)
    case 0x31: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    }
    #undef T7
    return VK_FORMAT_UNDEFINED;
}

/* driver pipeline cache kept on disk (work/build/pipeline_cache.bin): pipelines compiled in an earlier session
   are loaded instead of compiled again (no stutter the second time an effect appears) */
static VkPipelineCache g_pcache; static int g_pcache_init; static volatile LONG g_pcache_new;
static void pcache_path(char *out, size_t n) { snprintf(out, n, "%s\\..\\build\\pipeline_cache.bin", g_shader_dir); }
static VkPipelineCache pipeline_cache(void) {
    if (g_pcache_init) return g_pcache;
    g_pcache_init = 1;
    char path[MAX_PATH + 64]; pcache_path(path, sizeof path);
    void *data = NULL; long n = 0;
    FILE *f = fopen(path, "rb");
    if (f) { fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
             if (n > 0 && n < (512 << 20)) { data = malloc(n); if (fread(data, 1, n, f) != (size_t)n) { free(data); data = NULL; n = 0; } } else n = 0;
             fclose(f); }
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data ? (size_t)n : 0; ci.pInitialData = data;
    if (vkCreatePipelineCache(g_dev, &ci, NULL, &g_pcache) != VK_SUCCESS) {   /* stale/foreign data: start empty */
        ci.initialDataSize = 0; ci.pInitialData = NULL;
        if (vkCreatePipelineCache(g_dev, &ci, NULL, &g_pcache) != VK_SUCCESS) g_pcache = VK_NULL_HANDLE;
    }
    klog("vk: pipeline cache %s (%ld bytes loaded)", path, data ? n : 0L);
    free(data);
    return g_pcache;
}
/* write the cache file (after a batch of new pipelines; a temporary file then rename, so a crash cannot leave half a file) */
static void pipeline_cache_save(void) {
    if (!g_pcache) return;
    size_t n = 0;
    if (vkGetPipelineCacheData(g_dev, g_pcache, &n, NULL) != VK_SUCCESS || !n) return;
    void *data = malloc(n);
    if (data && vkGetPipelineCacheData(g_dev, g_pcache, &n, data) == VK_SUCCESS) {
        char path[MAX_PATH + 64], tmp[MAX_PATH + 72]; pcache_path(path, sizeof path); snprintf(tmp, sizeof tmp, "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        if (f) { size_t w = fwrite(data, 1, n, f); fclose(f); if (w == n) MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING); }
    }
    free(data);
}

/* list of the pipeline keys the game asked for (work/build/pipeline_keys.bin, appended as they are built): at start-up
   pipeline_prewarm() re-creates them (mostly from the driver cache above) before the game needs them, so their draws are
   not skipped while "still compiling". Header {magic, sizeof(PipeKey)}: a file from another key layout is ignored. */
#define PKEYS_MAGIC 0x5953454Bu   /* "KESY" */
static SRWLOCK g_pkeys_lock = SRWLOCK_INIT;
static void pkeys_path(char *out, size_t n) { snprintf(out, n, "%s\\..\\build\\pipeline_keys.bin", g_shader_dir); }
static void pkeys_append(const PipeKey *k) {
    char path[MAX_PATH + 64]; pkeys_path(path, sizeof path);
    AcquireSRWLockExclusive(&g_pkeys_lock);
    FILE *f = fopen(path, "ab");
    if (f) {
        fseek(f, 0, SEEK_END);
        if (ftell(f) == 0) { uint32_t hdr[2] = {PKEYS_MAGIC, (uint32_t)sizeof(PipeKey)}; fwrite(hdr, sizeof hdr, 1, f); }
        fwrite(k, sizeof *k, 1, f);
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_pkeys_lock);
}

/* compile the pipeline of a claimed table entry (render thread or a pipeline worker) */
static void pipeline_build(Pipe *pp, Program *prog, ShaderBin *vs, ShaderBin *fs) {
    const PipeKey *k = &pp->key;
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs->mod; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs->mod; st[1].pName = "main";
    VkVertexInputBindingDescription vb[16]; VkVertexInputAttributeDescription va[32];
    for (uint32_t i = 0; i < k->nbind; i++) vb[i] = (VkVertexInputBindingDescription){k->bind[i].binding, k->bind[i].stride, k->bind[i].instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    for (uint32_t i = 0; i < k->nattr; i++) va[i] = (VkVertexInputAttributeDescription){k->attr[i].loc, k->attr[i].binding, (VkFormat)k->attr[i].fmt, k->attr[i].offset};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = k->nbind; vi.pVertexBindingDescriptions = vb;
    vi.vertexAttributeDescriptionCount = k->nattr; vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = topology(k->topo);
    VkPipelineViewportDepthClipControlCreateInfoEXT dcc = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT};
    dcc.negativeOneToOne = k->neg_one_to_one ? VK_TRUE : VK_FALSE;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    if (g_has_clip_control) vp.pNext = &dcc;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = k->cull_mode; rs.frontFace = k->front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = k->depth_test; ds.depthWriteEnable = k->depth_write; ds.depthCompareOp = (VkCompareOp)k->depth_op;
    ds.stencilTestEnable = k->st_en;
    ds.front = (VkStencilOpState){(VkStencilOp)k->st_front[0], (VkStencilOp)k->st_front[2], (VkStencilOp)k->st_front[1], (VkCompareOp)k->st_front[3], 0xFF, 0xFF, 0};
    ds.back = (VkStencilOpState){(VkStencilOp)k->st_back[0], (VkStencilOp)k->st_back[2], (VkStencilOp)k->st_back[1], (VkCompareOp)k->st_back[3], 0xFF, 0xFF, 0};
    VkPipelineColorBlendAttachmentState cb[8]; memset(cb, 0, sizeof cb);
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cb[i].blendEnable = k->blend_en[i];
        cb[i].colorBlendOp = blend_op(k->blend[i][0]); cb[i].srcColorBlendFactor = blend_factor(k->blend[i][1]); cb[i].dstColorBlendFactor = blend_factor(k->blend[i][2]);
        cb[i].alphaBlendOp = blend_op(k->blend[i][3]); cb[i].srcAlphaBlendFactor = blend_factor(k->blend[i][4]); cb[i].dstAlphaBlendFactor = blend_factor(k->blend[i][5]);
        cb[i].colorWriteMask = k->wmask[i];
    }
    VkPipelineColorBlendStateCreateInfo bs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    bs.attachmentCount = k->ncolor; bs.pAttachments = cb;
    VkDynamicState dyn[13] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                             VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                             VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                             VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                             VK_DYNAMIC_STATE_STENCIL_OP};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 13; dy.pDynamicStates = dyn;
    VkFormat cf[8]; for (uint32_t i = 0; i < k->ncolor; i++) cf[i] = (VkFormat)k->cfmt[i];
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rci.colorAttachmentCount = k->ncolor; rci.pColorAttachmentFormats = cf;
    rci.depthAttachmentFormat = (VkFormat)k->dfmt; rci.stencilAttachmentFormat = (VkFormat)k->sfmt;
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.pNext = &rci; pi.stageCount = fs->mod ? 2 : 1; pi.pStages = st;   /* 1: depth-only (null fragment shader) */ pi.pVertexInputState = &vi; pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp; pi.pRasterizationState = &rs; pi.pMultisampleState = &ms; pi.pDepthStencilState = &ds;
    pi.pColorBlendState = &bs; pi.pDynamicState = &dy; pi.layout = prog->layout;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(g_dev, pipeline_cache(), 1, &pi, NULL, &pipe);
    if (r != VK_SUCCESS) { klog("vk: pipeline creation failed (%d)", r); InterlockedExchange(&pp->state, 3); return; }
    pp->pipe = pipe;
    InterlockedExchange(&pp->state, 2);                 /* publishes pipe (full barrier) */
    LONG n = InterlockedIncrement((volatile LONG *)&g_npipes);
    if (pp->prewarm) return;                            /* known key; the cache is saved once when the prewarm ends */
    pkeys_append(k);
    if (InterlockedIncrement(&g_pcache_new) % 25 == 0) pipeline_cache_save();
    if (n <= 20 || n % 100 == 0) klog("vk: %d pipelines", (int)n);
}

/* pipeline workers: new pipelines compile in the background; until one is ready its draws are skipped (an object
   shows up a few frames late instead of the whole frame stalling). SSBU_VK_SYNC_PIPELINES=1: compile in place. */
typedef struct PipeJob { Pipe *p; Program *prog; ShaderBin *vs, *fs; } PipeJob;
#define PJQ 4096
static PipeJob g_pjq[PJQ]; static uint32_t g_pjh, g_pjt;
static SRWLOCK g_pjl = SRWLOCK_INIT; static CONDITION_VARIABLE g_pjcv = CONDITION_VARIABLE_INIT;
static volatile LONG64 g_pipe_pending_skips;
static DWORD WINAPI pipeline_worker(void *unused) {
    for (;;) {
        AcquireSRWLockExclusive(&g_pjl);
        while (g_pjh == g_pjt) SleepConditionVariableSRW(&g_pjcv, &g_pjl, INFINITE, 0);
        PipeJob j = g_pjq[g_pjh++ % PJQ];
        ReleaseSRWLockExclusive(&g_pjl);
        pipeline_build(j.p, j.prog, j.vs, j.fs);
    }
    return 0;
}
static int pipelines_async(void) {
    static int a = -1;
    if (a < 0) {
        const char *e = getenv("SSBU_VK_SYNC_PIPELINES");
        a = !(e && *e == '1');
        if (a) for (int i = 0; i < 3; i++) { HANDLE h = CreateThread(NULL, 1 << 20, pipeline_worker, NULL, 0, NULL); CloseHandle(h); }
        klog("vk: pipelines compiled %s", a ? "in the background (3 workers)" : "in place");
    }
    return a;
}

static VkPipeline pipeline_get(const PipeKey *k, Program *prog, ShaderBin *vs, ShaderBin *fs) {
    uint64_t h = pkey_hash(k);
    uint32_t idx = (uint32_t)(h % MAX_PIPES);
    for (int probe = 0; probe < MAX_PIPES; probe++) {
        Pipe *p = &g_pipes[(idx + probe) % MAX_PIPES];
        if (!p->state) {                                   /* new: claim the entry, compile it */
            p->key = *k; p->h = h; p->pipe = VK_NULL_HANDLE; p->prewarm = 0;
            InterlockedExchange(&p->state, 1);
            pipeline_cache();                              /* created here, before any worker uses it */
            if (!pipelines_async()) { pipeline_build(p, prog, vs, fs); return p->state == 2 ? p->pipe : VK_NULL_HANDLE; }
            AcquireSRWLockExclusive(&g_pjl);
            if (g_pjt - g_pjh < PJQ) g_pjq[g_pjt++ % PJQ] = (PipeJob){p, prog, vs, fs};
            else { ReleaseSRWLockExclusive(&g_pjl); pipeline_build(p, prog, vs, fs); return p->state == 2 ? p->pipe : VK_NULL_HANDLE; }
            ReleaseSRWLockExclusive(&g_pjl);
            WakeConditionVariable(&g_pjcv);
            InterlockedIncrement64(&g_pipe_pending_skips);
            return VK_NULL_HANDLE;
        }
        if (p->h == h && !memcmp(&p->key, k, sizeof *k)) {
            if (p->state == 2) return p->pipe;
            if (p->state == 1) InterlockedIncrement64(&g_pipe_pending_skips);
            return VK_NULL_HANDLE;
        }
    }
    return VK_NULL_HANDLE;
}

/* start-up thread: re-create every pipeline listed in pipeline_keys.bin. Each table entry is claimed under g_vk_cs
   (as pipeline_get does) and built outside it (as the workers do); a key the game asked for first is simply skipped.
   SSBU_VK_NO_PREWARM=1 disables it. */
static DWORD WINAPI pipeline_prewarm(void *unused) {
    char path[MAX_PATH + 64]; pkeys_path(path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) { klog("vk: pipeline prewarm: no key list yet (%s)", path); return 0; }
    uint32_t hdr[2] = {0};
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    if (fread(hdr, sizeof hdr, 1, f) != 1 || hdr[0] != PKEYS_MAGIC || hdr[1] != sizeof(PipeKey)) {
        fclose(f); klog("vk: pipeline prewarm: %s has another key layout, ignored", path); return 0; }
    long nkeys = (size - (long)sizeof hdr) / (long)sizeof(PipeKey);
    PipeKey *keys = malloc(nkeys > 0 ? nkeys * sizeof(PipeKey) : 1);
    nkeys = keys ? (long)fread(keys, sizeof(PipeKey), nkeys, f) : 0;
    fclose(f);
    ULONGLONG t0 = GetTickCount64();
    int built = 0, known = 0, noshader = 0, failed = 0, full = 0;
    for (long i = 0; i < nkeys; i++) {
        const PipeKey *k = &keys[i];
        uint64_t h = pkey_hash(k);
        Pipe *claim = NULL; Program *prog = NULL; ShaderBin *vs, *fs;
        EnterCriticalSection(&g_vk_cs);
        pipeline_cache();
        vs = shader_get(k->vs, 1); fs = fs_get(k->fs);
        if (vs && fs) prog = program_get(vs, fs);
        if (prog) {
            uint32_t idx = (uint32_t)(h % MAX_PIPES); int probe;
            for (probe = 0; probe < MAX_PIPES; probe++) {
                Pipe *p = &g_pipes[(idx + probe) % MAX_PIPES];
                if (!p->state) { p->key = *k; p->h = h; p->pipe = VK_NULL_HANDLE; p->prewarm = 1; InterlockedExchange(&p->state, 1); claim = p; break; }
                if (p->h == h && !memcmp(&p->key, k, sizeof *k)) { known++; break; }
            }
            if (probe == MAX_PIPES) full++;
        } else noshader++;
        LeaveCriticalSection(&g_vk_cs);
        if (claim) { pipeline_build(claim, prog, vs, fs); if (claim->state == 2) built++; else failed++; }
    }
    free(keys);
    if (built) pipeline_cache_save();
    klog("vk: pipeline prewarm: %ld keys -> %d built, %d already present, %d without translated shader, %d failed, %d table full, in %llu ms",
         nkeys, built, known, noshader, failed, full, (unsigned long long)(GetTickCount64() - t0));
    return 0;
}

/* ---------------------------------------------------------------- textures */
static VkSampler g_samplers[512]; static uint32_t g_sampler_keys[512][4]; static int g_nsamplers;
static Image g_dummy_tex, g_dummy_cube, g_dummy_3d; static VkSampler g_dummy_sampler;
static VkImageView g_dummy_view[4];
static Image g_black_tex;   /* SHADOW TEST (temporary) */
volatile int g_shadow_test;  /* ctl "SHADOWTEST 0/1" */   /* 2D, 2D array, cube, 3D */
static int vt_index(VkImageViewType vt) { return vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? 1 : vt == VK_IMAGE_VIEW_TYPE_CUBE ? 2 : vt == VK_IMAGE_VIEW_TYPE_3D ? 3 : 0; }
static VkImageViewType sampler_vt(const char *t) {
    return strstr(t, "CubeArray") ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : strstr(t, "Cube") ? VK_IMAGE_VIEW_TYPE_CUBE
         : strstr(t, "3D") ? VK_IMAGE_VIEW_TYPE_3D : strstr(t, "Array") ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
}

static VkSamplerAddressMode address_mode(uint32_t m) {
    switch (m) {
    case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 2: case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    }
}
static VkSampler sampler_get(const uint32_t *tsc) {
    for (int i = 0; i < g_nsamplers; i++) if (!memcmp(g_sampler_keys[i], tsc, 16)) return g_samplers[i];
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = address_mode(tsc[0] & 7); si.addressModeV = address_mode((tsc[0] >> 3) & 7); si.addressModeW = address_mode((tsc[0] >> 6) & 7);
    si.compareEnable = (tsc[0] >> 9) & 1; si.compareOp = (VkCompareOp)((tsc[0] >> 10) & 7);
    si.magFilter = (tsc[1] & 3) == 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = ((tsc[1] >> 4) & 3) == 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = ((tsc[1] >> 6) & 3) == 3 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.maxLod = 0.25f;       /* only level 0 is uploaded for now */
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler s; VKCHECK(vkCreateSampler(g_dev, &si, NULL, &s));
    if (g_nsamplers < 512) { memcpy(g_sampler_keys[g_nsamplers], tsc, 16); g_samplers[g_nsamplers++] = s; }
    return s;
}

/* ck_wseq / ck_wsub: write-log position and submit when the contents were last checked or uploaded (see cb_upload):
   a texture checked earlier in the same submit, with no logged GPU write over it since, is not checked again */
typedef struct Texture { uint32_t tic[8]; uint64_t cpu; uint32_t check; Image im; uint32_t last_frame, checked_frame;
                         uint64_t ck_wseq; LONG64 ck_wsub; int wt; } Texture;   /* wt: write-tracking slot (pitch-linear) */
int ktrack_arm(uint64_t addr, uint64_t size);                   /* kernel.c: page-protection write tracking */
int ktrack_clean(int k, uint64_t addr, uint64_t size);
long long ktrack_faults(void);
static int64_t g_tex_track_skipped, g_tex_track_ok, g_tex_track_bad;
static int wlog_clean(uint64_t cpu, uint64_t n, uint64_t since);      /* defined with the write log, below */
static uint64_t g_wseq; static volatile LONG64 g_wsubmit; static SRWLOCK g_wlock;
static int cb_verify(void);
static volatile LONG64 g_tex_verify_ok, g_tex_verify_bad, g_tex_check_skipped;
static int64_t g_tck[4], g_tck_t[2], g_tck_sub0;   /* profile: checks done: [0] pitch-linear, [1] new submit, [2] logged write, [3] new texture; time pitch/block */
static int g_texidx[8192];   /* hash (address, descriptor) -> texture index + 1: direct lookup before the linear search */
static inline uint32_t tex_slot(uint64_t cpu, const uint32_t *tic) {
    uint64_t h = cpu * 0x9E3779B97F4A7C15ULL ^ ((uint64_t)tic[0] << 32 | tic[4]) * 0xC2B2AE3D27D4EB4FULL ^ (uint64_t)tic[5] * 0x165667B19E3779F9ULL;
    return (uint32_t)(h >> 51);   /* 13 bits */
}
#define MAX_TEX 4096
static Texture *g_tex; static int g_ntex;
static uint32_t g_frame;
static volatile LONG64 g_tex_uploads, g_tex_bad;

static const TexFormat *tex_format(uint32_t w0, int srgb) {
    uint32_t key = (w0 & 0x7FFFF) | (srgb ? 1u << 19 : 0);
    for (size_t i = 0; i < sizeof k_tex_formats / sizeof k_tex_formats[0]; i++) if (k_tex_formats[i].key == key) return &k_tex_formats[i];
    return NULL;
}
/* cheap content fingerprint: a few words spread over the texture */
/* whole-content hash, for pitch-linear textures the CPU keeps writing into (glyph caches: a new glyph changes a few
   hundred bytes of an 8 MB atlas, which sampling misses) */
/* diagnostic: which pitch-linear textures get the full check, and how often their contents really change */
typedef struct { uint64_t cpu, size; uint32_t w, h, fmt; int64_t checks, changes; } PitchStat;
static PitchStat g_pstat[16]; static int g_npstat;
static void pitch_stat(uint64_t cpu, uint64_t size, uint32_t w, uint32_t h, uint32_t fmt, int changed) {
    int k; for (k = 0; k < g_npstat; k++) if (g_pstat[k].cpu == cpu) break;
    if (k == g_npstat) { if (g_npstat == 16) return; g_pstat[g_npstat++] = (PitchStat){cpu, size, w, h, fmt, 0, 0}; }
    g_pstat[k].checks++; g_pstat[k].changes += changed;
}
static uint32_t full_check(const uint8_t *p, uint64_t size) {
    uint64_t h0 = 0x9E3779B97F4A7C15ULL, h1 = 0xC2B2AE3D27D4EB4FULL, h2 = 0x165667B19E3779F9ULL, h3 = 0x27D4EB2F165667C5ULL;
    uint64_t n = size / 32;
    const uint64_t *q = (const uint64_t *)p;
    for (uint64_t i = 0; i < n; i++, q += 4) {
        h0 = (h0 ^ q[0]) * 0x100000001B3ULL; h1 = (h1 ^ q[1]) * 0x100000001B3ULL;
        h2 = (h2 ^ q[2]) * 0x100000001B3ULL; h3 = (h3 ^ q[3]) * 0x100000001B3ULL;
    }
    for (uint64_t i = n * 32; i < size; i++) h0 = (h0 ^ p[i]) * 0x100000001B3ULL;
    uint64_t h = h0 ^ (h1 >> 7) ^ (h2 << 11) ^ (h3 >> 17);
    return (uint32_t)(h ^ (h >> 32));
}
static uint32_t sample_check(const uint8_t *p, uint64_t size) {
    uint32_t h = 2166136261u;
    for (uint64_t off = 0; off + 4 <= size; off += (size / 61) + 4) { uint32_t v; memcpy(&v, p + off, 4); h = (h ^ v) * 16777619u; }
    return h;
}
/* block-linear -> linear copy of level 0 (rows of blocks) */
static void deswizzle3d(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t db, uint32_t bpb, uint32_t gob_h, uint32_t gob_d) {
    uint32_t row_bytes = wb * bpb, gobs_x = (row_bytes + 63) / 64, block_bytes = 512 * gob_h * gob_d;
    uint32_t blocks_y = (hb + 8 * gob_h - 1) / (8 * gob_h);
    for (uint32_t z = 0; z < db; z++)
    for (uint32_t y = 0; y < hb; y++) {
        const uint8_t *rowbase = src + ((uint64_t)(z / gob_d) * blocks_y + y / (8 * gob_h)) * gobs_x * block_bytes
                               + ((z % gob_d) * gob_h + (y % (8 * gob_h)) / 8) * 512 + ((y % 8) / 2) * 64 + (y % 2) * 16;
        uint8_t *o = dst + ((uint64_t)z * hb + y) * row_bytes;
        for (uint32_t x = 0; x < row_bytes; x += 16) {
            const uint8_t *p = rowbase + (x / 64) * block_bytes + ((x % 64) / 32) * 256 + ((x % 32) / 16) * 32;
            uint32_t n = row_bytes - x < 16 ? row_bytes - x : 16;
            memcpy(o + x, p, n);
        }
    }
}
static void deswizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t bpb, uint32_t gob_h) {
    deswizzle3d(src, dst, wb, hb, 1, bpb, gob_h, 1);
}
/* bytes of one array layer of a block-linear texture: every mip level (GOB block height/depth shrink with the level),
   aligned to the level-0 block (Ryujinx SizeCalculator) */
static uint64_t bl_layer_size(uint32_t w, uint32_t h, uint32_t d, uint32_t levels, const TexFormat *tf, uint32_t gob_h, uint32_t gob_d) {
    uint64_t total = 0, align = 0;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t wl = w >> l ? w >> l : 1, hl = h >> l ? h >> l : 1, dl = d >> l ? d >> l : 1;
        uint32_t wb = (wl + tf->bw - 1) / tf->bw, hb = (hl + tf->bh - 1) / tf->bh;
        uint32_t gh = gob_h, gd = gob_d;
        while (gh > 1 && (hb + 7) / 8 <= gh / 2) gh >>= 1;
        while (gd > 1 && dl <= gd / 2) gd >>= 1;
        if (!l) align = 512ull * gh * gd;
        total += (uint64_t)((wb * tf->bpb + 63) / 64) * ((hb + 8 * gh - 1) / (8 * gh)) * ((dl + gd - 1) / gd) * 512 * gh * gd;
    }
    return levels > 1 ? (total + align - 1) / align * align : total;
}

/* returns image view for TIC entry, NULL on failure */
uint64_t guest_readable(uint64_t addr, uint64_t len);
static VkImageView texture_view(const uint32_t *tic, VkImageViewType want) {
    uint64_t va = tic[1] | ((uint64_t)(tic[2] & 0xFFFF) << 32);
    uint32_t type = (tic[2] >> 21) & 7;              /* 0 buffer, 2 linear, 3 block linear */
    uint32_t w = (tic[4] & 0xFFFF) + 1, h = (tic[5] & 0xFFFF) + 1;
    int srgb = (tic[4] >> 22) & 1;
    uint64_t avail = 0, cpu = gpu_translate_span(va, &avail);
    if (!cpu) return VK_NULL_HANDLE;
    /* a render target? sample it directly */
    int64_t q0 = prof_now(); Surface *s = surface_find(cpu); g_tp[0] += prof_now() - q0;
    {   /* SHADOW TEST (temporary): SSBU_SHADOW_TEST=1 replaces the variance shadow map (1024x1024 R16G16) by the black dummy */
        static int st = -1; if (st < 0) st = getenv("SSBU_SHADOW_TEST") != NULL;
        if ((st || g_shadow_test) && s && !s->depth && s->fmt == VK_FORMAT_R16G16_UNORM && s->w == 1024 && s->h == 1024) return g_black_tex.view;
    }
    if (s) return swz_view(&s->im, s->fmt, s->depth, tic_swizzle(tic), want);
    const TexFormat *tf = tex_format(tic[0], srgb);
    if (!tf || (type != 2 && type != 3)) {
        static int n; if (++n <= 20) klog("vk: texture format %#x (type %u, srgb %d) not supported", tic[0] & 0x7FFFF, type, srgb);
        InterlockedIncrement64(&g_tex_bad);
        return VK_NULL_HANDLE;
    }
    if (tf->vk >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && tf->vk <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        static int n; if (++n <= 10) klog("vk: ASTC texture %s %ux%u: decoder not written yet", tf->name, w, h);
        InterlockedIncrement64(&g_tex_bad);
        return VK_NULL_HANDLE;
    }
    uint32_t wb = (w + tf->bw - 1) / tf->bw, hb = (h + tf->bh - 1) / tf->bh;
    uint32_t gob_h = 1u << ((tic[3] >> 3) & 7), gob_d = 1u << ((tic[3] >> 6) & 7);
    /* target (TIC word 4 bits 23..26): 0 1D, 1 2D, 2 3D, 3 cube, 4 1D array, 5 2D array, 6 buffer, 7 2D no mip, 8 cube array */
    uint32_t target = (tic[4] >> 23) & 0xF, dm1 = (tic[5] >> 16) & 0x3FFF, levels = ((tic[7] >> 4) & 0xF) + 1;
    int kind = target == 2 ? 2 : (target == 3 || target == 8) ? 1 : 0;
    uint32_t n = target == 2 ? dm1 + 1 : target == 3 ? 6 : target == 8 ? 6 * (dm1 + 1) : (target == 4 || target == 5) ? dm1 + 1 : 1;
    if (type != 3) { kind = kind == 2 ? 0 : kind; if (target == 2) n = 1; }   /* pitch-linear 3D: not expected */
    uint64_t lin_size = (uint64_t)wb * hb * tf->bpb * n, src_size, layer_stride;   /* lin_size: all layers / slices */
    if (type == 3 && kind == 2) { layer_stride = 0; src_size = bl_layer_size(w, h, n, levels, tf, gob_h, gob_d); }
    else if (type == 3) { layer_stride = bl_layer_size(w, h, 1, levels, tf, gob_h, 1); src_size = layer_stride * (n - 1) + (uint64_t)((wb * tf->bpb + 63) / 64) * 512 * gob_h * ((hb + 8 * gob_h - 1) / (8 * gob_h)); }
    else { layer_stride = (uint64_t)((tic[3] & 0xFFFF) << 5) * hb; src_size = layer_stride * n; }
    /* cache lookup */
    Texture *t = NULL, *freeslot = NULL;
    int64_t q1 = prof_now();
    uint32_t ts = tex_slot(cpu, tic);
    {   int j = g_texidx[ts] - 1;
        if (j >= 0 && j < g_ntex && g_tex[j].im.img && g_tex[j].cpu == cpu && !memcmp(g_tex[j].tic, tic, 32)) t = &g_tex[j]; }
    if (!t) {
        for (int i = 0; i < g_ntex; i++) {
            if (!g_tex[i].im.img) { if (!freeslot) freeslot = &g_tex[i]; continue; }
            if (g_tex[i].cpu == cpu && !memcmp(g_tex[i].tic, tic, 32)) { t = &g_tex[i]; break; }
        }
        if (t) g_texidx[ts] = (int)(t - g_tex) + 1;
    }
    g_tp[1] += prof_now() - q1;
    if (!t && guest_readable(cpu, src_size) < src_size) {   /* first use: the upload would read uncommitted memory */
        static int n; if (++n <= 10) klog("vk: texture at %#llx (%llu bytes) not fully backed by guest memory", (unsigned long long)cpu, (unsigned long long)src_size);
        InterlockedIncrement64(&g_tex_bad);
        return VK_NULL_HANDLE;
    }
    /* cache hit: re-upload only when the contents changed (pitch-linear: full hash, at most once per frame) */
    if (t && type == 2 && t->checked_frame == g_frame) { t->last_frame = g_frame; return swz_view(&t->im, (VkFormat)tf->vk, 0, tic_swizzle(tic), want); }
    AcquireSRWLockShared(&g_wlock);
    int clean = t && t->ck_wsub == g_wsubmit && wlog_clean(cpu, src_size, t->ck_wseq);
    uint64_t wcur = g_wseq;
    ReleaseSRWLockShared(&g_wlock);
    if (clean && !cb_verify()) { g_tex_check_skipped++; t->last_frame = g_frame; return swz_view(&t->im, (VkFormat)tf->vk, 0, tic_swizzle(tic), want); }
    /* pitch-linear: no write to its pages since the last hash (page-protection tracking) -> contents unchanged */
    int tracked = t && type == 2 && ktrack_clean(t->wt, cpu, src_size);
    if (tracked && !cb_verify()) { g_tex_track_skipped++; t->checked_frame = g_frame; t->last_frame = g_frame;
                                   return swz_view(&t->im, (VkFormat)tf->vk, 0, tic_swizzle(tic), want); }
    int wslot = type == 2 ? ktrack_arm(cpu, src_size) : -1;   /* arm before hashing: a write during the hash re-dirties */
    int64_t q2 = prof_now();
    uint32_t check = type == 2 ? full_check(g_mem + cpu, src_size) : sample_check(g_mem + cpu, src_size);
    { int64_t dq = prof_now() - q2; g_tp[2] += dq; g_tck_t[type == 2 ? 0 : 1] += dq;
      g_tck[!t ? 3 : type == 2 ? 0 : t->ck_wsub != g_wsubmit ? 1 : 2]++; }
    if (clean) {   /* verify mode (SSBU_CB_VERIFY=1): the skip would have been right if the contents still match */
        if (check == t->check) g_tex_verify_ok++;
        else if (++g_tex_verify_bad <= 20) klog("vk: TEX VERIFY MISMATCH: texture at %#llx changed without a logged write", (unsigned long long)cpu);
    }
    if (tracked) {   /* verify mode: the tracked skip would have been right if the contents still match */
        if (check == t->check) g_tex_track_ok++;
        else if (++g_tex_track_bad <= 20) klog("vk: TEX TRACK MISMATCH: pitch texture at %#llx changed without a tracked write", (unsigned long long)cpu);
    }
    if (t) { t->checked_frame = g_frame; if (type == 2) t->wt = wslot; }
    if (type == 2) pitch_stat(cpu, src_size, w, h, tic[0] & 0x7F, !t || t->check != check);
    if (t && t->check == check) { t->last_frame = g_frame; t->ck_wseq = wcur; t->ck_wsub = g_wsubmit;
                                  return swz_view(&t->im, (VkFormat)tf->vk, 0, tic_swizzle(tic), want); }
    if (!t) {
        if (freeslot) t = freeslot;
        else if (g_ntex < MAX_TEX) t = &g_tex[g_ntex++];
        else { /* evict least recently used */
            t = &g_tex[0]; for (int i = 1; i < g_ntex; i++) if (g_tex[i].last_frame < t->last_frame) t = &g_tex[i];
            image_destroy_later(&t->im);
        }
        memcpy(t->tic, tic, 32); t->cpu = cpu; t->wt = type == 2 ? wslot : -1;
        t->im = image_create_ex(w, h, (VkFormat)tf->vk, 0, 1, kind, n);
        g_texidx[ts] = (int)(t - g_tex) + 1;
    }
    t->check = check; t->last_frame = g_frame; t->checked_frame = g_frame; t->ck_wseq = wcur; t->ck_wsub = g_wsubmit;
    /* upload level 0 of every layer (3D: every slice) */
    g_prof_tex += lin_size;
    uint64_t off = stream_alloc(lin_size, 16), slice = (uint64_t)wb * hb * tf->bpb;
    if (type == 3 && kind == 2) deswizzle3d(g_mem + cpu, g_smap + off, wb, hb, n, tf->bpb, gob_h, gob_d);
    else for (uint32_t L = 0; L < n; L++) {
        const uint8_t *src = g_mem + cpu + L * layer_stride; uint8_t *dst = g_smap + off + L * slice;
        if (type == 3) deswizzle(src, dst, wb, hb, tf->bpb, gob_h);
        else {
            uint32_t pitch = (tic[3] & 0xFFFF) << 5;
            for (uint32_t y = 0; y < hb; y++) memcpy(dst + (uint64_t)y * wb * tf->bpb, src + (uint64_t)y * pitch, wb * tf->bpb);
        }
    }
    end_rendering(); cmd_begin();
    VkBufferImageCopy bc = {0};
    bc.bufferOffset = off; bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bc.imageSubresource.layerCount = kind == 2 ? 1 : n;
    bc.imageExtent.width = w; bc.imageExtent.height = h; bc.imageExtent.depth = kind == 2 ? n : 1;
    vkCmdCopyBufferToImage(g_cmd, g_sbuf, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
    global_barrier();
    InterlockedIncrement64(&g_tex_uploads);
    { static int k; if (++k <= 30 || (n > 1 && k <= 200)) klog("vk: texture %ux%u%s%u %s uploaded", w, h, kind == 2 ? "x" : " layers ", n, tf->name); }
    return swz_view(&t->im, (VkFormat)tf->vk, 0, tic_swizzle(tic), want);
}

/* ---------------------------------------------------------------- init */
static int vk_init(void) {
    InitializeCriticalSection(&g_vk_cs);
    HMODULE lib = LoadLibraryA("vulkan-1.dll");
    if (!lib) { klog("vk: vulkan-1.dll not found"); return 0; }
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, "vkGetInstanceProcAddr");
#define LOADG(n) n = (PFN_##n)vkGetInstanceProcAddr(NULL, #n);
    VK_GLOBAL_FUNCS(LOADG)
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "twilight"; app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (vkCreateInstance(&ici, NULL, &g_inst) != VK_SUCCESS) { klog("vk: no Vulkan 1.3 instance"); return 0; }
#define LOADI(n) n = (PFN_##n)vkGetInstanceProcAddr(g_inst, #n);
    VK_INSTANCE_FUNCS(LOADI)
    uint32_t n = 8; VkPhysicalDevice pd[8];
    vkEnumeratePhysicalDevices(g_inst, &n, pd);
    if (!n) { klog("vk: no GPU"); return 0; }
    g_phys = pd[0];
    for (uint32_t i = 0; i < n; i++) {   /* prefer a discrete GPU */
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { g_phys = pd[i]; break; }
    }
    {   /* SSBU_GPU=<text>: use the GPU whose name contains that text (case-insensitive), e.g. "amd" or "nvidia" */
        const char *want = getenv("SSBU_GPU");
        for (uint32_t i = 0; want && *want && i < n; i++) {
            VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i], &p);
            char a[256], w[64]; size_t k;
            for (k = 0; p.deviceName[k] && k < sizeof a - 1; k++) a[k] = (char)tolower((unsigned char)p.deviceName[k]); a[k] = 0;
            for (k = 0; want[k] && k < sizeof w - 1; k++) w[k] = (char)tolower((unsigned char)want[k]); w[k] = 0;
            if (strstr(a, w)) { g_phys = pd[i]; break; }
        }
    }
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(g_phys, &props);
    klog("vk: using %s (Vulkan %u.%u)", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion));
    vkGetPhysicalDeviceMemoryProperties(g_phys, &g_memprops);
    uint32_t nq = 16; VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &nq, qp);
    for (g_qfam = 0; g_qfam < nq; g_qfam++) if (qp[g_qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    /* extensions */
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(g_phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = malloc(ne * sizeof *ep); vkEnumerateDeviceExtensionProperties(g_phys, NULL, &ne, ep);
    int has_push = 0;
    for (uint32_t i = 0; i < ne; i++) {
        if (!strcmp(ep[i].extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) has_push = 1;
        if (!strcmp(ep[i].extensionName, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) g_has_clip_control = 1;
        if (!strcmp(ep[i].extensionName, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME)) g_cb_robust = 1;
    }
    free(ep);
    if (!has_push) { klog("vk: VK_KHR_push_descriptor missing"); return 0; }
    const char *exts[6]; uint32_t next = 0;
    exts[next++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    if (g_has_clip_control) exts[next++] = VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME;
    /* robustness2: out-of-range constant buffer reads return 0 (as on the Switch), so a constant buffer is bound only over
     * the bytes the game supplied instead of zero-filling the rest of the range the shader declares (up to 64 KB per bind) */
    VkPhysicalDeviceRobustness2FeaturesEXT rb2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    if (g_cb_robust) {
        VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; q.pNext = &rb2;
        vkGetPhysicalDeviceFeatures2(g_phys, &q);
        VkPhysicalDeviceRobustness2PropertiesEXT rp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; p2.pNext = &rp;
        vkGetPhysicalDeviceProperties2(g_phys, &p2);
        const char *e = getenv("SSBU_CB_ROBUST");
        g_cb_robust = rb2.robustBufferAccess2 && q.features.robustBufferAccess && !(e && *e == '0');
        g_cb_robust_align = rp.robustUniformBufferAccessSizeAlignment ? rp.robustUniformBufferAccessSizeAlignment : 256;
        if (g_cb_robust_align < 16) g_cb_robust_align = 16;
        rb2.robustImageAccess2 = VK_FALSE; rb2.nullDescriptor = VK_FALSE; rb2.robustBufferAccess2 = (VkBool32)g_cb_robust;
        if (g_cb_robust) exts[next++] = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
        klog("vk: robustness2 %s (uniform size alignment %llu): constant buffers %s", g_cb_robust ? "on" : "off",
             (unsigned long long)g_cb_robust_align, g_cb_robust ? "bound over the supplied bytes only" : "zero-filled");
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g_qfam; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkPhysicalDeviceDepthClipControlFeaturesEXT dccf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    dccf.depthClipControl = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE; f13.synchronization2 = VK_TRUE;
    if (g_has_clip_control) f13.pNext = &dccf;
    if (g_cb_robust) { rb2.pNext = f13.pNext; f13.pNext = &rb2; }
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &f13;
    f2.features.independentBlend = VK_TRUE; f2.features.dualSrcBlend = VK_TRUE; f2.features.shaderImageGatherExtended = VK_TRUE;
    f2.features.samplerAnisotropy = VK_TRUE; f2.features.geometryShader = VK_TRUE; f2.features.depthClamp = VK_TRUE;
    f2.features.fillModeNonSolid = VK_TRUE; f2.features.textureCompressionBC = VK_TRUE;
    f2.features.vertexPipelineStoresAndAtomics = VK_TRUE; f2.features.fragmentStoresAndAtomics = VK_TRUE;
    f2.features.robustBufferAccess = (VkBool32)g_cb_robust;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = next; dci.ppEnabledExtensionNames = exts;
    VkResult r = vkCreateDevice(g_phys, &dci, NULL, &g_dev);
    if (r != VK_SUCCESS) { klog("vk: vkCreateDevice failed (%d)", r); return 0; }
#define LOADD(n) n = (PFN_##n)vkGetDeviceProcAddr(g_dev, #n); if (!n) klog("vk: missing %s", #n);
    VK_DEVICE_FUNCS(LOADD)
    vkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pci.queueFamilyIndex = g_qfam;
    VKCHECK(vkCreateCommandPool(g_dev, &pci, NULL, &g_pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g_pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 2;
    VKCHECK(vkAllocateCommandBuffers(g_dev, &cai, g_cmds));
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VKCHECK(vkCreateFence(g_dev, &fci, NULL, &g_fences[0]));
    VKCHECK(vkCreateFence(g_dev, &fci, NULL, &g_fences[1]));
    /* stream buffer */
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = STREAM_SIZE;
    bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VKCHECK(vkCreateBuffer(g_dev, &bci, NULL, &g_sbuf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g_dev, g_sbuf, &mr);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX) mai.memoryTypeIndex = find_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKCHECK(vkAllocateMemory(g_dev, &mai, NULL, &g_smem));
    VKCHECK(vkBindBufferMemory(g_dev, g_sbuf, g_smem, 0));
    VKCHECK(vkMapMemory(g_dev, g_smem, 0, VK_WHOLE_SIZE, 0, (void **)&g_smap));
    g_pipes = calloc(MAX_PIPES, sizeof(Pipe));
    g_tex = calloc(MAX_TEX, sizeof(Texture));
    /* shader directory */
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *sl = strrchr(exe, '\\'); if (sl) *sl = 0;
    snprintf(g_shader_dir, sizeof g_shader_dir, "%s\\..\\shader_out", exe);
    /* dummy texture (opaque white) + sampler */
    g_dummy_tex = image_create(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 0, 1);
    g_dummy_cube = image_create_ex(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 0, 1, 1, 6);
    g_dummy_3d = image_create_ex(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 0, 1, 2, 1);
    { VkClearColorValue c = {{1, 1, 1, 1}}; VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(g_cmd, g_dummy_tex.img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rr);
      vkCmdClearColorImage(g_cmd, g_dummy_3d.img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rr);
      rr.layerCount = 6; vkCmdClearColorImage(g_cmd, g_dummy_cube.img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rr); global_barrier(); }
    g_black_tex = image_create(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 0, 1);   /* SHADOW TEST */
    { VkClearColorValue c = {{0, 0, 0, 0}}; VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(g_cmd, g_black_tex.img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rr); global_barrier(); }
    g_dummy_view[0] = g_dummy_tex.view; g_dummy_view[2] = g_dummy_cube.view; g_dummy_view[3] = g_dummy_3d.view;
    g_dummy_view[1] = swz_view(&g_dummy_tex, VK_FORMAT_R8G8B8A8_UNORM, 0, SWZ_IDENTITY, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VKCHECK(vkCreateSampler(g_dev, &si, NULL, &g_dummy_sampler));
    klog("vk: ready (depth clip control %s)", g_has_clip_control ? "yes" : "no");
    {   /* pipelines of earlier sessions, re-created in the background before the game needs them */
        const char *e = getenv("SSBU_VK_NO_PREWARM");
        if (!(e && *e == '1')) {
            HANDLE th = CreateThread(NULL, 1 << 20, pipeline_prewarm, NULL, 0, NULL);
            if (th) { SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(th); }
        }
    }
    return 1;
}
static int vk_ready(void) {
    static volatile LONG once;
    if (g_vk_ok < 0) {
        if (InterlockedCompareExchange(&once, 1, 0) == 0) { g_vk_ok = vk_init(); }
        else while (g_vk_ok < 0) Sleep(1);
    }
    return g_vk_ok;
}

/* ---------------------------------------------------------------- render target set from the 3D registers */
static int gather_rts(const uint32_t *reg, RtSet *rt, Surface **cs, Surface **zs) {
    memset(rt, 0, sizeof *rt);
    uint32_t ctl = reg[M3D_RtControl];
    uint32_t count = ctl & 0xF;
    uint32_t w = 0, h = 0;
    for (uint32_t i = 0; i < count && i < 8; i++) {
        uint32_t idx = (ctl >> (4 + i * 3)) & 7;
        const uint32_t *r = &reg[M3D_RtColorState + idx * 16];
        uint64_t va = ((uint64_t)(r[0] & 0xFF) << 32) | r[1];
        if (!va || !r[4]) { rt->color[rt->ncolor] = VK_NULL_HANDLE; cs[rt->ncolor] = NULL; continue; }
        uint64_t cpu = gpu_translate(va);
        uint32_t rw = r[2], rh = r[3];
        if (r[5] & 0x1000) rw /= 4;          /* pitch-linear: width register holds the pitch in bytes (approx.) */
        Surface *s = cpu ? surface_get(cpu, rw, rh, r[4], 0) : NULL;
        if (!s) return 0;
        cs[rt->ncolor] = s;
        rt->color[rt->ncolor] = s->im.view; rt->cfmt[rt->ncolor] = s->fmt; rt->ncolor++;
        if (!w || rw < w) w = rw;
        if (!h || rh < h) h = rh;
    }
    *zs = NULL;
    if (reg[M3D_RtDepthStencilEnable]) {
        const uint32_t *z = &reg[M3D_RtDepthStencilState];
        uint64_t va = ((uint64_t)(z[0] & 0xFF) << 32) | z[1];
        uint64_t cpu = va ? gpu_translate(va) : 0;
        uint32_t zw = reg[M3D_RtDepthStencilSize], zh = reg[M3D_RtDepthStencilSize + 1];
        Surface *s = cpu ? surface_get(cpu, zw, zh, z[2], 1) : NULL;
        if (s) {
            *zs = s; rt->depth = s->im.view; rt->dfmt = s->fmt; rt->has_stencil = format_has_stencil(s->fmt);
            if (!w || zw < w) w = zw;
            if (!h || zh < h) h = zh;
        }
    }
    rt->w = w; rt->h = h;
    return rt->ncolor || rt->depth;
}

/* ---------------------------------------------------------------- clears */
int vk_clear(const uint32_t *reg, uint32_t v) {
    if (!vk_ready()) return 0;
    EnterCriticalSection(&g_vk_cs);
    uint32_t mask = (v >> 2) & 0xF, rtn = (v >> 6) & 0xF;
    int handled = 0;
    end_rendering(); cmd_begin();
    if (mask && rtn < 8) {
        uint32_t ctl = reg[M3D_RtControl];
        (void)ctl;
        const uint32_t *r = &reg[M3D_RtColorState + rtn * 16];
        uint64_t va = ((uint64_t)(r[0] & 0xFF) << 32) | r[1];
        uint64_t cpu = va ? gpu_translate(va) : 0;
        Surface *s = cpu ? surface_get(cpu, r[2], r[3], r[4], 0) : NULL;
        if (s) s->clears++;
        if (s) {
            VkClearColorValue c; memcpy(c.float32, &reg[M3D_ClearColors], 16);
            uint32_t f = s->mfmt;
            if (f == 0xC1 || f == 0xC8 || f == 0xCC || f == 0xD8 || f == 0xDC || f == 0xE3 || f == 0xEC || f == 0xF0 || f == 0xF5 ||
                f == 0xC2 || f == 0xC9 || f == 0xCD || f == 0xD2 || f == 0xD9 || f == 0xDD || f == 0xE4 || f == 0xED || f == 0xF1 || f == 0xF6)
                for (int i = 0; i < 4; i++) c.uint32[i] = (uint32_t)c.float32[i];
            VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(g_cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rr);
            handled = 1;
        }
    }
    if ((v & 3) && reg[M3D_RtDepthStencilEnable]) {
        const uint32_t *z = &reg[M3D_RtDepthStencilState];
        uint64_t va = ((uint64_t)(z[0] & 0xFF) << 32) | z[1];
        uint64_t cpu = va ? gpu_translate(va) : 0;
        Surface *s = cpu ? surface_get(cpu, reg[M3D_RtDepthStencilSize], reg[M3D_RtDepthStencilSize + 1], z[2], 1) : NULL;
        if (s) {
            VkClearDepthStencilValue dv; memcpy(&dv.depth, &reg[M3D_ClearDepthValue], 4); dv.stencil = reg[M3D_ClearStencilValue];
            VkImageSubresourceRange rr = {0, 0, 1, 0, 1};
            if (v & 1) rr.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
            if ((v & 2) && format_has_stencil(s->fmt)) rr.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (rr.aspectMask) vkCmdClearDepthStencilImage(g_cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &rr);
            handled = 1;
        }
    }
    global_barrier();
    if (handled) InterlockedIncrement64(&g_vk_clears);
    LeaveCriticalSection(&g_vk_cs);
    return handled;
}

/* ---------------------------------------------------------------- draws */
static uint64_t upload_guest(uint64_t va, uint64_t size, uint64_t align) {
    uint64_t avail, cpu = gpu_translate_span(va, &avail);
    uint64_t off = stream_alloc(size ? size : 4, align);
    if (cpu) memcpy(g_smap + off, g_mem + cpu, size < avail ? size : avail);
    else memset(g_smap + off, 0, size);
    return off;
}

/* constant buffers: many draws bind the same (often 64 KB) buffer. Within one use of the stream buffer, an
 * earlier copy is reused when the guest bytes still match it (compared, so updates between draws are seen). */
/* Guest writes made by GPU command processing (gpu.c: CB_DATA, inline uploads, DMA copies, semaphores, colour clears),
 * logged as ranges with increasing sequence numbers (consecutive writes extend the newest range and take a new number).
 * Within one submit, guest memory read by its draws changes only through these writes (the game does not write memory
 * pending GPU work reads), so a constant buffer copy made earlier in the same submit, with no logged write over its
 * range since, is still exact and is reused without comparing it. SSBU_CB_VERIFY=1 compares anyway and counts
 * disagreements (expected: 0). */
#define WLOG 512
typedef struct { uint64_t lo, hi, seq; } WRange;
static WRange g_wlog[WLOG]; static uint64_t g_wn, g_wseq; static volatile LONG64 g_wsubmit;
static SRWLOCK g_wlock = SRWLOCK_INIT;
void vk_note_write(uint64_t cpu, uint64_t len) {
    if (!cpu || !len) return;
    AcquireSRWLockExclusive(&g_wlock);
    WRange *l = g_wn ? &g_wlog[(g_wn - 1) % WLOG] : NULL;
    if (l && cpu >= l->lo && cpu <= l->hi) { if (cpu + len > l->hi) l->hi = cpu + len; l->seq = ++g_wseq; }
    else { WRange *s = &g_wlog[g_wn++ % WLOG]; s->lo = cpu; s->hi = cpu + len; s->seq = ++g_wseq; }
    ReleaseSRWLockExclusive(&g_wlock);
}
void vk_note_submit(void) { InterlockedIncrement64(&g_wsubmit); }
/* 1: no logged write over [cpu, cpu+n) after sequence `since` (0: one may exist, or the log no longer reaches back) */
static int wlog_clean(uint64_t cpu, uint64_t n, uint64_t since) {
    if (g_wseq == since) return 1;
    for (uint64_t i = g_wn; i > 0 && g_wn - i < WLOG; i--) {
        const WRange *s = &g_wlog[(i - 1) % WLOG];
        if (s->seq <= since) return 1;
        if (s->lo < cpu + n && cpu < s->hi) return 0;
    }
    return g_wn <= WLOG;   /* walked the whole log: clean only if nothing was overwritten */
}

typedef struct { uint64_t cpu, n, range, off; uint32_t epoch; uint64_t wseq; LONG64 wsub; } CbCache;
static CbCache g_cbc[2048];
volatile LONG64 g_prof_cb_reuse, g_prof_sec[9];
volatile LONG64 g_prof_cb_copy, g_prof_cb_zero, g_prof_cb_cmp, g_prof_cb_fast;   /* bytes copied / zero-filled / compared / reused unchecked */
static volatile LONG64 g_cb_verify_bad, g_cb_verify_ok;
static int cb_verify(void) { static int v = -1; if (v < 0) { const char *e = getenv("SSBU_CB_VERIFY"); v = e && *e == '1'; if (v) klog("vk: SSBU_CB_VERIFY: fast constant-buffer reuse is checked"); } return v; }
static uint64_t cb_upload(uint64_t cpu, uint64_t n, uint64_t range) {
    uint32_t h = (uint32_t)((cpu >> 4) * 0x9E3779B1u ^ (uint32_t)range * 0x85EBCA77u) & 2047;
    CbCache *e = &g_cbc[h];
    if (e->epoch == g_stream_epoch && e->cpu == cpu && e->n == n && e->range == range) {
        AcquireSRWLockShared(&g_wlock);
        int clean = e->wsub == g_wsubmit && wlog_clean(cpu, n, e->wseq);
        uint64_t cur = g_wseq;
        ReleaseSRWLockShared(&g_wlock);
        if (clean && !cb_verify()) { g_prof_cb_fast += n; g_prof_cb_reuse += range; return e->off; }
        g_prof_cb_cmp += n;
        int same = !n || !memcmp(g_smap + e->off, g_mem + cpu, n);
        if (clean) {   /* verify mode: the fast path would have reused this copy */
            if (same) InterlockedIncrement64(&g_cb_verify_ok);
            else if (InterlockedIncrement64(&g_cb_verify_bad) <= 20)
                klog("vk: CB VERIFY MISMATCH: cb at %#llx (%llu bytes) changed without a logged write", (unsigned long long)cpu, (unsigned long long)n);
        }
        if (same) { e->wseq = cur; e->wsub = g_wsubmit; g_prof_cb_reuse += range; return e->off; }
    }
    AcquireSRWLockShared(&g_wlock); uint64_t cur = g_wseq; ReleaseSRWLockShared(&g_wlock);
    uint64_t off = stream_alloc(range, 256);
    g_prof_cb_copy += n; g_prof_cb_zero += range - n;
    if (n) memcpy(g_smap + off, g_mem + cpu, n);
    if (n < range) memset(g_smap + off + n, 0, range - n);
    *e = (CbCache){cpu, n, range, off, g_stream_epoch, cur, g_wsubmit};
    return off;
}

/* vertex buffers: many draws (crowds, repeated props) bind the same guest range. Same rule as constant buffers: a copy made
 * earlier in the same submit, with no logged GPU write over its range since, is still exact (SSBU_CB_VERIFY=1 compares). */
typedef struct { uint64_t cpu, size, off, wseq; uint32_t epoch; LONG64 wsub; } VbCache;
static VbCache g_vbc[4096];
static volatile LONG64 g_prof_vb_reuse, g_vb_verify_ok, g_vb_verify_bad;
static uint64_t vb_upload(uint64_t va, uint64_t size) {
    uint64_t avail, cpu = va ? gpu_translate_span(va, &avail) : 0;
    if (!cpu || !size || avail < size) return upload_guest(va, size, 16);
    VbCache *e = &g_vbc[((uint32_t)((cpu >> 4) * 0x9E3779B1u) ^ (uint32_t)size * 0x85EBCA77u) & 4095];
    AcquireSRWLockShared(&g_wlock); uint64_t cur = g_wseq;
    int hit = e->epoch == g_stream_epoch && e->cpu == cpu && e->size == size && e->wsub == g_wsubmit && wlog_clean(cpu, size, e->wseq);
    ReleaseSRWLockShared(&g_wlock);
    if (hit) {
        if (cb_verify()) { if (!memcmp(g_smap + e->off, g_mem + cpu, size)) InterlockedIncrement64(&g_vb_verify_ok);
                           else if (InterlockedIncrement64(&g_vb_verify_bad) <= 20) klog("vk: VB VERIFY MISMATCH: vertex buffer at %#llx (%llu bytes) changed without a logged write", (unsigned long long)cpu, (unsigned long long)size); }
        g_prof_vb_reuse += size; return e->off;
    }
    uint64_t off = stream_alloc(size, 16);
    memcpy(g_smap + off, g_mem + cpu, size);
    *e = (VbCache){cpu, size, off, cur, g_stream_epoch, g_wsubmit};
    g_prof_vb += size;
    return off;
}

/* ---- compute outputs: GPU ranges written by a dispatch, by guest GPU VA. A dispatch's storage buffers are copies of guest
 * memory in the stream buffer; what the shader writes stays on the GPU (the guest memory is not updated). Later commands
 * recorded into the same stream epoch that read a range lying inside one of these bind the GPU copy instead of the
 * (stale) guest bytes. A recycled stream buffer (new epoch) drops the table. */
typedef struct CsOut { uint64_t va, size, off, shader; } CsOut;
#define MAX_CSOUT 512
static CsOut g_csout[MAX_CSOUT]; static int g_ncsout; static uint32_t g_csout_epoch;
volatile LONG64 g_cs_exec, g_cs_skipped, g_cs_skip_trans, g_cs_skip_unsup, g_cs_skip_lmem, g_cs_skip_pipe, g_cs_skip_other,
    g_vb_from_cs, g_vb_partial_cs, g_sb_from_cs, g_sb_partial_cs, g_csout_dropped;
static void csout_add(uint64_t va, uint64_t size, uint64_t off, uint64_t shader) {
    if (g_csout_epoch != g_stream_epoch) { g_ncsout = 0; g_csout_epoch = g_stream_epoch; }
    int j = 0;   /* a newer write replaces every older entry it overlaps */
    for (int i = 0; i < g_ncsout; i++) if (g_csout[i].va + g_csout[i].size <= va || va + size <= g_csout[i].va) g_csout[j++] = g_csout[i];
    g_ncsout = j;
    if (g_ncsout == MAX_CSOUT) { memmove(g_csout, g_csout + 1, sizeof g_csout[0] * (MAX_CSOUT - 1)); g_ncsout--; InterlockedIncrement64(&g_csout_dropped); }
    g_csout[g_ncsout++] = (CsOut){va, size, off, shader};
}
/* 1: [va, va+size) lies inside a compute output of this epoch (*off = its stream offset); -1: partial overlap; 0: none */
static int csout_find(uint64_t va, uint64_t size, uint64_t *off) {
    if (g_csout_epoch != g_stream_epoch || !g_ncsout || !va) return 0;
    for (int i = g_ncsout - 1; i >= 0; i--) {
        const CsOut *o = &g_csout[i];
        if (va >= o->va && va + size <= o->va + o->size) { *off = o->off + (va - o->va); return 1; }
        if (va < o->va + o->size && o->va < va + size) return -1;
    }
    return 0;
}

static int64_t g_ps[3];   /* profile: shader lookup, program lookup, render targets */
void vk_draw(const GpuDraw *d) {
    if (!vk_ready()) return;
    const uint32_t *reg = d->reg;
    int64_t ts0 = prof_now();
    EnterCriticalSection(&g_vk_cs);
    int64_t ts1 = prof_now(); g_prof_sec[0] += ts1 - ts0;
    int64_t tq0 = prof_now();
    ShaderBin *vs = d->shader[1] ? shader_get(d->shader[1], 1) : NULL;
    ShaderBin *fs = fs_get(d->shader[5]);
    int64_t tq1 = prof_now(); g_ps[0] += tq1 - tq0;            /* shader[5] == 0: depth-only draw (null fragment shader) */
    if (!vs || !fs || d->shader[0] || d->shader[2] || d->shader[3] || d->shader[4]) {
        InterlockedIncrement64(&g_vk_draws_skipped); InterlockedIncrement64((!vs || !fs) ? &g_skip_shader : &g_skip_stage);
        {   /* what the skipped draws are (distinct shader combinations) */
            static uint64_t seen[64][6]; static int nseen;
            int k; for (k = 0; k < nseen; k++) if (!memcmp(seen[k], d->shader, sizeof seen[k])) break;
            if (k == nseen && nseen < 64) {
                memcpy(seen[nseen++], d->shader, sizeof seen[0]);
                uint32_t cnt = d->indexed ? reg[M3D_IndexBufferCount] : reg[M3D_VertexBufferDrawState + 1];
                klog("vk: skipped draw: stages %016llx %016llx %016llx %016llx %016llx %016llx (vs %s, fs %s) rasterize %u tf %u count %u prim %u rt0 %#x",
                     (unsigned long long)d->shader[0], (unsigned long long)d->shader[1], (unsigned long long)d->shader[2], (unsigned long long)d->shader[3],
                     (unsigned long long)d->shader[4], (unsigned long long)d->shader[5], vs ? "ok" : "missing", fs ? "ok" : "missing",
                     reg[M3D_RasterizeEnable], reg[M3D_TfEnable], cnt, d->topology, reg[M3D_RtColorState + 4]);
            }
        }
        LeaveCriticalSection(&g_vk_cs);
        return;
    }
    for (int i = 0; i < g_nskip_fs; i++) if (g_skip_fs[i] == fs->hash || g_skip_fs[i] == vs->hash) { LeaveCriticalSection(&g_vk_cs); return; }
    Program *prog = program_get(vs, fs);
    int64_t tq2 = prof_now(); g_ps[1] += tq2 - tq1;
    RtSet rt; Surface *cs[8] = {0}, *zs = NULL;
    int rt_ok = prog && gather_rts(reg, &rt, cs, &zs);
    g_ps[2] += prof_now() - tq2;
    if (!rt_ok) { InterlockedIncrement64(&g_vk_draws_skipped); InterlockedIncrement64(&g_skip_rt); LeaveCriticalSection(&g_vk_cs); return; }
    for (int i = 0; i < 8; i++) if (cs[i]) cs[i]->draws++;

    cmd_begin();
    int64_t ts2 = prof_now(); g_prof_sec[1] += ts2 - ts1;
    /* ---- resources that need transfer commands first (textures), then the rendering scope */
    VkDescriptorImageInfo img_info[2][32]; uint32_t dbg_tic[2][32][8];
    ShaderBin *stages[2] = {vs, fs};
    int ubo_stage[2] = {0, 4};
    for (int s = 0; s < 2; s++) {
        ShaderBin *sb = stages[s];
        for (int i = 0; i < sb->ntex; i++) {
            VkImageView view = VK_NULL_HANDLE; VkSampler smp = g_dummy_sampler;
            /* handle: word at (handle * 4) in the texture constant buffer of this stage */
            uint32_t cbslot = reg[M3D_TextureBufferIndex];
            const GpuUbo *u = &d->ubo[ubo_stage[s]][cbslot & 31];
            uint32_t hw = 0;
            if (u->va) { uint64_t a = gpu_translate(u->va + (uint64_t)sb->tex[i].handle * 4); if (a) memcpy(&hw, g_mem + a, 4); }
            uint32_t tic_id = hw & 0xFFFFF, tsc_id = (hw >> 20) & 0xFFF;
            if (reg[M3D_SamplerIndex] == 1) tsc_id = tic_id;     /* sampler index via header index */
            uint64_t tic_va = ((uint64_t)(reg[M3D_TexturePoolState] & 0xFF) << 32 | reg[M3D_TexturePoolState + 1]) + (uint64_t)tic_id * 32;
            uint64_t tsc_va = ((uint64_t)(reg[M3D_SamplerPoolState] & 0xFF) << 32 | reg[M3D_SamplerPoolState + 1]) + (uint64_t)tsc_id * 32;
            uint64_t tic_a = gpu_translate(tic_va), tsc_a = gpu_translate(tsc_va);
            VkImageViewType want = sampler_vt(sb->tex[i].type);
            if (tic_a) view = texture_view((const uint32_t *)(g_mem + tic_a), want);
            if (tic_a) memcpy(dbg_tic[s][i], g_mem + tic_a, 32); else memset(dbg_tic[s][i], 0, 32);
            if (tsc_a) { int64_t q4 = prof_now(); smp = sampler_get((const uint32_t *)(g_mem + tsc_a)); g_tp[4] += prof_now() - q4; }
            if (!view) view = g_dummy_view[vt_index(want == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? VK_IMAGE_VIEW_TYPE_CUBE : want)];
            img_info[s][i] = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
        }
    }

    int64_t ts3 = prof_now(); g_prof_sec[2] += ts3 - ts2;
    /* ---- pipeline key */
    PipeKey k; memset(&k, 0, sizeof k);
    k.vs = vs->hash; k.fs = fs->hash;
    uint32_t prim = d->topology;
    k.topo = prim;
    /* vertex input */
    int binding_used[16] = {0};
    for (int loc = 0; loc < 32; loc++) {
        if (!(vs->in_mask >> loc & 1)) continue;
        uint32_t a = reg[M3D_VertexAttribState + loc];
        uint32_t buf = a & 0x1F, constant = (a >> 6) & 1, off = (a >> 7) & 0x3FFF, size = (a >> 21) & 0x3F, type = (a >> 27) & 7;
        VkFormat f = attr_format(size, type);
        if (f == VK_FORMAT_UNDEFINED) f = VK_FORMAT_R32G32B32A32_SFLOAT;
        if (constant) { buf = 16; off = 0; f = VK_FORMAT_R32G32B32A32_SFLOAT; }
        k.attr[k.nattr].loc = loc; k.attr[k.nattr].binding = buf; k.attr[k.nattr].offset = off; k.attr[k.nattr].fmt = f; k.nattr++;
        if (buf < 16) binding_used[buf] = 1;
    }
    int need_const = 0;
    for (uint32_t i = 0; i < k.nattr; i++) if (k.attr[i].binding == 16) need_const = 1;
    for (int b = 0; b < 16; b++) {
        if (!binding_used[b]) continue;
        uint32_t ctl = reg[M3D_VertexBufferState + b * 4];
        k.bind[k.nbind].binding = b; k.bind[k.nbind].stride = ctl & 0xFFF;
        k.bind[k.nbind].instanced = reg[M3D_VertexBufferInstanced + b] ? 1 : 0;
        k.nbind++;
    }
    if (need_const) { k.bind[k.nbind].binding = 16; k.bind[k.nbind].stride = 0; k.bind[k.nbind].instanced = 0; k.nbind++; }
    /* targets */
    k.ncolor = rt.ncolor;
    for (uint32_t i = 0; i < rt.ncolor; i++) k.cfmt[i] = rt.cfmt[i];
    k.dfmt = rt.depth ? rt.dfmt : VK_FORMAT_UNDEFINED; k.sfmt = rt.depth && rt.has_stencil ? rt.dfmt : VK_FORMAT_UNDEFINED;
    /* blend */
    int indep = reg[M3D_BlendIndependent] != 0;
    for (uint32_t i = 0; i < rt.ncolor; i++) {
        const uint32_t *b = indep ? &reg[M3D_BlendState + i * 8] : &reg[M3D_BlendStateCommon];
        k.blend_en[i] = reg[M3D_BlendEnable + (indep ? i : 0)] ? 1 : 0;
        if (k.blend_en[i]) {
            uint32_t sep = b[0];
            k.blend[i][0] = b[1]; k.blend[i][1] = b[2]; k.blend[i][2] = b[3];
            if (indep) { k.blend[i][3] = b[4]; k.blend[i][4] = b[5]; k.blend[i][5] = b[6]; }
            else { k.blend[i][3] = b[4]; k.blend[i][4] = b[5]; k.blend[i][5] = b[7]; }
            if (!sep) { k.blend[i][3] = k.blend[i][0]; k.blend[i][4] = k.blend[i][1]; k.blend[i][5] = k.blend[i][2]; }
        }
        uint32_t m = reg[M3D_RtColorMask + (reg[M3D_RtColorMaskShared] ? 0 : i)];
        k.wmask[i] = ((m & 1) ? 1 : 0) | ((m >> 4 & 1) ? 2 : 0) | ((m >> 8 & 1) ? 4 : 0) | ((m >> 12 & 1) ? 8 : 0);
        if (!fs->hash) { k.wmask[i] = 0; k.blend_en[i] = 0; memset(k.blend[i], 0, sizeof k.blend[i]); }   /* no fragment shader: no colour output */
    }
    if (rt.depth) {
        k.depth_test = reg[M3D_DepthTestEnable] ? 1 : 0;
        k.depth_write = reg[M3D_DepthWriteEnable] ? 1 : 0;
        k.depth_op = compare_op(reg[M3D_DepthTestFunc]);
        /* stencil: 0x4E0 enable, fail, zfail, zpass, func, ref, func mask, write mask; back: 0x565 two-sided, fail,
           zfail, zpass, func; back masks 0x3D5: ref, write mask, func mask */
        if (rt.has_stencil && reg[M3D_StencilTestState] && !g_no_stencil) {
            const uint32_t *f = &reg[M3D_StencilTestState], *b = &reg[M3D_StencilBackTestState];
            k.st_en = 1;
            k.st_front[0] = stencil_op(f[1]); k.st_front[1] = stencil_op(f[2]); k.st_front[2] = stencil_op(f[3]); k.st_front[3] = compare_op(f[4]);
            if (b[0]) { k.st_back[0] = stencil_op(b[1]); k.st_back[1] = stencil_op(b[2]); k.st_back[2] = stencil_op(b[3]); k.st_back[3] = compare_op(b[4]); }
            else memcpy(k.st_back, k.st_front, sizeof k.st_back);
        }
    }
    if (reg[M3D_FaceState]) {
        uint32_t cf = reg[M3D_FaceState + 2];
        k.cull_mode = cf == 0x404 ? VK_CULL_MODE_FRONT_BIT : cf == 0x405 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_AND_BACK;
    }
    k.front_ccw = reg[M3D_FaceState + 1] == 0x901;
    k.neg_one_to_one = g_has_clip_control && reg[M3D_DepthMode] == 0;
    PipeKey ds = k;             /* dynamic states (set after binding the pipeline) */
    k.depth_test = k.depth_write = k.depth_op = 0; k.st_en = 0;
    memset(k.st_front, 0, sizeof k.st_front); memset(k.st_back, 0, sizeof k.st_back);
    k.cull_mode = 0; k.front_ccw = 0;
    VkPipeline pipe = pipeline_get(&k, prog, vs, fs);
    if (!pipe) { InterlockedIncrement64(&g_vk_draws_skipped); InterlockedIncrement64(&g_skip_pipe); LeaveCriticalSection(&g_vk_cs); return; }

    int64_t ts4 = prof_now(); g_prof_sec[3] += ts4 - ts3;
    /* ---- per-draw data: vertex buffers, index buffer, constant buffers */
    VkBuffer vbufs[17]; VkDeviceSize voffs[17]; uint32_t firstb = 17, lastb = 0;
    for (uint32_t i = 0; i < k.nbind; i++) {
        uint32_t b = k.bind[i].binding;
        uint64_t off;
        if (b == 16) { off = stream_alloc(16, 16); float one[4] = {0, 0, 0, 1}; memcpy(g_smap + off, one, 16); }
        else {
            const uint32_t *vb = &reg[M3D_VertexBufferState + b * 4];
            uint64_t va = ((uint64_t)(vb[1] & 0xFF) << 32) | vb[2];
            uint64_t end = ((uint64_t)(reg[M3D_VertexBufferEndAddress + b * 2] & 0xFF) << 32) | reg[M3D_VertexBufferEndAddress + b * 2 + 1];
            uint64_t size = end >= va ? end - va + 1 : 0;
            if (size > (64u << 20)) size = 64u << 20;
            uint64_t cso = 0; int r = size ? csout_find(va, size, &cso) : 0;
            if (r == 1) { off = cso; InterlockedIncrement64(&g_vb_from_cs); }   /* vertices written by a compute dispatch */
            else {
                if (r < 0) {
                    InterlockedIncrement64(&g_vb_partial_cs);
                    static volatile LONG w; if (InterlockedIncrement(&w) <= 8)
                        klog("vk: vertex buffer %u va %#llx size %#llx only partly overlaps a compute output: guest bytes used", b,
                             (unsigned long long)va, (unsigned long long)size);
                }
                off = vb_upload(va, size);
            }
        }
        vbufs[b] = g_sbuf; voffs[b] = off;
        if (b < firstb) firstb = b;
        if (b > lastb) lastb = b;
    }
    /* constant buffers -> push descriptors */
    int64_t tcb0 = prof_now();
    VkDescriptorBufferInfo ub_info[2][18];
    for (int s = 0; s < 2; s++) {
        ShaderBin *sb = stages[s];
        for (int i = 0; i < sb->ncb; i++) {
            const GpuUbo *u = &d->ubo[ubo_stage[s]][sb->cb[i].slot];
            /* the shader declares exactly ceil(size/16) vec4s: bind that range; copy what the game bound, zero the rest */
            uint64_t range = ((uint64_t)sb->cb[i].size + 15) & ~15ull;
            if (range < 16) range = 16;
            if (range > 0x10000) range = 0x10000;
            g_prof_cb += range;
            uint64_t n = range, avail = 0, cpu = u->va ? gpu_translate_span(u->va, &avail) : 0;
            if (u->size && n > u->size) n = u->size;
            if (n > avail) n = avail;
            if (!cpu) n = 0;
            uint64_t bind = range;
            if (g_cb_robust) { bind = (n + g_cb_robust_align - 1) & ~(g_cb_robust_align - 1); if (!bind) bind = g_cb_robust_align; if (bind > range) bind = range; }
            uint64_t off = cb_upload(cpu, n, bind);
            ub_info[s][i] = (VkDescriptorBufferInfo){g_sbuf, off, bind};
        }
    }
    g_prof_sec[5] += prof_now() - tcb0;   /* constant buffer part of "buffers" */
    /* storage buffers: descriptor {u64 address, u32 size} at c0[off] of the stage */
    VkDescriptorBufferInfo sb_info[2][16];
    for (int s = 0; s < 2; s++) {
        ShaderBin *sb = stages[s];
        for (int i = 0; i < sb->nsb; i++) {
            const GpuUbo *c0 = &d->ubo[ubo_stage[s]][0];
            uint64_t addr = 0; uint32_t size = 0;
            uint64_t a = c0->va ? gpu_translate(c0->va + sb->sb[i].c0off) : 0;
            if (a) { memcpy(&addr, g_mem + a, 8); memcpy(&size, g_mem + a + 8, 4); }
            uint64_t n = size ? size : 16;
            if (n > (64u << 20)) n = 64u << 20;
            n = (n + 15) & ~15ull;
            uint64_t off = upload_guest(addr, n, 256); g_prof_sb += n;
            sb_info[s][i] = (VkDescriptorBufferInfo){g_sbuf, off, n};
        }
    }
    int64_t ts5 = prof_now(); g_prof_sec[4] += ts5 - ts4;
    /* index data */
    int indexed = d->indexed;
    uint32_t count = indexed ? reg[M3D_IndexBufferCount] : reg[M3D_VertexBufferDrawState + 1];
    uint32_t first = indexed ? reg[M3D_IndexBufferState + 5] : reg[M3D_VertexBufferDrawState];
    if (!count) { LeaveCriticalSection(&g_vk_cs); return; }
    uint64_t ioff = 0; VkIndexType itype = VK_INDEX_TYPE_UINT32; int use_index = 0; uint32_t icount = count;
    if (indexed) {
        uint32_t t = reg[M3D_IndexBufferState + 4];
        uint32_t isz = t == 0 ? 1 : t == 1 ? 2 : 4;
        uint64_t va = (((uint64_t)(reg[M3D_IndexBufferState] & 0xFF) << 32) | reg[M3D_IndexBufferState + 1]) + (uint64_t)first * isz;
        uint64_t avail, cpu = gpu_translate_span(va, &avail);
        uint32_t n_out = prim == 7 ? count / 4 * 6 : count;
        ioff = stream_alloc((uint64_t)n_out * 4, 16);
        uint32_t *o = (uint32_t *)(g_smap + ioff);
        for (uint32_t i = 0; i < count; i++) {
            uint32_t v = 0;
            if (cpu && (uint64_t)(i + 1) * isz <= avail) { const uint8_t *p = g_mem + cpu + (uint64_t)i * isz; v = isz == 1 ? p[0] : isz == 2 ? *(const uint16_t *)p : *(const uint32_t *)p; }
            if (prim == 7) {
                uint32_t q = i / 4, c = i % 4;
                static const int map[4][2] = {{0, 3}, {1, -1}, {2, 4}, {5, -1}};   /* quad v0..v3 -> tri (0,1,2) (0,2,3) */
                o[q * 6 + map[c][0]] = v;
                if (map[c][1] >= 0) o[q * 6 + map[c][1]] = v;
            } else o[i] = v;
        }
        use_index = 1; icount = n_out;
    } else if (prim == 7) {
        uint32_t nq = count / 4;
        ioff = stream_alloc((uint64_t)nq * 6 * 4, 16);
        uint32_t *o = (uint32_t *)(g_smap + ioff);
        for (uint32_t q = 0; q < nq; q++) {
            uint32_t b = first + q * 4;
            o[q * 6 + 0] = b; o[q * 6 + 1] = b + 1; o[q * 6 + 2] = b + 2; o[q * 6 + 3] = b; o[q * 6 + 4] = b + 2; o[q * 6 + 5] = b + 3;
        }
        use_index = 1; icount = nq * 6; first = 0;
    }

    /* ---- record */
    begin_rendering(&rt);
    if (vk_nodedup()) g_dsh.valid = 0;
    int dv = g_dsh.valid; g_dsh.valid = 1;
#define DSET(field, val, call) do { if (!dv || g_dsh.field != (val)) { g_dsh.field = (val); call; } } while (0)
    DSET(pipe, pipe, vkCmdBindPipeline(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe));
    DSET(cull, (int)ds.cull_mode, vkCmdSetCullMode(g_cmd, ds.cull_mode));
    DSET(front, (int)ds.front_ccw, vkCmdSetFrontFace(g_cmd, ds.front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE));
    DSET(dt, (int)ds.depth_test, vkCmdSetDepthTestEnable(g_cmd, ds.depth_test));
    DSET(dw, (int)ds.depth_write, vkCmdSetDepthWriteEnable(g_cmd, ds.depth_write));
    {   int op = ds.depth_test ? (int)ds.depth_op : (int)VK_COMPARE_OP_ALWAYS; DSET(dop, op, vkCmdSetDepthCompareOp(g_cmd, (VkCompareOp)op)); }
    DSET(st, (int)ds.st_en, vkCmdSetStencilTestEnable(g_cmd, ds.st_en));
    if (ds.st_en) {
        uint32_t f4[4] = {ds.st_front[0], ds.st_front[2], ds.st_front[1], ds.st_front[3]}, b4[4] = {ds.st_back[0], ds.st_back[2], ds.st_back[1], ds.st_back[3]};
        if (!dv || memcmp(g_dsh.sop[0], f4, 16)) { memcpy(g_dsh.sop[0], f4, 16); vkCmdSetStencilOp(g_cmd, VK_STENCIL_FACE_FRONT_BIT, f4[0], f4[1], f4[2], f4[3]); }
        if (!dv || memcmp(g_dsh.sop[1], b4, 16)) { memcpy(g_dsh.sop[1], b4, 16); vkCmdSetStencilOp(g_cmd, VK_STENCIL_FACE_BACK_BIT, b4[0], b4[1], b4[2], b4[3]); }
    }
    /* viewport 0 */
    const float *vt = (const float *)&reg[M3D_ViewportTransform];
    VkViewport vp;
    float sx = vt[0], sy = vt[1], sz = vt[2], tx = vt[3], ty = vt[4], tz = vt[5];
    vp.x = tx - sx; vp.width = 2 * sx; vp.y = ty - sy; vp.height = 2 * sy;
    if (vp.width < 0) { vp.x += vp.width; vp.width = -vp.width; }
    if (vp.width == 0 || vp.height == 0) { vp.x = 0; vp.y = 0; vp.width = (float)rt.w; vp.height = (float)rt.h; }
    if (k.neg_one_to_one) { vp.minDepth = tz - sz; vp.maxDepth = tz + sz; }
    else { vp.minDepth = tz; vp.maxDepth = tz + sz; }
    if (vp.minDepth < 0) vp.minDepth = 0;
    if (vp.minDepth > 1) vp.minDepth = 1;
    if (vp.maxDepth < 0) vp.maxDepth = 0;
    if (vp.maxDepth > 1) vp.maxDepth = 1;
    if (!dv || memcmp(&g_dsh.vp, &vp, sizeof vp)) { g_dsh.vp = vp; vkCmdSetViewport(g_cmd, 0, 1, &vp); }
    VkRect2D sc = {{0, 0}, {rt.w, rt.h}};
    const uint32_t *ss = &reg[M3D_ScissorState];
    if (ss[0]) {
        int32_t x1 = ss[1] & 0xFFFF, x2 = ss[1] >> 16, y1 = ss[2] & 0xFFFF, y2 = ss[2] >> 16;
        if (x2 > (int32_t)rt.w) x2 = rt.w;
        if (y2 > (int32_t)rt.h) y2 = rt.h;
        sc.offset.x = x1; sc.offset.y = y1;
        sc.extent.width = x2 > x1 ? x2 - x1 : 0; sc.extent.height = y2 > y1 ? y2 - y1 : 0;
    }
    if (!dv || memcmp(&g_dsh.sc, &sc, sizeof sc)) { g_dsh.sc = sc; vkCmdSetScissor(g_cmd, 0, 1, &sc); }
    if (!dv || memcmp(g_dsh.bc, &reg[M3D_BlendConstant], 16)) { memcpy(g_dsh.bc, &reg[M3D_BlendConstant], 16); vkCmdSetBlendConstants(g_cmd, g_dsh.bc); }
    {
        const uint32_t *f = &reg[M3D_StencilTestState], *bm = &reg[M3D_StencilBackMasks];
        int two = reg[M3D_StencilBackTestState] != 0;
        { uint32_t v_ = f[5] & 0xFF; if (!dv || g_dsh.sref[0] != v_) { g_dsh.sref[0] = v_; vkCmdSetStencilReference(g_cmd, VK_STENCIL_FACE_FRONT_BIT, v_); } }
        { uint32_t v_ = f[6] & 0xFF; if (!dv || g_dsh.scmp[0] != v_) { g_dsh.scmp[0] = v_; vkCmdSetStencilCompareMask(g_cmd, VK_STENCIL_FACE_FRONT_BIT, v_); } }
        { uint32_t v_ = f[7] & 0xFF; if (!dv || g_dsh.swm[0] != v_) { g_dsh.swm[0] = v_; vkCmdSetStencilWriteMask(g_cmd, VK_STENCIL_FACE_FRONT_BIT, v_); } }
        { uint32_t v_ = (two ? bm[0] : f[5]) & 0xFF; if (!dv || g_dsh.sref[1] != v_) { g_dsh.sref[1] = v_; vkCmdSetStencilReference(g_cmd, VK_STENCIL_FACE_BACK_BIT, v_); } }
        { uint32_t v_ = (two ? bm[2] : f[6]) & 0xFF; if (!dv || g_dsh.scmp[1] != v_) { g_dsh.scmp[1] = v_; vkCmdSetStencilCompareMask(g_cmd, VK_STENCIL_FACE_BACK_BIT, v_); } }
        { uint32_t v_ = (two ? bm[1] : f[7]) & 0xFF; if (!dv || g_dsh.swm[1] != v_) { g_dsh.swm[1] = v_; vkCmdSetStencilWriteMask(g_cmd, VK_STENCIL_FACE_BACK_BIT, v_); } }
    }
    for (uint32_t b = firstb; b <= lastb && firstb <= lastb; b++) {
        int used = 0; for (uint32_t i = 0; i < k.nbind; i++) if (k.bind[i].binding == b) used = 1;
        if (used && (!dv || g_dsh.vb[b] != vbufs[b] || g_dsh.vo[b] != voffs[b])) { g_dsh.vb[b] = vbufs[b]; g_dsh.vo[b] = voffs[b]; vkCmdBindVertexBuffers(g_cmd, b, 1, &vbufs[b], &voffs[b]); }
    }
#undef DSET
    int64_t ts6 = prof_now(); g_prof_sec[6] += ts6 - ts5;   /* dynamic state + vertex buffers */
    /* descriptors */
    for (int s = 0; s < 2; s++) {
        ShaderBin *sb = stages[s];
        VkWriteDescriptorSet w[64]; int nw = 0;
        for (int i = 0; i < sb->ncb; i++) {
            w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w[nw].dstBinding = sb->cb[i].slot; w[nw].descriptorCount = 1; w[nw].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w[nw].pBufferInfo = &ub_info[s][i]; nw++;
        }
        for (int i = 0; i < sb->ntex; i++) {
            w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w[nw].dstBinding = sb->tex[i].binding; w[nw].descriptorCount = 1; w[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[nw].pImageInfo = &img_info[s][i]; nw++;
        }
        for (int i = 0; i < sb->nsb; i++) {
            w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w[nw].dstBinding = sb->sb[i].binding; w[nw].descriptorCount = 1; w[nw].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w[nw].pBufferInfo = &sb_info[s][i]; nw++;
        }
        if (nw && s == 0) vkCmdPushDescriptorSetKHR(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, prog->layout, 0, nw, w);
        else if (nw) {   /* fragment stage: ordinary descriptor set 1 */
            VkDescriptorSet set = dset_alloc(sb->dsl);
            if (set) {
                for (int i = 0; i < nw; i++) w[i].dstSet = set;
                vkUpdateDescriptorSets(g_dev, (uint32_t)nw, w, 0, NULL);
                vkCmdBindDescriptorSets(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, prog->layout, 1, 1, &set, 0, NULL);
            }
        }
    }
    uint32_t first_instance = reg[M3D_FirstInstance] + d->instance;
    int64_t ts7 = prof_now(); g_prof_sec[7] += ts7 - ts6;   /* descriptors */
    {   /* debug: describe the first draws */
        static int ndbg; static int limit = -1; static uint32_t only_fmt;
        if (limit < 0) {
            const char *e = getenv("SSBU_VK_DEBUG"); limit = e ? atoi(e) : 0;
            e = getenv("SSBU_VK_DEBUG_FMT"); only_fmt = e ? (uint32_t)strtoul(e, NULL, 0) : 0;   /* only draws into this RT format */
        }
        int req = g_dbg_req > 0 && InterlockedDecrement(&g_dbg_req) >= 0;
        if (req || (ndbg < limit && (!only_fmt || (cs[0] && cs[0]->mfmt == only_fmt)))) {
            ndbg++;
            klog("vk: draw#%d vs %016llx fs %016llx prim %u %s count %u first %u inst %u | rt %u x [%ux%u] fmt0 %d depth %s | vp (%.1f %.1f %.1f %.1f) sc (%d %d %u %u) | blend %u wmask %x | ntex %d | stencil %u f %u/%u/%u/%u b %u/%u/%u/%u ref %u fm %x wm %x",
                 ndbg, (unsigned long long)vs->hash, (unsigned long long)fs->hash, prim, indexed ? "indexed" : "arrays", count, first, first_instance,
                 rt.ncolor, rt.w, rt.h, rt.ncolor ? rt.cfmt[0] : 0, rt.depth ? "yes" : "no", vp.x, vp.y, vp.width, vp.height,
                 sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height, k.blend_en[0], k.wmask[0], fs->ntex,
                 ds.st_en, ds.st_front[0], ds.st_front[1], ds.st_front[2], ds.st_front[3], ds.st_back[0], ds.st_back[1], ds.st_back[2], ds.st_back[3],
                 reg[M3D_StencilTestState + 5] & 0xFF, reg[M3D_StencilTestState + 6] & 0xFF, reg[M3D_StencilTestState + 7] & 0xFF);
            for (uint32_t i = 0; i < rt.ncolor; i++) if (cs[i]) klog("vk:    rt%u -> surface %#llx", i, (unsigned long long)cs[i]->addr);
            if (zs) klog("vk:    depth -> surface %#llx (%ux%u zfmt %#x) test %u write %u op %u", (unsigned long long)zs->addr, zs->w, zs->h, zs->mfmt, reg[M3D_DepthTestEnable], reg[M3D_DepthWriteEnable], reg[M3D_DepthTestFunc]);
            {   /* vertex shader constant buffers 3/4 (instance / model matrices): first 12 floats + content hash */
                for (int cbi = 3; cbi <= 4; cbi++) {
                    const GpuUbo *u = &d->ubo[0][cbi];
                    uint64_t a = u->va ? gpu_translate(u->va) : 0;
                    if (!a) continue;
                    const float *f = (const float *)(g_mem + a);
                    uint32_t h = 2166136261u; for (uint32_t j = 0; j < (u->size ? u->size : 64) && j < 0x10000; j++) h = (h ^ g_mem[a + j]) * 16777619u;
                    klog("vk:    cb%d va %#llx size %#x hash %08x: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f", cbi, (unsigned long long)u->va, u->size, h,
                         f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]);
                }
            }
            for (uint32_t i = 0; i < k.nattr; i++) {
                uint32_t a = reg[M3D_VertexAttribState + k.attr[i].loc], b = k.attr[i].binding;
                const uint32_t *vb = b < 16 ? &reg[M3D_VertexBufferState + b * 4] : NULL;
                uint64_t va = vb ? ((uint64_t)(vb[1] & 0xFF) << 32) | vb[2] : 0;
                uint64_t end = b < 16 ? ((uint64_t)(reg[M3D_VertexBufferEndAddress + b * 2] & 0xFF) << 32) | reg[M3D_VertexBufferEndAddress + b * 2 + 1] : 0;
                uint32_t vh = 2166136261u; { uint64_t vc = va ? gpu_translate(va) : 0, sz = end >= va ? end - va + 1 : 0; if (sz > 0x40000) sz = 0x40000;
                    if (vc) for (uint64_t j = 0; j < sz; j++) vh = (vh ^ g_mem[vc + j]) * 16777619u; }
                klog("vk:    attr %u: data hash %08x", k.attr[i].loc, vh);
                klog("vk:    attr %u: raw %#x binding %u offset %u fmt %d | buffer va %#llx cpu %#llx size %#llx stride %u enable %u",
                     k.attr[i].loc, a, b, k.attr[i].offset, (int)k.attr[i].fmt, (unsigned long long)va, (unsigned long long)(va ? gpu_translate(va) : 0),
                     (unsigned long long)(end >= va ? end - va + 1 : 0), vb ? vb[0] & 0xFFF : 0, vb ? (vb[0] >> 12) & 1 : 0);
            }
            for (int i = 0; i < fs->ntex; i++) {
                Surface *ts = NULL;
                const uint32_t *tc = dbg_tic[1][i];
                ts = surface_find(gpu_translate(tc[1] | ((uint64_t)(tc[2] & 0xFFFF) << 32)));   /* by address: views are swizzled copies */
                klog("vk:    tex binding %d handle %d view %p%s %s%llx | tic fmt %#x swz %#x va %#llx type %u %ux%u levels %u cpu %#llx", fs->tex[i].binding, fs->tex[i].handle, (void *)img_info[1][i].imageView,
                     (img_info[1][i].imageView == g_dummy_view[0] || img_info[1][i].imageView == g_dummy_view[1] || img_info[1][i].imageView == g_dummy_view[2] || img_info[1][i].imageView == g_dummy_view[3]) ? " (DUMMY)" : "", ts ? "= surface " : "", ts ? (unsigned long long)ts->addr : 0ULL,
                     tc[0] & 0x7FFFF, (tc[0] >> 19) & 0xFFF, (unsigned long long)(tc[1] | ((uint64_t)(tc[2] & 0xFFFF) << 32)), (tc[2] >> 21) & 7,
                     (tc[4] & 0xFFFF) + 1, (tc[5] & 0xFFFF) + 1, ((tc[7] >> 4) & 0xF) + 1,
                     (unsigned long long)gpu_translate_span(tc[1] | ((uint64_t)(tc[2] & 0xFFFF) << 32), &(uint64_t){0}));
            }
            for (uint32_t i = 0; i < k.nattr; i++) klog("vk:    attr loc %u binding %u off %u fmt %u stride %u", k.attr[i].loc, k.attr[i].binding, k.attr[i].offset, k.attr[i].fmt,
                 k.attr[i].binding < 16 ? (reg[M3D_VertexBufferState + k.attr[i].binding * 4] & 0xFFF) : 0);
            for (int i = 0; i < vs->ncb; i++) klog("vk:    vs cb%d va %#llx size %u", vs->cb[i].slot, (unsigned long long)d->ubo[0][vs->cb[i].slot].va, d->ubo[0][vs->cb[i].slot].size);
            for (int i = 0; i < fs->ncb; i++) klog("vk:    fs cb%d va %#llx size %u", fs->cb[i].slot, (unsigned long long)d->ubo[4][fs->cb[i].slot].va, d->ubo[4][fs->cb[i].slot].size);
        }
    }
    if (use_index) {
        /* the index data always sits in the stream buffer as 32-bit values: bind it once at 0 and select by firstIndex */
        uint32_t first_index = 0;
        if (!vk_nodedup() && itype == VK_INDEX_TYPE_UINT32 && !(ioff & 3) && ioff / 4 <= 0xFFFFFFFFull) {
            if (g_dsh.ib != g_sbuf) { vkCmdBindIndexBuffer(g_cmd, g_sbuf, 0, itype); g_dsh.ib = g_sbuf; }
            first_index = (uint32_t)(ioff / 4);
        } else { vkCmdBindIndexBuffer(g_cmd, g_sbuf, ioff, itype); g_dsh.ib = VK_NULL_HANDLE; }
        int32_t base_vertex = indexed ? (int32_t)reg[M3D_FirstVertex] : 0;
        vkCmdDrawIndexed(g_cmd, icount, 1, first_index, base_vertex, first_instance);
    } else {
        vkCmdDraw(g_cmd, count, 1, first, first_instance);
    }
    InterlockedIncrement64(&g_vk_draws);
    g_prof_sec[8] += prof_now() - ts7;   /* index buffer + draw call */
    LeaveCriticalSection(&g_vk_cs);
}

/* ---------------------------------------------------------------- present: read back the surface at cpu_addr */
/* SSBU_VK_DUMP_SURF=<frame>: at that present, write every colour surface to work/build/surf/<addr>_<w>x<h>_<vkfmt>.raw */
static uint32_t vk_format_size(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_D32_SFLOAT: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;
    }
}
static void dump_surfaces(void) {
    char dir[MAX_PATH + 16]; snprintf(dir, sizeof dir, "%s\\..\\build\\surf", g_shader_dir);   /* next to the exe */
    CreateDirectoryA(dir, NULL);
    for (int i = 0; i < g_nsurf; i++) {
        Surface *s = &g_surf[i];
        uint32_t bpp = vk_format_size(s->fmt);
        if ((s->depth && s->fmt != VK_FORMAT_D32_SFLOAT) || !s->im.img || !bpp) { klog("vk: dump: surface %#llx skipped (vk format %d)", (unsigned long long)s->addr, s->fmt); continue; }
        uint64_t size = (uint64_t)s->w * s->h * bpp;
        end_rendering(); cmd_begin();
        uint64_t off = stream_alloc(size, 16);
        VkBufferImageCopy bc = {0};
        bc.bufferOffset = off; bc.imageSubresource.aspectMask = s->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT; bc.imageSubresource.layerCount = 1;
        bc.imageExtent.width = s->w; bc.imageExtent.height = s->h; bc.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(g_cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, g_sbuf, 1, &bc);
        global_barrier();
        uint8_t *mapped = g_smap;
        vk_submit_wait();
        char path[MAX_PATH + 64];
        snprintf(path, sizeof path, "%s\\%llx_%ux%u_%d.raw", dir, (unsigned long long)s->addr, s->w, s->h, s->fmt);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(mapped + off, 1, size, f); fclose(f); }
        uint64_t nz = 0;
        for (uint64_t k = 0; k < size; k++) nz += mapped[off + k] != 0;
        klog("vk: dump: surface %#llx %ux%u vk format %d: %.1f%% non-zero bytes", (unsigned long long)s->addr, s->w, s->h, s->fmt,
             100.0 * nz / size);
    }
}

/* ---- "mode cinema" (SSBU_CINEMA=1, ctl CINEMA 0|1): warm film-like grade of the final image, applied to the BGRA output.
   S-shaped contrast curve (table), then a warm tint that depends on the hue: warm pixels (red > blue: skin, ground,
   fire) get warmer in the mid tones, blue pixels (sky, water) get slightly deeper, so the sky does not turn yellow;
   then a little more saturation and a soft vignette (separable: column factor * row factor). Tuned offline on a real
   frame (2026-12-06): contrast 0.55, warm 0.12, cool 0.04, saturation x1.15. Rows are split over a thread pool. */
static int g_cinema = -1;
static uint8_t g_cin_lut[256];
static uint16_t *g_cin_vx, *g_cin_vy; static int g_cin_w, g_cin_h;
static void cinema_init(int w, int h) {
    if (!g_cin_lut[255]) {
        for (int i = 0; i < 256; i++) {
            double x = i / 255.0, sc = x * x * (3.0 - 2.0 * x), y = x + (sc - x) * 0.55;
            g_cin_lut[i] = (uint8_t)(y * 255.0 + 0.5);
        }
    }
    if (g_cin_w != w || g_cin_h != h) {
        free(g_cin_vx); free(g_cin_vy);
        g_cin_vx = malloc(sizeof(uint16_t) * w); g_cin_vy = malloc(sizeof(uint16_t) * h);
        for (int x = 0; x < w; x++) { double d = (x - (w - 1) * 0.5) / (w * 0.5); g_cin_vx[x] = (uint16_t)(256.0 * (1.0 - 0.16 * d * d * d * d - 0.06 * d * d)); }
        for (int y = 0; y < h; y++) { double d = (y - (h - 1) * 0.5) / (h * 0.5); g_cin_vy[y] = (uint16_t)(256.0 * (1.0 - 0.16 * d * d * d * d - 0.06 * d * d)); }
        g_cin_w = w; g_cin_h = h;
    }
}
static uint32_t *g_cin_buf; static int g_cin_bw, g_cin_bh; static volatile LONG g_cin_next;
static void cinema_rows(int y0, int y1) {
    int w = g_cin_bw;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = g_cin_buf + (int64_t)y * w; uint32_t fy = g_cin_vy[y];
        for (int x = 0; x < w; x++) {
            uint32_t c = row[x];
            int b = g_cin_lut[c & 0xFF], g = g_cin_lut[(c >> 8) & 0xFF], r = g_cin_lut[(c >> 16) & 0xFF];
            int l = (77 * r + 151 * g + 28 * b) >> 8, m = (l * (255 - l)) >> 6;          /* m: mid-tone weight 0..254 */
            int d = (r - b) * 3, e = -d; d = d < 0 ? 0 : d > 255 ? 255 : d; e = e < 0 ? 0 : e > 255 ? 255 : e;
            int t = (m * d) >> 8, u = (m * e) >> 8;                                      /* warm / blue amount */
            r += ((t * 31) >> 8) - ((u * 10) >> 8);
            g += ((t * 9) >> 8) + ((u * 2) >> 8);
            b += ((u * 7) >> 8) - ((t * 31) >> 8);
            r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
            l = (77 * r + 151 * g + 28 * b) >> 8;                                        /* saturation x1.15 */
            r = l + (((r - l) * 294) >> 8); g = l + (((g - l) * 294) >> 8); b = l + (((b - l) * 294) >> 8);
            uint32_t f = (g_cin_vx[x] * fy) >> 8;
            r = (r * (int)f) >> 8; g = (g * (int)f) >> 8; b = (b * (int)f) >> 8;
            r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
            row[x] = 0xFF000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        }
    }
}
#define CIN_CHUNK 32
static void cinema_take(void) {   /* takes 32-row chunks until none is left */
    for (;;) {
        int y0 = (int)InterlockedIncrement(&g_cin_next) - 1;
        y0 *= CIN_CHUNK; if (y0 >= g_cin_bh) return;
        cinema_rows(y0, y0 + CIN_CHUNK < g_cin_bh ? y0 + CIN_CHUNK : g_cin_bh);
    }
}
static VOID CALLBACK cinema_work(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WORK work) { (void)inst; (void)ctx; (void)work; cinema_take(); }
static void cinema_apply(uint32_t *bgra, int w, int h) {
    static PTP_WORK work; static int nwork = -1;
    cinema_init(w, h);
    if (nwork < 0) {
        SYSTEM_INFO si; GetSystemInfo(&si);
        nwork = (int)si.dwNumberOfProcessors / 2; if (nwork > 8) nwork = 8; if (nwork < 0) nwork = 0;
        work = nwork ? CreateThreadpoolWork(cinema_work, NULL, NULL) : NULL; if (!work) nwork = 0;
        klog("vk: cinema mode: %d helper threads", nwork);
    }
    g_cin_buf = bgra; g_cin_bw = w; g_cin_bh = h; g_cin_next = 0;
    for (int k = 0; k < nwork; k++) SubmitThreadpoolWork(work);
    cinema_take();                               /* this thread works too */
    if (nwork) WaitForThreadpoolWorkCallbacks(work, FALSE);
}
void vk_set_cinema(int on) { g_cinema = on; }

int vk_present(uint64_t cpu_addr, uint32_t *bgra, int w, int h) {
    if (g_vk_ok != 1) return 0;
    EnterCriticalSection(&g_vk_cs);
    g_frame++;
    {
        static long dump_at = -2;
        if (dump_at == -2) { const char *e = getenv("SSBU_VK_DUMP_SURF"); dump_at = e ? atol(e) : -1; }
        if ((long)g_frame == dump_at || (g_surf_req && InterlockedExchange(&g_surf_req, 0))) dump_surfaces();
    }
    Surface *s = surface_find(cpu_addr);
    static uint64_t miss_logged;
    if (!s || s->depth || (int)s->w < w || (int)s->h < h) {
        if (miss_logged++ < 8)
            klog("vk: present %#llx (%dx%d): %s", (unsigned long long)cpu_addr, w, h, !s ? "no surface at that address" :
                 s->depth ? "depth surface" : "surface smaller than the window");
        vk_submit_wait(); LeaveCriticalSection(&g_vk_cs); return 0;
    }
    s->presents++;
    int64_t tp0 = prof_now();
    end_rendering(); cmd_begin();
    uint64_t size = (uint64_t)w * h * 4;
    uint64_t off = stream_alloc(size, 16);
    VkBufferImageCopy bc = {0};
    bc.bufferOffset = off; bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bc.imageSubresource.layerCount = 1;
    bc.imageExtent.width = w; bc.imageExtent.height = h; bc.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(g_cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, g_sbuf, 1, &bc);
    global_barrier();
    /* the copy of this frame is read at the next present, once the GPU has finished it: the GPU renders frame
       N while frame N+1 is recorded (SSBU_VK_SYNC_PRESENT=1: wait for each frame, no latency) */
    static int sync_present = -1;
    if (sync_present < 0) { const char *e = getenv("SSBU_VK_SYNC_PRESENT"); sync_present = e && *e == '1'; }
    static uint64_t prev_off; static int prev_w, prev_h, have_prev; static VkFormat prev_fmt;
    uint64_t show_off = off; int show_w = w, show_h = h; VkFormat show_fmt = s->fmt;
    if (sync_present) vk_submit_wait();
    else {
        vk_submit_flip();         /* waits for the slot holding the previous frame's copy */
        if (!have_prev) { prev_off = off; prev_w = w; prev_h = h; prev_fmt = s->fmt; have_prev = 1;
                          g_prof_present += prof_now() - tp0; LeaveCriticalSection(&g_vk_cs); return 1; }
        show_off = prev_off; show_w = prev_w; show_h = prev_h; show_fmt = prev_fmt;
        prev_off = off; prev_w = w; prev_h = h; prev_fmt = s->fmt;
        if (show_w != w || show_h != h) { g_prof_present += prof_now() - tp0; LeaveCriticalSection(&g_vk_cs); return 1; }
    }
    const uint32_t *p = (const uint32_t *)(g_smap + show_off);
    int bgr = show_fmt == VK_FORMAT_B8G8R8A8_UNORM || show_fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (show_fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
        for (int64_t i = 0; i < (int64_t)w * h; i++) { uint32_t c = p[i];
            bgra[i] = 0xFF000000u | ((c >> 2) & 0xFF) << 16 | ((c >> 12) & 0xFF) << 8 | ((c >> 22) & 0xFF); }
    } else if (bgr) {
        for (int64_t i = 0; i < (int64_t)w * h; i++) bgra[i] = p[i] | 0xFF000000u;
    } else {
        for (int64_t i = 0; i < (int64_t)w * h; i++) { uint32_t c = p[i]; bgra[i] = (c & 0xFF00FF00u) | ((c & 0xFF) << 16) | ((c >> 16) & 0xFF) | 0xFF000000u; }
    }
    if (g_cinema < 0) { const char *e = getenv("SSBU_CINEMA"); g_cinema = e && *e == '1'; }
    if (g_cinema) cinema_apply(bgra, w, h);
    g_prof_present += prof_now() - tp0;
    {
        static int64_t last, freq; static uint64_t nf;
        if (!freq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); freq = f.QuadPart; last = prof_now(); }
        if (++nf == 300) {
            int64_t now = prof_now(); double k = 1000.0 / freq / nf;
            klog("vk: profile per frame (last %llu): total %.1f ms | draw recording %.1f ms (%lld draws) | GPU waits %.1f ms (incl. present) | present readback %.1f ms | per frame MB: vertex %.1f const %.1f (%.1f reused) storage %.1f texture %.1f | draw ms: lock %.1f, shaders+rt %.1f, textures %.1f, pipeline %.1f, buffers %.1f",
                 (unsigned long long)nf, (now - last) * k, g_prof_draw * k, (long long)(g_prof_ndraw / nf), g_prof_wait * k, g_prof_present * k,
                 g_prof_vb / 1048576.0 / nf, g_prof_cb / 1048576.0 / nf, g_prof_cb_reuse / 1048576.0 / nf, g_prof_sb / 1048576.0 / nf, g_prof_tex / 1048576.0 / nf,
                 g_prof_sec[0] * k, g_prof_sec[1] * k, g_prof_sec[2] * k, g_prof_sec[3] * k, g_prof_sec[4] * k);
            klog("vk: profile draw tail per frame: dynamic state + vertex buffers %.1f ms, descriptors %.1f ms, index + draw %.1f ms",
                 g_prof_sec[6] * k, g_prof_sec[7] * k, g_prof_sec[8] * k);
            klog("vk: profile const buffers per frame: %.1f ms | MB copied %.1f, zero-filled %.1f, compared %.1f, reused unchecked %.1f | verify ok %lld, MISMATCH %lld",
                 g_prof_sec[5] * k, g_prof_cb_copy / 1048576.0 / nf, g_prof_cb_zero / 1048576.0 / nf, g_prof_cb_cmp / 1048576.0 / nf,
                 g_prof_cb_fast / 1048576.0 / nf, (long long)g_cb_verify_ok, (long long)g_cb_verify_bad);
            g_prof_cb_copy = g_prof_cb_zero = g_prof_cb_cmp = g_prof_cb_fast = 0;
            klog("vk: profile textures per frame: surface lookup %.2f, texture lookup %.2f, content check %.2f, views %.2f, samplers %.2f ms (%d textures cached, %d surfaces, %d views, %d samplers) | checks skipped %lld, verify ok %lld, MISMATCH %lld",
                 g_tp[0] * k, g_tp[1] * k, g_tp[2] * k, g_tp[3] * k, g_tp[4] * k, g_ntex, g_nsurf, g_nswz, g_nsamplers,
                 (long long)(g_tex_check_skipped / (int64_t)nf), (long long)g_tex_verify_ok, (long long)g_tex_verify_bad);
            klog("vk: profile texture checks per frame: pitch-linear %lld (%.2f ms), block-linear: new submit %lld, logged write %lld, new texture %lld (%.2f ms) | submits per frame %.1f",
                 (long long)(g_tck[0] / (int64_t)nf), g_tck_t[0] * k, (long long)(g_tck[1] / (int64_t)nf), (long long)(g_tck[2] / (int64_t)nf),
                 (long long)(g_tck[3] / (int64_t)nf), g_tck_t[1] * k, (double)(g_wsubmit - g_tck_sub0) / nf);
            for (int k = 0; k < g_npstat; k++)
                klog("vk: profile pitch texture %#llx size %#llx %ux%u fmt %#x: checked %lld, changed %lld (of %d frames)",
                     (unsigned long long)g_pstat[k].cpu, (unsigned long long)g_pstat[k].size, g_pstat[k].w, g_pstat[k].h, g_pstat[k].fmt,
                     (long long)g_pstat[k].checks, (long long)g_pstat[k].changes, (int)nf);
            g_npstat = 0;
            klog("vk: profile pitch textures tracked: skipped %lld per frame, write faults %lld (total) | verify ok %lld, MISMATCH %lld",
                 (long long)(g_tex_track_skipped / (int64_t)nf), ktrack_faults(), (long long)g_tex_track_ok, (long long)g_tex_track_bad);
            g_tex_track_skipped = 0;
            klog("vk: profile vertex buffers per frame: MB reused %.1f | verify ok %lld, MISMATCH %lld", g_prof_vb_reuse / 1048576.0 / nf, (long long)g_vb_verify_ok, (long long)g_vb_verify_bad);
            g_prof_vb_reuse = 0;
            klog("vk: profile draw prep per frame: shader lookup %.2f, program lookup %.2f, render targets %.2f ms", g_ps[0] * k, g_ps[1] * k, g_ps[2] * k);
            memset(g_ps, 0, sizeof g_ps);
            memset(g_tck, 0, sizeof g_tck); memset(g_tck_t, 0, sizeof g_tck_t); g_tck_sub0 = g_wsubmit;
            g_tex_check_skipped = 0;
            memset(g_tp, 0, sizeof g_tp);
            {   /* GPU thread (gpu.c): where its time goes */
                extern volatile LONG64 g_gt_idle, g_gt_run, g_gt_present, g_gt_shcap, g_pace_wait, g_fb_lock_wait;
                double rec = g_prof_draw * k, run = g_gt_run * k;
                klog("vk: profile GPU thread per frame: idle %.1f ms | command processing %.1f ms (of which draw recording %.1f, shader identification %.1f, other %.1f) | presents %.1f ms (of which vk_present %.1f, 60 Hz pacing wait %.1f, window lock wait %.1f)",
                     g_gt_idle * k, run, rec, g_gt_shcap * k, run - rec - g_gt_shcap * k, g_gt_present * k, g_prof_present * k, g_pace_wait * k, g_fb_lock_wait * k);
                g_gt_idle = g_gt_run = g_gt_present = g_gt_shcap = g_pace_wait = g_fb_lock_wait = 0;
            }
            memset((void *)g_prof_sec, 0, sizeof g_prof_sec);
            last = now; nf = 0; g_prof_draw = g_prof_wait = g_prof_present = g_prof_ndraw = 0;
            g_prof_vb = g_prof_cb = g_prof_sb = g_prof_tex = g_prof_cb_reuse = 0;
        }
    }
    LeaveCriticalSection(&g_vk_cs);
    return 2;                     /* 2: this present wrote a new image into bgra (1: handled, nothing written) */
}

void vk_dump_stats(void) {
    klog("vk: %lld draws recorded, %lld skipped, %lld clears, %lld submits, %d pipelines, %d surfaces, %d textures (%lld uploads, %lld unsupported)",
         (long long)g_vk_draws, (long long)g_vk_draws_skipped, (long long)g_vk_clears, (long long)g_vk_submits, g_npipes, g_nsurf, g_ntex,
         (long long)g_tex_uploads, (long long)g_tex_bad);
    klog("vk: skipped draws by reason: shader not translated %lld, geometry/tessellation stage %lld, render target %lld, pipeline %lld (of which still compiling %lld)",
         (long long)g_skip_shader, (long long)g_skip_stage, (long long)g_skip_rt, (long long)g_skip_pipe, (long long)g_pipe_pending_skips);
    klog("vk: compute: %lld dispatches executed, %lld NOT executed (not translated %lld, unsupported %lld, local memory %lld, pipeline %lld, other %lld)",
         (long long)g_cs_exec, (long long)g_cs_skipped, (long long)g_cs_skip_trans, (long long)g_cs_skip_unsup, (long long)g_cs_skip_lmem,
         (long long)g_cs_skip_pipe, (long long)g_cs_skip_other);
    klog("vk: compute outputs used: vertex buffers %lld (partial overlap, guest bytes used: %lld), compute inputs %lld (partial %lld), table drops %lld",
         (long long)g_vb_from_cs, (long long)g_vb_partial_cs, (long long)g_sb_from_cs, (long long)g_sb_partial_cs, (long long)g_csout_dropped);
    for (int i = 0; i < g_nsurf; i++) {
        Surface *s = &g_surf[i];
        klog("vk:   surface %#llx %ux%u fmt %#x %s: %llu draws, %llu clears, %llu presents", (unsigned long long)s->addr, s->w, s->h,
             s->mfmt, s->depth ? "depth" : "color", (unsigned long long)s->draws, (unsigned long long)s->clears,
             (unsigned long long)s->presents);
    }
}

/* ---------------------------------------------------------------- compute dispatch
 * The program is translated like the graphics ones (maxwell2glsl, capture .s6 + its QMD for the local memory size) into a
 * GLSL compute shader whose block size is set by specialization constants 0/1/2. Resources (set 0, push descriptors):
 * constant buffers = the QMD's cb slots, storage buffers = descriptors {u64 address, u32 size} at c0[0x310 + 16k].
 * Storage buffers are copies of guest memory in the stream buffer (or of an earlier compute output of this epoch); the
 * written ones are registered as compute outputs (csout) for the draws that read them. Nothing is written back to guest
 * memory. A dispatch that cannot be executed is counted by reason and logged once per shader and reason: never
 * reported as executed. */
typedef struct CPipe { uint64_t h; uint32_t blk[3]; VkPipelineLayout layout; VkPipeline pipe; } CPipe;
#define MAX_CPIPES 1024
static CPipe g_cpipes[MAX_CPIPES]; static int g_ncpipes;
static CPipe *cpipe_get(ShaderBin *s, const uint32_t blk[3]) {
    for (int i = 0; i < g_ncpipes; i++)
        if (g_cpipes[i].h == s->hash && !memcmp(g_cpipes[i].blk, blk, sizeof g_cpipes[i].blk)) return g_cpipes[i].pipe ? &g_cpipes[i] : NULL;
    if (g_ncpipes >= MAX_CPIPES) return NULL;
    CPipe *p = &g_cpipes[g_ncpipes++]; memset(p, 0, sizeof *p); p->h = s->hash; memcpy(p->blk, blk, sizeof p->blk);
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1; pl.pSetLayouts = &s->dsl;
    VKCHECK(vkCreatePipelineLayout(g_dev, &pl, NULL, &p->layout));
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo si = {3, me, sizeof(uint32_t) * 3, blk};
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = s->mod; ci.stage.pName = "main"; ci.stage.pSpecializationInfo = &si;
    ci.layout = p->layout;
    VkResult r = vkCreateComputePipelines(g_dev, pipeline_cache(), 1, &ci, NULL, &p->pipe);
    if (r != VK_SUCCESS) { p->pipe = VK_NULL_HANDLE; klog("vk: compute pipeline %016llx block %ux%ux%u failed (%d)", (unsigned long long)s->hash, blk[0], blk[1], blk[2], r); return NULL; }
    InterlockedIncrement(&g_pcache_new);
    klog("vk: compute pipeline %016llx block %ux%ux%u created", (unsigned long long)s->hash, blk[0], blk[1], blk[2]);
    return p;
}
static void cs_not_executed(const GpuCompute *c, volatile LONG64 *reason, const char *why) {
    InterlockedIncrement64(&g_cs_skipped); InterlockedIncrement64(reason);
    static struct { uint64_t h; const char *why; } seen[256]; static int nseen;
    for (int i = 0; i < nseen; i++) if (seen[i].h == c->shader && seen[i].why == why) return;
    if (nseen < 256) { seen[nseen].h = c->shader; seen[nseen].why = why; nseen++; }
    klog("vk: compute %016llx NOT executed: %s (grid %ux%ux%u block %ux%ux%u lmem %#x shared %#x)", (unsigned long long)c->shader, why,
         c->grid[0], c->grid[1], c->grid[2], c->block[0], c->block[1], c->block[2], c->lmem, c->shared);
}
void vk_dispatch(const GpuCompute *c) {
    if (!vk_ready() || !c->shader) return;
    EnterCriticalSection(&g_vk_cs);
    ShaderBin *s = shader_get(c->shader, 6);
    const char *why = NULL; volatile LONG64 *reason = &g_cs_skip_other;
    if (!s) { why = "shader not translated yet (background translation) or translation failed"; reason = &g_cs_skip_trans; }
    else if (s->unsupported) { why = "translated shader has unsupported instructions"; reason = &g_cs_skip_unsup; }
    else if (c->lmem > s->lmem && c->lmem) { why = "QMD local memory larger than the translated shader's"; reason = &g_cs_skip_lmem; }
    else if (!c->grid[0] || !c->grid[1] || !c->grid[2] || !c->block[0] || !c->block[1] || !c->block[2]) why = "empty grid or block";
    else if (!c->cb[0].va) why = "no constant buffer 0 (storage descriptors)";
    if (why) { cs_not_executed(c, reason, why); LeaveCriticalSection(&g_vk_cs); return; }
    CPipe *cp = cpipe_get(s, c->block);
    if (!cp) { cs_not_executed(c, &g_cs_skip_pipe, "compute pipeline creation failed"); LeaveCriticalSection(&g_vk_cs); return; }
    /* host-side setup first (stream allocations may recycle the stream buffer: then redo it in the fresh epoch),
       GPU commands after */
    VkDescriptorBufferInfo ub[18]; VkDescriptorBufferInfo sbi[16];
    uint64_t sb_va[16], sb_n[16]; VkBufferCopy cps[16]; int ncp = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
    uint32_t epoch0 = g_stream_epoch; ncp = 0;
    /* constant buffers: same upload/reuse as the draws */
    for (int i = 0; i < s->ncb; i++) {
        int slot = s->cb[i].slot;
        const GpuUbo *u = slot < 8 ? &c->cb[slot] : NULL;
        uint64_t range = ((uint64_t)s->cb[i].size + 15) & ~15ull;
        if (range < 16) range = 16;
        if (range > 0x10000) range = 0x10000;
        uint64_t n = range, avail = 0, cpu = (u && u->va) ? gpu_translate_span(u->va, &avail) : 0;
        if (u && u->size && n > u->size) n = u->size;
        if (n > avail) n = avail;
        if (!cpu) n = 0;
        ub[i] = (VkDescriptorBufferInfo){g_sbuf, cb_upload(cpu, n, range), range};
    }
    /* storage buffers */
    for (int i = 0; i < s->nsb; i++) {
        uint64_t addr = 0; uint32_t size = 0;
        uint64_t a = gpu_translate(c->cb[0].va + s->sb[i].c0off);
        if (a) { memcpy(&addr, g_mem + a, 8); memcpy(&size, g_mem + a + 8, 4); }
        uint64_t n = size ? size : 16;
        if (n > (64u << 20)) n = 64u << 20;
        n = (n + 15) & ~15ull;
        uint64_t off, cso = 0; int r = addr ? csout_find(addr, n, &cso) : 0;
        if (r == 1 && !(cso & 255)) { off = cso; InterlockedIncrement64(&g_sb_from_cs); }       /* chained: bind the earlier output */
        else if (r == 1) {                                                                       /* unaligned: GPU copy */
            off = stream_alloc(n, 256);
            cps[ncp++] = (VkBufferCopy){cso, off, n};
            InterlockedIncrement64(&g_sb_from_cs);
        } else {
            if (r < 0) {
                InterlockedIncrement64(&g_sb_partial_cs);
                static volatile LONG w; if (InterlockedIncrement(&w) <= 8)
                    klog("vk: compute %016llx storage %d va %#llx size %#llx only partly overlaps an earlier compute output: guest bytes used",
                         (unsigned long long)c->shader, i, (unsigned long long)addr, (unsigned long long)n);
            }
            off = upload_guest(addr, n, 256);
        }
        sbi[i] = (VkDescriptorBufferInfo){g_sbuf, off, n};
        sb_va[i] = addr; sb_n[i] = n;
    }
    if (g_stream_epoch == epoch0) break;   /* else the stream buffer was recycled meanwhile: offsets and csout are stale */
    }
    cmd_begin();
    end_rendering();                      /* dispatches are recorded outside dynamic rendering */
    if (ncp) { vkCmdCopyBuffer(g_cmd, g_sbuf, g_sbuf, (uint32_t)ncp, cps); global_barrier(); }
    VkWriteDescriptorSet w[34]; int nw = 0;
    for (int i = 0; i < s->ncb; i++) {
        w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[nw].dstBinding = s->cb[i].slot; w[nw].descriptorCount = 1; w[nw].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w[nw].pBufferInfo = &ub[i]; nw++;
    }
    for (int i = 0; i < s->nsb; i++) {
        w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[nw].dstBinding = s->sb[i].binding; w[nw].descriptorCount = 1; w[nw].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[nw].pBufferInfo = &sbi[i]; nw++;
    }
    vkCmdBindPipeline(g_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    if (nw) vkCmdPushDescriptorSetKHR(g_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp->layout, 0, nw, w);
    vkCmdDispatch(g_cmd, c->grid[0], c->grid[1], c->grid[2]);
    global_barrier();                     /* compute writes -> vertex fetch / shader reads / copies recorded after it */
    for (int i = 0; i < s->nsb; i++) if (s->sb[i].written && sb_va[i]) csout_add(sb_va[i], sb_n[i], sbi[i].offset, c->shader);
    LONG64 n = InterlockedIncrement64(&g_cs_exec);
    {   /* first executions of each shader */
        static uint64_t seen[128]; static int nseen; int k;
        for (k = 0; k < nseen; k++) if (seen[k] == c->shader) break;
        if (k == nseen && nseen < 128) {
            seen[nseen++] = c->shader;
            char sb[400]; int m = 0;
            for (int i = 0; i < s->nsb; i++) m += snprintf(sb + m, sizeof sb - m, " sb%d%s=%#llx+%#llx", (s->sb[i].c0off - 0x310) / 16,
                                                           s->sb[i].written ? "(w)" : "", (unsigned long long)sb_va[i], (unsigned long long)sb_n[i]);
            klog("vk: compute %016llx EXECUTED (dispatch #%lld) grid %ux%ux%u block %ux%ux%u lmem %#x:%s", (unsigned long long)c->shader, (long long)n,
                 c->grid[0], c->grid[1], c->grid[2], c->block[0], c->block[1], c->block[2], s->lmem, sb);
        }
    }
    LeaveCriticalSection(&g_vk_cs);
}
