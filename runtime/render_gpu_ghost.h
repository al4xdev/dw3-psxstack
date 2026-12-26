#ifndef RENDER_GPU_GHOST_H
#define RENDER_GPU_GHOST_H

#include "port_harness.h"

int render_gpu_active(void);
const char *render_gpu_describe(void);
void render_gpu_ghost_begin(void);
void render_gpu_ghost_set(int slot, const u8 *rgba, int w, int h, int x, int y);
void render_gpu_ghost_clear(int slot);
void render_gpu_ghost_occlude_rect(const void *key, int x, int y, int w, int h);
void render_gpu_ghost_clear_occlusion(const void *key);

#endif /* RENDER_GPU_GHOST_H */
