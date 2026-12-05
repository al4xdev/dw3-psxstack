/* The GLES renderer (M1 of docs/gpu in the game repository): the VRAM as an RGBA8 texture on the Mali-G31, rendered
 * offscreen through EGL on a GBM device, with no window and no DRM master.
 *
 * Why offscreen: taking a window means SDL's KMSDRM swap, which costs 17 ms on this handheld (one 60 Hz frame of
 * waiting, docs/gpu/measurements.txt section 4), while writing the picture into /dev/fb0 costs 0.55-0.77 ms. So the
 * renderer never owns the display: it renders, hands the picture back, and the existing fb0 present shows it.
 *
 * What M1 does, and what it deliberately does not:
 *  - holds the VRAM target (RGBA8, 1024 x 512, one texel per VRAM pixel, alpha = the mask bit);
 *  - follows the shim's transfers (LoadImage, Fill, CopyVRAM) by uploading the rectangles they touched from the
 *    shim's own VRAM, which is exact and costs a dirty rect rather than a reasoning about wrap-around, masks and
 *    overlap. Those three are 0-2 per battle frame (docs/gpu/09), so a real GPU-side transfer buys nothing measurable
 *    yet - M5 turns Fill into a scissored clear and Copy into a blit when the profile asks for it;
 *  - installs itself as a listener that replaces the rasteriser, so the polygons are NOT drawn by the CPU once M2/M3
 *    exist (gpu_set_listener_replaces). Until then it counts them, so a test can see how much is left to implement;
 *  - reads the whole VRAM back (glReadPixels, 10.8 ms, only on a checkpoint) in the shim's 16-bit format.
 *
 * The present (display pass into RGB565, read back, memcpy into /dev/fb0) is M1d and lands with the video wiring. */
#ifdef PSXSTACK_EGL

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <gbm.h>

#include "platform.h"
#include "port_harness.h"
#include "port_runtime.h"
#include "psyq_internal.h"
#include "render_gles.h"

#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

/* Loaded dynamically via dlopen() so --renderer software starts even when libgbm/libEGL are absent. */
static void *gles_so_egl;
static void *gles_so_gl;
static void *gles_so_gbm;

static struct {
    struct gbm_device *(*gbm_create_device)(int fd);
    void (*gbm_device_destroy)(struct gbm_device *gbm);

    EGLBoolean (EGLAPIENTRY *eglBindAPI)(EGLenum api);
    EGLBoolean (EGLAPIENTRY *eglChooseConfig)(EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config);
    EGLContext (EGLAPIENTRY *eglCreateContext)(EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint *attrib_list);
    EGLSurface (EGLAPIENTRY *eglCreatePbufferSurface)(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list);
    EGLBoolean (EGLAPIENTRY *eglDestroyContext)(EGLDisplay dpy, EGLContext ctx);
    EGLBoolean (EGLAPIENTRY *eglDestroySurface)(EGLDisplay dpy, EGLSurface surface);
    EGLDisplay (EGLAPIENTRY *eglGetDisplay)(EGLNativeDisplayType display_id);
    EGLint (EGLAPIENTRY *eglGetError)(void);
    __eglMustCastToProperFunctionPointerType (EGLAPIENTRY *eglGetProcAddress)(const char *procname);
    EGLBoolean (EGLAPIENTRY *eglInitialize)(EGLDisplay dpy, EGLint *major, EGLint *minor);
    EGLBoolean (EGLAPIENTRY *eglMakeCurrent)(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx);
    EGLBoolean (EGLAPIENTRY *eglTerminate)(EGLDisplay dpy);

