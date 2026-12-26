/* The hardware renderer (render_gpu.h; issue #31, docs/PORT.md "Rendering"): SDL_GPU on Vulkan, on Windows on Direct3D
 * 12 first (SDL's order; SDL_GPU_DRIVER=vulkan picks Vulkan there), only in the PSXSTACK_SDL build. Two parts:
 *
 * The present. A picture goes into the window's swapchain (or, read back, into a screenshot: `--gpu-screenshot`)
 * through one pair of shaders (shaders/present*.hlsl, compiled to SPIR-V, for Windows also to DXIL, at build time:
 * render_gpu_shaders.h), nearest-scaled with integer arithmetic into video.c's 4:3 rectangle: either video.c's 32-bit
 * image (the software path's picture, pixel for pixel the SDL_Renderer path's) or a 15-bit display cut from the
 * rasteriser's target.
 *
 * The rasteriser (phase 2: internal scale 1). gpu.c's listener reports every triangle, rectangle, line segment, fill,
 * VRAM copy and CPU-to-VRAM transfer as gpu.c decodes it (psyq/psyq_internal.h); this file records them as units
 * of one frame and runs them at the vsync into a 1024x512 RGBA8 target, a VRAM of its own: each 5-bit channel as
 * c << 3, the mask bit in alpha. Its pixel shader (raster.frag.hlsl) is gpu.c's gpu_pixel in integers: coverage is the
 * GPU's (vertices shifted by half a pixel: the top-left rule then is gpu.c's span rule), attributes are gpu.c's plane
 * equations evaluated per pixel, and blending, dithering and the mask test read the target from a background copy
 * (no fixed-function blending: DECISIONS "The hardware renderer"). Two copies keep the stream's order:
 *  - the software VRAM's copy (R16_UINT, the texels and CLUTs): before a unit samples a block that gpu.c wrote since
 *    the last upload (gpu.c's write stamps), the block is copied now and uploaded at that point of the frame; so is a
 *    transfer's rectangle before the transfer is drawn. It has 1024 rows: an extended VRAM's rows 512-1023 (gpu.c
 *    "The extension") hold only textures and CLUTs, so they are in the copy and not in the target (a transfer, fill
 *    or copy there is drawn only where it reaches the target's rows);
 *  - the background (a copy of the target): before a unit that reads the background (semi-transparent, mask-checked;
 *    a VRAM copy), the 16x16 tiles of its rectangle that something drew into since their last copy are copied. A unit
 *    is one triangle or one line segment (a quad's two triangles may overlap, a polyline's segments share a pixel).
 * Widescreen (render_gpu_wide.c): the target is then 1024 + 512 VRAM pixels wide, and every unit drawn into a display
 * buffer is drawn a second time into that buffer's wide canvas in the strip (render_gpu_unit_*, below the listener).
 * Above scale 1 a triangle whose vertices the GTE shadow knows is drawn at their sub-pixel positions, with float
 * attribute planes (render_gpu_subpixel.c, F_PRECISE; docs/PORT.md "Sub-pixel precision").
 * At internal scale 1 the target is the software VRAM, pixel for pixel, but for what tests/host/gpu_hw_mismatches.json
 * lists (tests/host/gpu_hw_replay.py checks it against the gpu golden family).
 *
 * Measured on SDL 3.4.18 (issue #31, the plan's "What was verified"): on the offscreen video driver NVIDIA's Vulkan
 * driver gives a device but no presentable surface (claiming the window fails: video.c falls back), while Mesa's
 * lavapipe presents to it (VK_EXT_headless_surface: tests/port/render_gpu.py runs the window path headless there); a
 * window that had an OpenGL SDL_Renderer cannot be claimed by Vulkan afterwards on Wayland, while a released claim
 * leaves the window usable by SDL_Renderer (so render_gpu_open comes first and releases everything on failure);
 * destroying the device before SDL_Quit exits cleanly on NVIDIA (the EGL teardown crash video.c avoids). The swapchain
 * is SDR (8-bit, not sRGB-encoded: the bytes pass through), presented in mailbox mode when the window supports it,
 * else immediate, else vsync: the SDL_Renderer path presents without vsync and pump.c paces the frames.
 *
 * Measured on D3D12 under Wine (dw2003recomp issue #67), on Wine's own vkd3d and on vkd3d-proton: the pictures are the
 * Vulkan build's byte for byte, at internal scale 1 the software image; Wine's vkd3d checks the DXIL's signature as
 * Windows does, but reports no display support for any swapchain format, so SDL refuses the swapchain parameters
 * there and the window presents with the claim's own (SDR, vsync). */
#ifdef PSXSTACK_SDL
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port_harness.h"
#include "psxstack/port_runtime.h"
#include "psyq_internal.h"
#include "render_gpu.h"
#include "render_gpu_ghost.h"
#include "render_gpu_internal.h"
#include "render_gpu_wide.h"
#include "render_gpu_subpixel.h"
#include "render_gpu_textures.h"

#include "render_gpu_shaders.h"
#include "psxstack/port_gpu_mesh.h"
#include "overlay_frag_spv.h"
#include "mesh3d_vert_spv.h"
#include "mesh3d_frag_spv.h"
#ifdef _WIN32
#include "overlay_frag_dxil.h"
#include "mesh3d_vert_dxil.h"
#include "mesh3d_frag_dxil.h"
#endif

extern int port_touch_draw_rgba(u32 *rgba, int w, int h, const int game_rect[4]);

#define RENDER_IMAGE_W 640 /* video.c's VIDEO_MAX_W, VIDEO_MAX_H: the largest display image */
#define RENDER_IMAGE_H 576
#define VRAM_W 1024
#define VRAM_H 512 /* the target's rows (the drawing area's) */
#define MIRROR_H 1024 /* the VRAM copy's: gpu.c's VRAM, extended or not (gpu_vram_rows) */
#define TILE 16 /* the background's dirty tiles */
#define TILES_X ((VRAM_W + RENDER_WIDE_COLS) / TILE) /* the target's widest: the VRAM and the wide canvas strip */
#define TILES_Y (VRAM_H / TILE)
#define BLOCKS 16 /* gpu.c's write-stamp blocks per row (64 pixels each) */
#define STAMP_NONE 0xFFFFFFFFu
#define RENDER_MAX_SCALE 8
#define RENDER_INFLIGHT 3 /* frames the GPU may lag behind: a slow device (software Vulkan) holds the game back */

/* ---- The units (raster.vert.hlsl's and raster.frag.hlsl's uniforms) ---- */

enum { OP_TRIANGLE, OP_RECT, OP_FILL, OP_COPY, OP_LOAD, OP_SEGMENT };
enum {
    F_RAW = 1,
    F_SEMI = 2,
    F_GOURAUD = 4,
    F_DITHER = 8,
    F_SET_MASK = 16,
    F_CHECK_MASK = 32,
    F_PAIRS = 64,
    F_BACKGROUND = 128,
    F_PRECISE = 256, /* a triangle at sub-pixel positions, attributes from the float planes `sp` */
    F_REPLACED = 512, /* a texture pack's replacement (render_gpu_packs.c) is sampled instead of the VRAM */
    F_HW_BLEND = 1024, /* the semi-transparent pixels only, blended by the fixed-function blender (raster_blend) */
    F_HW_OPAQUE = 2048, /* the opaque pixels only of a textured semi-transparent unit split for the blender */
    F_SOFT_SHADOW = 4096,
    F_SMOOTH_3D = 8192
};
#define PIPE_DEPTH 5

typedef struct {
    float v01[4], v2[4], rect[4], target[4];
    Sint32 mode[4];
} RasterGeometry;

typedef struct {
    Sint32 kind[4], a[4], col[4], nrg[4], nbu[4], nva[4], tex[4], win[4], s01[4], s2[4], res[4], uvr[4], cmin[4],
        cmax[4];
    float sp[SUBPIXEL_PLANES][4]; /* F_PRECISE: the planes (render_gpu_subpixel.h) */
    Sint32 rep[4]; /* F_REPLACED: the replacement's rectangle in the texture page (u0, v0, w, h in texels) */
} RasterUnit;

/* An entry of the frame's list, in stream order. */
enum { REC_DRAW, REC_UPLOAD, REC_BACKGROUND, REC_MESH, REC_DEPTH_CLEAR };
typedef struct {
    int kind;
    int x, y, w, h;   /* the upload's or the background copy's rectangle; the draw's scissor */
    size_t offset;    /* the upload's pixels in the staging buffer (bytes) */
    int vertices;     /* the draw's: 3 (a triangle) or 6 (a rectangle) */
    RasterGeometry geometry;
    RasterUnit unit;
    SDL_GPUTexture *replacement; /* F_REPLACED: the texture, sampled linearly or nearest */
    int pipe;                    /* 0: pipe_raster; 1 + abr: pipe_blend[abr] (F_HW_BLEND) */
    int linear;
    int mesh_slot;
    int mesh_ofs_x, mesh_ofs_y;
    int done; /* a draw already sent with an earlier run (raster_run) */
} Record;

/* A run: up to RUN_MAX draws sent as one instanced draw, their geometries and units pushed together (one uniform
 * section, 4 KiB in SDL_GPU: 11 units of 352 bytes). The shaders' RUN_MAX is the same. */
#define RUN_MAX 11
/* How far past a run's first draw raster_run looks for more of it. */
#define RUN_SCAN 64

#define GPU_MESH_MAX_TEX 16
#define GPU_MESH_MAX_SLOTS 64
typedef struct {
    int active;
    int consumed;
    int age;
    int tex_id;
    int clear_depth;
    PortGpuMeshVert *verts;
    int vert_count;
    int vert_cap;
    int gpu_first_vert;
    int gpu_vert_count;
} GpuMeshSlot;

typedef struct {
    const void *key;
    int x, y, w, h;
    unsigned int last_seen_frame;
} RenderGhostOcclusion;

#define RENDER_GPU_GHOST_OCCLUSIONS 8

static struct {
    SDL_GPUDevice *device;
    SDL_Window *window;                    /* claimed; NULL headless */
    SDL_GPUTextureFormat swap_format;      /* the swapchain's (SDR: B8G8R8A8 or R8G8B8A8 UNORM) */
    int dxil;                              /* the device takes DXIL, not SPIR-V (D3D12) */
    SDL_GPUShader *vert, *frag, *frag_vram, *overlay_frag;
    SDL_GPUShader *ghost_vert, *ghost_frag;
    SDL_GPUGraphicsPipeline *pipe_swap, *pipe_vram_swap; /* the presents into the swapchain's format */
    SDL_GPUGraphicsPipeline *pipe_off, *pipe_vram_off;   /* into B8G8R8A8_UNORM (the readback target) */
    SDL_GPUGraphicsPipeline *pipe_overlay_off, *pipe_overlay_swap;
    SDL_GPUGraphicsPipeline *pipe_ghost_off, *pipe_ghost_swap;
    SDL_GPUSampler *sampler;               /* bound with the textures (the shaders read them with Load) */
    SDL_GPUSampler *sampler_linear;        /* a texture pack's replacements, filtered (render_gpu_packs.c) */
    SDL_GPUTexture *no_replacement;        /* bound in the replacement's slot while none is */
    SDL_GPUTexture *image;                 /* the software image, RENDER_IMAGE_W x RENDER_IMAGE_H */
    SDL_GPUTransferBuffer *upload;         /* its pixels on the way */
    SDL_GPUTexture *overlay_tex;
    SDL_GPUTransferBuffer *overlay_upload;
    SDL_GPUTexture *ghost_textures[5];
    SDL_GPUTransferBuffer *ghost_uploads[5];
    int ghost_width[5], ghost_height[5];
    int ghost_x[5], ghost_y[5];
    int ghost_active[5];
    u8 *ghost_pixels[5];
    size_t ghost_capacity[5];
    SDL_Texture *ghost_software_textures[5];
    int ghost_software_width[5], ghost_software_height[5];
    u8 *ghost_software_pixels[5];
    size_t ghost_software_capacity[5];
    RenderGhostOcclusion ghost_occlusions[RENDER_GPU_GHOST_OCCLUSIONS];
    unsigned int ghost_frame_serial;
    u32 *overlay_buf;
    int overlay_w, overlay_h;
    SDL_GPUTexture *target;                /* the readback's offscreen target and its download buffer */
    SDL_GPUTransferBuffer *download;
    int target_w, target_h;
    int submit_failed;
    char describe[160];

    /* The rasteriser. */
    int raster;
    int scale;                             /* the internal scale: the target is cols scale x 512 scale */
    int cols;                              /* the target's width in VRAM pixels: 1024, plus the wide canvas strip
                                              (render_gpu_wide.c) when widescreen is enabled */
    int pair_x0;                           /* >= 0: the drawing area's x0 the per-pair rule uses (a wide copy) */
    SDL_GPUShader *raster_vert, *raster_frag;
    SDL_GPUGraphicsPipeline *pipe_raster;
    SDL_GPUGraphicsPipeline *pipe_raster_depth;
    SDL_GPUGraphicsPipeline *pipe_blend[4]; /* the semi-transparency modes in the fixed-function blender */
    SDL_GPUTexture *raster_depth;
    int depth_dirty;
    int blend;                             /* 1: semi-transparent units through pipe_blend (raster_blend) */
    SDL_GPUTexture *vram_target;           /* RGBA8 1024 scale x 512 scale: the rasteriser's VRAM */
    SDL_GPUTexture *background;            /* its copy, what units read */
    SDL_GPUTexture *mirror;                /* R16_UINT 1024x1024: the software VRAM's copy */
    SDL_GPUTransferBuffer *staging_buf;    /* the frame's uploads */
    Uint32 staging_buf_size;
    SDL_GPUTransferBuffer *vram_download;  /* render_gpu_read_vram */
    Record *recs;
    size_t nrecs, caprecs;
    u8 *staging;                           /* the frame's upload pixels */
    size_t nstaging, capstaging;
    u32 uploaded[MIRROR_H][BLOCKS];        /* the stamp each block had at its last upload; STAMP_NONE: never */
    u32 generation;                        /* gpu.c's stamp generation at the last check */
    u8 dirty[TILES_Y][TILES_X];            /* drawn into since the tile's last background copy */
    SDL_GPUFence *inflight[RENDER_INFLIGHT]; /* the last frames' fences: at most RENDER_INFLIGHT frames queued */
    unsigned frame;

    /* "heavy" logs: a line a second of what the frames cost (render_gpu_stat) */
    struct {
        long long sec0;
        unsigned frames, presents, null_swaps, passes, mesh_passes, copy_passes, uploads, copies, draws, runs;
        long long fence_ns, acquire_ns, run_ns;
        unsigned bg[5]; /* background copies by what asked: a semi draw, a mask-tested draw, a transfer, a VRAM copy,
                           a mirror */
    } st;

    /* Native 3D Z-buffered mesh overlay (port_gpu_mesh.h). */
    SDL_GPUShader *mesh_vert, *mesh_frag;
    SDL_GPUGraphicsPipeline *pipe_mesh3d;
    SDL_GPUTexture *depth_target, *depth_target_wide;
    SDL_GPUTexture *mesh_tex[GPU_MESH_MAX_TEX];
    int mesh_tex_w[GPU_MESH_MAX_TEX], mesh_tex_h[GPU_MESH_MAX_TEX];
    int mesh_pipe_failed;
    SDL_GPUBuffer *mesh_vbuf;
    SDL_GPUTransferBuffer *mesh_vbuf_upload;
    size_t mesh_vbuf_cap;
    PortGpuMeshVert *mesh_cpu_verts;
    size_t mesh_capverts;
    GpuMeshSlot mesh_slots[GPU_MESH_MAX_SLOTS];
} r;

static int gpu_depth_on = 1;
static int gpu_soft_shadows_on = 0;
static int gpu_smooth_3d_on = 0;

void render_gpu_set_depth(int on) {
    gpu_depth_on = on != 0;
}

void render_gpu_set_soft_shadows(int on) {
    gpu_soft_shadows_on = on != 0;
}

void render_gpu_set_smooth_3d(int on) {
    gpu_smooth_3d_on = on != 0;
}

int render_gpu_soft_shadows(void) {
    return r.raster && r.scale > 1 && gpu_soft_shadows_on &&
           !(render_present_image() && render_gpu_wide_pad() == 0);
}

/* ---- Recording ---- */

static Record *rec_add(int kind) {
    Record *e;
    if (r.nrecs == r.caprecs) {
        size_t cap = r.caprecs ? r.caprecs * 2 : 1024;
        Record *n = realloc(r.recs, cap * sizeof(*n));
        if (n == NULL) {
            port_fatal("renderer: gpu: out of memory (%zu units)", cap);
        }
        r.recs = n;
        r.caprecs = cap;
    }
    e = &r.recs[r.nrecs++];
    memset(e, 0, sizeof(*e));
    e->kind = kind;
    return e;
}

static size_t staging_add(const void *data, size_t size) {
    size_t at = r.nstaging;
    if (r.nstaging + size > r.capstaging) {
        size_t cap = r.capstaging ? r.capstaging : 1 << 20;
        u8 *n;
        while (cap < r.nstaging + size) {
            cap *= 2;
        }
        n = realloc(r.staging, cap);
        if (n == NULL) {
            port_fatal("renderer: gpu: out of memory (%zu bytes of uploads)", cap);
        }
        r.staging = n;
        r.capstaging = cap;
    }
    memcpy(r.staging + at, data, size);
    r.nstaging += size;
    return at;
}

/* Brings the VRAM copy up to date over the rows y0 .. y0 + h - 1 and the columns x0 .. x0 + w - 1 (both wrapping):
 * every block among them that gpu.c wrote since its last upload is copied now and uploaded at this point of the frame.
 * Consecutive rows with the same span of blocks become one upload. */
