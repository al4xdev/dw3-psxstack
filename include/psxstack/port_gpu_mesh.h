#ifndef PSXSTACK_PORT_GPU_MESH_H
#define PSXSTACK_PORT_GPU_MESH_H

#include <stdint.h>

typedef struct {
    float x, y, z;
    float u, v;
    float r, g, b;
} PortGpuMeshVert;

int port_gpu_mesh_active(void);
int port_gpu_mesh_register_tex(int tex_id, int w, int h, const uint8_t *rgba);
int port_gpu_mesh_begin_draw(int tex_id, int clear_depth);
void port_gpu_mesh_push_tris(int slot_id, const PortGpuMeshVert *verts, int vert_count);

#endif