    void (GL_APIENTRY *glActiveTexture)(GLenum texture);
    void (GL_APIENTRY *glAttachShader)(GLuint program, GLuint shader);
    void (GL_APIENTRY *glBindBuffer)(GLenum target, GLuint buffer);
    void (GL_APIENTRY *glBindFramebuffer)(GLenum target, GLuint framebuffer);
    void (GL_APIENTRY *glBindTexture)(GLenum target, GLuint texture);
    void (GL_APIENTRY *glBindVertexArray)(GLuint array);
    void (GL_APIENTRY *glBlitFramebuffer)(GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1, GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1, GLbitfield mask, GLenum filter);
    void (GL_APIENTRY *glBufferData)(GLenum target, GLsizeiptr size, const void *data, GLenum usage);
    GLenum (GL_APIENTRY *glCheckFramebufferStatus)(GLenum target);
    void (GL_APIENTRY *glCompileShader)(GLuint shader);
    GLuint (GL_APIENTRY *glCreateProgram)(void);
    GLuint (GL_APIENTRY *glCreateShader)(GLenum type);
    void (GL_APIENTRY *glDeleteBuffers)(GLsizei n, const GLuint *buffers);
    void (GL_APIENTRY *glDeleteFramebuffers)(GLsizei n, const GLuint *framebuffers);
    void (GL_APIENTRY *glDeleteProgram)(GLuint program);
    void (GL_APIENTRY *glDeleteShader)(GLuint shader);
    void (GL_APIENTRY *glDeleteTextures)(GLsizei n, const GLuint *textures);
    void (GL_APIENTRY *glDeleteVertexArrays)(GLsizei n, const GLuint *arrays);
    void (GL_APIENTRY *glDisable)(GLenum cap);
    void (GL_APIENTRY *glDrawArrays)(GLenum mode, GLint first, GLsizei count);
    void (GL_APIENTRY *glEnableVertexAttribArray)(GLuint index);
    void (GL_APIENTRY *glFramebufferTexture2D)(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
    void (GL_APIENTRY *glGenBuffers)(GLsizei n, GLuint *buffers);
    void (GL_APIENTRY *glGenFramebuffers)(GLsizei n, GLuint *framebuffers);
    void (GL_APIENTRY *glGenTextures)(GLsizei n, GLuint *textures);
    void (GL_APIENTRY *glGenVertexArrays)(GLsizei n, GLuint *arrays);
    GLint (GL_APIENTRY *glGetAttribLocation)(GLuint program, const GLchar *name);
    void (GL_APIENTRY *glGetProgramiv)(GLuint program, GLenum pname, GLint *params);
    void (GL_APIENTRY *glGetShaderInfoLog)(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *infoLog);
    void (GL_APIENTRY *glGetShaderiv)(GLuint shader, GLenum pname, GLint *params);
    const GLubyte *(GL_APIENTRY *glGetString)(GLenum name);
    GLint (GL_APIENTRY *glGetUniformLocation)(GLuint program, const GLchar *name);
    void (GL_APIENTRY *glLinkProgram)(GLuint program);
    void *(GL_APIENTRY *glMapBufferRange)(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access);
    void (GL_APIENTRY *glReadPixels)(GLint x, GLint y, GLint width, GLint height, GLenum format, GLenum type, void *pixels);
    void (GL_APIENTRY *glShaderSource)(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length);
    void (GL_APIENTRY *glTexImage2D)(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels);
    void (GL_APIENTRY *glTexParameteri)(GLenum target, GLenum pname, GLint param);
    void (GL_APIENTRY *glTexSubImage2D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels);
    void (GL_APIENTRY *glUniform1i)(GLint location, GLint v0);
    GLboolean (GL_APIENTRY *glUnmapBuffer)(GLenum target);
    void (GL_APIENTRY *glUseProgram)(GLuint program);
    void (GL_APIENTRY *glVertexAttribPointer)(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer);
    void (GL_APIENTRY *glViewport)(GLint x, GLint y, GLsizei width, GLsizei height);
} gles_api;

static void *gles_open_so(const char *const *names) {
    for (int i = 0; names[i] != NULL; i++) {
        void *h = dlopen(names[i], RTLD_LAZY | RTLD_LOCAL);
        if (h != NULL) {
            return h;
        }
    }
    return NULL;
}

static int gles_load_egl_gl(char *why, size_t why_size) {
    static const char *const egl_names[] = {"libEGL.so.1", "libEGL.so", "libMali.so", NULL};
    static const char *const gl_names[] = {"libGLESv2.so.2", "libGLESv2.so", "libMali.so", NULL};
    static const char *const gbm_names[] = {"libgbm.so.1", "libgbm.so", "libMali.so", NULL};

    if (gles_so_egl == NULL) {
        gles_so_egl = gles_open_so(egl_names);
    }
    if (gles_so_gl == NULL) {
        gles_so_gl = gles_open_so(gl_names);
    }
    if (gles_so_egl == NULL || gles_so_gl == NULL) {
        snprintf(why, why_size, "libEGL/libGLESv2 unavailable");
        return 0;
    }
    if (gles_so_gbm == NULL) {
        gles_so_gbm = gles_open_so(gbm_names);
    }

#define LOAD_SYM(so, fn) do { \
        *(void **)(&gles_api.fn) = dlsym((so), #fn); \
        if (gles_api.fn == NULL) { \
            snprintf(why, why_size, "missing symbol %s", #fn); \
            return 0; \
        } \
    } while (0)
#define LOAD_GL(fn) do { \
        *(void **)(&gles_api.fn) = dlsym(gles_so_gl, #fn); \
        if (gles_api.fn == NULL && gles_api.eglGetProcAddress != NULL) { \
            *(void **)(&gles_api.fn) = (void *)gles_api.eglGetProcAddress(#fn); \
        } \
        if (gles_api.fn == NULL) { \
            snprintf(why, why_size, "missing GL symbol %s", #fn); \
            return 0; \
        } \
    } while (0)

    if (gles_so_gbm != NULL) {
        *(void **)(&gles_api.gbm_create_device) = dlsym(gles_so_gbm, "gbm_create_device");
        *(void **)(&gles_api.gbm_device_destroy) = dlsym(gles_so_gbm, "gbm_device_destroy");
    }

    LOAD_SYM(gles_so_egl, eglBindAPI);
    LOAD_SYM(gles_so_egl, eglChooseConfig);
    LOAD_SYM(gles_so_egl, eglCreateContext);
    LOAD_SYM(gles_so_egl, eglCreatePbufferSurface);
    LOAD_SYM(gles_so_egl, eglDestroyContext);
    LOAD_SYM(gles_so_egl, eglDestroySurface);
    LOAD_SYM(gles_so_egl, eglGetDisplay);
    LOAD_SYM(gles_so_egl, eglGetError);
    LOAD_SYM(gles_so_egl, eglGetProcAddress);
    LOAD_SYM(gles_so_egl, eglInitialize);
    LOAD_SYM(gles_so_egl, eglMakeCurrent);
    LOAD_SYM(gles_so_egl, eglTerminate);

    LOAD_GL(glActiveTexture);
    LOAD_GL(glAttachShader);
    LOAD_GL(glBindBuffer);
    LOAD_GL(glBindFramebuffer);
    LOAD_GL(glBindTexture);
    LOAD_GL(glBindVertexArray);
    LOAD_GL(glBlitFramebuffer);
    LOAD_GL(glBufferData);
    LOAD_GL(glCheckFramebufferStatus);
    LOAD_GL(glCompileShader);
    LOAD_GL(glCreateProgram);
    LOAD_GL(glCreateShader);
    LOAD_GL(glDeleteBuffers);
    LOAD_GL(glDeleteFramebuffers);
    LOAD_GL(glDeleteProgram);
    LOAD_GL(glDeleteShader);
    LOAD_GL(glDeleteTextures);
    LOAD_GL(glDeleteVertexArrays);
    LOAD_GL(glDisable);
    LOAD_GL(glDrawArrays);
    LOAD_GL(glEnableVertexAttribArray);
    LOAD_GL(glFramebufferTexture2D);
    LOAD_GL(glGenBuffers);
    LOAD_GL(glGenFramebuffers);
    LOAD_GL(glGenTextures);
    LOAD_GL(glGenVertexArrays);
    LOAD_GL(glGetAttribLocation);
    LOAD_GL(glGetProgramiv);
    LOAD_GL(glGetShaderInfoLog);
    LOAD_GL(glGetShaderiv);
    LOAD_GL(glGetString);
    LOAD_GL(glGetUniformLocation);
    LOAD_GL(glLinkProgram);
    LOAD_GL(glMapBufferRange);
    LOAD_GL(glReadPixels);
    LOAD_GL(glShaderSource);
    LOAD_GL(glTexImage2D);
    LOAD_GL(glTexParameteri);
    LOAD_GL(glTexSubImage2D);
    LOAD_GL(glUniform1i);
    LOAD_GL(glUnmapBuffer);
    LOAD_GL(glUseProgram);
    LOAD_GL(glVertexAttribPointer);
    LOAD_GL(glViewport);
#undef LOAD_SYM
#undef LOAD_GL
    return 1;
}

#define gbm_create_device        gles_api.gbm_create_device
#define gbm_device_destroy       gles_api.gbm_device_destroy
#define eglBindAPI               gles_api.eglBindAPI
#define eglChooseConfig          gles_api.eglChooseConfig
#define eglCreateContext         gles_api.eglCreateContext
#define eglCreatePbufferSurface  gles_api.eglCreatePbufferSurface
#define eglDestroyContext        gles_api.eglDestroyContext
#define eglDestroySurface        gles_api.eglDestroySurface
#define eglGetDisplay            gles_api.eglGetDisplay
#define eglGetError              gles_api.eglGetError
#define eglGetProcAddress        gles_api.eglGetProcAddress
#define eglInitialize            gles_api.eglInitialize
#define eglMakeCurrent           gles_api.eglMakeCurrent
#define eglTerminate             gles_api.eglTerminate
#define glActiveTexture          gles_api.glActiveTexture
#define glAttachShader           gles_api.glAttachShader
#define glBindBuffer             gles_api.glBindBuffer
#define glBindFramebuffer        gles_api.glBindFramebuffer
#define glBindTexture            gles_api.glBindTexture
#define glBindVertexArray        gles_api.glBindVertexArray
#define glBlitFramebuffer        gles_api.glBlitFramebuffer
#define glBufferData             gles_api.glBufferData
#define glCheckFramebufferStatus gles_api.glCheckFramebufferStatus
#define glCompileShader          gles_api.glCompileShader
#define glCreateProgram          gles_api.glCreateProgram
#define glCreateShader           gles_api.glCreateShader
#define glDeleteBuffers          gles_api.glDeleteBuffers
#define glDeleteFramebuffers     gles_api.glDeleteFramebuffers
#define glDeleteProgram          gles_api.glDeleteProgram
#define glDeleteShader           gles_api.glDeleteShader
#define glDeleteTextures         gles_api.glDeleteTextures
#define glDeleteVertexArrays     gles_api.glDeleteVertexArrays
#define glDisable                gles_api.glDisable
#define glDrawArrays             gles_api.glDrawArrays
#define glEnableVertexAttribArray gles_api.glEnableVertexAttribArray
#define glFramebufferTexture2D   gles_api.glFramebufferTexture2D
#define glGenBuffers             gles_api.glGenBuffers
#define glGenFramebuffers        gles_api.glGenFramebuffers
#define glGenTextures            gles_api.glGenTextures
#define glGenVertexArrays        gles_api.glGenVertexArrays
#define glGetAttribLocation      gles_api.glGetAttribLocation
#define glGetProgramiv           gles_api.glGetProgramiv
#define glGetShaderInfoLog       gles_api.glGetShaderInfoLog
#define glGetShaderiv            gles_api.glGetShaderiv
#define glGetString              gles_api.glGetString
#define glGetUniformLocation     gles_api.glGetUniformLocation
#define glLinkProgram            gles_api.glLinkProgram
#define glMapBufferRange         gles_api.glMapBufferRange
#define glReadPixels             gles_api.glReadPixels
#define glShaderSource           gles_api.glShaderSource
#define glTexImage2D             gles_api.glTexImage2D
#define glTexParameteri          gles_api.glTexParameteri
#define glTexSubImage2D          gles_api.glTexSubImage2D
#define glUniform1i              gles_api.glUniform1i
#define glUnmapBuffer            gles_api.glUnmapBuffer
#define glUseProgram             gles_api.glUseProgram
#define glVertexAttribPointer    gles_api.glVertexAttribPointer
#define glViewport               gles_api.glViewport

#define VRAM_W 1024
#define VRAM_H 512

static int gles_fd = -1;
static struct gbm_device *gles_gbm;
static EGLDisplay gles_dpy = EGL_NO_DISPLAY;
static EGLSurface gles_surf = EGL_NO_SURFACE;
static EGLContext gles_ctx = EGL_NO_CONTEXT;
static GLuint gles_vram;   /* the target: one texel per VRAM pixel, drawn into and sampled from the copy */
static GLuint gles_fbo;
static GLuint gles_read;   /* the read copy the future batch shader samples: a texture cannot be both */
static GLuint gles_read_fbo;
static int gles_open;
static int gles_rasterising;
static char gles_what[96];

/* What the listener was asked to draw but cannot yet: the M2/M3/M4 work, counted so a test can report it. */
static unsigned gles_ev_count[8];
static unsigned gles_undrawn_gouraud, gles_undrawn_semi, gles_undrawn_dither;
static unsigned long gles_uploaded; /* pixels uploaded from the shim's VRAM since the start (logged by the check) */

/* The batch the drawing accumulates in (M2: untextured rectangles). It flushes when the state a draw depends on
 * changes - the drawing area (a scissor) and the mask flags - or when the vertex buffer fills, which is the same rule
 * the reference uses (gpu_hw.cpp:4280-4289). One draw call costs 11.2 us on this handheld, so a batch of one primitive
 * per call is not an option (docs/gpu/09 measures ~110 batches for ~1060 primitives per battle frame). */
typedef struct {
    float x, y;      /* VRAM pixel coordinates */
    float r, g, b;   /* the colour, 0..255 (what the shim's modulation multiplies by) */
    float mask;      /* 1.0 marks the pixel, 0.0 leaves it clear */
    float u, v;      /* texture coordinates in texels, already in the page's space */
    float page_x, page_y;      /* the texture page's corner in the VRAM */
    float clut_x, clut_y;      /* the CLUT's first entry */
    float win_x, win_y, win_z, win_w; /* the texture window: u_and, u_or, v_and, v_or */
    float flags;     /* depth - 1: 0 four-bit, 1 eight-bit, 2 fifteen-bit, 3 untextured */
    float raw;       /* 1: the texel as it is, 0: modulated by the colour */
    /* The four things the shader would otherwise take from a uniform, and the drawing area it would take from the
     * scissor. A uniform or a scissor is state of the *batch*, so every change of it ends the draw - and a battle frame
     * changes one of them ~80 times. As vertex data they cost nothing and the frame is one draw. */
    float semi;      /* 0 opaque, 1..4 the PS1's modes 0..3 */
    float check;     /* the mask test */
    float gouraud;   /* the 8-bit pipeline (dither and Gouraud shading) */
    float dither;
    float ax0, ay0, ax1, ay1; /* the drawing area, inclusive, in VRAM pixels */
} GlesVertex;

#define GLES_BATCH_MAX 16384
static GlesVertex gles_batch[GLES_BATCH_MAX];
static int gles_batch_n;
static GLuint gles_prog_flat, gles_prog_tex, gles_vbo, gles_vbo_points;
/* One vertex array object per pipeline, holding the attribute setup: re-issuing the pointers and their enables for every
 * batch was ~14 of the ~25 API calls a batch cost. */
static GLuint gles_vao_tex, gles_vao_points;
static GLint gles_loc_pos = -1, gles_loc_col = -1; /* the flat program's */
static struct {
    GLint pos, col, uv, page, win, flags, state, area, vram;
} gles_tex_loc;
static int gles_batch_textured; /* the kind of primitives in the batch: the two programs cannot mix */
/* The primitive being packed: its state goes into every vertex it emits. */
static int gles_cur_state[4];      /* semi, check, gouraud, dither */
static int gles_cur_area[4] = {0, 0, VRAM_W - 1, VRAM_H - 1};

/* Line segments. The PS1's stepping is the emulator's own (gpu_segment_walk), so the pixels are enumerated on the CPU
 * and drawn as points with their colour - what the SDL3 renderer does too (render_gpu.c raster_segment). It is the one
 * place where the CPU still touches pixels, and at the few hundred segments a 2D frame has it is a few thousand points,
 * not a span loop. */
#define GLES_POINTS_MAX 16384
static GlesVertex gles_points[GLES_POINTS_MAX];
static int gles_points_n;
static int gles_points_mask;

/* DW3_GLES_LOG=1: once a second, where a frame's milliseconds go. A battle frame is ~19 ms of a 20 ms budget, so "the
 * renderer is slow" is not an instrument: the listener (vertex building), the flush (draw submission), the read copy
 * (the blit that makes the drawn pixels sampleable) and the present (its own split, in render_gles_read_display) are
 * timed apart, and whatever is left of the frame is the game's own CPU time. */
static int gles_log_on = -1;
/* The timer is the ARM generic counter (port_gpu_cycles, a register read) and not port_clock_ns: on this handheld the
 * latter is a clock_gettime the vDSO does not answer, so it cost ~3 us a call - and the listener took two per event,
 * 3300 a frame, which read as "the listener is 14 ms" when it was the instrument measuring itself. */
static double gles_ns_per_cycle;
static long long gles_t_listen, gles_t_flush, gles_t_rsync, gles_t_frame;
/* The listener's time by event kind (GpuEventKind). One number for all of them said "the listener is 14 ms a frame" and
 * left the next question unasked - the same mistake the undrawn counter made before it had reasons. */
static long long gles_t_kind[8];
static unsigned gles_n_kind[8];
static long long gles_log_sec;
static unsigned gles_n_listen, gles_n_flush, gles_n_draw, gles_n_frame;

static int gles_logging(void) {
    if (gles_log_on < 0) {
        const char *env = getenv("DW3_GLES_LOG");

        gles_log_on = env != NULL && env[0] == '1';
        if (gles_log_on) {
            /* The cycles of a piece of wall time, so the totals can be printed in milliseconds. */
            long long ns0 = (long long)port_clock_ns();
            unsigned long long c0 = port_gpu_cycles();
            long long ns1 = ns0;
            unsigned long long c1;

            while (ns1 - ns0 < 2000000LL) {
                ns1 = (long long)port_clock_ns();
            }
            c1 = port_gpu_cycles();
            gles_ns_per_cycle = c1 > c0 ? (double)(ns1 - ns0) / (double)(c1 - c0) : 1.0;
        }
    }
    return gles_log_on;
}

/* Cycles as milliseconds, averaged over the frames of the window. */
static double gles_ms(long long cycles, double frames) {
    return (double)cycles * gles_ns_per_cycle / frames / 1e6;
}

/* Called at the end of the frame, with the frame's own time already accumulated. The averages are per frame, so the
 * listener and the flush read as shares of one frame even though they are called per primitive. */
static void gles_log_tick(void) {
    long long now;

    if (!gles_logging()) {
        return;
    }
    now = (long long)port_gpu_cycles();
    if (gles_log_sec == 0) {
        gles_log_sec = now;
        return;
    }
    if ((double)(now - gles_log_sec) * gles_ns_per_cycle < 1e9) {
        return;
    }
    if (gles_n_frame > 0) {
        double n = (double)gles_n_frame;

        port_log("gles: per frame over %u vsyncs: listener %.2f ms (%u calls), flush %.2f ms (%u flushes, %u draws), "
                 "read copy %.2f ms, frame %.2f ms; present separate",
                 gles_n_frame, gles_ms(gles_t_listen, n), gles_n_listen,
                 gles_ms(gles_t_flush, n), gles_n_flush, gles_n_draw,
                 gles_ms(gles_t_rsync, n), gles_ms(gles_t_frame, n));
        port_log("gles: the listener by kind: tri %.2f ms (%u), rect %.2f ms (%u), seg %.2f ms (%u), fill %.2f ms (%u), "
                 "copy %.2f ms (%u), load %.2f ms (%u), power %.2f ms (%u)",
                 gles_ms(gles_t_kind[GPU_EV_TRIANGLE], n), gles_n_kind[GPU_EV_TRIANGLE],
                 gles_ms(gles_t_kind[GPU_EV_RECT], n), gles_n_kind[GPU_EV_RECT],
                 gles_ms(gles_t_kind[GPU_EV_SEGMENT], n), gles_n_kind[GPU_EV_SEGMENT],
                 gles_ms(gles_t_kind[GPU_EV_FILL], n), gles_n_kind[GPU_EV_FILL],
                 gles_ms(gles_t_kind[GPU_EV_COPY], n), gles_n_kind[GPU_EV_COPY],
                 gles_ms(gles_t_kind[GPU_EV_LOAD], n), gles_n_kind[GPU_EV_LOAD],
                 gles_ms(gles_t_kind[GPU_EV_POWER_ON], n), gles_n_kind[GPU_EV_POWER_ON]);
    }
    gles_log_sec = now;
    gles_t_listen = gles_t_flush = gles_t_rsync = gles_t_frame = 0;
    gles_n_listen = gles_n_flush = gles_n_draw = gles_n_frame = 0;
    memset(gles_t_kind, 0, sizeof(gles_t_kind));
    memset(gles_n_kind, 0, sizeof(gles_n_kind));
}

static void gles_point(void *ctx, int x, int y, int r, int g, int b) {
    GlesVertex *v;

    (void)ctx;
    if (gles_points_n >= GLES_POINTS_MAX) {
        return;
    }
    v = &gles_points[gles_points_n++];
    memset(v, 0, sizeof(*v));
    v->x = (float)x;
    v->y = (float)y;
    v->r = (float)r;
    v->g = (float)g;
    v->b = (float)b;
    v->mask = gles_points_mask ? 1.0f : 0.0f;
}

static void gles_flush_points(void) {
    GLsizei n = (GLsizei)gles_points_n;

    if (n <= 0) {
        return;
    }
    glUseProgram(gles_prog_flat);
    glBindVertexArray(gles_vao_points);
    glBindBuffer(GL_ARRAY_BUFFER, gles_vbo_points);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)n * sizeof(GlesVertex)), gles_points, GL_STREAM_DRAW);
    glBindFramebuffer(GL_FRAMEBUFFER, gles_fbo);
    glDrawArrays(GL_POINTS, 0, n);
    glBindVertexArray(0);
    gles_n_draw++;
    gles_points_n = 0;
}
static int gles_drawn[4];          /* what the target has drawn since the read copy was last refreshed */
static int gles_replace = 1;  /* the listener draws instead of the software rasteriser (--renderer gles) */
static int gles_off_flat;     /* DW3_GLES_NOFLAT=1: untextured primitives are counted, not drawn (bisecting) */
static int gles_off_tex;      /* DW3_GLES_NOTEX=1: textured ones */
static int gles_off_env = -1;
static long gles_trace = -1;  /* DW3_GLES_TRACE=<frame>: log every rectangle of that frame (bisecting) */

/* 5-5-5-1 to 8-8-8-8, the packing the target holds: r, g, b scaled from 5 bits, alpha the mask bit. Scaled by 255/31
 * with rounding, which is what makes the round trip exact (docs/gpu/02). */
static void gles_expand(const u16 *src, int stride, int x, int y, int w, int h, u8 *dst) {
    int i, j;

    for (j = 0; j < h; j++) {
        const u16 *row = src + (size_t)(y + j) * (size_t)stride + x;
        u8 *out = dst + (size_t)j * (size_t)w * 4;

        for (i = 0; i < w; i++) {
            unsigned v = row[i];

            out[i * 4 + 0] = (u8)((((v >> 0) & 31) * 255 + 15) / 31);
            out[i * 4 + 1] = (u8)((((v >> 5) & 31) * 255 + 15) / 31);
            out[i * 4 + 2] = (u8)((((v >> 10) & 31) * 255 + 15) / 31);
            out[i * 4 + 3] = (u8)(((v >> 15) & 1) ? 255 : 0);
        }
    }
}

static int gles_upload_rect(int x, int y, int w, int h) {
    const u16 *vram = gpu_vram_pixels();
    int stride = gpu_vram_stride();
    u8 *rgba;

    if (w <= 0 || h <= 0) {
        return 1;
    }
    rgba = malloc((size_t)w * (size_t)h * 4);
    if (rgba == NULL) {
        return 0;
    }
    gles_expand(vram, stride, x, y, w, h, rgba);
    gles_uploaded += (unsigned long)w * (unsigned long)h;
    glBindTexture(GL_TEXTURE_2D, gles_vram);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    free(rgba);
    return 1;
}

/* The flat (untextured) rectangle shader: one colour per primitive, no blending, no dithering, the mask bit in alpha.
 * GLSL ES 1.00 on purpose - the blob gives an ES 3.2 context whatever is asked (docs/gpu/06), and a 1.00 shader is
 * what a plain ES 2.0 device would also take. */
static const char *GLES_FLAT_VS =
    "attribute vec2 a_pos;\n"
    "attribute vec4 a_col;\n" /* rgb + the mask bit in a */
    "varying vec4 v_col;\n"
    "void main() {\n"
    "  v_col = a_col;\n"
    "  /* a VRAM pixel centre in clip space: 1024 wide, 512 tall, row 0 at the bottom of the target */\n"
    "  gl_Position = vec4((a_pos.x + 0.5) / 512.0 - 1.0, (a_pos.y + 0.5) / 256.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char *GLES_FLAT_FS =
    "precision highp float;\n"
    "varying vec4 v_col;\n"
    /* The PS1 quantises an untextured pixel to 5 bits: the shim's `c >> 3` (gpu.c gpu_pixel). Writing the 8-bit colour
     * straight through left every pixel one step off (31 became 4 of 31 instead of 3), which is what the VRAM check
     * reported before this line existed. */
    "void main() {\n"
    "  vec3 c5 = min(floor(v_col.rgb / 8.0), vec3(31.0));\n"
    "  gl_FragColor = vec4(floor(c5 * 8.22580645 + 0.5) / 255.0, v_col.a);\n"
    "}\n";

/* The textured shader. Written for ES 3.00 on purpose: this device gives an ES 3.2 context whatever is asked for
 * (docs/gpu/06), and with integers the PS1's texture path becomes a transcription instead of a trick - the 4-bit and
 * 8-bit index extraction, the texture window's (u & and) | or and the mask bit are the hardware's operations, and
 * texelFetch removes any sampling precision doubt.
 *
 *   texel  = VRAM[page + windowed(u, v)]: 4-bit or 8-bit through the CLUT, or 15-bit direct
 *   texel 0x0000 -> the pixel is not drawn (the PS1's "transparent texel")
 *   5-bit output -> raw: the texel; else (texel * vertex colour) >> 7, clamped to 31
 *   mask bit     -> the texel's bit 15, or 1 with set-mask
 *
 * The target stores 8 bits per channel, so a 5-bit value v is written as round(v * 255 / 31), which the readback maps
 * back to exactly v (docs/gpu/02). */
static const char *GLES_TEX_VS =
    "#version 300 es\n"
    "in vec2 a_pos;\n"
    "in vec4 a_col;\n"    /* rgb 0..255, a the mask bit */
    "in vec2 a_uv;\n"
    "in vec4 a_page;\n"   /* page x, page y, clut x, clut y */
    "in vec4 a_win;\n"    /* u_and, u_or, v_and, v_or */
    "in vec2 a_flags;\n"  /* x: depth (0 4-bit, 1 8-bit, 2 15-bit, 3 untextured); y: raw */
    "in vec4 a_state;\n"  /* semi mode, the mask test, the 8-bit pipeline, dither */
    "in vec4 a_area;\n"   /* the drawing area: x0, y0, x1, y1, inclusive */
    "out vec4 v_col;\n"
    "out vec2 v_uv;\n"
    "flat out ivec4 v_page;\n"
    "flat out ivec4 v_win;\n"
    "flat out ivec2 v_flags;\n"
    "flat out ivec4 v_state;\n"
    "flat out ivec4 v_area;\n"
    "void main() {\n"
    "  v_col = a_col;\n"
    "  v_uv = a_uv;\n"
    "  v_page = ivec4(a_page + 0.5);\n"
    "  v_win = ivec4(a_win + 0.5);\n"
    "  v_flags = ivec2(a_flags + 0.5);\n"
    "  v_state = ivec4(a_state + 0.5);\n"
    "  v_area = ivec4(a_area + 0.5);\n"
    "  gl_Position = vec4((a_pos.x + 0.5) / 512.0 - 1.0, (a_pos.y + 0.5) / 256.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char *GLES_TEX_FS =
    "#version 300 es\n"
    "#extension GL_ARM_shader_framebuffer_fetch : require\n" /* the destination read: semi-transparency and the mask
                                                              * test, exact and free on this device (docs/gpu/06) */
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform highp sampler2D u_vram;\n"
    "in vec4 v_col;\n"            /* rgb 0..255, a the set-mask flag */
    "in vec2 v_uv;\n"
    "flat in ivec4 v_page;\n"
    "flat in ivec4 v_win;\n"
    "flat in ivec2 v_flags;\n"
    "flat in ivec4 v_state;\n"    /* semi mode, the mask test, the 8-bit pipeline, dither */
    "flat in ivec4 v_area;\n"
    "out vec4 o_col;\n"
    /* one VRAM texel as the 16-bit value it holds, mask bit included */
    "uint word(ivec2 t) {\n"
    "  vec4 c = texelFetch(u_vram, t, 0);\n"
    "  return uint(c.r * 31.0 + 0.5) | (uint(c.g * 31.0 + 0.5) << 5) | (uint(c.b * 31.0 + 0.5) << 10)\n"
    "       | (c.a > 0.5 ? 0x8000u : 0u);\n"
    "}\n"
    /* psx-spx "Dithering", the matrix the shim carries (gpu.c gpu_dither). */
    "int dither_at(ivec2 p) {\n"
    "  int i = (p.y & 3) * 4 + (p.x & 3);\n"
    "  int m[16] = int[16](-4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2);\n"
    "  return m[i];\n"
    "}\n"
    "vec4 unpack5(uint v) {\n"
    "  return vec4(float(v & 31u), float((v >> 5) & 31u), float((v >> 10) & 31u), float((v >> 15) & 1u));\n"
    "}\n"
    "void main() {\n"
    /* The drawing area, which the scissor test used to apply: per vertex instead, so a primitive with another area does
     * not end the draw. Inclusive, and an inverted pair covers nothing - what an empty scissor did. */
    "  ivec2 fp = ivec2(floor(gl_FragCoord.xy));\n"
    "  if (fp.x < v_area.x || fp.x > v_area.z || fp.y < v_area.y || fp.y > v_area.w) { discard; }\n"
    "  ivec2 uv = ivec2(floor(v_uv + 0.5));\n"       /* the PS1 samples whole texels */
    "  uv.x = (uv.x & v_win.x) | v_win.y;\n"          /* the texture window, exactly as the shim does it */
    "  uv.y = (uv.y & v_win.z) | v_win.w;\n"
    "  int depth = v_flags.x;\n"
    "  bool raw = v_flags.y != 0;\n"
    "  uint texel = 0u;\n"
    "  if (depth == 0) {\n"
    "    uint w = word(ivec2(v_page.x + (uv.x >> 2), v_page.y + uv.y));\n"
    "    uint index = (w >> uint((uv.x & 3) * 4)) & 0xFu;\n"
    "    texel = word(ivec2(v_page.z + int(index), v_page.w));\n"
    "  } else if (depth == 1) {\n"
    "    uint w = word(ivec2(v_page.x + (uv.x >> 1), v_page.y + uv.y));\n"
    "    uint index = (w >> uint((uv.x & 1) * 8)) & 0xFFu;\n"
    "    texel = word(ivec2(v_page.z + int(index), v_page.w));\n"
    "  } else if (depth == 2) {\n"
    "    texel = word(ivec2(v_page.x + uv.x, v_page.y + uv.y));\n"
    "  }\n"
    "  vec4 t = unpack5(texel);\n"
    /* The PS1 skips only a texel that is exactly 0x0000 (gpu.c gpu_pixel: "if (t == 0) return"). A texel of 0x8000
     * is a real pixel - colour 0 with the mask bit set - and the shim draws it; testing the low 15 bits instead
     * dropped it and left the previous content there, which was the 502-pixel difference the VRAM check found. */
    "  if (depth != 3 && texel == 0u) { discard; }\n"
    /* The shim's interpolated colour is an integer at every pixel: it carries the Gouraud planes as exact rationals and
     * takes the floor at each step (gpu.c gpu_interp_at, gpu_interp_step). Feeding the fractional value into the
     * modulation made every model pixel one step darker than the shim's - the battle check's 4.4%, whose dominant
     * channel delta was (-1,-1,-1) in 55% of the differing pixels. */
    "  vec3 vc = floor(v_col.rgb);\n"
    /* An untextured primitive has no texel: its foreground is the colour itself, quantised to 5 bits (the shim's
     * `fr = r >> 3` in gpu_pixel). Without this the depth-3 path read the zero texel and drew black. */
    "  vec3 colour = raw ? t.rgb : (depth == 3 ? floor(vc * 0.125) : floor(t.rgb * vc / 128.0));\n"
    "  colour = min(colour, vec3(31.0));\n"
    "  float mask = ((texel & 0x8000u) != 0u || v_col.a > 0.5) ? 1.0 : 0.0;\n"
    /* The destination, through the ARM/Mali fragment-fetch extension: the mask test and the four PS1 modes, in 5-bit
     * units with the shim's clamping (gpu.c gpu_blend). A pixel only blends where the texel's bit 15 is set. */
    "  vec4 bg = gl_LastFragColorARM;\n"
    "  vec3 bg5 = floor(bg.rgb * 31.0 + 0.5);\n"
    "  if (v_state.y != 0 && bg.a > 0.5) { discard; }\n"
    /* A textured pixel blends only where its texel's bit 15 is set, unless the mode is 0 (which blends everywhere);
     * an untextured one has no texel, so it blends wherever the primitive says so (gpu.c gpu_pixel). */
    "  bool blend = v_state.x != 0 && (depth == 3 || v_state.x == 1 || (texel & 0x8000u) != 0u);\n"
    "  int mode = v_state.x - 1;\n"
    "  if (v_state.z != 0) {\n"
    /* The dithered pipeline, in 8-bit units as the shim computes it (gpu.c gpu_pixel, m->eight): the foreground is
     * (texel * colour) >> 4, or the texel << 3 raw, or the colour itself untextured; the blend against the background
     * << 3 happens before the dither offset, and the result is cut to 5 bits at the end. */
    "    vec3 fg8 = raw ? t.rgb * 8.0 : (depth != 3 ? floor(t.rgb * vc / 16.0) : vc);\n"
    "    if (blend) {\n"
    "      vec3 bg8 = bg5 * 8.0;\n"
    "      if (mode == 0) { fg8 = (bg8 + fg8) * 0.5; }\n"
    "      else if (mode == 1) { fg8 = bg8 + fg8; }\n"
    "      else if (mode == 2) { fg8 = bg8 - fg8; }\n"
    "      else { fg8 = bg8 + floor(fg8 * 0.25); }\n"
    "    }\n"
    "    if (v_state.w != 0) { fg8 += float(dither_at(fp)); }\n"
    "    fg8 = clamp(fg8, vec3(0.0), vec3(255.0));\n"
    "    colour = floor(fg8 / 8.0);\n"
    "  } else if (blend) {\n"
    "    if (mode == 0) { colour = floor((bg5 + colour) * 0.5); }\n"
    "    else if (mode == 1) { colour = min(bg5 + colour, vec3(31.0)); }\n"
    "    else if (mode == 2) { colour = max(bg5 - colour, vec3(0.0)); }\n"
    "    else { colour = min(bg5 + floor(colour * 0.25), vec3(31.0)); }\n"
    "    colour = clamp(colour, vec3(0.0), vec3(31.0));\n"
    "  }\n"
    "  o_col = vec4(floor(colour * 8.22580645 + 0.5) / 255.0, mask);\n" /* 255 / 31 */
    "}\n";

static GLuint gles_shader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    GLint ok = 0;

    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {0};