static void sync_vram(int x0, int y0, int w, int h) {
    const u32 *stamps = gpu_block_stamps();
    const u16 *vram = gpu_vram_pixels();
    unsigned need = 0;
    int j, rows = gpu_vram_rows(), first, last;
    Record *run = NULL;
    u32 now;

    if (w <= 0 || h <= 0) {
        return;
    }
    if (gpu_stamp_generation() != r.generation) {
        r.generation = gpu_stamp_generation();
        memset(r.uploaded, 0xFF, sizeof(r.uploaded)); /* the stamps started over: every block again */
    }
    if (w >= VRAM_W) {
        need = 0xFFFF;
    } else {
        int i;
        for (i = 0; i < w; i += 64 - ((x0 + i) & 63)) {
            need |= 1u << (((x0 + i) & 1023) >> 6);
        }
        need |= 1u << (((x0 + w - 1) & 1023) >> 6);
    }
    /* Only the blocks from the first needed to the last are looked at: a texture page is one or two of the 16, and this
     * runs for every textured unit over every row of its page. */
    first = __builtin_ctz(need);
    last = 31 - __builtin_clz(need);
    now = gpu_stamp_bump(); /* the blocks' stamps are at most `now`; later writes carry newer ones */
    for (j = 0; j < (h < rows ? h : rows); j++) {
        int y = (y0 + j) & (rows - 1), b, lo = -1, hi = -1;
        const u32 *row_stamps = stamps + y * BLOCKS;
        for (b = first; b <= last; b++) {
            if ((need >> b & 1) && (r.uploaded[y][b] == STAMP_NONE || row_stamps[b] > r.uploaded[y][b])) {
                lo = lo < 0 ? b : lo;
                hi = b;
            }
        }
        if (lo < 0) {
            run = NULL;
            continue;
        }
        for (b = lo; b <= hi; b++) {
            r.uploaded[y][b] = now;
        }
        if (run != NULL && run->y + run->h == y && run->x == lo * 64 && run->w == (hi - lo + 1) * 64) {
            run->h++;
        } else {
            run = rec_add(REC_UPLOAD);
            run->x = lo * 64;
            run->y = y;
            run->w = (hi - lo + 1) * 64;
            run->h = 1;
            run->offset = r.nstaging;
        }
        staging_add(vram + y * psyq_gpu_vram_stride() + lo * 64, (size_t)(hi - lo + 1) * 64 * 2);
    }
}

/* The rectangle clipped to the target (the VRAM, and the wide canvas strip right of it); 0 when empty. */
static int clip(int *x, int *y, int *w, int *h) {
    if (*x < 0) {
        *w += *x;
        *x = 0;
    }
    if (*y < 0) {
        *h += *y;
        *y = 0;
    }
    if (*x + *w > r.cols) {
        *w = r.cols - *x;
    }
    if (*y + *h > VRAM_H) {
        *h = VRAM_H - *y;
    }
    return *w > 0 && *h > 0;
}

/* Before a unit reads the target over this rectangle: the dirty tiles in it are copied to the background. */
static int bg_reason; /* r.st.bg's index for the next sync_background */
static void sync_background(int x, int y, int w, int h) {
    int tx0, ty0, tx1, ty1, tx, ty, dirty = 0;
    Record *e;
    if (!clip(&x, &y, &w, &h)) {
        return;
    }
    tx0 = x / TILE, ty0 = y / TILE, tx1 = (x + w - 1) / TILE, ty1 = (y + h - 1) / TILE;
    for (ty = ty0; ty <= ty1; ty++) {
        for (tx = tx0; tx <= tx1; tx++) {
            dirty |= r.dirty[ty][tx];
            r.dirty[ty][tx] = 0;
        }
    }
    if (!dirty) {
        return;
    }
    r.st.bg[bg_reason]++;
    e = rec_add(REC_BACKGROUND);
    e->x = tx0 * TILE;
    e->y = ty0 * TILE;
    e->w = (tx1 - tx0 + 1) * TILE;
    e->h = (ty1 - ty0 + 1) * TILE;
}

static void mark_dirty(int x, int y, int w, int h) {
    int tx, ty;
    if (!clip(&x, &y, &w, &h)) {
        return;
    }
    for (ty = y / TILE; ty <= (y + h - 1) / TILE; ty++) {
        for (tx = x / TILE; tx <= (x + w - 1) / TILE; tx++) {
            r.dirty[ty][tx] = 1;
        }
    }
}

/* A draw of the unit u over [x0, x1) x [y0, y1) (a rectangle, or a triangle's bounding box) within the scissor. */
static Record *draw_add(const RasterUnit *u, int vertices, int sx, int sy, int sw, int sh) {
    Record *e = rec_add(REC_DRAW);
    e->unit = *u;
    e->vertices = vertices;
    e->x = sx;
    e->y = sy;
    e->w = sw;
    e->h = sh;
    e->unit.res[0] = r.scale;
    e->unit.res[1] = r.cols * r.scale;
    e->unit.res[2] = VRAM_H * r.scale;
    e->geometry.target[0] = (float)(r.cols * r.scale);
    e->geometry.target[1] = (float)(VRAM_H * r.scale);
    e->geometry.target[2] = (float)r.scale;
    e->geometry.target[3] = vertices == 3 ? 0.5f : 0.0f;
    e->geometry.mode[0] = vertices == 3 ? 0 : 1;
    return e;
}

static void rect_geometry(Record *e, int x, int y, int w, int h) {
    e->geometry.rect[0] = (float)x;
    e->geometry.rect[1] = (float)y;
    e->geometry.rect[2] = (float)(x + w);
    e->geometry.rect[3] = (float)(y + h);
}

/* Semi-transparency through the fixed-function blender. Reading the background from a copy of the target ends the
 * render pass before every unit that overlaps one drawn since: the battles' techniques and some arenas draw hundreds
 * of overlapping semi-transparent particles a frame, and the passes and copies cost more CPU than the whole game (a
 * Snapdragon 8 Gen 1: 600 to 1300 copies a frame, 13 to 25 ms of driver work, at any internal scale). The PS1's four
 * modes are the blender's: B/2 + F/2 (B takes a constant of 0.5; the shader gives F/2, since a modulated texel may
 * exceed 255 before the blend), B + F, B - F (reverse subtract), B + F/4 (the shader gives F/4); the mask bit in
 * alpha is written, not blended. A textured unit blends only its texels with bit 15, so it becomes two draws over
 * disjoint pixels: the opaque texels through pipe_raster, then the semi-transparent ones through the blender. Above
 * scale 1 the picture is the shader path's but for mode 0's rounding: the device quantises F/2 to 8 bits before the
 * blend and rounds B/2 + F/2 to the nearest, where the shift truncates (B + F) (one 8-bit step, two where such units
 * stack; no offset can fix it, the tie's direction depending on both parities); at scale 1 the target keeps the values between 5-bit steps the blend makes, and a dithered
 * unit is dithered before the blend instead of after it (one step at most). A mask-tested unit keeps the background
 * copy. `<prefix>_BLEND=shader` keeps the exact path everywhere (the exactness tests). */
/* What a CLUT texture's visible texels can be: bit 0 some opaque one (a non-zero entry without bit 15), bit 1 some
 * semi-transparent one (with it). Every entry of the CLUT is looked at, as the VRAM holds it at this point of the
 * stream, so a texture that uses part of it may be split when it need not be, never the reverse. A 15-bit texture or a
 * pack's replacement (whose alpha decides): 3. */
static int clut_kinds(const RasterUnit *u) {
    const u16 *vram = gpu_vram_pixels();
    int depth = u->kind[3], n, k, kinds = 0;
    const u16 *row;
    if ((depth != 1 && depth != 2) || (u->kind[1] & F_REPLACED)) {
        return 3;
    }
    n = depth == 1 ? 16 : 256;
    row = vram + (size_t)(u->tex[3] & (gpu_vram_rows() - 1)) * (size_t)gpu_vram_stride();
    for (k = 0; k < n && kinds != 3; k++) {
        u16 c = row[(u->tex[2] + k) & 1023]; /* gpu.c wraps the CLUT's x */
        if (c != 0) {
            kinds |= (c & 0x8000) ? 2 : 1;
        }
    }
    return kinds;
}

static void raster_blend(Record *e) {
    int textured = e->unit.kind[3] != 0, kinds;
    if (!(e->unit.kind[1] & F_HW_BLEND)) {
        return;
    }
    /* Most effects' CLUTs are all semi-transparent (or all opaque): one draw, not two over the same pixels with a
     * pipeline change between them (each change costs the driver new descriptor sets). */
    kinds = (e->unit.kind[1] & F_SOFT_SHADOW) ? 2 : (textured ? clut_kinds(&e->unit) : 2);
    if (kinds != 3) {
        if (kinds & 2) {
            e->pipe = 1 + e->unit.kind[2];
        } else {
            e->unit.kind[1] = (e->unit.kind[1] & ~F_HW_BLEND) | F_HW_OPAQUE;
            e->pipe = 0;
        }
        return;
    }
    if (textured) {
        Record half = *e;
        Record *b;
        e->unit.kind[1] = (e->unit.kind[1] & ~F_HW_BLEND) | F_HW_OPAQUE;
        e->pipe = 0;
        b = rec_add(REC_DRAW); /* may move r.recs: e is not used after this */
        *b = half;
        b->pipe = 1 + half.unit.kind[2];
    } else {
        e->pipe = 1 + e->unit.kind[2];
    }
}

/* A texture pack's replacement for a textured triangle's or rectangle's unit (render_gpu_packs.c), when packs are
 * loaded and one has the unit's texture. */
static void replace(Record *e, const GpuEvent *ev) {
    RenderTexReplacement rp;
    if (render_gpu_tex_packs() && ev->textured && render_gpu_tex_replacement(r.device, ev, &rp)) {
        e->unit.kind[1] |= F_REPLACED;
        e->unit.rep[0] = rp.u0;
        e->unit.rep[1] = rp.v0;
        e->unit.rep[2] = rp.w;
        e->unit.rep[3] = rp.h;
        e->replacement = rp.texture;
        e->linear = rp.linear;
    }
}

/* The flags, blend mode, depth, texture page, CLUT and window of a drawing event. */
static void unit_mode(RasterUnit *u, int op, const GpuEvent *ev) {
    memset(u, 0, sizeof(*u));
    u->kind[0] = op;
    u->kind[1] = (ev->raw ? F_RAW : 0) | (ev->semi ? F_SEMI : 0) | (ev->gouraud ? F_GOURAUD : 0) |
                 (ev->dither ? F_DITHER : 0) | (ev->set_mask ? F_SET_MASK : 0) | (ev->check_mask ? F_CHECK_MASK : 0) |
                 (ev->semi || ev->check_mask ? F_BACKGROUND : 0);
    if (r.blend && ev->semi && !ev->check_mask) {
        u->kind[1] = (u->kind[1] & ~F_BACKGROUND) | F_HW_BLEND; /* no background copy: raster_blend */
    }
    u->kind[2] = ev->abr;
    u->kind[3] = ev->textured;
    u->tex[0] = ev->tex_x;
    u->tex[1] = ev->tex_y;
    u->tex[2] = ev->clut_x;
    u->tex[3] = ev->clut_y;
    u->win[0] = ev->u_and;
    u->win[1] = ev->u_or;
    u->win[2] = ev->v_and;
    u->win[3] = ev->v_or;
    u->nva[2] = r.pair_x0 >= 0 ? r.pair_x0 : ev->area_x0;
}

/* The drawing area as a scissor clipped to the VRAM; 0 when empty. */
static int area(const GpuEvent *ev, int *x, int *y, int *w, int *h) {
    *x = ev->area_x0;
    *y = ev->area_y0;
    *w = ev->area_x1 - ev->area_x0 + 1;
    *h = ev->area_y1 - ev->area_y0 + 1;
    return clip(x, y, w, h);
}

/* The texels and the CLUT a textured unit may read: texture rows v_lo .. v_hi of its page (all 256 under a texture
 * window or when the range wraps), the page's width in VRAM words, the CLUT's entries. */
static void sync_texture(const GpuEvent *ev, int v_lo, int v_hi) {
    static const int page_words[4] = { 0, 64, 128, 256 };
    if (!ev->textured) {
        return;
    }
    if (ev->v_and != 0xFF || v_lo < 0 || v_hi > 255 || v_lo > v_hi) {
        v_lo = 0;
        v_hi = 255;
    }
    sync_vram(ev->tex_x, ev->tex_y + v_lo, page_words[ev->textured], v_hi - v_lo + 1);
    if (ev->textured < 3) {
        sync_vram(ev->clut_x, ev->clut_y, ev->textured == 1 ? 16 : 256, 1);
    }
}

