/* gpu.h - interface between the GPU command processor (gpu.c), the Vulkan backend (vk.c) and the display (vi.c). */
#pragma once
#include <stdint.h>

/* GPU virtual address -> guest address (0 if unmapped); _span also returns the contiguous bytes available */
uint64_t gpu_translate(uint64_t va);
uint64_t gpu_translate_span(uint64_t va, uint64_t *avail);
uint64_t gpu_nvmap_addr(uint32_t handle);

/* constant buffer bound to a stage slot (stage 0 vertex, 1 tess ctrl, 2 tess eval, 3 geometry, 4 fragment) */
typedef struct GpuUbo { uint64_t va; uint32_t size; } GpuUbo;

typedef struct GpuDraw {
    const uint32_t *reg;          /* 3D register file */
    const GpuUbo (*ubo)[18];      /* [5][18] */
    uint64_t shader[6];           /* program hash per pipeline slot (0 = not bound) */
    uint32_t topology;            /* Maxwell primitive type (DRAW_BEGIN & 0xffff) */
    uint32_t instance;            /* instance index of this draw (DRAW_BEGIN increment/reset bits) */
    int indexed;                  /* INDEX_BUFFER_COUNT written since the last draw */
} GpuDraw;

/* compute dispatch (from the QMD of a LAUNCH) */
typedef struct GpuCompute {
    const uint32_t *reg;          /* compute register file (texture pools 0x557/0x55D, bindless cbuf 0x982) */
    uint64_t shader;              /* program hash (work/shaders/<hash>.s6.bin) */
    uint32_t grid[3], block[3], shared;
    uint32_t lmem;                /* local memory bytes per thread (QMD word 45 bits 0-19, LOCAL_POS_ALLOC) */
    GpuUbo cb[8];
} GpuCompute;

void vk_draw(const GpuDraw *d);
void vk_dispatch(const GpuCompute *c);
int  vk_clear(const uint32_t *reg, uint32_t clear_buffers_value);   /* 1 if executed on the GPU */
int  vk_present(uint64_t cpu_addr, uint32_t *bgra, int w, int h);  /* 0: not a GPU surface; 1: handled, no image written; 2: image written */
void vk_dump_stats(void);