        glGetShaderInfoLog(sh, sizeof(log) - 1, NULL, log);
        port_log("gles: shader compile failed: %s", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

/* Compiles the flat program and its buffer; 0 on failure (why says it). */
static int gles_pipelines(char *why, size_t why_size) {
    GLuint vs = gles_shader(GL_VERTEX_SHADER, GLES_FLAT_VS);
    GLuint fs = vs != 0 ? gles_shader(GL_FRAGMENT_SHADER, GLES_FLAT_FS) : 0;
    GLint ok = 0;

    if (fs == 0) {
        snprintf(why, why_size, "the flat shaders did not compile");
        return 0;
    }
    gles_prog_flat = glCreateProgram();
    glAttachShader(gles_prog_flat, vs);
    glAttachShader(gles_prog_flat, fs);
    glLinkProgram(gles_prog_flat);
    glGetProgramiv(gles_prog_flat, GL_LINK_STATUS, &ok);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok) {
        snprintf(why, why_size, "the flat program did not link");
        return 0;
    }
    gles_loc_pos = glGetAttribLocation(gles_prog_flat, "a_pos");
    gles_loc_col = glGetAttribLocation(gles_prog_flat, "a_col");

    {
        GLuint tvs = gles_shader(GL_VERTEX_SHADER, GLES_TEX_VS);
        GLuint tfs = tvs != 0 ? gles_shader(GL_FRAGMENT_SHADER, GLES_TEX_FS) : 0;

        if (tfs == 0) {
            snprintf(why, why_size, "the textured shaders did not compile");
            return 0;
        }
        gles_prog_tex = glCreateProgram();
        glAttachShader(gles_prog_tex, tvs);
        glAttachShader(gles_prog_tex, tfs);
        glLinkProgram(gles_prog_tex);
        glGetProgramiv(gles_prog_tex, GL_LINK_STATUS, &ok);
        glDeleteShader(tvs);
        glDeleteShader(tfs);
        if (!ok) {
            snprintf(why, why_size, "the textured program did not link");
            return 0;
        }
        gles_tex_loc.pos = glGetAttribLocation(gles_prog_tex, "a_pos");
        gles_tex_loc.col = glGetAttribLocation(gles_prog_tex, "a_col");
        gles_tex_loc.uv = glGetAttribLocation(gles_prog_tex, "a_uv");
        gles_tex_loc.page = glGetAttribLocation(gles_prog_tex, "a_page");
        gles_tex_loc.win = glGetAttribLocation(gles_prog_tex, "a_win");
        gles_tex_loc.flags = glGetAttribLocation(gles_prog_tex, "a_flags");
        gles_tex_loc.state = glGetAttribLocation(gles_prog_tex, "a_state");
        gles_tex_loc.area = glGetAttribLocation(gles_prog_tex, "a_area");
        gles_tex_loc.vram = glGetUniformLocation(gles_prog_tex, "u_vram");
    }
    /* The attribute setup lives in a vertex array object per pipeline, so a batch is a bind, an upload and a draw. Each
     * batch's storage is handed out fresh by the orphaning glBufferData in the flush, not reused. */
    glGenBuffers(1, &gles_vbo);
    glGenBuffers(1, &gles_vbo_points);
    glBindBuffer(GL_ARRAY_BUFFER, gles_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(GLES_BATCH_MAX * sizeof(GlesVertex)), NULL, GL_STREAM_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, gles_vbo_points);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(GLES_POINTS_MAX * sizeof(GlesVertex)), NULL, GL_STREAM_DRAW);