static void raster_triangle(const GpuEvent *ev) {
    const GpuVertex *a = &ev->v[0], *b = &ev->v[1], *c = &ev->v[2];
    const GpuVertex *s[3] = { a, b, c }, *t;
    RasterUnit u;
    Record *e;
    int dx1 = b->x - a->x, dy1 = b->y - a->y, dx2 = c->x - a->x, dy2 = c->y - a->y;
    int den = dx1 * dy2 - dx2 * dy1, sign = den < 0 ? -1 : 1;
    int sx, sy, sw, sh, x0, y0, x1, y1;
    int vmin = a->v, vmax = a->v;
    float pos[3][2], sp[SUBPIXEL_PLANES][4];
    int precise;

    if (!area(ev, &sx, &sy, &sw, &sh)) {
        return;
    }
    /* Above scale 1, the vertices at their sub-pixel positions when the GTE shadow has them (within half a pixel of
     * the integers: the box grows by one). */
    precise = r.scale > 1 && render_subpixel_triangle(ev, pos, sp);
    /* The bounding box within the scissor. */
    x0 = SDL_min(a->x, SDL_min(b->x, c->x)) - precise;
    y0 = SDL_min(a->y, SDL_min(b->y, c->y)) - precise;
    x1 = SDL_max(a->x, SDL_max(b->x, c->x)) + precise;
    y1 = SDL_max(a->y, SDL_max(b->y, c->y)) + precise;
    x0 = SDL_max(x0, sx);
    y0 = SDL_max(y0, sy);
    x1 = SDL_min(x1, sx + sw - 1);
    y1 = SDL_min(y1, sy + sh - 1);
    if (x0 > x1 || y0 > y1) {
        return;
    }
    unit_mode(&u, OP_TRIANGLE, ev);
    if (ev->gouraud && ev->textured && !ev->dither && !ev->semi && !ev->check_mask && r.scale == 1) {
        u.kind[1] |= F_PAIRS; /* gpu.c's colour per pair of pixels: a scale-1 rule (smooth above it) */
    }
    u.a[0] = a->x;
    u.a[1] = a->y;
    u.a[2] = a->u;
    u.a[3] = a->v;
    u.col[0] = a->r;
    u.col[1] = a->g;
    u.col[2] = a->b;
    u.col[3] = den * sign;
#define PLANE(dst0, dst1, f)                                                                                          \
    do {                                                                                                             \
        int e1 = b->f - a->f, e2 = c->f - a->f;                                                                      \
        dst0 = (e1 * dy2 - e2 * dy1) * sign;                                                                         \
        dst1 = (e2 * dx1 - e1 * dx2) * sign;                                                                         \
    } while (0)
    PLANE(u.nrg[0], u.nrg[1], r);
    PLANE(u.nrg[2], u.nrg[3], g);
    PLANE(u.nbu[0], u.nbu[1], b);
    PLANE(u.nbu[2], u.nbu[3], u);
    PLANE(u.nva[0], u.nva[1], v);
#undef PLANE
    /* Sorted by y as gpu.c sorts them (the per-pair rule's span start). */
    if (s[1]->y < s[0]->y) {
        t = s[0], s[0] = s[1], s[1] = t;
    }
    if (s[2]->y < s[1]->y) {
        t = s[1], s[1] = s[2], s[2] = t;
    }
    if (s[1]->y < s[0]->y) {
        t = s[0], s[0] = s[1], s[1] = t;
    }
    u.s01[0] = s[0]->x;
    u.s01[1] = s[0]->y;
    u.s01[2] = s[1]->x;
    u.s01[3] = s[1]->y;
    u.s2[0] = s[2]->x;
    u.s2[1] = s[2]->y;
    vmin = SDL_min(vmin, SDL_min(b->v, c->v));
    vmax = SDL_max(vmax, SDL_max(b->v, c->v));
    /* The vertices' ranges: above scale 1 a sample point may lie just outside the triangle (raster.frag.hlsl) */
    u.uvr[0] = SDL_min(a->u, SDL_min(b->u, c->u));
    u.uvr[1] = SDL_max(a->u, SDL_max(b->u, c->u));
    u.uvr[2] = vmin;
    u.uvr[3] = vmax;
    u.cmin[0] = SDL_min(a->r, SDL_min(b->r, c->r));
    u.cmin[1] = SDL_min(a->g, SDL_min(b->g, c->g));
    u.cmin[2] = SDL_min(a->b, SDL_min(b->b, c->b));
    u.cmax[0] = SDL_max(a->r, SDL_max(b->r, c->r));
    u.cmax[1] = SDL_max(a->g, SDL_max(b->g, c->g));
    u.cmax[2] = SDL_max(a->b, SDL_max(b->b, c->b));
    sync_texture(ev, vmin, vmax);
    if (u.kind[1] & F_BACKGROUND) {
        bg_reason = (u.kind[1] & F_SEMI) ? 0 : 1;
        sync_background(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
    }
    if (precise) {
        u.kind[1] |= F_PRECISE;
        memcpy(u.sp, sp, sizeof(u.sp));
    }
    e = draw_add(&u, 3, sx, sy, sw, sh);
    replace(e, ev);
    if (precise && gpu_smooth_3d_on && r.scale > 1 && ev->textured && e->replacement == NULL) {
        e->unit.kind[1] |= F_SMOOTH_3D;
    }
    e->geometry.v01[0] = precise ? pos[0][0] : (float)a->x;
    e->geometry.v01[1] = precise ? pos[0][1] : (float)a->y;
    e->geometry.v01[2] = precise ? pos[1][0] : (float)b->x;
    e->geometry.v01[3] = precise ? pos[1][1] : (float)b->y;
    e->geometry.v2[0] = precise ? pos[2][0] : (float)c->x;
    e->geometry.v2[1] = precise ? pos[2][1] : (float)c->y;
    if (r.raster_depth != NULL && precise && a->z > 0 && b->z > 0 && c->z > 0 &&
        !(e->unit.kind[1] & (F_SEMI | F_BACKGROUND | F_CHECK_MASK))) {
        e->geometry.mode[1] = a->z;
        e->geometry.mode[2] = b->z;
        e->geometry.mode[3] = c->z;
        e->pipe = PIPE_DEPTH;
        r.depth_dirty = 1;
    }
    raster_blend(e);
    mark_dirty(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}

static void raster_rect(const GpuEvent *ev) {
    RasterUnit u;
    Record *e;
    int sx, sy, sw, sh, x = ev->x, y = ev->y, w = ev->w, h = ev->h;

    if (!area(ev, &sx, &sy, &sw, &sh)) {
        return;
    }
    /* The rectangle within the scissor. */
    if (x < sx) {
        w -= sx - x;
        x = sx;
    }
    if (y < sy) {
        h -= sy - y;
        y = sy;
    }
    w = SDL_min(w, sx + sw - x);
    h = SDL_min(h, sy + sh - y);
    if (w <= 0 || h <= 0) {
        return;
    }
    unit_mode(&u, OP_RECT, ev);
    u.a[0] = ev->v[0].x;
    u.a[1] = ev->v[0].y;
    u.a[2] = ev->v[0].u;
    u.a[3] = ev->v[0].v;
    u.col[0] = ev->v[0].r;
    u.col[1] = ev->v[0].g;
    u.col[2] = ev->v[0].b;
    if (ev->soft_shadow && gpu_soft_shadows_on && r.scale > 1) {
        u.kind[1] |= F_SOFT_SHADOW;
        u.uvr[0] = ev->w;
        u.uvr[1] = ev->h;
    } else {
        sync_texture(ev, ev->v[0].v + (y - ev->y), ev->v[0].v + (y - ev->y) + h - 1);
    }
    if (u.kind[1] & F_BACKGROUND) {
        bg_reason = (u.kind[1] & F_SEMI) ? 0 : 1;
        sync_background(x, y, w, h);
    }
    e = draw_add(&u, 6, sx, sy, sw, sh);
    if (!(u.kind[1] & F_SOFT_SHADOW)) {
        replace(e, ev);
    }
    rect_geometry(e, x, y, w, h);
    raster_blend(e);
    mark_dirty(x, y, w, h);
}

/* A line segment as one OP_SEGMENT draw over its clipped bounding box: raster.frag.hlsl evaluates the exact integer
 * stepping of psyq/gpu.c's gpu_segment_walk per VRAM pixel, avoiding per-pixel draws and widescreen background copies. */
static void raster_segment(const GpuEvent *ev) {
    const GpuVertex *a0 = &ev->v[0], *b0 = &ev->v[1];
    const GpuVertex *a = a0, *b = b0, *ca, *cb;
    int dx = b->x - a->x, dy = b->y - a->y;
    int adx = abs(dx), ady = abs(dy);
    int xmajor = adx >= ady;
    int major, minor, c, sx, sy;
    int xlim = ev->area_x1, ylim = ev->area_y1;
    int asx, asy, asw, ash;
    int x0, y0, x1, y1, w, h;
    RasterUnit u;
    Record *e;

    if (adx > 1023 || ady > 511 || !area(ev, &asx, &asy, &asw, &ash)) {
        return;
    }
    if ((xmajor && dx < 0) || (!xmajor && dy < 0)) {
        const GpuVertex *t = a;
        a = b;
        b = t;
        dx = -dx;
        dy = -dy;
    }
    if (dx != 0 && dy != 0) {
        xlim--;
        ylim--;
    }
    if (!xmajor && dx < 0) {
        ca = b0;
        cb = a0;
    } else {
        ca = a0;
        cb = b0;
    }
    sx = dx < 0 ? -1 : 1;
    sy = dy < 0 ? -1 : 1;
    if (xmajor) {
        major = adx;
        minor = ady;
        c = (major + minor - 1) >> 1;
    } else {
        major = ady;
        minor = adx;
        c = dx > 0 ? (major - 1) >> 1 : major >> 1;
    }
    x0 = SDL_max(SDL_min(a->x, b->x), ev->area_x0);
    y0 = SDL_max(SDL_min(a->y, b->y), ev->area_y0);
    x1 = SDL_min(SDL_max(a->x, b->x), xlim);
    y1 = SDL_min(SDL_max(a->y, b->y), ylim);
    w = x1 - x0 + 1;
    h = y1 - y0 + 1;
    if (w <= 0 || h <= 0 || !clip(&x0, &y0, &w, &h)) {
        return;
    }
    unit_mode(&u, OP_SEGMENT, ev);
    u.a[0] = a->x;
    u.a[1] = a->y;
    u.a[2] = major;
    u.a[3] = minor;
    u.col[0] = ca->r;
    u.col[1] = ca->g;
    u.col[2] = ca->b;
    u.nrg[0] = c;
    u.nrg[1] = xmajor;
    u.nrg[2] = sx;
    u.nrg[3] = sy;
    u.nbu[0] = cb->r - ca->r;
    u.nbu[1] = cb->g - ca->g;
    u.nbu[2] = cb->b - ca->b;
    if (u.kind[1] & F_BACKGROUND) {
        bg_reason = (u.kind[1] & F_SEMI) ? 0 : 1;
        sync_background(x0, y0, w, h);
    }
    e = draw_add(&u, 6, asx, asy, asw, ash);
    rect_geometry(e, x0, y0, w, h);
    raster_blend(e);
    mark_dirty(x0, y0, w, h);
}

/* A rectangle at (x, y) wrapping at the VRAM's edges, as up to four rectangles inside it: each piece's corner and size
 * in piece[k][0..3], the piece's offset from (x, y) in piece[k][4..5]. An extended VRAM's rows past the target's are
 * left out (they have no pixels in the target). */
static int split_wrap(int x, int y, int w, int h, int piece[4][6]) {
    int n = 0, i, j, rows = gpu_vram_rows();
    int xs[2][3], ys[2][3], nx = 0, ny = 0;
    x &= 1023;
    y &= rows - 1;
    w = SDL_min(w, VRAM_W);
    h = SDL_min(h, rows);
    xs[nx][0] = x, xs[nx][1] = SDL_min(w, VRAM_W - x), xs[nx++][2] = 0;
    if (x + w > VRAM_W) {
        xs[nx][0] = 0, xs[nx][1] = x + w - VRAM_W, xs[nx++][2] = VRAM_W - x;
    }
    ys[ny][0] = y, ys[ny][1] = SDL_min(h, rows - y), ys[ny++][2] = 0;
    if (y + h > rows) {
        ys[ny][0] = 0, ys[ny][1] = y + h - rows, ys[ny++][2] = rows - y;
    }
    for (j = 0; j < ny; j++) {
        if (ys[j][0] >= VRAM_H) {
            continue;
        }
        for (i = 0; i < nx; i++) {
            piece[n][0] = xs[i][0];
            piece[n][1] = ys[j][0];
            piece[n][2] = xs[i][1];
            piece[n][3] = SDL_min(ys[j][1], VRAM_H - ys[j][0]);
            piece[n][4] = xs[i][2];
            piece[n][5] = ys[j][2];
            n++;
        }
    }
    return n;
}

static void raster_fill(const GpuEvent *ev) {
    int piece[4][6], n, k;
    RasterUnit u;
    memset(&u, 0, sizeof(u));
    u.kind[0] = OP_FILL;
    u.a[0] = ev->color;
    n = split_wrap(ev->x, ev->y, ev->w, ev->h, piece);
    for (k = 0; k < n; k++) {
        Record *e = draw_add(&u, 6, piece[k][0], piece[k][1], piece[k][2], piece[k][3]);
        rect_geometry(e, piece[k][0], piece[k][1], piece[k][2], piece[k][3]);
        mark_dirty(piece[k][0], piece[k][1], piece[k][2], piece[k][3]);
    }
}

/* A transfer's rectangle: the VRAM copy brought up to date there, then drawn from it into the target. */
static void raster_load(int x, int y, int w, int h, int check_mask) {
    int piece[4][6], n, k;
    RasterUnit u;
    memset(&u, 0, sizeof(u));
    u.kind[0] = OP_LOAD;
    u.kind[1] = check_mask ? F_CHECK_MASK | F_BACKGROUND : 0;
    sync_vram(x, y, w, h);
    n = split_wrap(x, y, w, h, piece);
    for (k = 0; k < n; k++) {
        Record *e;
        if (check_mask) {
            bg_reason = 2;
            sync_background(piece[k][0], piece[k][1], piece[k][2], piece[k][3]);
        }
        e = draw_add(&u, 6, piece[k][0], piece[k][1], piece[k][2], piece[k][3]);
        rect_geometry(e, piece[k][0], piece[k][1], piece[k][2], piece[k][3]);
        mark_dirty(piece[k][0], piece[k][1], piece[k][2], piece[k][3]);
    }
}

/* The cuts of [0, n) where a or b + offset reaches `size`: 0, the wraps inside, n (sorted, unique). */
static int cuts(int a, int b, int n, int size, int out[4]) {
    int k = 0, c1 = size - a, c2 = size - b, i, j;
    out[k++] = 0;
    if (c1 > 0 && c1 < n) {
        out[k++] = c1;
    }
    if (c2 > 0 && c2 < n && c2 != c1) {
        out[k++] = c2;
    }
    out[k++] = n;
    for (i = 1; i < k; i++) {
        for (j = i; j > 0 && out[j] < out[j - 1]; j--) {
            int t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    }
    return k;
}

/* A VRAM copy, in pieces where neither the source nor the destination wraps; each reads the background (the source,
 * and the destination's mask bits), but for a copy that smears (below). */
static void raster_copy(const GpuEvent *ev) {
    int xs[4], ys[4], nx, ny, i, j;
    int ddx = ((ev->sx - ev->x + 512) & 1023) - 512, ddy = ((ev->sy - ev->y + 256) & 511) - 256;
    RasterUnit u;
    /* A copy from or into an extended VRAM's rows past the target's: the destination's rows in the target from the
     * VRAM (the source may have no pixels in the target). */
    if (gpu_vram_rows() > VRAM_H && (ev->sy + ev->h > VRAM_H || ev->y + ev->h > VRAM_H)) {
        raster_load(ev->x, ev->y, ev->w, ev->h, 0);
        return;
    }
    /* gpu.c copies pixel by pixel, rows from the top, each from the left, reading the VRAM as it writes: a copy whose
     * destination overlaps its source further on re-reads pixels it wrote (it smears). The event comes after the copy:
     * such a copy's destination is then taken from the VRAM, as a transfer is. */
    if (abs(ddx) < ev->w && abs(ddy) < ev->h && (ddy < 0 || (ddy == 0 && ddx < 0))) {
        raster_load(ev->x, ev->y, ev->w, ev->h, 0);
        return;
    }
    memset(&u, 0, sizeof(u));
    u.kind[0] = OP_COPY;
    u.kind[1] = F_BACKGROUND | (ev->set_mask ? F_SET_MASK : 0) | (ev->check_mask ? F_CHECK_MASK : 0);
    nx = cuts(ev->sx, ev->x, ev->w, VRAM_W, xs);
    ny = cuts(ev->sy, ev->y, ev->h, VRAM_H, ys);
    for (j = 0; j + 1 < ny; j++) {
        for (i = 0; i + 1 < nx; i++) {
            int pw = xs[i + 1] - xs[i], ph = ys[j + 1] - ys[j];
            int dx = (ev->x + xs[i]) & 1023, dy = (ev->y + ys[j]) & 511;
            int sx = (ev->sx + xs[i]) & 1023, sy = (ev->sy + ys[j]) & 511;
            Record *e;
            bg_reason = 3;
            sync_background(sx, sy, pw, ph);
            sync_background(dx, dy, pw, ph);
            u.s2[2] = sx - dx;
            u.s2[3] = sy - dy;
            e = draw_add(&u, 6, dx, dy, pw, ph);
            rect_geometry(e, dx, dy, pw, ph);
            mark_dirty(dx, dy, pw, ph);
        }
    }
}

static void raster_mesh(const GpuEvent *ev) {
    Record *e;
    int x0 = ev->area_x0, y0 = ev->area_y0, x1 = ev->area_x1 + 1, y1 = ev->area_y1 + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > r.cols) x1 = r.cols;
    if (y1 > VRAM_H) y1 = VRAM_H;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    e = rec_add(REC_MESH);
    e->x = x0;
    e->y = y0;
    e->w = x1 - x0;
    e->h = y1 - y0;
    e->mesh_slot = ev->w;
    e->mesh_ofs_x = ev->x;
    e->mesh_ofs_y = ev->y;
    mark_dirty(x0, y0, x1 - x0, y1 - y0);
}

static void raster_event(const GpuEvent *ev) {
    if (r.cols > VRAM_W) {
        render_gpu_wide_before(ev); /* a display buffer gets its wide canvas (render_gpu_wide.c) */
    }
    switch (ev->kind) {
    case GPU_EV_TRIANGLE:
        raster_triangle(ev);
        break;
    case GPU_EV_RECT:
        raster_rect(ev);
        break;
    case GPU_EV_SEGMENT:
        raster_segment(ev);
        break;
    case GPU_EV_FILL:
        if (r.raster_depth != NULL && r.depth_dirty && ev->w >= 256 && ev->h >= 200) {
            rec_add(REC_DEPTH_CLEAR);
            r.depth_dirty = 0;
        }
        raster_fill(ev);
        break;
    case GPU_EV_COPY:
        raster_copy(ev);
        break;
    case GPU_EV_LOAD:
        raster_load(ev->x, ev->y, ev->w, ev->h, ev->check_mask);
        break;
    case GPU_EV_POWER_ON:
        memset(r.uploaded, 0xFF, sizeof(r.uploaded));
        raster_load(0, 0, VRAM_W, VRAM_H, 0);
        break;
    case GPU_EV_MESH:
        raster_mesh(ev);
        break;
    case GPU_EV_OTAG:
        if (r.raster_depth != NULL && r.depth_dirty) {
            rec_add(REC_DEPTH_CLEAR);
            r.depth_dirty = 0;
        }
        return;
    }
    if (r.cols > VRAM_W) {
        render_gpu_wide_event(ev); /* its copy in the wide canvas (render_gpu_wide.c), when a display buffer has one */
    }
    render_gpu_tex_event(ev); /* the texture keys, after the units took their replacement (render_gpu_textures.c) */
}

/* ---- For render_gpu_wide.c (render_gpu_wide.h): units drawn into the wide canvas strip ---- */

/* A triangle, rectangle or segment event already moved into the canvas; pair_x0: the drawing area's x0 the per-pair
 * rule keeps (the copy's widened area must not move a span's start inside the picture). */
void render_gpu_unit_event(const GpuEvent *ev, int pair_x0) {
    r.pair_x0 = pair_x0;
    switch (ev->kind) {
    case GPU_EV_TRIANGLE:
        raster_triangle(ev);
        break;
    case GPU_EV_RECT:
        raster_rect(ev);
        break;
    case GPU_EV_SEGMENT:
        raster_segment(ev);
        break;
    case GPU_EV_MESH:
        raster_mesh(ev);
        break;
    default:
        break;
    }
    r.pair_x0 = -1;
}

/* An opaque fill of the target's rectangle (no VRAM wrap: the canvas lies right of the VRAM). */
void render_gpu_unit_fill(int x, int y, int w, int h, u16 color) {
    RasterUnit u;
    Record *e;
    if (!clip(&x, &y, &w, &h)) {
        return;
    }
    memset(&u, 0, sizeof(u));
    u.kind[0] = OP_FILL;
    u.a[0] = color;
    e = draw_add(&u, 6, x, y, w, h);
    rect_geometry(e, x, y, w, h);
    mark_dirty(x, y, w, h);
}

/* The target's w x h pixels at (sx, sy) copied to (dx, dy), as they are at this point of the frame. */
void render_gpu_unit_mirror(int sx, int sy, int dx, int dy, int w, int h) {
    RasterUnit u;
    Record *e;
    if (w <= 0 || h <= 0) {
        return;
    }
    memset(&u, 0, sizeof(u));
    u.kind[0] = OP_COPY;
    u.kind[1] = F_BACKGROUND;
    bg_reason = 4;
    sync_background(sx, sy, w, h);
    u.s2[2] = sx - dx;
    u.s2[3] = sy - dy;
    e = draw_add(&u, 6, dx, dy, w, h);
    rect_geometry(e, dx, dy, w, h);
    mark_dirty(dx, dy, w, h);
}

/* ---- The device ---- */

static void render_release(void) {
    if (r.raster) {
        gpu_set_listener(render_gpu_tex_active() ? render_gpu_tex_event : NULL);
        render_subpixel_stop();
    }
    if (r.device != NULL) {
        size_t f;
        for (f = 0; f < RENDER_INFLIGHT; f++) {
            if (r.inflight[f] != NULL) {
                SDL_ReleaseGPUFence(r.device, r.inflight[f]);
            }
        }
    }
    if (r.device != NULL) {
        render_present_release(r.device); /* the filter's pipelines (render_gpu_present.c) */
    }
    if (r.device != NULL) {
        SDL_GPUTexture *textures[] = { r.target, r.image, r.overlay_tex, r.vram_target, r.background, r.mirror,
                                       r.no_replacement, r.depth_target, r.depth_target_wide, r.raster_depth };
        SDL_GPUTransferBuffer *buffers[] = { r.download, r.upload, r.overlay_upload, r.staging_buf, r.vram_download,
                                             r.mesh_vbuf_upload };
        SDL_GPUGraphicsPipeline *pipes[] = { r.pipe_off, r.pipe_swap, r.pipe_vram_off, r.pipe_vram_swap,
                                             r.pipe_overlay_off, r.pipe_overlay_swap, r.pipe_ghost_off,
                                             r.pipe_raster, r.pipe_raster_depth, r.pipe_mesh3d,
                                             r.pipe_blend[0], r.pipe_blend[1], r.pipe_blend[2], r.pipe_blend[3] };
        SDL_GPUShader *shaders[] = { r.frag, r.vert, r.frag_vram, r.overlay_frag,
                                     r.ghost_vert, r.ghost_frag, r.raster_vert, r.raster_frag,
                                     r.mesh_vert, r.mesh_frag };
        size_t i;
        for (i = 0; i < GPU_MESH_MAX_TEX; i++) {
            if (r.mesh_tex[i] != NULL) {
                SDL_ReleaseGPUTexture(r.device, r.mesh_tex[i]);
            }
        }
        if (r.mesh_vbuf != NULL) {
            SDL_ReleaseGPUBuffer(r.device, r.mesh_vbuf);
        }
        free(r.mesh_cpu_verts);
        for (i = 0; i < GPU_MESH_MAX_SLOTS; i++) {
            free(r.mesh_slots[i].verts);
        }
        for (i = 0; i < SDL_arraysize(textures); i++) {
            if (textures[i] != NULL) {
                SDL_ReleaseGPUTexture(r.device, textures[i]);
            }
        }
        for (i = 0; i < SDL_arraysize(buffers); i++) {
            if (buffers[i] != NULL) {
                SDL_ReleaseGPUTransferBuffer(r.device, buffers[i]);
            }
        }
        for (i = 0; i < 5; i++) {
            if (r.ghost_textures[i] != NULL) {
                SDL_ReleaseGPUTexture(r.device, r.ghost_textures[i]);
            }
            if (r.ghost_uploads[i] != NULL) {
                SDL_ReleaseGPUTransferBuffer(r.device, r.ghost_uploads[i]);
            }
        }
        if (r.sampler != NULL) {
            SDL_ReleaseGPUSampler(r.device, r.sampler);
        }
        if (r.sampler_linear != NULL) {
            SDL_ReleaseGPUSampler(r.device, r.sampler_linear);
        }
        render_gpu_tex_packs_release(r.device);
        for (i = 0; i < SDL_arraysize(pipes); i++) {
            if (pipes[i] != NULL) {
                SDL_ReleaseGPUGraphicsPipeline(r.device, pipes[i]);
            }
        }
        if (r.pipe_ghost_swap != NULL && r.pipe_ghost_swap != r.pipe_ghost_off) {
            SDL_ReleaseGPUGraphicsPipeline(r.device, r.pipe_ghost_swap);
        }
        for (i = 0; i < SDL_arraysize(shaders); i++) {
            if (shaders[i] != NULL) {
                SDL_ReleaseGPUShader(r.device, shaders[i]);
            }
        }
        if (r.window != NULL) {
            SDL_ReleaseWindowFromGPUDevice(r.device, r.window);
        }
        SDL_DestroyGPUDevice(r.device);
    }
    free(r.recs);
    free(r.staging);
    free(r.overlay_buf);
    {
        int i;
        for (i = 0; i < 5; i++) {
            if (r.ghost_software_textures[i] != NULL) {
                SDL_DestroyTexture(r.ghost_software_textures[i]);
            }
            free(r.ghost_software_pixels[i]);
            free(r.ghost_pixels[i]);
        }
    }
    memset(&r, 0, sizeof(r));
}

/* A shader from its SPIR-V or its DXIL (render_gpu_internal.h's RENDER_SHADER), whichever the device takes. */
SDL_GPUShader *render_shader(const unsigned char *spv, size_t spv_size, const unsigned char *dxil, size_t dxil_size,
                             SDL_GPUShaderStage stage, int samplers, int uniforms) {
    SDL_GPUShaderCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.code = r.dxil ? dxil : spv;
    ci.code_size = r.dxil ? dxil_size : spv_size;
    ci.entrypoint = "main";
    ci.format = r.dxil ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV;
    ci.stage = stage;
    ci.num_samplers = (Uint32)samplers;
    ci.num_uniform_buffers = (Uint32)uniforms;
    return SDL_CreateGPUShader(r.device, &ci);
}

SDL_GPUGraphicsPipeline *render_pipeline(SDL_GPUShader *vert, SDL_GPUShader *frag, SDL_GPUTextureFormat format) {
    SDL_GPUGraphicsPipelineCreateInfo ci;
    SDL_GPUColorTargetDescription target;
    memset(&ci, 0, sizeof(ci));
    memset(&target, 0, sizeof(target));
    target.format = format;
    ci.vertex_shader = vert;
    ci.fragment_shader = frag;
    ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    ci.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    ci.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    ci.target_info.color_target_descriptions = &target;
    ci.target_info.num_color_targets = 1;
    return SDL_CreateGPUGraphicsPipeline(r.device, &ci);
}

static SDL_GPUGraphicsPipeline *render_overlay_pipeline(SDL_GPUShader *vert, SDL_GPUShader *frag,
                                                        SDL_GPUTextureFormat format) {
    SDL_GPUGraphicsPipelineCreateInfo ci;
    SDL_GPUColorTargetDescription target;
    memset(&ci, 0, sizeof(ci));
    memset(&target, 0, sizeof(target));
    target.format = format;
    target.blend_state.enable_blend = true;
    target.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    target.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    target.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
    target.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    target.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    target.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    ci.vertex_shader = vert;
    ci.fragment_shader = frag;
    ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    ci.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    ci.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    ci.target_info.color_target_descriptions = &target;
    ci.target_info.num_color_targets = 1;
    return SDL_CreateGPUGraphicsPipeline(r.device, &ci);
}

static SDL_GPUGraphicsPipeline *render_raster_pipeline(SDL_GPUShader *vert, SDL_GPUShader *frag, int has_depth,
                                                       int depth_test) {
    SDL_GPUGraphicsPipelineCreateInfo ci;
    SDL_GPUColorTargetDescription target;
    memset(&ci, 0, sizeof(ci));
    memset(&target, 0, sizeof(target));
    target.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ci.vertex_shader = vert;
    ci.fragment_shader = frag;
    ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    ci.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    ci.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    ci.target_info.color_target_descriptions = &target;
    ci.target_info.num_color_targets = 1;
    if (has_depth) {
        ci.target_info.has_depth_stencil_target = true;
        ci.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        ci.depth_stencil_state.enable_depth_test = depth_test != 0;
        ci.depth_stencil_state.enable_depth_write = depth_test != 0;
        ci.depth_stencil_state.compare_op =
            depth_test ? SDL_GPU_COMPAREOP_GREATER_OR_EQUAL : SDL_GPU_COMPAREOP_ALWAYS;
    }
    return SDL_CreateGPUGraphicsPipeline(r.device, &ci);
}

/* The rasteriser's pipeline for semi-transparency mode abr in the blender (raster_blend): the colour blended, the mask
 * bit in alpha written as the shader gives it. */
static SDL_GPUGraphicsPipeline *render_blend_pipeline(SDL_GPUShader *vert, SDL_GPUShader *frag, int abr,
                                                      int has_depth) {
    SDL_GPUGraphicsPipelineCreateInfo ci;
    SDL_GPUColorTargetDescription target;
    memset(&ci, 0, sizeof(ci));
    memset(&target, 0, sizeof(target));
    target.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    target.blend_state.enable_blend = true;
    target.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE; /* mode 0: the shader gives F / 2 */
    target.blend_state.dst_color_blendfactor = abr == 0 ? SDL_GPU_BLENDFACTOR_CONSTANT_COLOR : SDL_GPU_BLENDFACTOR_ONE;
    target.blend_state.color_blend_op = abr == 2 ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT : SDL_GPU_BLENDOP_ADD;
    target.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    target.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    target.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    ci.vertex_shader = vert;
    ci.fragment_shader = frag;
    ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    ci.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    ci.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    ci.target_info.color_target_descriptions = &target;
    ci.target_info.num_color_targets = 1;
    if (has_depth) {
        ci.target_info.has_depth_stencil_target = true;
        ci.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        ci.depth_stencil_state.enable_depth_test = false;
        ci.depth_stencil_state.enable_depth_write = false;
        ci.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
    }
    return SDL_CreateGPUGraphicsPipeline(r.device, &ci);
}

static SDL_GPUTexture *render_texture(SDL_GPUTextureFormat format, int w, int h, SDL_GPUTextureUsageFlags usage) {
    SDL_GPUTextureCreateInfo ti;
    memset(&ti, 0, sizeof(ti));
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = format;
    ti.usage = usage;
    ti.width = (Uint32)w;
    ti.height = (Uint32)h;
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    return SDL_CreateGPUTexture(r.device, &ti);
}

static SDL_GPUTransferBuffer *render_buffer(SDL_GPUTransferBufferUsage usage, Uint32 size) {
    SDL_GPUTransferBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.usage = usage;
    bi.size = size;
    return SDL_CreateGPUTransferBuffer(r.device, &bi);
}

static int render_fail(char *why, size_t why_size, const char *what) {
    snprintf(why, why_size, "%s: %s", what, SDL_GetError());
    render_release();
    return 0;
}

int render_gpu_open(SDL_Window *window, char *why, size_t why_size) {
    SDL_GPUSamplerCreateInfo si;
    SDL_PropertiesID props;
    SDL_GPUShaderFormat formats;

    if (r.device != NULL) {
        return 1;
    }
    props = SDL_CreateProperties();
    if (props == 0) {
        return render_fail(why, why_size, "SDL_CreateProperties");
    }

    /* Preserve the shader formats and debug setting from SDL_CreateGPUDevice. */
    SDL_SetBooleanProperty(
        props,
        SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN,
        (RENDER_SHADER_FORMATS & SDL_GPU_SHADERFORMAT_SPIRV) != 0
    );
    SDL_SetBooleanProperty(
        props,
        SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXIL_BOOLEAN,
        (RENDER_SHADER_FORMATS & SDL_GPU_SHADERFORMAT_DXIL) != 0
    );
    SDL_SetBooleanProperty(
        props,
        SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN,
        false
    );

    SDL_SetBooleanProperty(
        props,
        SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN,
        false
    );
    SDL_SetBooleanProperty(
        props,
        SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN,
        false
    );

    r.device = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props);

    if (r.device == NULL) {
        return render_fail(why, why_size, "SDL_CreateGPUDeviceWithProperties");
    }
    formats = SDL_GetGPUShaderFormats(r.device) & RENDER_SHADER_FORMATS;
    if (formats == 0) {
        SDL_SetError("the device takes neither SPIR-V nor DXIL");
        return render_fail(why, why_size, "SDL_GetGPUShaderFormats");
    }
    r.dxil = !(formats & SDL_GPU_SHADERFORMAT_SPIRV);
    props = SDL_GetGPUDeviceProperties(r.device);
    snprintf(r.describe, sizeof(r.describe), "%s, %s", SDL_GetGPUDeviceDriver(r.device),
             SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, "unnamed device"));
    if (window != NULL) {
        SDL_GPUPresentMode mode = SDL_GPU_PRESENTMODE_VSYNC;
        if (!SDL_ClaimWindowForGPUDevice(r.device, window)) {
            return render_fail(why, why_size, "SDL_ClaimWindowForGPUDevice");
        }
        r.window = window;
        /* DW3_PRESENT (mailbox, immediate or vsync; Android: the debug.dw3.present property, android_entry.c) forces
         * one: on an Adreno phone mailbox is suspected of freezing the picture while the game runs on. */
        const char *want = getenv(PSXSTACK_GAME_ENV_PREFIX "_PRESENT");
        if (want != NULL && strcmp(want, "vsync") == 0) {
            /* FIFO: every swapchain supports it */
        } else if (want != NULL && strcmp(want, "immediate") == 0 &&
                   SDL_WindowSupportsGPUPresentMode(r.device, window, SDL_GPU_PRESENTMODE_IMMEDIATE)) {
            mode = SDL_GPU_PRESENTMODE_IMMEDIATE;
        } else if (SDL_WindowSupportsGPUPresentMode(r.device, window, SDL_GPU_PRESENTMODE_MAILBOX)) {
            mode = SDL_GPU_PRESENTMODE_MAILBOX;
        } else if (SDL_WindowSupportsGPUPresentMode(r.device, window, SDL_GPU_PRESENTMODE_IMMEDIATE)) {
            mode = SDL_GPU_PRESENTMODE_IMMEDIATE;
        }
        if (!SDL_SetGPUSwapchainParameters(r.device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode)) {
            /* Wine's own vkd3d reports no D3D12_FORMAT_SUPPORT1_DISPLAY, so SDL refuses any composition there: the
             * claim's swapchain stays as it is (SDR, vsync), which presents. */
            mode = SDL_GPU_PRESENTMODE_VSYNC;
        }
        r.swap_format = SDL_GetGPUSwapchainTextureFormat(r.device, window);
        snprintf(r.describe + strlen(r.describe), sizeof(r.describe) - strlen(r.describe), ", %s",
                 mode == SDL_GPU_PRESENTMODE_MAILBOX     ? "mailbox"
                 : mode == SDL_GPU_PRESENTMODE_IMMEDIATE ? "immediate"
                                                         : "vsync");
    }
    r.vert = render_shader(RENDER_SHADER(present_vert), SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
    r.frag = render_shader(RENDER_SHADER(present_frag), SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    r.frag_vram = render_shader(RENDER_SHADER(present_vram_frag), SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    r.overlay_frag = render_shader(RENDER_SHADER(overlay_frag), SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    r.ghost_vert = render_shader(RENDER_SHADER(ghost_vert), SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    r.ghost_frag = render_shader(RENDER_SHADER(ghost_frag), SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 0);
    if (r.vert == NULL || r.frag == NULL || r.frag_vram == NULL || r.overlay_frag == NULL ||
        r.ghost_vert == NULL || r.ghost_frag == NULL) {
        return render_fail(why, why_size, "SDL_CreateGPUShader");
    }
    r.pipe_off = render_pipeline(r.vert, r.frag, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    r.pipe_vram_off = render_pipeline(r.vert, r.frag_vram, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    r.pipe_overlay_off = render_overlay_pipeline(r.vert, r.overlay_frag, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    r.pipe_ghost_off = render_overlay_pipeline(r.ghost_vert, r.ghost_frag, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    if (r.pipe_off == NULL || r.pipe_vram_off == NULL || r.pipe_overlay_off == NULL || r.pipe_ghost_off == NULL) {
        return render_fail(why, why_size, "SDL_CreateGPUGraphicsPipeline");
    }
    if (window != NULL && r.swap_format != SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM) {
        r.pipe_swap = render_pipeline(r.vert, r.frag, r.swap_format);
        r.pipe_vram_swap = render_pipeline(r.vert, r.frag_vram, r.swap_format);
        r.pipe_overlay_swap = render_overlay_pipeline(r.vert, r.overlay_frag, r.swap_format);
        r.pipe_ghost_swap = render_overlay_pipeline(r.ghost_vert, r.ghost_frag, r.swap_format);
        if (r.pipe_swap == NULL || r.pipe_vram_swap == NULL || r.pipe_overlay_swap == NULL || r.pipe_ghost_swap == NULL) {
            return render_fail(why, why_size, "SDL_CreateGPUGraphicsPipeline (swapchain)");
        }
    } else if (window != NULL) {
        r.pipe_ghost_swap = r.pipe_ghost_off;
    }
    memset(&si, 0, sizeof(si));
    si.min_filter = SDL_GPU_FILTER_NEAREST;
    si.mag_filter = SDL_GPU_FILTER_NEAREST;
    si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    r.sampler = SDL_CreateGPUSampler(r.device, &si);
    /* B8G8R8A8: 0xFFRRGGBB in memory is B, G, R, A */
    r.image = render_texture(SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, RENDER_IMAGE_W, RENDER_IMAGE_H,
                             SDL_GPU_TEXTUREUSAGE_SAMPLER);
    r.upload = render_buffer(SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, RENDER_IMAGE_W * RENDER_IMAGE_H * 4);
    if (r.sampler == NULL || r.image == NULL || r.upload == NULL) {
        return render_fail(why, why_size, "the present's texture");
    }
    return 1;
}

int render_gpu_active(void) {
    return r.device != NULL;
}

void render_gpu_ghost_begin(void) {
    int i;

    for (i = 0; i < 5; i++) {
        r.ghost_active[i] = 0;
    }

    if (++r.ghost_frame_serial == 0) {
        r.ghost_frame_serial = 1;
        memset(r.ghost_occlusions, 0, sizeof(r.ghost_occlusions));
    }
    for (i = 0; i < RENDER_GPU_GHOST_OCCLUSIONS; i++) {
        if (r.ghost_occlusions[i].key != NULL &&
            r.ghost_occlusions[i].last_seen_frame < r.ghost_frame_serial) {
            memset(&r.ghost_occlusions[i], 0, sizeof(r.ghost_occlusions[i]));
        }
    }
}

void render_gpu_ghost_clear(int slot) {
    if (slot < 0 || slot >= 5) {
        return;
    }
    r.ghost_active[slot] = 0;
}

void render_gpu_ghost_occlude_rect(const void *key, int x, int y, int w, int h) {
    int i;
    int free_slot = -1;

    if (key == NULL || w <= 0 || h <= 0) {
        return;
    }

    for (i = 0; i < RENDER_GPU_GHOST_OCCLUSIONS; i++) {
        if (r.ghost_occlusions[i].key == key) {
            r.ghost_occlusions[i].x = x;
            r.ghost_occlusions[i].y = y;
            r.ghost_occlusions[i].w = w;
            r.ghost_occlusions[i].h = h;
            r.ghost_occlusions[i].last_seen_frame = r.ghost_frame_serial + 1;
            return;
        }
        if (r.ghost_occlusions[i].key == NULL && free_slot < 0) {
            free_slot = i;
        }
    }

    if (free_slot >= 0) {
        r.ghost_occlusions[free_slot].key = key;
        r.ghost_occlusions[free_slot].x = x;
        r.ghost_occlusions[free_slot].y = y;
        r.ghost_occlusions[free_slot].w = w;
        r.ghost_occlusions[free_slot].h = h;
        r.ghost_occlusions[free_slot].last_seen_frame = r.ghost_frame_serial + 1;
    } else {
        static int full_logs;
        if (port_log_verbose() && full_logs++ < 3) {
            port_log("ghost dialog occlusion: no free rectangle slots");
        }
    }
}

void render_gpu_ghost_clear_occlusion(const void *key) {
    int i;

    if (key == NULL) {
        return;
    }

    for (i = 0; i < RENDER_GPU_GHOST_OCCLUSIONS; i++) {
        if (r.ghost_occlusions[i].key == key) {
            memset(&r.ghost_occlusions[i], 0, sizeof(r.ghost_occlusions[i]));
            return;
        }
    }
}

void render_gpu_ghost_set(int slot, const u8 *rgba, int w, int h, int x, int y) {
    size_t bytes;
    u8 *pixels;

    if (slot < 0 || slot >= 5 || rgba == NULL ||
        w <= 0 || h <= 0 || w > 512 || h > 512) {
        return;
    }

    if ((size_t)w > (size_t)-1 / 4 / (size_t)h) {
        return;
    }
    bytes = (size_t)w * (size_t)h * 4;

    if (bytes > r.ghost_capacity[slot]) {
        pixels = realloc(r.ghost_pixels[slot], bytes);
        if (pixels == NULL) {
            r.ghost_active[slot] = 0;
            return;
        }
        r.ghost_pixels[slot] = pixels;
        r.ghost_capacity[slot] = bytes;
    }

    memcpy(r.ghost_pixels[slot], rgba, bytes);
    r.ghost_width[slot] = w;
    r.ghost_height[slot] = h;
    r.ghost_x[slot] = x;
    r.ghost_y[slot] = y;
    r.ghost_active[slot] = 1;
}

const char *render_gpu_describe(void) {
    return r.device != NULL ? r.describe : "";
}

int render_gpu_raster_start(int scale, char *why, size_t why_size) {
    if (r.device == NULL) {
        snprintf(why, why_size, "no device");
        return 0;
    }
    if (r.raster) {
        return 1;
    }
    r.raster_vert = render_shader(RENDER_SHADER(raster_vert), SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    r.raster_frag = render_shader(RENDER_SHADER(raster_frag), SDL_GPU_SHADERSTAGE_FRAGMENT, 3, 1);
    if (r.raster_vert == NULL || r.raster_frag == NULL) {
        snprintf(why, why_size, "the rasteriser's shaders: %s", SDL_GetError());
        return 0;
    }
    /* The target and its background copy at the scale asked for (2 x 4 bytes x 1024 x 512 per scale squared: 256 MB
     * at 8), or at the largest scale below it that the device can allocate (logged). */
    scale = SDL_clamp(scale, 1, RENDER_MAX_SCALE);
    r.cols = VRAM_W + (render_gpu_wide_enabled() ? RENDER_WIDE_COLS : 0); /* x 1.5 with the wide canvas strip */
    r.pair_x0 = -1;
    for (r.scale = scale; r.scale >= 1; r.scale--) {
        int w = r.cols * r.scale, h = VRAM_H * r.scale;
        r.vram_target = render_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, w, h,
                                       SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        r.background = r.vram_target != NULL
                           ? render_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER)
                           : NULL;
        if (r.background != NULL) {
            break;
        }
        port_log("renderer: gpu: no %dx%d target at internal scale %d (%s)", w, h, r.scale, SDL_GetError());
        if (r.vram_target != NULL) {
            SDL_ReleaseGPUTexture(r.device, r.vram_target);
            r.vram_target = NULL;
        }
    }
    if (r.vram_target == NULL) {
        snprintf(why, why_size, "the rasteriser's target: %s", SDL_GetError());
        return 0;
    }
    if (gpu_depth_on && r.scale > 1) {
        r.raster_depth = render_texture(SDL_GPU_TEXTUREFORMAT_D32_FLOAT, r.cols * r.scale, VRAM_H * r.scale,
                                        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
        if (r.raster_depth == NULL) {
            port_log("renderer: gpu: no depth buffer (%s); continuing without it", SDL_GetError());
        }
    }
    {
        int has_depth = r.raster_depth != NULL;
        r.pipe_raster = render_raster_pipeline(r.raster_vert, r.raster_frag, has_depth, 0);
        if (has_depth) {
            r.pipe_raster_depth = render_raster_pipeline(r.raster_vert, r.raster_frag, 1, 1);
            if (r.pipe_raster_depth == NULL) {
                port_log("renderer: gpu: no depth pipeline (%s); continuing without it", SDL_GetError());
                SDL_ReleaseGPUTexture(r.device, r.raster_depth);
                r.raster_depth = NULL;
                if (r.pipe_raster != NULL) {
                    SDL_ReleaseGPUGraphicsPipeline(r.device, r.pipe_raster);
                }
                has_depth = 0;
                r.pipe_raster = render_raster_pipeline(r.raster_vert, r.raster_frag, 0, 0);
            }
        }
        {
            const char *b = getenv(PSXSTACK_GAME_ENV_PREFIX "_BLEND");
            int abr;
            r.blend = !(b != NULL && strcmp(b, "shader") == 0);
            for (abr = 0; r.blend && abr < 4; abr++) {
                r.pipe_blend[abr] = render_blend_pipeline(r.raster_vert, r.raster_frag, abr, has_depth);
                if (r.pipe_blend[abr] == NULL) {
                    port_log("renderer: gpu: no blend pipeline (%s); semi-transparency from background copies",
                             SDL_GetError());
                    r.blend = 0;
                }
            }
            port_log("renderer: gpu: semi-transparency %s%s", r.blend ? "in the blender" : "from background copies",
                     has_depth ? ", depth buffer on" : "");
        }
    }
    r.mirror = render_texture(SDL_GPU_TEXTUREFORMAT_R16_UINT, VRAM_W, MIRROR_H, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    r.no_replacement = render_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 1, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    {
        SDL_GPUSamplerCreateInfo si;
        memset(&si, 0, sizeof(si));
        si.min_filter = si.mag_filter = SDL_GPU_FILTER_LINEAR;
        si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        si.max_lod = 1000.0f;
        r.sampler_linear = SDL_CreateGPUSampler(r.device, &si);
    }
    r.vram_download = render_buffer(SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, VRAM_W * VRAM_H * 4);
    if (r.pipe_raster == NULL || r.mirror == NULL || r.vram_download == NULL || r.no_replacement == NULL ||
        r.sampler_linear == NULL) {
        snprintf(why, why_size, "the rasteriser's pipeline and textures: %s", SDL_GetError());
        return 0;
    }
    if (r.scale != scale) {
        port_log("renderer: gpu: internal scale %d instead of %d", r.scale, scale);
    }
    r.generation = gpu_stamp_generation();
    memset(r.uploaded, 0xFF, sizeof(r.uploaded));
    memset(r.dirty, 1, sizeof(r.dirty));
    raster_load(0, 0, VRAM_W, VRAM_H, 0); /* the target starts as the VRAM is now */
    r.raster = 1;
    port_log("renderer: gpu: internal scale %d (a %dx%d target)", r.scale, r.cols * r.scale, VRAM_H * r.scale);
    gpu_set_listener(raster_event);
    render_subpixel_start(r.scale);
    return 1;
}

int render_gpu_scale(void) {
    return r.raster ? r.scale : 1;
}

int render_gpu_rasterising(void) {
    return r.raster;
}

void render_gpu_raster_resync(void) {
    if (r.raster) {
        memset(r.uploaded, 0xFF, sizeof(r.uploaded));
        raster_load(0, 0, VRAM_W, VRAM_H, 0);
    }
}

/* ---- Running the frame's units ---- */

/* The recorded units into cb, in order, then the list starts over. */
static void raster_run(SDL_GPUCommandBuffer *cb) {
    SDL_GPURenderPass *pass = NULL;
    SDL_GPUCopyPass *copy = NULL;
    SDL_GPUTexture *bound = NULL; /* the replacement's slot */
    int bound_linear = 0, bound_pipe = 0, scissor_set = 0, depth_clear_pending = 1, frame_has_depth = 0;
    SDL_Rect bound_scissor = { 0, 0, 0, 0 };
    size_t i;

    if (r.raster_depth != NULL) {
        for (i = 0; i < r.nrecs; i++) {
            if (r.recs[i].kind == REC_DRAW && r.recs[i].pipe == PIPE_DEPTH) {
                frame_has_depth = 1;
                break;
            }
        }
    }

    if (r.nstaging > 0) {
        void *map;
        if (r.staging_buf == NULL || r.staging_buf_size < r.nstaging) {
            Uint32 size = r.staging_buf_size ? r.staging_buf_size : 1 << 20;
            while (size < r.nstaging) {
                size *= 2;
            }
            if (r.staging_buf != NULL) {
                SDL_ReleaseGPUTransferBuffer(r.device, r.staging_buf);
            }
            r.staging_buf = render_buffer(SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size);
            r.staging_buf_size = r.staging_buf != NULL ? size : 0;
            if (r.staging_buf == NULL) {
                port_fatal("renderer: gpu: no upload buffer of %u bytes: %s", size, SDL_GetError());
            }
        }
        map = SDL_MapGPUTransferBuffer(r.device, r.staging_buf, true);
        if (map == NULL) {
            port_fatal("renderer: gpu: SDL_MapGPUTransferBuffer: %s", SDL_GetError());
        }
        memcpy(map, r.staging, r.nstaging);
        SDL_UnmapGPUTransferBuffer(r.device, r.staging_buf);
    }
    int mesh_uploaded = 0;
    {
        size_t pack_nverts = 0;
        for (i = 0; i < r.nrecs; i++) {
            if (r.recs[i].kind == REC_MESH) {
                int sid = r.recs[i].mesh_slot;
                if (sid >= 0 && sid < GPU_MESH_MAX_SLOTS) {
                    GpuMeshSlot *ms = &r.mesh_slots[sid];
                    if (ms->active && ms->vert_count > 0 && ms->gpu_vert_count == 0) {
                        size_t need = pack_nverts + (size_t)ms->vert_count;
                        if (need > r.mesh_capverts) {
                            size_t cap = r.mesh_capverts ? r.mesh_capverts * 2 : 16384;
                            PortGpuMeshVert *nv;
                            while (cap < need) cap *= 2;
                            nv = realloc(r.mesh_cpu_verts, cap * sizeof(*nv));
                            if (nv == NULL) {
                                continue;
                            }
                            r.mesh_cpu_verts = nv;
                            r.mesh_capverts = cap;
                        }
                        memcpy(r.mesh_cpu_verts + pack_nverts, ms->verts, (size_t)ms->vert_count * sizeof(*ms->verts));
                        ms->gpu_first_vert = (int)pack_nverts;
                        ms->gpu_vert_count = ms->vert_count;
                        pack_nverts = need;
                    }
                    if (ms->active) {
                        ms->consumed = 1;
                    }
                }
            }
        }
        if (pack_nverts > 0) {
            size_t vbytes = pack_nverts * sizeof(PortGpuMeshVert);
            void *map;
            SDL_GPUTransferBufferLocation tloc;
            SDL_GPUBufferRegion dreg;
            if (r.mesh_vbuf_cap < vbytes) {
                size_t cap = vbytes < 65536 ? 65536 : vbytes * 2;
                SDL_GPUBufferCreateInfo bi;
                if (r.mesh_vbuf != NULL) SDL_ReleaseGPUBuffer(r.device, r.mesh_vbuf);
                if (r.mesh_vbuf_upload != NULL) SDL_ReleaseGPUTransferBuffer(r.device, r.mesh_vbuf_upload);
                memset(&bi, 0, sizeof(bi));
                bi.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
                bi.size = (Uint32)cap;
                r.mesh_vbuf = SDL_CreateGPUBuffer(r.device, &bi);
                r.mesh_vbuf_upload = render_buffer(SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, (Uint32)cap);
                r.mesh_vbuf_cap = (r.mesh_vbuf != NULL && r.mesh_vbuf_upload != NULL) ? cap : 0;
            }
            if (r.mesh_vbuf != NULL && r.mesh_vbuf_upload != NULL && r.mesh_vbuf_cap >= vbytes) {
                map = SDL_MapGPUTransferBuffer(r.device, r.mesh_vbuf_upload, true);
                if (map != NULL) {
                    memcpy(map, r.mesh_cpu_verts, vbytes);
                    SDL_UnmapGPUTransferBuffer(r.device, r.mesh_vbuf_upload);
                    copy = SDL_BeginGPUCopyPass(cb);
                    if (copy != NULL) {
                        memset(&tloc, 0, sizeof(tloc));
                        tloc.transfer_buffer = r.mesh_vbuf_upload;
                        memset(&dreg, 0, sizeof(dreg));
                        dreg.buffer = r.mesh_vbuf;
                        dreg.size = (Uint32)vbytes;
                        SDL_UploadToGPUBuffer(copy, &tloc, &dreg, true);
                        SDL_EndGPUCopyPass(copy);
                        copy = NULL;
                        mesh_uploaded = 1;
                    }
                }
            }
        }
    }
    for (i = 0; i < r.nrecs; i++) {
        const Record *e = &r.recs[i];
        if (e->kind == REC_DEPTH_CLEAR) {
            if (pass != NULL) {
                SDL_EndGPURenderPass(pass);
                pass = NULL;
            }
            depth_clear_pending = 1;
            continue;
        }
        if (e->kind == REC_DRAW) {
            SDL_Rect scissor;
            static RasterGeometry run_geometry[RUN_MAX];
            static RasterUnit run_unit[RUN_MAX];
            size_t j;
            int n = 0;
            if (e->done) {
                continue;
            }
            if (copy != NULL) {
                SDL_EndGPUCopyPass(copy);
                copy = NULL;
            }
            if (pass == NULL) {
                SDL_GPUColorTargetInfo ct;
                SDL_GPUDepthStencilTargetInfo dt;
                SDL_GPUTextureSamplerBinding bind[3];
                memset(&ct, 0, sizeof(ct));
                ct.texture = r.vram_target;
                ct.load_op = SDL_GPU_LOADOP_LOAD;
                ct.store_op = SDL_GPU_STOREOP_STORE;
                if (r.raster_depth != NULL) {
                    memset(&dt, 0, sizeof(dt));
                    dt.texture = r.raster_depth;
                    dt.clear_depth = 0.0f;
                    dt.load_op = !frame_has_depth ? SDL_GPU_LOADOP_DONT_CARE
                                 : depth_clear_pending ? SDL_GPU_LOADOP_CLEAR
                                                       : SDL_GPU_LOADOP_LOAD;
                    dt.store_op = frame_has_depth ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE;
                    dt.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                    dt.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                    depth_clear_pending = 0;
                    pass = SDL_BeginGPURenderPass(cb, &ct, 1, &dt);
                } else {
                    pass = SDL_BeginGPURenderPass(cb, &ct, 1, NULL);
                }
                r.st.passes++;
                SDL_BindGPUGraphicsPipeline(pass, r.pipe_raster);
                bound_pipe = 0;
                if (r.blend) {
                    SDL_FColor half = { 0.5f, 0.5f, 0.5f, 0.5f }; /* mode 0's factors */
                    SDL_SetGPUBlendConstants(pass, half);
                }
                bind[0].texture = r.mirror;
                bind[0].sampler = r.sampler;
                bind[1].texture = r.background;
                bind[1].sampler = r.sampler;
                bind[2].texture = r.no_replacement;
                bind[2].sampler = r.sampler;
                SDL_BindGPUFragmentSamplers(pass, 0, bind, 3);
                bound = NULL;
                scissor_set = 0;
            }
            if (e->pipe != bound_pipe) {
                SDL_GPUTextureSamplerBinding bind[3];
                SDL_GPUGraphicsPipeline *p = e->pipe == PIPE_DEPTH ? r.pipe_raster_depth
                                             : e->pipe ? r.pipe_blend[e->pipe - 1]
                                                       : r.pipe_raster;
                SDL_BindGPUGraphicsPipeline(pass, p);
                bind[0].texture = r.mirror;
                bind[0].sampler = r.sampler;
                bind[1].texture = r.background;
                bind[1].sampler = r.sampler;
                bind[2].texture = r.no_replacement;
                bind[2].sampler = r.sampler;
                SDL_BindGPUFragmentSamplers(pass, 0, bind, 3);
                bound = NULL;
                bound_pipe = e->pipe;
            }
            if (e->replacement != NULL && (e->replacement != bound || e->linear != bound_linear)) {
                SDL_GPUTextureSamplerBinding rb;
                rb.texture = e->replacement;
                rb.sampler = e->linear ? r.sampler_linear : r.sampler;
                SDL_BindGPUFragmentSamplers(pass, 2, &rb, 1);
                bound = e->replacement;
                bound_linear = e->linear;
            }
            scissor.x = e->x * r.scale;
            scissor.y = e->y * r.scale;
            scissor.w = e->w * r.scale;
            scissor.h = e->h * r.scale;
            if (!scissor_set || scissor.x != bound_scissor.x || scissor.y != bound_scissor.y ||
                scissor.w != bound_scissor.w || scissor.h != bound_scissor.h) {
                SDL_SetGPUScissor(pass, &scissor);
                bound_scissor = scissor;
                scissor_set = 1;
            }
            /* The run: e, then the draws after it in the same pipeline, under the same scissor, with no replacement
             * or the one bound. A draw whose scissor is disjoint from e's is passed over and keeps its place among
             * the draws left (it writes none of the run's pixels, so the two orders draw the same picture: a
             * widescreen scene draws each primitive into the 4:3 screen and then into the wide canvas); any other
             * draw, or anything else in the list, ends the run. */
            run_geometry[n] = e->geometry;
            run_unit[n++] = e->unit;
            for (j = i + 1; j < r.nrecs && j <= i + RUN_SCAN && n < RUN_MAX; j++) {
                Record *f = &r.recs[j];
                if (f->kind != REC_DRAW) {
                    break;
                }
                if (f->done) {
                    continue;
                }
                if (f->x == e->x && f->y == e->y && f->w == e->w && f->h == e->h && f->pipe == e->pipe &&
                    (f->replacement == NULL || (f->replacement == bound && f->linear == bound_linear))) {
                    run_geometry[n] = f->geometry;
                    run_unit[n++] = f->unit;
                    f->done = 1;
                    continue;
                }
                if (f->x + f->w <= e->x || e->x + e->w <= f->x || f->y + f->h <= e->y || e->y + e->h <= f->y) {
                    continue;
                }
                break;
            }
            SDL_PushGPUVertexUniformData(cb, 0, run_geometry, (Uint32)(n * sizeof(RasterGeometry)));
            SDL_PushGPUFragmentUniformData(cb, 0, run_unit, (Uint32)(n * sizeof(RasterUnit)));
            SDL_DrawGPUPrimitives(pass, 6, (Uint32)n, 0, 0);
            r.st.draws += (unsigned)n;
            r.st.runs++;
            continue;
        }
        if (e->kind == REC_MESH) {
            int sid = e->mesh_slot;
            SDL_GPUTexture *depth_tex = (e->x >= VRAM_W) ? r.depth_target_wide : r.depth_target;
            if (copy != NULL) {
                SDL_EndGPUCopyPass(copy);
                copy = NULL;
            }
            if (pass != NULL) {
                SDL_EndGPURenderPass(pass);
                pass = NULL;
            }
            if (mesh_uploaded && sid >= 0 && sid < GPU_MESH_MAX_SLOTS && r.pipe_mesh3d != NULL &&
                depth_tex != NULL && r.mesh_vbuf != NULL) {
                const GpuMeshSlot *ms = &r.mesh_slots[sid];
                if (ms->active && ms->gpu_vert_count > 0 && ms->tex_id >= 0 && ms->tex_id < GPU_MESH_MAX_TEX &&
                    r.mesh_tex[ms->tex_id] != NULL) {
                    SDL_GPUColorTargetInfo ct;
                    SDL_GPUDepthStencilTargetInfo dt;
                    SDL_GPUTextureSamplerBinding tb;
                    SDL_GPUBufferBinding vb;
                    SDL_Rect scissor;
                    float ubuf[4];
                    SDL_GPURenderPass *mpass;
                    memset(&ct, 0, sizeof(ct));
                    ct.texture = r.vram_target;
                    ct.load_op = SDL_GPU_LOADOP_LOAD;
                    ct.store_op = SDL_GPU_STOREOP_STORE;
                    memset(&dt, 0, sizeof(dt));
                    dt.texture = depth_tex;
                    dt.clear_depth = 1.0f;
                    dt.load_op = ms->clear_depth ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                    dt.store_op = SDL_GPU_STOREOP_STORE;
                    dt.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                    dt.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                    mpass = SDL_BeginGPURenderPass(cb, &ct, 1, &dt);
                    r.st.mesh_passes++;
                    if (mpass != NULL) {
                        SDL_BindGPUGraphicsPipeline(mpass, r.pipe_mesh3d);
                        tb.texture = r.mesh_tex[ms->tex_id];
                        tb.sampler = r.sampler_linear;
                        SDL_BindGPUFragmentSamplers(mpass, 0, &tb, 1);
                        vb.buffer = r.mesh_vbuf;
                        vb.offset = 0;
                        SDL_BindGPUVertexBuffers(mpass, 0, &vb, 1);
                        scissor.x = e->x * r.scale;
                        scissor.y = e->y * r.scale;
                        scissor.w = e->w * r.scale;
                        scissor.h = e->h * r.scale;
                        SDL_SetGPUScissor(mpass, &scissor);
                        ubuf[0] = (float)r.cols;
                        ubuf[1] = (float)VRAM_H;
                        ubuf[2] = (float)e->mesh_ofs_x;
                        ubuf[3] = (float)e->mesh_ofs_y;
                        SDL_PushGPUVertexUniformData(cb, 0, ubuf, sizeof(ubuf));
                        SDL_DrawGPUPrimitives(mpass, (Uint32)ms->gpu_vert_count, 1, (Uint32)ms->gpu_first_vert, 0);
                        SDL_EndGPURenderPass(mpass);
                    }
                }
            }
            continue;
        }
        if (pass != NULL) {
            SDL_EndGPURenderPass(pass);
            pass = NULL;
        }
        if (copy == NULL) {
            copy = SDL_BeginGPUCopyPass(cb);
            r.st.copy_passes++;
        }
        if (e->kind == REC_UPLOAD) {
            r.st.uploads++;
            SDL_GPUTextureTransferInfo src;
            SDL_GPUTextureRegion dst;
            memset(&src, 0, sizeof(src));
            src.transfer_buffer = r.staging_buf;
            src.offset = (Uint32)e->offset;
            src.pixels_per_row = (Uint32)e->w;
            src.rows_per_layer = (Uint32)e->h;
            memset(&dst, 0, sizeof(dst));
            dst.texture = r.mirror;
            dst.x = (Uint32)e->x;
            dst.y = (Uint32)e->y;
            dst.w = (Uint32)e->w;
            dst.h = (Uint32)e->h;
            dst.d = 1;
            SDL_UploadToGPUTexture(copy, &src, &dst, false);
        } else {
            SDL_GPUTextureLocation src, dst;
            memset(&src, 0, sizeof(src));
            memset(&dst, 0, sizeof(dst));
            r.st.copies++;
            src.texture = r.vram_target;
            dst.texture = r.background;
            src.x = dst.x = (Uint32)(e->x * r.scale);
            src.y = dst.y = (Uint32)(e->y * r.scale);
            SDL_CopyGPUTextureToTexture(copy, &src, &dst, (Uint32)(e->w * r.scale), (Uint32)(e->h * r.scale), 1,
                                        false);
        }
    }
    if (pass != NULL) {
        SDL_EndGPURenderPass(pass);
    }
    if (copy != NULL) {
        SDL_EndGPUCopyPass(copy);
    }
    r.nrecs = 0;
    r.nstaging = 0;
    r.depth_dirty = 0;
    for (i = 0; i < GPU_MESH_MAX_SLOTS; i++) {
        GpuMeshSlot *ms = &r.mesh_slots[i];
        if (ms->consumed) {
            ms->active = 0;
            ms->consumed = 0;
            ms->age = 0;
            ms->vert_count = 0;
            ms->gpu_vert_count = 0;
        }
    }
}

static void mesh_slots_age(void) {
    int i;
    for (i = 0; i < GPU_MESH_MAX_SLOTS; i++) {
        GpuMeshSlot *ms = &r.mesh_slots[i];
        if (ms->active && !ms->consumed) {
            if (++ms->age > 1) {
                ms->active = 0;
                ms->age = 0;
                ms->vert_count = 0;
                ms->gpu_vert_count = 0;
            }
        }
    }
}

/* With "heavy" logs, a line a second: the frames' render passes (each one on a tiler GPU loads and stores the whole
 * 1024 scale x 512 scale target), copies, and the time spent waiting on the GPU (fence) and on the swapchain
 * (acquire). Measures the Android reports of a slow internal scale 2 in the battles' techniques. */
static void render_gpu_stat(void) {
    long long now = (long long)SDL_GetTicksNS();
    if (r.st.sec0 == 0) {
        r.st.sec0 = now;
        return;
    }
    if (now - r.st.sec0 < 1000000000LL) {
        return;
    }
    if (port_log_verbose()) {
        unsigned f = r.st.frames ? r.st.frames : 1;
        port_log("renderer: gpu: 1 s: %u frames, %u presents (%u without an image); a frame: %.1f draws in %.1f runs, "
                 "%.1f passes, %.1f mesh "
                 "passes, %.1f copy passes, %.1f uploads, %.1f copies; run %.2f ms, fence wait %.2f ms, acquire "
                 "%.2f ms; copies: semi %.1f, mask %.1f, transfer %.1f, vram copy %.1f, mirror %.1f",
                 r.st.frames, r.st.presents, r.st.null_swaps, (double)r.st.draws / f, (double)r.st.runs / f,
                 (double)r.st.passes / f, (double)r.st.mesh_passes / f,
                 (double)r.st.copy_passes / f, (double)r.st.uploads / f, (double)r.st.copies / f,
                 r.st.run_ns / 1e6 / f, r.st.fence_ns / 1e6 / f, r.st.acquire_ns / 1e6 / f,
                 (double)r.st.bg[0] / f, (double)r.st.bg[1] / f, (double)r.st.bg[2] / f, (double)r.st.bg[3] / f,
                 (double)r.st.bg[4] / f);
    }
    memset(&r.st, 0, sizeof(r.st));
    r.st.sec0 = now;
}

void render_gpu_frame(void) {
    SDL_GPUCommandBuffer *cb;
    SDL_GPUFence **slot;
    long long t0;
    if (!r.raster) {
        return;
    }
    if (r.nrecs == 0) {
        mesh_slots_age();
        return;
    }
    /* The frame RENDER_INFLIGHT frames ago must be done: a run without a window (nothing else waits: no swapchain)
     * never queues more than that, however slow the device. */
    slot = &r.inflight[r.frame++ % RENDER_INFLIGHT];
    r.st.frames++;
    t0 = (long long)SDL_GetTicksNS();
    if (*slot != NULL) {
        SDL_WaitForGPUFences(r.device, true, slot, 1);
        SDL_ReleaseGPUFence(r.device, *slot);
        *slot = NULL;
    }
    r.st.fence_ns += (long long)SDL_GetTicksNS() - t0;
    cb = SDL_AcquireGPUCommandBuffer(r.device);
    if (cb == NULL) {
        port_fatal("renderer: gpu: SDL_AcquireGPUCommandBuffer: %s", SDL_GetError());
    }
    t0 = (long long)SDL_GetTicksNS();
    raster_run(cb);
    r.st.run_ns += (long long)SDL_GetTicksNS() - t0;
    render_gpu_stat();
    mesh_slots_age();
    *slot = SDL_SubmitGPUCommandBufferAndAcquireFence(cb);
    if (*slot == NULL) {
        port_fatal("renderer: gpu: SDL_SubmitGPUCommandBufferAndAcquireFence: %s", SDL_GetError());
    }    if (render_gpu_tex_packs()) {
        render_gpu_tex_packs_frame(r.device); /* the packs' textures past their budget released */
    }
}

int render_gpu_read_vram(u16 *out) {
    SDL_GPUCommandBuffer *cb;
    SDL_GPUCopyPass *copy;
    SDL_GPUTextureRegion region;
    SDL_GPUTextureTransferInfo info;
    SDL_GPUFence *fence;
    const u8 *map;
    int i;

    if (!r.raster || r.scale != 1) {
        return 0;
    }
    cb = SDL_AcquireGPUCommandBuffer(r.device);
    if (cb == NULL) {
        return 0;
    }
    raster_run(cb);
    memset(&region, 0, sizeof(region));
    region.texture = r.vram_target;
    region.w = VRAM_W;
    region.h = VRAM_H;
    region.d = 1;
    memset(&info, 0, sizeof(info));
    info.transfer_buffer = r.vram_download;
    info.pixels_per_row = VRAM_W;
    info.rows_per_layer = VRAM_H;
    copy = SDL_BeginGPUCopyPass(cb);
    SDL_DownloadFromGPUTexture(copy, &region, &info);
    SDL_EndGPUCopyPass(copy);
    fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cb);
    if (fence == NULL) {
        return 0;
    }
    SDL_WaitForGPUFences(r.device, true, &fence, 1);
    SDL_ReleaseGPUFence(r.device, fence);
    map = SDL_MapGPUTransferBuffer(r.device, r.vram_download, false);
    if (map == NULL) {
        return 0;
    }
    for (i = 0; i < VRAM_W * VRAM_H; i++) {
        const u8 *p = map + i * 4; /* R, G, B, A: each channel c << 3, the mask bit in A */
        out[i] = (u16)((p[0] >> 3) | ((p[1] >> 3) << 5) | ((p[2] >> 3) << 10) | (p[3] >= 128 ? 0x8000 : 0));
    }
    SDL_UnmapGPUTransferBuffer(r.device, r.vram_download);
    return 1;
}

/* ---- The present ---- */

/* The image's upload into r.image (a copy pass on cb). */
static int render_upload(SDL_GPUCommandBuffer *cb, const u32 *pixels, int w, int h) {
    SDL_GPUTextureTransferInfo src;
    SDL_GPUTextureRegion dst;
    SDL_GPUCopyPass *copy;
    void *map;

    if (w <= 0 || h <= 0 || w > RENDER_IMAGE_W || h > RENDER_IMAGE_H) {
        return 0;
    }
    map = SDL_MapGPUTransferBuffer(r.device, r.upload, true);
    if (map == NULL) {
        return 0;
    }
    memcpy(map, pixels, (size_t)w * (size_t)h * 4);
    SDL_UnmapGPUTransferBuffer(r.device, r.upload);
    memset(&src, 0, sizeof(src));
    src.transfer_buffer = r.upload;
    src.pixels_per_row = (Uint32)w;
    src.rows_per_layer = (Uint32)h;
    memset(&dst, 0, sizeof(dst));
    dst.texture = r.image;
    dst.w = (Uint32)w;
    dst.h = (Uint32)h;
    dst.d = 1;
    copy = SDL_BeginGPUCopyPass(cb);
    SDL_UploadToGPUTexture(copy, &src, &dst, true);
    SDL_EndGPUCopyPass(copy);
    return 1;
}

/* The present's render pass into `target`: black, then the picture at `rect`: the w x h image, or (vram_xy) the w x h
 * display at that corner of the VRAM target, at the internal scale; `filtered`: through the present filter when one
 * is set (render_gpu_present.c), else nearest. */
static void render_draw(SDL_GPUCommandBuffer *cb, SDL_GPUTexture *target, SDL_GPUGraphicsPipeline *pipe, int w, int h,
                        const int *vram_xy, const int rect[4], int filtered) {
    SDL_GPUColorTargetInfo ct;
    SDL_GPURenderPass *pass;
    SDL_GPUTextureSamplerBinding bind;
    SDL_Rect scissor;
    RenderPresentView u; /* dst, src, disp (cut) as present*.frag.hlsl read them; param for a filter */
    SDL_GPUGraphicsPipeline *filter = filtered ? render_present_pipeline(target != r.target) : NULL;

    memset(&u, 0, sizeof(u));
    u.dst[0] = rect[0];
    u.dst[1] = rect[1];
    u.dst[2] = rect[2];
    u.dst[3] = rect[3];
    u.src[0] = w;
    u.src[1] = h;
    if (vram_xy != NULL) { /* the display at the internal scale, in the 1024 N x 512 N target */
        int wide[2];
        u.src[0] = w * r.scale;
        u.src[1] = h * r.scale;
        u.src[2] = VRAM_W * r.scale;
        u.src[3] = VRAM_H * r.scale;
        u.cut[0] = vram_xy[0] & 1023;
        u.cut[1] = vram_xy[1] & 511;
        u.cut[2] = r.scale;
        if (render_gpu_wide_cut(vram_xy, w, h, wide)) { /* a wide picture: its canvas, right of the VRAM */
            u.src[2] = r.cols * r.scale;
            u.cut[0] = wide[0];
            u.cut[1] = wide[1];
        }
    }
    if (filter != NULL) {
        u.cut[3] = h; /* the display's lines */
        render_present_params(&u);
        if (vram_xy != NULL && render_present_image()) {
            /* a wide picture for a filter of the 1x image (render_gpu_present: the software image is 4:3): its canvas
             * at 1x, every N-th target pixel (a 1x pixel's N x N block's corner) */
            u.src[0] = w;
            u.src[1] = h;
            u.param[3] = (float)r.scale;
        }
        if (rect[2] > 0 && rect[3] > 0) { /* the filter's first pass, if any */
            render_present_prepare(cb, vram_xy != NULL ? r.vram_target : r.image, r.sampler, &u);
        }
    }
    memset(&ct, 0, sizeof(ct));
    ct.texture = target;
    ct.load_op = SDL_GPU_LOADOP_CLEAR;
    ct.store_op = SDL_GPU_STOREOP_STORE;
    ct.clear_color.a = 1.0f;
    pass = SDL_BeginGPURenderPass(cb, &ct, 1, NULL);
    if (rect[2] > 0 && rect[3] > 0) {
        SDL_BindGPUGraphicsPipeline(pass, filter != NULL ? filter : pipe);
        scissor.x = rect[0];
        scissor.y = rect[1];
        scissor.w = rect[2];
        scissor.h = rect[3];
        SDL_SetGPUScissor(pass, &scissor);
        bind.texture = vram_xy != NULL ? r.vram_target : r.image;
        bind.sampler = r.sampler;
        SDL_BindGPUFragmentSamplers(pass, 0, &bind, 1);
        if (filter != NULL) {
            render_present_bind(pass, r.sampler);
        }
        SDL_PushGPUFragmentUniformData(cb, 0, &u,
                                       filter != NULL    ? sizeof(u)
                                       : vram_xy != NULL ? sizeof(Sint32) * 12
                                                         : sizeof(Sint32) * 8);
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    }
    SDL_EndGPURenderPass(pass);
}

/* The rectangle clipped to the output (a window smaller than the image's lines gives video.c's scaled-down rectangle,
 * whose position may round outside). */
static void render_clip(int rect[4], int ow, int oh) {
    if (rect[0] < 0) {
        rect[2] += rect[0];
        rect[0] = 0;
    }
    if (rect[1] < 0) {
        rect[3] += rect[1];
        rect[1] = 0;
    }
    if (rect[0] + rect[2] > ow) {
        rect[2] = ow - rect[0];
    }
    if (rect[1] + rect[3] > oh) {
        rect[3] = oh - rect[1];
    }
}

/* The picture's source on cb: the VRAM target (the units run first) or the uploaded image. 0 on failure. */
static int render_source(SDL_GPUCommandBuffer *cb, const u32 *pixels, int w, int h, const int **vram_xy) {
    if (*vram_xy != NULL && r.raster) {
        raster_run(cb);
        return 1;
    }
    *vram_xy = NULL;
    return render_upload(cb, pixels, w, h);
}


static u8 *render_gpu_ghost_apply_occlusion(int slot) {
    int i;
    int gw = r.ghost_width[slot];
    int gh = r.ghost_height[slot];
    int gx = r.ghost_x[slot];
    int gy = r.ghost_y[slot];
    size_t bytes = (size_t)gw * (size_t)gh * 4u;
    u8 *pixels;

    if (bytes > r.ghost_software_capacity[slot]) {
        pixels = realloc(r.ghost_software_pixels[slot], bytes);
        if (pixels == NULL) {
            return NULL;
        }
        r.ghost_software_pixels[slot] = pixels;
        r.ghost_software_capacity[slot] = bytes;
    }

    pixels = r.ghost_software_pixels[slot];
    memcpy(pixels, r.ghost_pixels[slot], bytes);

    for (i = 0; i < RENDER_GPU_GHOST_OCCLUSIONS; i++) {
        const RenderGhostOcclusion *occlusion = &r.ghost_occlusions[i];
        int left, top, right, bottom, x, y;

        if (occlusion->key == NULL) {
            continue;
        }

        left = occlusion->x - gx;
        top = occlusion->y - gy;
        right = left + occlusion->w;
        bottom = top + occlusion->h;

        if (left < 0) left = 0;
        if (top < 0) top = 0;
        if (right > gw) right = gw;
        if (bottom > gh) bottom = gh;

        if (left >= right || top >= bottom) {
            continue;
        }

        for (y = top; y < bottom; y++) {
            for (x = left; x < right; x++) {
                pixels[((size_t)y * (size_t)gw + (size_t)x) * 4u + 3u] = 0;
            }
        }
    }

    return pixels;
}


/* SDL_Renderer fallback for devices without an SDL_GPU backend. */
void render_gpu_ghost_software(SDL_Renderer *renderer, const SDL_FRect *game_dst, int game_w, int game_h) {
    int i;
    SDL_Rect previous_clip, game_clip;
    int previous_clip_enabled;
    int wide_pad;

    if (renderer == NULL || game_dst == NULL || game_w <= 0 || game_h <= 0 ||
        game_dst->w <= 0.0f || game_dst->h <= 0.0f) {
        return;
    }

    previous_clip_enabled = SDL_RenderClipEnabled(renderer);
    if (previous_clip_enabled) {
        SDL_GetRenderClipRect(renderer, &previous_clip);
    }
    game_clip.x = (int)game_dst->x;
    game_clip.y = (int)game_dst->y;
    game_clip.w = (int)game_dst->w;
    game_clip.h = (int)game_dst->h;
    if (!SDL_SetRenderClipRect(renderer, &game_clip)) {
        return;
    }
    wide_pad = render_gpu_wide_pad();

    for (i = 0; i < 5; i++) {
        int gw, gh, x, y;
        size_t bytes;
        u8 *pixels;
        SDL_FRect dst;
        int j;

        if (!r.ghost_active[i] || r.ghost_pixels[i] == NULL) {
            continue;
        }

        gw = r.ghost_width[i];
        gh = r.ghost_height[i];
        if (gw <= 0 || gh <= 0 || gw > 512 || gh > 512) {
            continue;
        }

        bytes = (size_t)gw * (size_t)gh * 4u;
        if (bytes > r.ghost_software_capacity[i]) {
            pixels = realloc(r.ghost_software_pixels[i], bytes);
            if (pixels == NULL) {
                continue;
            }
            r.ghost_software_pixels[i] = pixels;
            r.ghost_software_capacity[i] = bytes;
        }

        pixels = r.ghost_software_pixels[i];
        memcpy(pixels, r.ghost_pixels[i], bytes);

        /* Apply dialog occlusion to the copy, never to the original RGBA data. */
        for (j = 0; j < RENDER_GPU_GHOST_OCCLUSIONS; j++) {
            const RenderGhostOcclusion *o = &r.ghost_occlusions[j];
            int left, top, right, bottom, px, py;

            if (o->key == NULL) {
                continue;
            }

            left = o->x - r.ghost_x[i];
            top = o->y - r.ghost_y[i];
            right = left + o->w;
            bottom = top + o->h;

            if (left < 0) left = 0;
            if (top < 0) top = 0;
            if (right > gw) right = gw;
            if (bottom > gh) bottom = gh;

            for (py = top; py < bottom; py++) {
                for (px = left; px < right; px++) {
                    pixels[((size_t)py * (size_t)gw + (size_t)px) * 4u + 3u] = 0;
                }
            }
        }

        if (r.ghost_software_textures[i] == NULL ||
            r.ghost_software_width[i] != gw || r.ghost_software_height[i] != gh) {
            if (r.ghost_software_textures[i] != NULL) {
                SDL_DestroyTexture(r.ghost_software_textures[i]);
                r.ghost_software_textures[i] = NULL;
            }

            r.ghost_software_textures[i] =
                SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, gw, gh);
            if (r.ghost_software_textures[i] == NULL) {
                if (port_log_verbose()) {
                    port_log("ghost software texture failed: slot=%d size=%dx%d error=%s",
                             i, gw, gh, SDL_GetError());
                }
                continue;
            }

            SDL_SetTextureBlendMode(r.ghost_software_textures[i], SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(r.ghost_software_textures[i], SDL_SCALEMODE_NEAREST);
            SDL_SetTextureAlphaMod(r.ghost_software_textures[i], 153);
            r.ghost_software_width[i] = gw;
            r.ghost_software_height[i] = gh;
        }

        if (!SDL_UpdateTexture(r.ghost_software_textures[i], NULL, pixels, gw * 4)) {
            continue;
        }

        x = (int)(game_dst->x + (float)(r.ghost_x[i] + wide_pad) * game_dst->w / (float)game_w);
        y = (int)(game_dst->y + (float)r.ghost_y[i] * game_dst->h / (float)game_h);
        dst.x = (float)x;
        dst.y = (float)y;
        dst.w = (float)gw * game_dst->w / (float)game_w;
        dst.h = (float)gh * game_dst->h / (float)game_h;

        SDL_RenderTexture(renderer, r.ghost_software_textures[i], NULL, &dst);
    }

    SDL_SetRenderClipRect(renderer, previous_clip_enabled ? &previous_clip : NULL);
}

static void render_gpu_draw_ghosts(SDL_GPUCommandBuffer *cb, SDL_GPUTexture *swap, Uint32 sw, Uint32 sh,
                                  const int *rect, int game_w, int game_h) {
    int i, uploaded[5] = {0};
    int wide_pad = 0;
    SDL_GPUGraphicsPipeline *pipe;
    SDL_GPUColorTargetInfo target;
    SDL_GPURenderPass *pass;
    SDL_Rect scissor;

    if (game_w <= 0 || game_h <= 0 || rect[2] <= 0 || rect[3] <= 0) {
        return;
    }

    pipe = r.pipe_ghost_swap ? r.pipe_ghost_swap : r.pipe_ghost_off;
    if (pipe == NULL || r.sampler == NULL) {
        static int pipeline_logs;
        if (port_log_verbose() && pipeline_logs++ < 5) {
            port_log("ghost GPU draw skipped: pipeline=%p sampler=%p swap_format=%d error=%s",
                     (void *)pipe, (void *)r.sampler, (int)r.swap_format, SDL_GetError());
        }
        return;
    }

    for (i = 0; i < 5; i++) {
        SDL_GPUTextureTransferInfo src;
        SDL_GPUTextureRegion dst;
        SDL_GPUCopyPass *copy;
        void *mapped;
        size_t bytes;
        int gw, gh;

        if (!r.ghost_active[i] || r.ghost_pixels[i] == NULL) {
            continue;
        }

        gw = r.ghost_width[i];
        gh = r.ghost_height[i];
        if (gw <= 0 || gh <= 0 || gw > 512 || gh > 512) {
            continue;
        }

        if (r.ghost_textures[i] == NULL) {
            r.ghost_textures[i] = render_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 512, 512,
                                                  SDL_GPU_TEXTUREUSAGE_SAMPLER);
        }
        if (r.ghost_uploads[i] == NULL) {
            r.ghost_uploads[i] = render_buffer(SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, 512u * 512u * 4u);
        }
        if (r.ghost_textures[i] == NULL || r.ghost_uploads[i] == NULL) {
            if (port_log_verbose()) {
                port_log("ghost GPU resource failed: slot=%d texture=%p upload=%p error=%s",
                         i, (void *)r.ghost_textures[i], (void *)r.ghost_uploads[i],
                         SDL_GetError());
            }
            continue;
        }

        bytes = (size_t)gw * (size_t)gh * 4u;
        {
            u8 *occluded_pixels = render_gpu_ghost_apply_occlusion(i);

            if (occluded_pixels == NULL) {
                continue;
            }
            mapped = SDL_MapGPUTransferBuffer(r.device, r.ghost_uploads[i], true);
            if (mapped == NULL) {
                if (port_log_verbose()) {
                    port_log("ghost GPU map failed: slot=%d error=%s", i, SDL_GetError());
                }
                continue;
            }
            memcpy(mapped, occluded_pixels, bytes);
        }
        SDL_UnmapGPUTransferBuffer(r.device, r.ghost_uploads[i]);

        memset(&src, 0, sizeof(src));
        src.transfer_buffer = r.ghost_uploads[i];
        src.pixels_per_row = (Uint32)gw;
        src.rows_per_layer = (Uint32)gh;

        memset(&dst, 0, sizeof(dst));
        dst.texture = r.ghost_textures[i];
        dst.w = (Uint32)gw;
        dst.h = (Uint32)gh;
        dst.d = 1;

        copy = SDL_BeginGPUCopyPass(cb);
        if (copy == NULL) {
            if (port_log_verbose()) {
                port_log("ghost GPU copy pass failed: slot=%d error=%s", i, SDL_GetError());
            }
            continue;
        }
        SDL_UploadToGPUTexture(copy, &src, &dst, true);
        SDL_EndGPUCopyPass(copy);
        uploaded[i] = 1;
        {
            static int ghost_upload_logs;
            if (port_log_verbose() && ghost_upload_logs++ < 10) {
                port_log("ghost GPU upload: slot=%d texture=%p size=%dx%d format=%d",
                         i, (void *)r.ghost_textures[i], gw, gh,
                         (int)SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
            }
        }
    }

    for (i = 0; i < 5; i++) {
        if (uploaded[i]) {
            break;
        }
    }
    if (i == 5) {
        static int ghost_no_upload_logs;
        if (port_log_verbose() && ghost_no_upload_logs++ < 5) {
            port_log("ghost GPU: no slots uploaded");
        }
        return;
    }

    wide_pad = render_gpu_wide_pad();

    memset(&target, 0, sizeof(target));
    target.texture = swap;
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    pass = SDL_BeginGPURenderPass(cb, &target, 1, NULL);
    if (pass == NULL) {
        if (port_log_verbose()) {
            port_log("ghost GPU render pass failed: error=%s", SDL_GetError());
        }
        return;
    }

    SDL_BindGPUGraphicsPipeline(pass, pipe);

    scissor.x = rect[0];
    scissor.y = rect[1];
    scissor.w = rect[2];
    scissor.h = rect[3];
    SDL_SetGPUScissor(pass, &scissor);

    for (i = 0; i < 5; i++) {
        SDL_GPUTextureSamplerBinding binding;
        struct {
            float dst[4];
            float viewport[2];
            float uv_scale[2];
        } uniforms;
        float sx, sy;

        if (!uploaded[i]) {
            continue;
        }

        sx = (float)rect[2] / (float)game_w;
        sy = (float)rect[3] / (float)game_h;

        uniforms.dst[0] = (float)rect[0] + (float)(r.ghost_x[i] + wide_pad) * sx;
        uniforms.dst[1] = (float)rect[1] + (float)r.ghost_y[i] * sy;
        uniforms.dst[2] = (float)r.ghost_width[i] * sx;
        uniforms.dst[3] = (float)r.ghost_height[i] * sy;
        uniforms.viewport[0] = (float)sw;
        uniforms.viewport[1] = (float)sh;
        uniforms.uv_scale[0] = (float)r.ghost_width[i] / 512.0f;
        uniforms.uv_scale[1] = (float)r.ghost_height[i] / 512.0f;

        binding.texture = r.ghost_textures[i];
        binding.sampler = r.sampler;
        SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
        SDL_PushGPUVertexUniformData(cb, 0, &uniforms, sizeof(uniforms));
        SDL_DrawGPUPrimitives(pass, 6, 1, 0, 0);
        {
            static int ghost_draw_logs;
            if (port_log_verbose() && ghost_draw_logs++ < 10) {
                port_log("ghost GPU draw: slot=%d pos=(%d,%d) size=%dx%d swap=%ux%u game=%dx%d rect=(%d,%d,%d,%d)",
                         i, r.ghost_x[i], r.ghost_y[i],
                         r.ghost_width[i], r.ghost_height[i],
                         sw, sh, game_w, game_h,
                         rect[0], rect[1], rect[2], rect[3]);
            }
        }
    }

    SDL_EndGPURenderPass(pass);
}

int render_gpu_present(const u32 *pixels, int w, int h, const int *vram_xy, RenderDestFn dest) {
    SDL_GPUCommandBuffer *cb;
    SDL_GPUTexture *swap = NULL;
    Uint32 sw = 0, sh = 0;
    int rect[4] = { 0, 0, 0, 0 }, wide[2];

    if (r.device == NULL || r.window == NULL) {
        return 0;
    }
    if (render_present_image() && vram_xy != NULL && !render_gpu_wide_cut(vram_xy, w, h, wide)) {
        vram_xy = NULL; /* the filter takes the 1x image (the target's units still run every vsync); a wide picture
                           keeps its canvas (render_draw) */
    }
    cb = SDL_AcquireGPUCommandBuffer(r.device);
    if (cb == NULL) {
        goto failed;
    }
    if (!render_source(cb, pixels, w, h, &vram_xy)) {
        SDL_CancelGPUCommandBuffer(cb);
        goto failed;
    }
    {
        long long t0 = (long long)SDL_GetTicksNS();
        int ok = SDL_WaitAndAcquireGPUSwapchainTexture(cb, r.window, &swap, &sw, &sh);
        r.st.acquire_ns += (long long)SDL_GetTicksNS() - t0;
        r.st.presents++;
        if (ok && swap == NULL) {
            r.st.null_swaps++;
        }
        if (!ok) {
            SDL_SubmitGPUCommandBuffer(cb); /* the units recorded into it still run */
            goto failed;
        }
    }
    {
        static int ghost_swap_logs;
        if (port_log_verbose() && ghost_swap_logs++ < 10) {
            port_log("ghost GPU swapchain: swap=%p size=%ux%u device=%p window=%p",
                     (void *)swap, sw, sh, (void *)r.device, (void *)r.window);
        }
    }
    if (swap != NULL) { /* NULL: the window is minimised or occluded; nothing to draw this frame */
        SDL_GPUGraphicsPipeline *pipe = vram_xy != NULL ? (r.pipe_vram_swap ? r.pipe_vram_swap : r.pipe_vram_off)
                                                        : (r.pipe_swap ? r.pipe_swap : r.pipe_off);
        int ow = (int)(sw <= 1280 ? sw : 1280);
        int oh = (int)((long long)sh * ow / (sw > 0 ? sw : 1));
        int grect[4], tr = -1;
        if (oh < 1) {
            oh = 1;
        }
        dest((int)sw, (int)sh, rect);
        render_clip(rect, (int)sw, (int)sh);
        grect[0] = (int)((long long)rect[0] * ow / (sw > 0 ? (int)sw : 1));
        grect[1] = (int)((long long)rect[1] * oh / (sh > 0 ? (int)sh : 1));
        grect[2] = (int)((long long)rect[2] * ow / (sw > 0 ? (int)sw : 1));
        grect[3] = (int)((long long)rect[3] * oh / (sh > 0 ? (int)sh : 1));
        if (r.overlay_buf != NULL || port_touch_draw_rgba(NULL, ow, oh, grect) >= 0) {
            if (r.overlay_buf == NULL || r.overlay_w != ow || r.overlay_h != oh) {
                if (r.overlay_tex != NULL) {
                    SDL_ReleaseGPUTexture(r.device, r.overlay_tex);
                }
                if (r.overlay_upload != NULL) {
                    SDL_ReleaseGPUTransferBuffer(r.device, r.overlay_upload);
                }
                free(r.overlay_buf);
                r.overlay_buf = calloc((size_t)ow * (size_t)oh, sizeof(u32));
                r.overlay_tex = render_texture(SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, ow, oh, SDL_GPU_TEXTUREUSAGE_SAMPLER);
                r.overlay_upload = render_buffer(SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, (Uint32)ow * (Uint32)oh * 4u);
                r.overlay_w = ow;
                r.overlay_h = oh;
            }
            if (r.overlay_buf != NULL && r.overlay_tex != NULL && r.overlay_upload != NULL) {
                tr = port_touch_draw_rgba(r.overlay_buf, ow, oh, grect);
                if (tr > 0) {
                    void *omap = SDL_MapGPUTransferBuffer(r.device, r.overlay_upload, true);
                    if (omap != NULL) {
                        SDL_GPUTextureTransferInfo osrc;
                        SDL_GPUTextureRegion odst;
                        SDL_GPUCopyPass *ocopy;
                        memcpy(omap, r.overlay_buf, (size_t)ow * (size_t)oh * 4u);
                        SDL_UnmapGPUTransferBuffer(r.device, r.overlay_upload);
                        memset(&osrc, 0, sizeof(osrc));
                        osrc.transfer_buffer = r.overlay_upload;
                        osrc.pixels_per_row = (Uint32)ow;
                        osrc.rows_per_layer = (Uint32)oh;
                        memset(&odst, 0, sizeof(odst));
                        odst.texture = r.overlay_tex;
                        odst.w = (Uint32)ow;
                        odst.h = (Uint32)oh;
                        odst.d = 1;
                        ocopy = SDL_BeginGPUCopyPass(cb);
                        SDL_UploadToGPUTexture(ocopy, &osrc, &odst, true);
                        SDL_EndGPUCopyPass(ocopy);
                    } else {
                        tr = -1;
                    }
                }
            }
        }
        render_draw(cb, swap, pipe, w, h, vram_xy, rect, 1);
        render_gpu_draw_ghosts(cb, swap, sw, sh, rect, w, h);
        if (tr >= 0) {
            SDL_GPUGraphicsPipeline *opipe = r.pipe_overlay_swap ? r.pipe_overlay_swap : r.pipe_overlay_off;
            SDL_GPUColorTargetInfo oct;
            SDL_GPURenderPass *opass;
            SDL_GPUTextureSamplerBinding obind;
            SDL_Rect oscissor;
            Sint32 ou[8];
            memset(&oct, 0, sizeof(oct));
            oct.texture = swap;
            oct.load_op = SDL_GPU_LOADOP_LOAD;
            oct.store_op = SDL_GPU_STOREOP_STORE;
            opass = SDL_BeginGPURenderPass(cb, &oct, 1, NULL);
            SDL_BindGPUGraphicsPipeline(opass, opipe);
            oscissor.x = 0;
            oscissor.y = 0;
            oscissor.w = (int)sw;
            oscissor.h = (int)sh;
            SDL_SetGPUScissor(opass, &oscissor);
            obind.texture = r.overlay_tex;
            obind.sampler = r.sampler;
            SDL_BindGPUFragmentSamplers(opass, 0, &obind, 1);
            ou[0] = 0;
            ou[1] = 0;
            ou[2] = (Sint32)sw;
            ou[3] = (Sint32)sh;
            ou[4] = ow;
            ou[5] = oh;
            ou[6] = 0;
            ou[7] = 0;
            SDL_PushGPUFragmentUniformData(cb, 0, ou, sizeof(ou));
            SDL_DrawGPUPrimitives(opass, 3, 1, 0, 0);
            SDL_EndGPURenderPass(opass);
        }
    }
    if (!SDL_SubmitGPUCommandBuffer(cb)) {
        goto failed;
    }
    return 1;
failed:
    if (!r.submit_failed) {
        port_log("renderer: gpu: a frame was not presented: %s", SDL_GetError());
        r.submit_failed = 1;
    }
    return 0;
}

int render_gpu_readback(const u32 *pixels, int w, int h, const int *vram_xy, int ow, int oh, RenderDestFn dest,
                        u32 *out) {
    SDL_GPUCommandBuffer *cb;
    SDL_GPUCopyPass *copy;
    SDL_GPUTextureRegion region;
    SDL_GPUTextureTransferInfo info;
    SDL_GPUFence *fence;
    const void *map;
    int rect[4] = { 0, 0, ow, oh }, wide[2];

    if (r.device == NULL || ow <= 0 || oh <= 0) {
        return 0;
    }
    if (r.target == NULL || r.target_w != ow || r.target_h != oh) {
        if (r.target != NULL) {
            SDL_ReleaseGPUTexture(r.device, r.target);
            SDL_ReleaseGPUTransferBuffer(r.device, r.download);
        }
        r.target = render_texture(SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, ow, oh,
                                  SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        r.download = render_buffer(SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, (Uint32)ow * (Uint32)oh * 4);
        r.target_w = ow;
        r.target_h = oh;
        if (r.target == NULL || r.download == NULL) {
            port_log("renderer: gpu: no %dx%d readback target: %s", ow, oh, SDL_GetError());
            return 0;
        }
    }
    if (dest != NULL && render_present_image() && vram_xy != NULL && !render_gpu_wide_cut(vram_xy, w, h, wide)) {
        vram_xy = NULL; /* a filtered picture from the 1x image, as the window's */
    }
    cb = SDL_AcquireGPUCommandBuffer(r.device);
    if (cb == NULL) {
        return 0;
    }
    if (!render_source(cb, pixels, w, h, &vram_xy)) {
        SDL_CancelGPUCommandBuffer(cb);
        return 0;
    }
    if (dest != NULL) {
        dest(ow, oh, rect);
        render_clip(rect, ow, oh);
    }
    render_draw(cb, r.target, vram_xy != NULL ? r.pipe_vram_off : r.pipe_off, w, h, vram_xy, rect, dest != NULL);
    memset(&region, 0, sizeof(region));
    region.texture = r.target;
    region.w = (Uint32)ow;
    region.h = (Uint32)oh;
    region.d = 1;
    memset(&info, 0, sizeof(info));
    info.transfer_buffer = r.download;
    info.pixels_per_row = (Uint32)ow;
    info.rows_per_layer = (Uint32)oh;
    copy = SDL_BeginGPUCopyPass(cb);
    SDL_DownloadFromGPUTexture(copy, &region, &info);
    SDL_EndGPUCopyPass(copy);
    fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cb);
    if (fence == NULL) {
        return 0;
    }
    SDL_WaitForGPUFences(r.device, true, &fence, 1);
    SDL_ReleaseGPUFence(r.device, fence);
    map = SDL_MapGPUTransferBuffer(r.device, r.download, false);
    if (map == NULL) {
        return 0;
    }
    memcpy(out, map, (size_t)ow * (size_t)oh * 4); /* B, G, R, A bytes: 0xAARRGGBB words, A = 255 */
    SDL_UnmapGPUTransferBuffer(r.device, r.download);
    return 1;
}

void render_gpu_set_filter(const PortFilter *f) {
    char why[256];
    if (r.device == NULL) {
        return;
    }
    if (!render_present_set(r.device, r.vert, r.window != NULL ? r.swap_format : SDL_GPU_TEXTUREFORMAT_INVALID, f, why,
                            sizeof(why))) {
        port_log("renderer: gpu: filter %s unavailable (%s); none", port_filter_names[f->kind], why);
    } else if (f->kind != PORT_FILTER_NONE) {
        port_log("renderer: gpu: filter %s", port_filter_names[f->kind]);
    }
}

void render_gpu_close(void) {
    if (r.device != NULL) {
        SDL_WaitForGPUIdle(r.device);
    }
    render_release();
}

static int gpu_mesh_ensure_pipeline(void) {
    SDL_GPUGraphicsPipelineCreateInfo ci;
    SDL_GPUColorTargetDescription ctd;
    SDL_GPUVertexBufferDescription vbd;
    SDL_GPUVertexAttribute attrs[3];
    int need_wide = r.cols > VRAM_W;
    if (r.pipe_mesh3d != NULL && r.depth_target != NULL && (!need_wide || r.depth_target_wide != NULL)) {
        return 1;
    }
    if (r.mesh_pipe_failed || !r.raster || r.device == NULL) {
        return 0;
    }
    if (r.depth_target == NULL) {
        int w = r.cols * r.scale, h = VRAM_H * r.scale;
        r.depth_target = render_texture(SDL_GPU_TEXTUREFORMAT_D32_FLOAT, w, h, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
        if (r.depth_target == NULL) {
            r.mesh_pipe_failed = 1;
            port_log("renderer: gpu: mesh3d depth target failed: %s", SDL_GetError());
            return 0;
        }
    }
    if (need_wide && r.depth_target_wide == NULL) {
        int w = r.cols * r.scale, h = VRAM_H * r.scale;
        r.depth_target_wide =
            render_texture(SDL_GPU_TEXTUREFORMAT_D32_FLOAT, w, h, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
        if (r.depth_target_wide == NULL) {
            r.mesh_pipe_failed = 1;
            port_log("renderer: gpu: mesh3d wide depth target failed: %s", SDL_GetError());
            return 0;
        }
    }
    if (r.mesh_vert == NULL) {
        r.mesh_vert = render_shader(RENDER_SHADER(mesh3d_vert), SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
        r.mesh_frag = render_shader(RENDER_SHADER(mesh3d_frag), SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 0);
    }
    if (r.mesh_vert == NULL || r.mesh_frag == NULL) {
        r.mesh_pipe_failed = 1;
        port_log("renderer: gpu: mesh3d shaders failed: %s", SDL_GetError());
        return 0;
    }
    if (r.pipe_mesh3d == NULL) {
        memset(&ci, 0, sizeof(ci));
        memset(&ctd, 0, sizeof(ctd));
        memset(&vbd, 0, sizeof(vbd));
        memset(attrs, 0, sizeof(attrs));
        ctd.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        vbd.slot = 0;
        vbd.pitch = sizeof(PortGpuMeshVert);
        vbd.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        attrs[0].location = 0; attrs[0].buffer_slot = 0; attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3; attrs[0].offset = 0;
        attrs[1].location = 1; attrs[1].buffer_slot = 0; attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2; attrs[1].offset = 12;
        attrs[2].location = 2; attrs[2].buffer_slot = 0; attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3; attrs[2].offset = 20;
        ci.vertex_shader = r.mesh_vert;
        ci.fragment_shader = r.mesh_frag;
        ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        ci.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        ci.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        ci.depth_stencil_state.enable_depth_test = true;
        ci.depth_stencil_state.enable_depth_write = true;
        ci.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
        ci.vertex_input_state.vertex_buffer_descriptions = &vbd;
        ci.vertex_input_state.num_vertex_buffers = 1;
        ci.vertex_input_state.vertex_attributes = attrs;
        ci.vertex_input_state.num_vertex_attributes = 3;
        ci.target_info.color_target_descriptions = &ctd;
        ci.target_info.num_color_targets = 1;
        ci.target_info.has_depth_stencil_target = true;
        ci.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        r.pipe_mesh3d = SDL_CreateGPUGraphicsPipeline(r.device, &ci);
        if (r.pipe_mesh3d == NULL) {
            r.mesh_pipe_failed = 1;
            port_log("renderer: gpu: mesh3d pipeline failed: %s", SDL_GetError());
            return 0;
        }
    }
    return 1;
}

int port_gpu_mesh_active(void) {
    return r.raster && gpu_mesh_ensure_pipeline();
}

int port_gpu_mesh_register_tex(int tex_id, int w, int h, const uint8_t *rgba) {
    SDL_GPUTransferBuffer *tb;
    SDL_GPUCommandBuffer *cb;
    SDL_GPUCopyPass *cp;
    SDL_GPUTextureTransferInfo src;
    SDL_GPUTextureRegion dst;
    SDL_GPUTexture *tex;
    int created = 0;
    void *map;
    if (!r.raster || r.device == NULL || tex_id < 0 || tex_id >= GPU_MESH_MAX_TEX || w <= 0 || h <= 0 || rgba == NULL) {
        return 0;
    }
    tex = r.mesh_tex[tex_id];
    if (tex != NULL && (r.mesh_tex_w[tex_id] != w || r.mesh_tex_h[tex_id] != h)) {
        SDL_ReleaseGPUTexture(r.device, tex);
        r.mesh_tex[tex_id] = NULL;
        r.mesh_tex_w[tex_id] = 0;
        r.mesh_tex_h[tex_id] = 0;
        tex = NULL;
    }
    if (tex == NULL) {
        tex = render_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        if (tex == NULL) {
            return 0;
        }
        created = 1;
    }
    tb = render_buffer(SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, (Uint32)(w * h * 4));
    if (tb == NULL) {
        if (created) SDL_ReleaseGPUTexture(r.device, tex);
        return 0;
    }
    map = SDL_MapGPUTransferBuffer(r.device, tb, false);
    if (map == NULL) {
        port_log("renderer: gpu: mesh3d tex map failed: %s", SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(r.device, tb);
        if (created) SDL_ReleaseGPUTexture(r.device, tex);
        return 0;
    }
    memcpy(map, rgba, (size_t)w * (size_t)h * 4);
    SDL_UnmapGPUTransferBuffer(r.device, tb);
    cb = SDL_AcquireGPUCommandBuffer(r.device);
    if (cb == NULL) {
        port_log("renderer: gpu: mesh3d tex command buffer failed: %s", SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(r.device, tb);
        if (created) SDL_ReleaseGPUTexture(r.device, tex);
        return 0;
    }
    cp = SDL_BeginGPUCopyPass(cb);
    if (cp == NULL) {
        port_log("renderer: gpu: mesh3d tex copy pass failed: %s", SDL_GetError());
        SDL_CancelGPUCommandBuffer(cb);
        SDL_ReleaseGPUTransferBuffer(r.device, tb);
        if (created) SDL_ReleaseGPUTexture(r.device, tex);
        return 0;
    }
    memset(&src, 0, sizeof(src));
    src.transfer_buffer = tb;
    src.pixels_per_row = (Uint32)w;
    src.rows_per_layer = (Uint32)h;
    memset(&dst, 0, sizeof(dst));
    dst.texture = tex;
    dst.w = (Uint32)w;
    dst.h = (Uint32)h;
    dst.d = 1;
    SDL_UploadToGPUTexture(cp, &src, &dst, false);
    SDL_EndGPUCopyPass(cp);
    SDL_SubmitGPUCommandBuffer(cb);
    SDL_ReleaseGPUTransferBuffer(r.device, tb);
    r.mesh_tex[tex_id] = tex;
    r.mesh_tex_w[tex_id] = w;
    r.mesh_tex_h[tex_id] = h;
    return 1;
}

int port_gpu_mesh_begin_draw(int tex_id, int clear_depth) {
    int i;
    if (!port_gpu_mesh_active()) {
        return -1;
    }
    for (i = 0; i < GPU_MESH_MAX_SLOTS; i++) {
        if (!r.mesh_slots[i].active) {
            GpuMeshSlot *ms = &r.mesh_slots[i];
            ms->active = 1;
            ms->consumed = 0;
            ms->age = 0;
            ms->tex_id = tex_id;
            ms->clear_depth = clear_depth;
            ms->vert_count = 0;
            ms->gpu_vert_count = 0;
            return i;
        }
    }
    return -1;
}

void port_gpu_mesh_push_tris(int slot_id, const PortGpuMeshVert *verts, int vert_count) {
    GpuMeshSlot *ms;
    int need;
    if (slot_id < 0 || slot_id >= GPU_MESH_MAX_SLOTS || verts == NULL || vert_count <= 0) {
        return;
    }
    ms = &r.mesh_slots[slot_id];
    if (!ms->active) {
        return;
    }
    need = ms->vert_count + vert_count;
    if (need > ms->vert_cap) {
        int cap = ms->vert_cap ? ms->vert_cap * 2 : 1024;
        PortGpuMeshVert *nv;
        while (cap < need) cap *= 2;
        nv = realloc(ms->verts, (size_t)cap * sizeof(*nv));
        if (nv == NULL) {
            return;
        }
        ms->verts = nv;
        ms->vert_cap = cap;
    }
    memcpy(ms->verts + ms->vert_count, verts, (size_t)vert_count * sizeof(*verts));
    ms->vert_count = need;
}
#else
#include "psxstack/port_gpu_mesh.h"
int port_gpu_mesh_active(void) { return 0; }
int port_gpu_mesh_register_tex(int tex_id, int w, int h, const uint8_t *rgba) { (void)tex_id; (void)w; (void)h; (void)rgba; return 0; }
int port_gpu_mesh_begin_draw(int tex_id, int clear_depth) { (void)tex_id; (void)clear_depth; return -1; }
void port_gpu_mesh_push_tris(int slot_id, const PortGpuMeshVert *verts, int vert_count) { (void)slot_id; (void)verts; (void)vert_count; }
#endif
