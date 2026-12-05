/* psxstack/port_gpu_mesh.h: native GPU Z-buffered 3D mesh pass (docs/PORT.md "Rendering";
 * docs/GAME_CONTRACT.md "What the stack provides").
 *
 * Only active under the SDL3 GPU hardware rasterizer; software and GLES builds return 0 / -1 so
 * callers fall back to PS1 primitives. Up to 16 RGBA8 texture ids (0..15) and 64 concurrent slots
 * (0..63) are supported.
 *
 * Draw order is interleaved with PS1 ordering tables via a 1-word GP0 0x1F marker packet:
 *   pkt[1] = 0x1F000000u | (slot_id & 0xFFFFFFu)
 * A slot stays alive across mid-frame raster flushes until its 0x1F marker is replayed by
 * DrawOTag (or aged out after one vsync if never submitted). */
#ifndef PSXSTACK_PORT_GPU_MESH_H
#define PSXSTACK_PORT_GPU_MESH_H

#include <stdint.h>

typedef struct {
    float x, y, z; /* screen-space XY (PS1 draw-offset coords) and normalized depth Z in [0, 1] */
    float u, v;    /* normalized texture coordinates in [0, 1] */
    float r, g, b; /* linear vertex modulation (1.0 = neutral) */
} PortGpuMeshVert;

/* Returns 1 when the GPU 3D mesh pipeline is ready, 0 otherwise (software/GLES or pipeline failure). */
int port_gpu_mesh_active(void);
/* Registers or replaces RGBA8 texture `tex_id` (0..15) of size `w` x `h`. Returns 1 on success, 0 on failure. */
int port_gpu_mesh_register_tex(int tex_id, int w, int h, const uint8_t *rgba);
/* Allocates a mesh draw slot bound to `tex_id`; `clear_depth != 0` clears the depth buffer before drawing.
 * Returns the slot id (0..63) to embed in a GP0 0x1F OT marker, or -1 if unavailable. */
int port_gpu_mesh_begin_draw(int tex_id, int clear_depth);
/* Appends `vert_count` triangle-list vertices to `slot_id`. Safe to interleave across active slots. */
void port_gpu_mesh_push_tris(int slot_id, const PortGpuMeshVert *verts, int vert_count);

#endif