    glGenVertexArrays(1, &gles_vao_tex);
    glBindVertexArray(gles_vao_tex);
    glBindBuffer(GL_ARRAY_BUFFER, gles_vbo);
    glEnableVertexAttribArray((GLuint)gles_tex_loc.pos);
    glVertexAttribPointer((GLuint)gles_tex_loc.pos, 2, GL_FLOAT, GL_FALSE, sizeof(GlesVertex), (void *)0);
    glEnableVertexAttribArray((GLuint)gles_tex_loc.col);
    glVertexAttribPointer((GLuint)gles_tex_loc.col, 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          (void *)(2 * sizeof(float)));
    glEnableVertexAttribArray((GLuint)gles_tex_loc.uv);
    glVertexAttribPointer((GLuint)gles_tex_loc.uv, 2, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          (void *)(6 * sizeof(float)));
    glEnableVertexAttribArray((GLuint)gles_tex_loc.page);
    glVertexAttribPointer((GLuint)gles_tex_loc.page, 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          (void *)(8 * sizeof(float)));
    glEnableVertexAttribArray((GLuint)gles_tex_loc.win);
    glVertexAttribPointer((GLuint)gles_tex_loc.win, 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          (void *)(12 * sizeof(float)));
    glEnableVertexAttribArray((GLuint)gles_tex_loc.flags);
    glVertexAttribPointer((GLuint)gles_tex_loc.flags, 2, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          (void *)(16 * sizeof(float)));
    glEnableVertexAttribArray((GLuint)gles_tex_loc.state);
    glVertexAttribPointer((GLuint)gles_tex_loc.state, 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          (void *)(18 * sizeof(float)));
    glEnableVertexAttribArray((GLuint)gles_tex_loc.area);
    glVertexAttribPointer((GLuint)gles_tex_loc.area, 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          (void *)(22 * sizeof(float)));

    /* The line segments use the flat program's two attributes, with their own buffer. */
    glGenVertexArrays(1, &gles_vao_points);
    glBindVertexArray(gles_vao_points);
    glBindBuffer(GL_ARRAY_BUFFER, gles_vbo_points);
    glEnableVertexAttribArray((GLuint)gles_loc_pos);
    glVertexAttribPointer((GLuint)gles_loc_pos, 2, GL_FLOAT, GL_FALSE, sizeof(GlesVertex), (void *)0);
    glEnableVertexAttribArray((GLuint)gles_loc_col);
    glVertexAttribPointer((GLuint)gles_loc_col, 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          (void *)(2 * sizeof(float)));
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE0);
    glViewport(0, 0, VRAM_W, VRAM_H);
    glDisable(GL_SCISSOR_TEST); /* the drawing area is a fragment test now (GLES_TEX_FS) */
    glUseProgram(gles_prog_tex);
    glUniform1i(gles_tex_loc.vram, 0); /* the sampler's unit: constant for the program's life */
    return 1;
}

/* Copies what has been drawn since the last call into the read texture, which is what the textured shader samples: a
 * texture cannot be sampled while it is the render target (docs/gpu/02). Only the rectangle the batch covered is
 * copied, so the cost follows what was drawn, not the page's size. */
static void gles_read_blit(void) {
    int x0 = gles_drawn[0], y0 = gles_drawn[1];
    int x1 = gles_drawn[2], y1 = gles_drawn[3];
    int w, h;

    /* A transfer or a copy adds a rectangle that may run past an edge (it wraps), and a blit's rectangles must be
     * inside the target. */
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > VRAM_W) x1 = VRAM_W;
    if (y1 > VRAM_H) y1 = VRAM_H;
    w = x1 - x0;
    h = y1 - y0;
    if (w <= 0 || h <= 0) {
        return;
    }
    /* No scissor to dodge any more: the drawing area is a fragment test. It used to be one, and because
     * glBlitFramebuffer obeys it, the copy took only the display area (title screens set 0,0..319,239) and none of the
     * texture pages at x = 640 - every sprite then sampled zeros, discarded itself and drew nothing. */
    {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, gles_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gles_read_fbo);
        glBlitFramebuffer(x0, y0, x1, y1, x0, y0, x1, y1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    gles_drawn[0] = gles_drawn[2] = VRAM_W;
    gles_drawn[1] = gles_drawn[3] = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, gles_fbo);
}

static void gles_read_sync(void) {
    unsigned long long t0 = gles_logging() ? port_gpu_cycles() : 0;

    gles_read_blit();
    if (t0 != 0) {
        gles_t_rsync += (long long)(port_gpu_cycles() - t0);
    }
}

static void gles_draw_add(int x0, int y0, int x1, int y1) {
    if (gles_drawn[0] >= gles_drawn[2]) {
        gles_drawn[0] = x0;
        gles_drawn[1] = y0;
        gles_drawn[2] = x1;
        gles_drawn[3] = y1;
        return;
    }
    if (x0 < gles_drawn[0]) gles_drawn[0] = x0;
    if (y0 < gles_drawn[1]) gles_drawn[1] = y0;
    if (x1 > gles_drawn[2]) gles_drawn[2] = x1;
    if (y1 > gles_drawn[3]) gles_drawn[3] = y1;
}

/* One draw call for everything accumulated. The scissor is the PS1 drawing area; the mask bit is the vertex alpha. */
static void gles_flush_body(void) {
    GLsizei n = (GLsizei)gles_batch_n;
    int textured = gles_batch_textured;

    if (n <= 0) {
        gles_batch_n = 0;
        return;
    }
    gles_flush_points(); /* the points below came earlier in the stream */
    (void)textured;
    /* One program for everything the frame draws: the semi-transparency, the mask test, the 8-bit pipeline and the
     * drawing area are vertex data now (GlesVertex), so the only reasons a batch ends are a full buffer, an upload and a
     * run of line segments. The flat program serves the points alone. */
    glUseProgram(gles_prog_tex);
    glBindTexture(GL_TEXTURE_2D, gles_read);
    glBindVertexArray(gles_vao_tex);
    glBindBuffer(GL_ARRAY_BUFFER, gles_vbo);
    /* A glBufferData per batch, which orphans: the driver hands out fresh storage instead of making this write wait for
     * every draw still reading the old one. A glBufferSubData into a reused buffer instead cost 60 ms a frame on a 2D
     * scene - 105 us per draw, all of it stall. What the vertex array object saves is the attribute setup. */
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)n * sizeof(GlesVertex)), gles_batch, GL_STREAM_DRAW);
    glBindFramebuffer(GL_FRAMEBUFFER, gles_fbo);
    glDrawArrays(GL_TRIANGLES, 0, n);
    glBindVertexArray(0);
    gles_n_draw++;
    gles_batch_n = 0;
}

static void gles_flush(void) {
    unsigned long long t0 = gles_logging() ? port_gpu_cycles() : 0;

    gles_flush_body();
    if (t0 != 0) {
        gles_t_flush += (long long)(port_gpu_cycles() - t0);
        gles_n_flush++;
    }
}

/* The state the primitive being packed gives every vertex it emits: the blend mode, the mask test and the drawing
 * area. None of them ends a draw any more, which is what made a battle frame ~80 batches and a 2D frame ~40. */
static void gles_batch_state(const GpuEvent *ev) {
    gles_cur_state[0] = ev->semi ? ev->abr + 1 : 0;
    gles_cur_state[1] = ev->check_mask ? 1 : 0;
    /* The drawing area is inclusive and clipped to the VRAM; an inverted pair covers nothing, which is what an empty
     * scissor used to say. */
    gles_cur_area[0] = ev->area_x0 < 0 ? 0 : ev->area_x0;
    gles_cur_area[1] = ev->area_y0 < 0 ? 0 : ev->area_y0;
    gles_cur_area[2] = ev->area_x1 > VRAM_W - 1 ? VRAM_W - 1 : ev->area_x1;
    gles_cur_area[3] = ev->area_y1 > VRAM_H - 1 ? VRAM_H - 1 : ev->area_y1;
}

/* The primitive's state into one of its vertices (see GlesVertex). */
static void gles_state_into(GlesVertex *v) {
    v->semi = (float)gles_cur_state[0];
    v->check = (float)gles_cur_state[1];
    v->gouraud = (float)gles_cur_state[2];
    v->dither = (float)gles_cur_state[3];
    v->ax0 = (float)gles_cur_area[0];
    v->ay0 = (float)gles_cur_area[1];
    v->ax1 = (float)gles_cur_area[2];
    v->ay1 = (float)gles_cur_area[3];
}

static void gles_batch_kind(int textured) {
    gles_batch_textured = textured;
}

/* The 8-bit pipeline (dither and Gouraud shading): per vertex, like the rest of the primitive's state. */
static void gles_batch_flags(int gouraud, int dither) {
    gles_cur_state[2] = gouraud;
    gles_cur_state[3] = dither;
}

/* One vertex of a textured primitive: the page and the window travel per vertex (they change between primitives far
 * more often than between batches, and the reference does the same with its BatchVertex). */
static void gles_tex_vertex(float x, float y, float u, float v, const GpuEvent *ev, const GpuVertex *col) {
    GlesVertex *gv;

    gles_batch_kind(1);
    if (gles_batch_n >= GLES_BATCH_MAX) {
        gles_flush();
    }
    gv = &gles_batch[gles_batch_n++];
    memset(gv, 0, sizeof(*gv));
    gv->x = x;
    gv->y = y;
    /* The colour is per vertex when the primitive is Gouraud (the PS1 interpolates it across the triangle) and the
     * first vertex's otherwise, which is what the shim does. */
    gv->r = (float)col->r;
    gv->g = (float)col->g;
    gv->b = (float)col->b;
    gv->mask = ev->set_mask ? 1.0f : 0.0f;
    gv->u = u;
    gv->v = v;
    gv->page_x = (float)ev->tex_x;
    gv->page_y = (float)ev->tex_y;
    gv->clut_x = (float)ev->clut_x;
    gv->clut_y = (float)ev->clut_y;
    gv->win_x = (float)ev->u_and;
    gv->win_y = (float)ev->u_or;
    gv->win_z = (float)ev->v_and;
    gv->win_w = (float)ev->v_or;
    gv->flags = (float)(ev->textured - 1); /* 0 4-bit, 1 8-bit, 2 15-bit */
    gv->raw = ev->raw ? 1.0f : 0.0f;
    gles_state_into(gv);
}

/* A rectangle: two triangles, the drawing area and the mask bit in the shader. Textured ones take their u, v from the
 * corner and advance one texel per pixel, which is what the shim's own loop does. */
static void gles_rect(const GpuEvent *ev) {
    float x0 = (float)ev->x, y0 = (float)ev->y;
    float x1 = x0 + (float)ev->w, y1 = y0 + (float)ev->h;

    gles_batch_state(ev);
    /* Per primitive, textured or not: the shim's 8-bit pipeline is the primitive's dither flag (gpu.c, `m.eight =
     * m.dither`). A rectangle does not interpolate, so its colour is the same at all six vertices. */
    gles_batch_flags(ev->dither, ev->dither);
    if (ev->w <= 0 || ev->h <= 0) {
        return;
    }
    if (gles_trace >= 0 && port_frames == gles_trace) {
        /* DW3_GLES_TRACE=<frame>: every rectangle of that frame, with everything that decides its pixels. */
        port_log("gles trace: %s rect %dx%d at %d,%d colour %d,%d,%d tex %d semi %d dither %d page %d,%d clut %d,%d"
                 " uv %d,%d win %x/%x area %d,%d..%d,%d check %d set %d",
                 ev->textured ? "tex" : "flat", ev->w, ev->h, ev->x, ev->y, ev->v[0].r, ev->v[0].g, ev->v[0].b,
                 ev->textured, ev->semi, ev->dither, ev->tex_x, ev->tex_y, ev->clut_x, ev->clut_y, ev->v[0].u,
                 ev->v[0].v, ev->u_and, ev->v_and, ev->area_x0, ev->area_y0, ev->area_x1, ev->area_y1, ev->check_mask,
                 ev->set_mask != 0);
    }
    if (ev->textured) {
        float u0 = (float)ev->v[0].u, v0 = (float)ev->v[0].v;
        float u1 = u0 + (float)ev->w, v1 = v0 + (float)ev->h;

        gles_tex_vertex(x0, y0, u0, v0, ev, &ev->v[0]);
        gles_tex_vertex(x1, y0, u1, v0, ev, &ev->v[0]);
        gles_tex_vertex(x0, y1, u0, v1, ev, &ev->v[0]);
        gles_tex_vertex(x1, y0, u1, v0, ev, &ev->v[0]);
        gles_tex_vertex(x1, y1, u1, v1, ev, &ev->v[0]);
        gles_tex_vertex(x0, y1, u0, v1, ev, &ev->v[0]);
        gles_draw_add(ev->x, ev->y, ev->x + ev->w, ev->y + ev->h);
        return;
    }
    {
        /* An untextured rectangle is an untextured primitive like any other: depth 3 through the one program, its
         * colour as the vertex colour. The shim's 8-bit pipeline takes it when it dithers, and its blend modes are in
         * the shader either way. */
        int i;

        for (i = 0; i < 6; i++) {
            static const int corner[6][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}};
            float x = corner[i][0] ? x1 : x0;
            float y = corner[i][1] ? y1 : y0;

            gles_tex_vertex(x, y, 0.0f, 0.0f, ev, &ev->v[0]);
            gles_batch[gles_batch_n - 1].flags = 3.0f; /* untextured */
        }
        gles_draw_add(ev->x, ev->y, ev->x + ev->w, ev->y + ev->h);
    }
}

/* A flat triangle: textured or not, no Gouraud shading, no dithering, opaque. The PS1 interpolates u and v linearly
 * in screen space; with every vertex at w = 1 that is exactly what a varying does here. */
static void gles_triangle(const GpuEvent *ev) {
    int i;

    /* One program for every triangle: depth 3 when it has no texture. The 8-bit pipeline is the dither path, as in the
     * shim (`m.eight = m.dither`), and the flat program stays for the line segments' points. */
    gles_batch_state(ev);
    gles_batch_flags(ev->gouraud || ev->dither, ev->dither);
    for (i = 0; i < 3; i++) {
        if (ev->textured) {
            gles_tex_vertex((float)ev->v[i].x, (float)ev->v[i].y, (float)ev->v[i].u, (float)ev->v[i].v, ev,
                            &ev->v[i]);
        } else {
            gles_tex_vertex((float)ev->v[i].x, (float)ev->v[i].y, 0.0f, 0.0f, ev, &ev->v[i]);
            gles_batch[gles_batch_n - 1].flags = 3.0f; /* untextured */
        }
    }
    {
        int x0 = ev->v[0].x, x1 = x0, y0 = ev->v[0].y, y1 = y0;

        for (i = 1; i < 3; i++) {
            if (ev->v[i].x < x0) x0 = ev->v[i].x;
            if (ev->v[i].x > x1) x1 = ev->v[i].x;
            if (ev->v[i].y < y0) y0 = ev->v[i].y;
            if (ev->v[i].y > y1) y1 = ev->v[i].y;
        }
        gles_draw_add(x0, y0, x1 + 1, y1 + 1);
    }
}
/* A transfer writes its rectangle with every pixel's coordinates masked to the VRAM's edges (gpu.c's gpu_fill,
 * gpu_copy and gpu_load_pixel all do `& 1023` / `& 511`), so a rectangle that runs past an edge lands wrapped. The
 * upload has to split it the same way: one glTexSubImage2D cannot write outside the texture. At most four pieces. */
static void gles_upload_wrapped(int x, int y, int w, int h) {
    int x0[2], x1[2], y0[2], y1[2];
    int nx = 0, ny = 0, i, j;

    if (w <= 0 || h <= 0) {
        return;
    }
    /* A transfer lands in the target at once, so anything already queued must be drawn first: the shim'''s order is
     * "the drawing, then the transfer", and a batch flushed after the upload would paint over it. That inversion is
     * what made the title screen come out as its background colour with the movie frame gone. */
    gles_flush();
    x &= 1023;
    y &= 511;
    x0[nx] = x;
    x1[nx] = x + w > VRAM_W ? VRAM_W : x + w;
    nx++;
    if (x + w > VRAM_W) {
        x0[nx] = 0;
        x1[nx] = (x + w) & 1023;
        if (x1[nx] == 0) {
            x1[nx] = VRAM_W; /* an exact multiple wrapped onto the start: the whole row */
        }
        nx++;
    }
    y0[ny] = y;
    y1[ny] = y + h > VRAM_H ? VRAM_H : y + h;
    ny++;
    if (y + h > VRAM_H) {
        y0[ny] = 0;
        y1[ny] = (y + h) & 511;
        if (y1[ny] == 0) {
            y1[ny] = VRAM_H;
        }
        ny++;
    }
    for (j = 0; j < ny; j++) {
        for (i = 0; i < nx; i++) {
            /* The source coordinates come from the start of the write, which is what the shim's own loop walks. */
            gles_upload_rect(x0[i], y0[j], x1[i] - x0[i], y1[j] - y0[j]);
        }
    }
}

/* GP0 80h on the GPU (M5): the target already holds the true VRAM - the drawing that the shim's own copy sees in its
 * array, plus every primitive the CPU never drew - so a copy is a blit from the read copy, translated, and not an
 * upload of the shim's rectangle. The upload cost 6.5 ms a copy in a battle, all of it waiting for the frame's drawing
 * to finish before the CPU could touch the texture; a blit is ordered after that drawing and costs nothing.
 *
 * The source is the read copy because a texture cannot be read while it is the target (docs/gpu/02): the reader is
 * brought up to date first, which is the same blit render_gles_frame does at the end of the frame. */
static void gles_copy_region(int sx, int sy, int dx, int dy, int w, int h) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, gles_read_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gles_fbo);
    glBlitFramebuffer(sx, sy, sx + w, sy + h, dx, dy, dx + w, dy + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, gles_fbo);
}

static void gles_copy_gpu(const GpuEvent *ev) {
    int sx = ev->sx & (VRAM_W - 1), sy = ev->sy & (VRAM_H - 1);
    int dx = ev->x & (VRAM_W - 1), dy = ev->y & (VRAM_H - 1);
    int ox, oy;

    gles_flush();     /* the drawing before the copy belongs to its source */
    gles_read_sync(); /* and the read copy is what the blit reads */
    /* Both ends wrap at the VRAM's edges, so a piece never crosses one in either: at most four pieces, which is how the
     * upload splits it too. */
    for (oy = 0; oy < ev->h; oy += 1) {
        int ph = ev->h - oy;
        int sy0 = (sy + oy) & (VRAM_H - 1);
        int dy0 = (dy + oy) & (VRAM_H - 1);

        if (ph > VRAM_H - sy0) ph = VRAM_H - sy0;
        if (ph > VRAM_H - dy0) ph = VRAM_H - dy0;
        for (ox = 0; ox < ev->w; ox += 1) {
            int pw = ev->w - ox;
            int sx0 = (sx + ox) & (VRAM_W - 1);
            int dx0 = (dx + ox) & (VRAM_W - 1);

            if (pw > VRAM_W - sx0) pw = VRAM_W - sx0;
            if (pw > VRAM_W - dx0) pw = VRAM_W - dx0;
            gles_copy_region(sx0, sy0, dx0, dy0, pw, ph);
            ox += pw - 1;
        }
        oy += ph - 1;
    }
    gles_draw_add(dx, dy, dx + ev->w, dy + ev->h);
}

/* The listener: gpu.c calls this instead of rasterising (gpu_set_listener_replaces). The transfers are uploaded at
 * once, in order, so they interleave with the drawing that follows; everything else is counted until its milestone
 * exists. */
static void gles_event_body(const GpuEvent *ev) {
    if (!gles_rasterising) {
        return;
    }
    switch (ev->kind) {
    case GPU_EV_COPY:
        /* A plain copy is a blit. One with the mask rules (the destination's bit 15 tested, or the copied pixel's set)
         * would need a per-pixel pass, so those keep the CPU's answer: they are rare, and the shim has already computed
         * it. */
        if (!ev->check_mask && !ev->set_mask) {
            gles_copy_gpu(ev);
        } else {
            gles_upload_wrapped(ev->x, ev->y, ev->w, ev->h);
            gles_draw_add(ev->x, ev->y, ev->x + ev->w, ev->y + ev->h);
        }
        break;
    case GPU_EV_LOAD:
    case GPU_EV_FILL:
        /* One upload per transfer: the shim's VRAM already holds the result, including the wrap-around and the row order
         * of an overlapping copy, so the target cannot disagree with it. */
        gles_upload_wrapped(ev->x, ev->y, ev->w, ev->h);
        gles_draw_add(ev->x, ev->y, ev->x + ev->w, ev->y + ev->h);
        break;
    case GPU_EV_POWER_ON:
        gles_upload_rect(0, 0, VRAM_W, VRAM_H);
        gles_draw_add(0, 0, VRAM_W, VRAM_H);
        break;
    case GPU_EV_MESH:
        break;
    case GPU_EV_RECT:
        if (gles_off_flat && !ev->textured) {
            gles_ev_count[ev->kind]++; /* DW3_GLES_NOFLAT: bisecting what paints a region */
        } else if (gles_off_tex && ev->textured) {
            gles_ev_count[ev->kind]++; /* DW3_GLES_NOTEX */
        } else if (ev->dither) {
            gles_ev_count[ev->kind]++; /* dithered: M4b, the dither matrix */
        } else {
            gles_rect(ev);
        }
        break;
    case GPU_EV_TRIANGLE:
        if ((gles_off_flat && !ev->textured) || (gles_off_tex && ev->textured)) {
            gles_ev_count[ev->kind]++;
        } else {
            gles_triangle(ev);
        }
        break;
    case GPU_EV_SEGMENT:
        if (gles_off_flat) {
            gles_ev_count[ev->kind]++;
        } else {
            gles_flush(); /* a triangle batch drawn after the line would paint over it */
            gles_points_mask = ev->set_mask ? 1 : 0;
            gpu_segment_walk(&ev->v[0], &ev->v[1], ev->gouraud, gles_point, NULL);
        }
        break;
    }
}

static void gles_event(const GpuEvent *ev) {
    unsigned long long t0 = gles_logging() ? port_gpu_cycles() : 0;

    gles_event_body(ev);
    if (t0 != 0) {
        long long d = (long long)(port_gpu_cycles() - t0);
        int kind = (int)ev->kind;

        gles_t_listen += d;
        gles_n_listen++;
        if (kind >= 0 && kind < 8) {
            gles_t_kind[kind] += d;
            gles_n_kind[kind]++;
        }
    }
}

const char *render_gles_describe(void) {
    return gles_open ? gles_what : "";
}

int render_gles_active(void) {
    return gles_open;
}

/* Offscreen context: prefers a GBM device + pbuffer (Mali-G31) and falls back to EGL_PLATFORM_SURFACELESS_MESA
 * (Mesa/Panfrost) or EGL_DEFAULT_DISPLAY (fbdev-only Mali blobs), which all need no window and no DRM master. */
static int gles_try_init_display(EGLDisplay dpy, int need_pbuffer, EGLint *major, EGLint *minor, char *why, size_t why_size) {
    static const EGLint pb_cfg[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    static const EGLint sl_cfg[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    static const EGLint pb_attr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;

    if (dpy == EGL_NO_DISPLAY) {
        return 0;
    }
    if (!eglInitialize(dpy, major, minor)) {
        snprintf(why, why_size, "eglInitialize failed: 0x%x", (unsigned)eglGetError());
        return 0;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        snprintf(why, why_size, "eglBindAPI(ES) failed: 0x%x", (unsigned)eglGetError());
        eglTerminate(dpy);
        return 0;
    }
    if (!eglChooseConfig(dpy, need_pbuffer ? pb_cfg : sl_cfg, &cfg, 1, &ncfg) || ncfg < 1) {
        snprintf(why, why_size, "no %s config: 0x%x", need_pbuffer ? "pbuffer" : "surfaceless", (unsigned)eglGetError());
        eglTerminate(dpy);
        return 0;
    }
    if (need_pbuffer) {
        gles_surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
        if (gles_surf == EGL_NO_SURFACE) {
            snprintf(why, why_size, "eglCreatePbufferSurface failed: 0x%x", (unsigned)eglGetError());
            eglTerminate(dpy);
            return 0;
        }
    } else {
        gles_surf = EGL_NO_SURFACE;
    }
    gles_ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (gles_ctx == EGL_NO_CONTEXT) {
        static const EGLint ctx2[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

        gles_ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx2);
    }
    if (gles_ctx == EGL_NO_CONTEXT) {
        snprintf(why, why_size, "eglCreateContext failed: 0x%x", (unsigned)eglGetError());
        if (gles_surf != EGL_NO_SURFACE) {
            eglDestroySurface(dpy, gles_surf);
            gles_surf = EGL_NO_SURFACE;
        }
        eglTerminate(dpy);
        return 0;
    }
    if (!eglMakeCurrent(dpy, gles_surf, gles_surf, gles_ctx)) {
        snprintf(why, why_size, "eglMakeCurrent failed: 0x%x", (unsigned)eglGetError());
        eglDestroyContext(dpy, gles_ctx);
        gles_ctx = EGL_NO_CONTEXT;
        if (gles_surf != EGL_NO_SURFACE) {
            eglDestroySurface(dpy, gles_surf);
            gles_surf = EGL_NO_SURFACE;
        }
        eglTerminate(dpy);
        return 0;
    }
    gles_dpy = dpy;
    return 1;
}

/* 1 when two DRM nodes (by sysfs name, "card0") sit on the same device. */
static int gles_same_drm_device(const char *a, const char *b) {
    char pa[64], pb[64], ra[PATH_MAX], rb[PATH_MAX];
    snprintf(pa, sizeof(pa), "/sys/class/drm/%s/device", a);
    snprintf(pb, sizeof(pb), "/sys/class/drm/%s/device", b);
    return realpath(pa, ra) != NULL && realpath(pb, rb) != NULL && strcmp(ra, rb) == 0;
}

int render_gles_open(char *why, size_t why_size) {
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display;
    EGLint major = 0, minor = 0;
    const char *version, *renderer;
    static const char *const split_nodes[] = {"/dev/dri/renderD128", "/dev/dri/card0", "/dev/dri/card1", NULL};
    static const char *const same_nodes[] = {"/dev/dri/card0", "/dev/dri/renderD128", "/dev/dri/card1", NULL};
    /* The render node first only where it is a separate GPU from the display (card0 there may be display-only KMS).
     * Where both are one device, as rockchip-drm on the RK3326, card0 first: Rockchip's libmali calls
     * drmSetInterfaceVersion on the fd it is given, and their BSP kernel (EmuELEC 5.10) lets that ioctl through on a
     * render node, which has no master, and oopses on the NULL (drm_setversion -> master->unique). The game dies
     * holding the DRM lock and the handheld needs a hard reset. */
    const char *const *dri_nodes = gles_same_drm_device("card0", "renderD128") ? same_nodes : split_nodes;

    if (gles_open) {
        return 1;
    }
    if (!gles_load_egl_gl(why, why_size)) {
        return 0;
    }
    get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");

    /* 1. GBM on /dev/dri/{renderD128,card0,card1}: renderD128 first avoids opening display-only KMS on split drivers. */
    if (gbm_create_device != NULL && gbm_device_destroy != NULL && get_platform_display != NULL) {
        for (int i = 0; dri_nodes[i] != NULL; i++) {
            gles_fd = open(dri_nodes[i], O_RDWR | O_CLOEXEC);
            if (gles_fd < 0) {
                continue;
            }
            gles_gbm = gbm_create_device(gles_fd);
            if (gles_gbm != NULL) {
                EGLDisplay dpy = get_platform_display(EGL_PLATFORM_GBM_KHR, gles_gbm, NULL);
                if (gles_try_init_display(dpy, 1, &major, &minor, why, why_size) ||
                    gles_try_init_display(dpy, 0, &major, &minor, why, why_size)) {
                    break;
                }
                gbm_device_destroy(gles_gbm);
                gles_gbm = NULL;
            }
            close(gles_fd);
            gles_fd = -1;
        }
    }

    /* 2. Mesa surfaceless EGL (Panfrost / modern Mesa where GBM refuses pbuffers). */
    if (gles_dpy == EGL_NO_DISPLAY && get_platform_display != NULL) {
        EGLDisplay dpy = get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
        gles_try_init_display(dpy, 0, &major, &minor, why, why_size);
    }

    /* 3. Default EGL display (fbdev-only Mali blobs lacking GBM). */
    if (gles_dpy == EGL_NO_DISPLAY) {
        EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (!gles_try_init_display(dpy, 1, &major, &minor, why, why_size)) {
            gles_try_init_display(dpy, 0, &major, &minor, why, why_size);
        }
    }

    if (gles_dpy == EGL_NO_DISPLAY) {
        if (why_size > 0 && why[0] == '\0') {
            snprintf(why, why_size, "no usable EGL display");
        }
        render_gles_close();
        return 0;
    }
    version = (const char *)glGetString(GL_VERSION);
    renderer = (const char *)glGetString(GL_RENDERER);
    snprintf(gles_what, sizeof(gles_what), "EGL %d.%d, %s, %s", major, minor, renderer != NULL ? renderer : "?",
             version != NULL ? version : "?");
    gles_open = 1;
    return 1;
}

int render_gles_raster_start(int scale, char *why, size_t why_size) {
    GLenum st;

    if (!gles_open) {
        snprintf(why, why_size, "no EGL context");
        return 0;
    }
    if (scale != 1) {
        /* M1 and the milestones after it draw at native resolution: the 2x belongs to the present, where it costs
         * nothing and keeps the picture pixel-exact (docs/gpu/08). */
        snprintf(why, why_size, "internal scale %d is not implemented (native only for now)", scale);
        return 0;
    }
    if (gles_rasterising) {
        return 1;
    }
    glGenTextures(1, &gles_vram);
    glBindTexture(GL_TEXTURE_2D, gles_vram);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VRAM_W, VRAM_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &gles_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, gles_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gles_vram, 0);
    st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        snprintf(why, why_size, "VRAM target incomplete: 0x%x", (unsigned)st);
        render_gles_close();
        return 0;
    }
    glGenTextures(1, &gles_read);
    glBindTexture(GL_TEXTURE_2D, gles_read);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VRAM_W, VRAM_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &gles_read_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, gles_read_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gles_read, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, gles_fbo);
    /* The target starts as the VRAM is now (the shim's power-on state or a loaded state). */
    gles_upload_rect(0, 0, VRAM_W, VRAM_H);
    if (gles_off_env < 0) {
        const char *e;

        gles_off_env = 0;
        e = getenv("DW3_GLES_NOFLAT");
        gles_off_flat = e != NULL && e[0] == '1';
        e = getenv("DW3_GLES_NOTEX");
        gles_off_tex = e != NULL && e[0] == '1';
        e = getenv("DW3_GLES_TRACE");
        gles_trace = e != NULL ? atol(e) : -1;
    }
    if (!gles_pipelines(why, why_size)) {
        render_gles_close();
        return 0;
    }
    gles_batch_n = 0;
    gles_batch_textured = 0;
    /* The upload above is what the read copy has to catch up with before the first textured batch: resetting this
     * rectangle to empty here left the read texture all zeros, so every sprite sampled texel 0x0000, discarded itself
     * and drew nothing - the title screen came out as its background colour, with no error anywhere. */
    gles_draw_add(0, 0, VRAM_W, VRAM_H);
    gles_cur_state[0] = gles_cur_state[1] = gles_cur_state[2] = gles_cur_state[3] = 0;
    gles_cur_area[0] = gles_cur_area[1] = 0;
    gles_cur_area[2] = VRAM_W - 1;
    gles_cur_area[3] = VRAM_H - 1;
    gles_rasterising = 1;
    gpu_set_listener(gles_event);
    gpu_set_listener_replaces(gles_replace);
    return 1;
}

void render_gles_set_replace(int on) {
    gles_replace = on != 0;
}

int render_gles_rasterising(void) {
    return gles_rasterising;
}

/* Once per vsync. The transfers upload as they happen, so nothing is pending here yet; this is where the batch
 * flush, the read copy (blit of the dirty rectangle) and the display pass land as M2 and M3 arrive. */
void render_gles_frame(void) {
    unsigned long long t0 = gles_logging() ? port_gpu_cycles() : 0;

    if (!gles_rasterising) {
        return;
    }
    gles_flush();
    gles_flush_points();
    /* Everything drawn this vsync goes into the read copy once, here: the next vsync's textured primitives sample it.
     * One blit of the rectangle that changed, instead of one per batch. */
    gles_read_sync();
    if (t0 != 0) {
        gles_t_frame += (long long)(port_gpu_cycles() - t0);
        gles_n_frame++;
        gles_log_tick();
    }
}

/* The display area back as 16-bit pixels, for the present that already exists (runtime/fbdev_present.c does the 2x
 * nearest scaling and the 15-to-16-bit expansion with NEON, 0.77 ms measured).
 *
 * The readback is the renderer's largest remaining cost and almost all of it is waiting: glReadPixels cannot return
 * until the frame's drawing has finished. So this call reads the frame that the *previous* vsync issued and issues this
 * one's into a pixel buffer object, which costs the CPU nothing; a vsync later the wait lands on work that finished
 * long ago. One frame of display latency (20 ms at PAL) buys back ~10 ms of every frame. The first call has nothing
 * pending, so it takes the blocking path once and issues the first buffered read on its way out. 0 on failure. */
#define GLES_PBO 3 /* the readback buffers: the map lands as many vsyncs behind as it takes to never wait */
static GLuint gles_pbo[GLES_PBO];
static int gles_pbo_bytes;
static int gles_pbo_head = -1; /* the slot the last read was issued into, or -1 */
static int gles_pbo_filled;    /* slots holding an issued read: GLES_PBO once the ring is full */
/* A mapped pixel buffer is uncached memory: converting 320x240 straight out of it cost 7.1 ms, a memcpy of the same
 * bytes into ordinary memory and the conversion from there a fraction of that. */
static u8 *gles_display_scratch;

/* The display rectangle into buf (a pixel unpack buffer, where `offset` is a byte offset into it), or into out when buf
 * is 0. */
static void gles_read_pixels(int x, int y, int w, int h, u8 *out, GLuint buf, size_t offset) {
    glBindFramebuffer(GL_FRAMEBUFFER, gles_fbo);
    if (buf != 0) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buf);
        glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void *)offset);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    } else {
        glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out + offset);
    }
}

/* A display rectangle with the PS1's wrap at the VRAM's edges: a 576-line PAL display runs off the bottom of the 512-row
 * VRAM and goes on at row 0, and the shim masks every row with & 511 (`video_convert` does the same). Reading it as one
 * rectangle made the renderer's picture of that mode wrong past row 512 - the software path had it right. The pieces are
 * read back to back, so they land in the output in order; columns are not split (this game's display areas never cross
 * the right edge). */
static void gles_read_pixels_wrapped(int x, int y, int w, int h, u8 *out, GLuint buf) {
    int sy = y & (VRAM_H - 1);
    int first = h;

    if (sy + h > VRAM_H) {
        first = VRAM_H - sy;
    }
    gles_read_pixels(x, sy, w, first, out, buf, 0);
    if (first < h) {
        gles_read_pixels(x, 0, w, h - first, out, buf, (size_t)first * (size_t)w * 4);
    }
}

/* 8-bit RGBA from the target to the shim's 5-5-5 for the present: round(v * 31 / 255), the inverse of the expansion the
 * upload does, so the picture is the same 5-bit value the PS1 wrote (docs/gpu/02). */
static void gles_display_convert(const u8 *rgba, u16 *out, int w, int h) {
    int i, j;

    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            const u8 *p = rgba + ((size_t)j * w + i) * 4;
            unsigned r = ((unsigned)p[0] * 31 + 127) / 255;
            unsigned g = ((unsigned)p[1] * 31 + 127) / 255;
            unsigned b = ((unsigned)p[2] * 31 + 127) / 255;

            out[(size_t)j * w + i] = (u16)((r & 31) | ((g & 31) << 5) | ((b & 31) << 10));
        }
    }
}

/* The display area, now and not a frame later: what a screenshot needs, because a picture of the *previous* vsync is
 * not the frame that was asked for. It blocks on the GPU like the present used to, which is why the present does not use
 * it. 0 on failure. */
int render_gles_read_display_now(u16 *out, int x, int y, int w, int h) {
    u8 *rgba;

    if (!gles_rasterising || out == NULL || w <= 0 || h <= 0) {
        return 0;
    }
    rgba = malloc((size_t)w * (size_t)h * 4);
    if (rgba == NULL) {
        return 0;
    }
    gles_read_pixels_wrapped(x, y, w, h, rgba, 0);
    gles_display_convert(rgba, out, w, h);
    free(rgba);
    return 1;
}

int render_gles_read_display(u16 *out, int x, int y, int w, int h) {
    /* DW3_GLES_LOG=1: what the display readback costs, split in its two halves (the mapping, which is where the wait
     * lands, and the 8-to-5-bit conversion), once a second. */
    static long long log_sec;
    static unsigned long long log_read, log_conv;
    static unsigned log_n;
    long long t_read = 0;
    size_t bytes;
    int slot;

    if (!gles_rasterising || out == NULL || w <= 0 || h <= 0) {
        return 0;
    }
    bytes = (size_t)w * (size_t)h * 4;
    if (gles_pbo[0] == 0 || gles_pbo_bytes != (int)bytes) {
        int i;

        if (gles_pbo[0] == 0) {
            glGenBuffers(GLES_PBO, gles_pbo);
        }
        for (i = 0; i < GLES_PBO; i++) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, gles_pbo[i]);
            glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)bytes, NULL, GL_STREAM_READ);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        gles_pbo_bytes = (int)bytes;
        gles_pbo_head = -1;
        gles_pbo_filled = 0;
        free(gles_display_scratch);
        gles_display_scratch = malloc(bytes);
        if (gles_display_scratch == NULL) {
            return 0;
        }
        if (gles_logging()) {
            port_log("gles: display readback buffers for %dx%d (%d bytes)", w, h, (int)bytes);
        }
    }
    if (gles_logging()) {
        t_read = (long long)port_gpu_cycles();
    }
    if (gles_pbo_filled < GLES_PBO) {
        /* Priming: the picture is read now (so it is never late at startup) and a buffered read is issued as well. */
        gles_read_pixels_wrapped(x, y, w, h, gles_display_scratch, 0);
        if (t_read != 0) {
            long long t1 = (long long)port_gpu_cycles();

            log_read += (unsigned long long)(t1 - t_read);
            t_read = t1;
        }
        gles_display_convert(gles_display_scratch, out, w, h);
    } else {
        /* The oldest read, issued GLES_PBO-1 vsyncs ago: by now the GPU has finished it however busy it was. */
        const u8 *map;

        glBindBuffer(GL_PIXEL_PACK_BUFFER, gles_pbo[(gles_pbo_head + 1) % GLES_PBO]);
        map = (const u8 *)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)bytes, GL_MAP_READ_BIT);
        if (t_read != 0) {
            long long t1 = (long long)port_gpu_cycles();

            log_read += (unsigned long long)(t1 - t_read);
            t_read = t1;
        }
        if (map != NULL) {
            memcpy(gles_display_scratch, map, bytes);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            gles_display_convert(gles_display_scratch, out, w, h);
        }
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    /* This vsync's read into the ring's oldest slot, which the mapping just freed (the next one while priming). */
    slot = (gles_pbo_head + 1) % GLES_PBO;
    gles_read_pixels_wrapped(x, y, w, h, NULL, gles_pbo[slot]);
    gles_pbo_head = slot;
    if (gles_pbo_filled < GLES_PBO) {
        gles_pbo_filled++;
    }
    if (t_read != 0) {
        long long now = (long long)port_gpu_cycles();

        log_conv += (unsigned long long)(now - t_read);
        log_n++;
        if (log_sec == 0) {
            log_sec = now;
        } else if ((double)(now - log_sec) * gles_ns_per_cycle >= 1e9) {
            port_log("gles: present readback %.2f ms (the wait %.2f, 5-bit conversion %.2f), %u presents",
                     (double)(log_read + log_conv) * gles_ns_per_cycle / log_n / 1e6,
                     (double)log_read * gles_ns_per_cycle / log_n / 1e6,
                     (double)log_conv * gles_ns_per_cycle / log_n / 1e6, log_n);
            log_read = log_conv = 0;
            log_n = 0;
            log_sec = now;
        }
    }
    return 1;
}

/* The whole target back as the shim's 16-bit pixels: the exactness test's comparison (and, later, the checkpoint).
 * glReadPixels of 1024x512 costs 10.8 ms on the handheld, so this is a save-time operation, never per frame. */
int render_gles_read_vram(u16 *out) {
    u8 *rgba;
    int x, y, stride;

    if (!gles_rasterising || out == NULL) {
        return 0;
    }
    rgba = malloc((size_t)VRAM_W * VRAM_H * 4);
    if (rgba == NULL) {
        return 0;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, gles_fbo);
    glReadPixels(0, 0, VRAM_W, VRAM_H, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    /* 1024 wide, the caller's layout: the shim's own array is padded (gpu_vram_stride) and a caller that wants that
     * arrangement - a save state - copies each row there itself (savestate.c). */
    stride = VRAM_W;
    for (y = 0; y < VRAM_H; y++) {
        for (x = 0; x < VRAM_W; x++) {
            const u8 *p = rgba + ((size_t)y * VRAM_W + x) * 4;
            unsigned r = ((unsigned)p[0] * 31 + 127) / 255;
            unsigned g = ((unsigned)p[1] * 31 + 127) / 255;
            unsigned b = ((unsigned)p[2] * 31 + 127) / 255;

            out[(size_t)y * (size_t)stride + x] =
                (u16)((r & 31) | ((g & 31) << 5) | ((b & 31) << 10) | (p[3] >= 128 ? 0x8000 : 0));
        }
    }
    free(rgba);
    return 1;
}

/* The events the listener could not draw yet, by GpuEventKind: M1 reports them instead of pretending. */
void render_gles_undrawn_reasons(unsigned *gouraud, unsigned *semi, unsigned *dither) {
    if (gouraud != NULL) *gouraud = gles_undrawn_gouraud;
    if (semi != NULL) *semi = gles_undrawn_semi;
    if (dither != NULL) *dither = gles_undrawn_dither;
}

unsigned long render_gles_uploaded(void) {
    return gles_uploaded;
}

unsigned render_gles_undrawn(int kind) {
    return (kind >= 0 && kind < 8) ? gles_ev_count[kind] : 0;
}

void render_gles_feed(const void *ev) {
    gles_event((const GpuEvent *)ev);
}

void render_gles_close(void) {
    if (gles_rasterising) {
        gpu_set_listener_replaces(0);
        gpu_set_listener(NULL);
        gles_rasterising = 0;
    }
    if (gles_vbo != 0) {
        glDeleteBuffers(1, &gles_vbo);
        gles_vbo = 0;
    }
    if (gles_pbo[0] != 0) {
        glDeleteBuffers(2, gles_pbo);
        gles_pbo[0] = gles_pbo[1] = 0;
        gles_pbo_bytes = 0;
        gles_pbo_head = -1;
        gles_pbo_filled = 0;
    }
    free(gles_display_scratch);
    gles_display_scratch = NULL;
    if (gles_vbo_points != 0) {
        glDeleteBuffers(1, &gles_vbo_points);
        gles_vbo_points = 0;
    }
    if (gles_vao_tex != 0) {
        glDeleteVertexArrays(1, &gles_vao_tex);
        gles_vao_tex = 0;
    }
    if (gles_vao_points != 0) {
        glDeleteVertexArrays(1, &gles_vao_points);
        gles_vao_points = 0;
    }
    if (gles_prog_flat != 0) {
        glDeleteProgram(gles_prog_flat);
        gles_prog_flat = 0;
    }
    if (gles_vram != 0) {
        glDeleteFramebuffers(1, &gles_fbo);
        glDeleteTextures(1, &gles_vram);
        gles_fbo = gles_vram = 0;
    }
    if (gles_read != 0) {
        glDeleteFramebuffers(1, &gles_read_fbo);
        glDeleteTextures(1, &gles_read);
        gles_read_fbo = gles_read = 0;
    }
    if (gles_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(gles_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (gles_ctx != EGL_NO_CONTEXT) {
            eglDestroyContext(gles_dpy, gles_ctx);
        }
        if (gles_surf != EGL_NO_SURFACE) {
            eglDestroySurface(gles_dpy, gles_surf);
        }
        eglTerminate(gles_dpy);
    }
    gles_ctx = EGL_NO_CONTEXT;
    gles_surf = EGL_NO_SURFACE;
    gles_dpy = EGL_NO_DISPLAY;
    if (gles_gbm != NULL) {
        gbm_device_destroy(gles_gbm);
        gles_gbm = NULL;
    }
    if (gles_fd >= 0) {
        close(gles_fd);
        gles_fd = -1;
    }
    gles_open = 0;
    gles_what[0] = '\0';
}

#endif /* PSXSTACK_EGL */
