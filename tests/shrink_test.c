// shrink_test.c - checks the shrinking step dot by dot against a plain calculation, and times it. Needs a Pi 5 and no screen.
// build and run: make test
#include "../src/shrink.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/v3d_drm.h>
#include <linux/dma-heap.h>
#include <linux/dma-buf.h>
#include <gbm.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#define UP(x, a) (((x) + (a) - 1) / (a) * (a))
static int card; static uint32_t *px; static size_t bytes; static int colh, ah;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static int sample(int ten, int s, int y) {              /* sample s of row y, counted from the start of the column memory */
  if (ten) return px[((size_t)(s / 96) * colh + y) * 32 + s % 96 / 3] >> (s % 96 % 3 * 10) & 1023;
  return ((uint8_t *)px)[((size_t)(s / 128) * colh + y) * 128 + s % 128];
}
static int source(int w, int h, int ten) {              /* noise in the video chip's layout, in memory the graphics chip can read */
  int cols = ten ? UP(w, 96) / 96 : UP(w, 128) / 128; ah = UP(h, 16); colh = ah * 3 / 2; bytes = UP((size_t)cols * 128 * colh, 4096);
  if (getenv("CMA")) {                                  /* one solid block, as the video chip gets its memory */
    int hp = open("/dev/dma_heap/linux,cma", O_RDWR | O_CLOEXEC); struct dma_heap_allocation_data q = { .len = bytes, .fd_flags = O_RDWR | O_CLOEXEC }; if (hp < 0 || ioctl(hp, DMA_HEAP_IOCTL_ALLOC, &q)) return -1;
    close(hp); px = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, q.fd, 0); uint32_t x = 88172645u, *c = malloc(bytes); struct dma_buf_sync sy = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE }; ioctl(q.fd, DMA_BUF_IOCTL_SYNC, &sy);
    for (size_t i = 0; i < bytes / 4; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; c[i] = ten ? x & 0x3FFFFFFF : x; }
    memcpy(px, c, bytes); sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE; ioctl(q.fd, DMA_BUF_IOCTL_SYNC, &sy); munmap(px, bytes); px = c; return q.fd;
  }
  struct drm_v3d_create_bo b = { .size = bytes }; if (ioctl(card, DRM_IOCTL_V3D_CREATE_BO, &b)) return -1;
  struct drm_v3d_mmap_bo m = { .handle = b.handle }; struct drm_prime_handle e = { .handle = b.handle, .flags = O_CLOEXEC | O_RDWR };
  if (ioctl(card, DRM_IOCTL_V3D_MMAP_BO, &m) || ioctl(card, DRM_IOCTL_PRIME_HANDLE_TO_FD, &e)) return -1;
  px = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, card, m.offset); uint32_t x = 88172645u;
  for (size_t i = 0; i < bytes / 4; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; px[i] = ten ? x & 0x3FFFFFFF : x; }
  uint32_t *c = malloc(bytes); memcpy(c, px, bytes); munmap(px, bytes); px = c; return e.fd;
}
static uint16_t *back(const struct shr_dst *o, int i) {  /* read a plane back through OpenGL */
  int w = i ? o->w / 2 : o->w, h = i ? o->h / 2 : o->h; static GLuint prg; static PFNEGLCREATEIMAGEKHRPROC mk; static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind;
  if (!prg) {
    mk = (void *)eglGetProcAddress("eglCreateImageKHR"); bind = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES"); GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER);
    const char *vs = "#version 310 es\nvoid main(){gl_Position=vec4(gl_VertexID==1?3.:-1.,gl_VertexID==2?3.:-1.,0,1);}", *fs = "#version 310 es\nprecision highp float;uniform highp sampler2D t;out highp uvec4 o;void main(){o=uvec4(texelFetch(t,ivec2(gl_FragCoord.xy),0)*65535.+.5);}";
    glShaderSource(v, 1, &vs, NULL); glShaderSource(f, 1, &fs, NULL); glCompileShader(v); glCompileShader(f); prg = glCreateProgram(); glAttachShader(prg, v); glAttachShader(prg, f); glLinkProgram(prg); GLuint va; glGenVertexArrays(1, &va); glBindVertexArray(va);
  }
  EGLint a[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_LINUX_DRM_FOURCC_EXT, o->ten ? (i ? DRM_FORMAT_GR1616 : DRM_FORMAT_R16) : i ? DRM_FORMAT_GR88 : DRM_FORMAT_R8, EGL_DMA_BUF_PLANE0_FD_EXT, o->fd[i], EGL_DMA_BUF_PLANE0_OFFSET_EXT, o->off[i],
    EGL_DMA_BUF_PLANE0_PITCH_EXT, o->pitch[i], EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (EGLint)o->mod, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (EGLint)(o->mod >> 32), EGL_NONE };
  EGLImageKHR im = mk(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a); if (!im) { printf("import of plane %d failed %#x\n", i, eglGetError()); exit(1); }
  GLuint t, r, fb; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); bind(GL_TEXTURE_2D, im); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glGenRenderbuffers(1, &r); glBindRenderbuffer(GL_RENDERBUFFER, r); glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA16UI, w, h); glGenFramebuffers(1, &fb); glBindFramebuffer(GL_FRAMEBUFFER, fb); glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, r);
  glViewport(0, 0, w, h); glUseProgram(prg); glDrawArrays(GL_TRIANGLES, 0, 3); uint32_t *q = malloc((size_t)w * h * 16); glReadPixels(0, 0, w, h, GL_RGBA_INTEGER, GL_UNSIGNED_INT, q);
  uint16_t *u = malloc((size_t)w * h * 4); for (size_t k = 0; k < (size_t)w * h; k++) { u[k * 2] = q[k * 4]; u[k * 2 + 1] = q[k * 4 + 1]; } free(q);
  glDeleteFramebuffers(1, &fb); glDeleteRenderbuffers(1, &r); glDeleteTextures(1, &t); ((PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR"))(eglGetCurrentDisplay(), im); return u;
}
static double want(int ten, int uv, int k, double x, double y, int w, int h) {   /* the plain calculation: four neighbours, weighed by distance */
  int i = floor(x), j = floor(y); double f = x - i, g = y - j, v = 0; int W = uv ? w / 2 : w, H = uv ? h / 2 : h;
  for (int b = 0; b < 2; b++) for (int a = 0; a < 2; a++) { int q = i + a < 0 ? 0 : i + a >= W ? W - 1 : i + a, r = j + b < 0 ? 0 : j + b >= H ? H - 1 : j + b; v += (a ? f : 1 - f) * (b ? g : 1 - g) * sample(ten, uv ? q * 2 + k : q, uv ? ah + r : r); }
  return v;
}
int main(int argc, char **argv) {
  card = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC); struct gbm_device *gb = gbm_create_device(card); EGLDisplay ed = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gb, NULL); eglInitialize(ed, NULL, NULL); eglBindAPI(EGL_OPENGL_ES_API);
  EGLContext cx = eglCreateContext(ed, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, (EGLint[]){ EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE }); if (!eglMakeCurrent(ed, EGL_NO_SURFACE, EGL_NO_SURFACE, cx)) { puts("no OpenGL ES"); return 2; }
  struct shr *s = shr_open(); if (!s) { puts("no Vulkan on the graphics chip"); return 2; }
  static const struct { int w, h, ten, W, H, T; const char *n; } t[] = { { 3840, 2160, 1, 1920, 1080, 1, "4K 10 bit to 1080p, quick way" }, { 3840, 2160, 1, 1920, 1080, 0, "4K 10 bit to 1080p 8 bit" }, { 3840, 2160, 0, 1920, 1080, 0, "4K 8 bit to 1080p" },
    { 3840, 2160, 1, 2560, 1440, 1, "4K 10 bit to 1440p" }, { 4096, 2160, 1, 1920, 1012, 1, "cinema 4K to 1920x1012" }, { 1280, 720, 0, 640, 360, 1, "720p 8 bit to 640x360, 10 bit out" }, { 1920, 1088, 1, 960, 544, 1, "1088 rows, quick way" } };
  int faults = 0;
  for (unsigned n = 0; n < sizeof t / sizeof *t; n++) {
    int fd = source(t[n].w, t[n].h, t[n].ten); struct shr_src *a = fd < 0 ? NULL : shr_import(s, fd, bytes); struct shr_dst o = { .w = t[n].W, .h = t[n].H, .ten = t[n].T };
    if (!a || shr_target(s, &o)) { printf("FAULT  %s: could not start\n", t[n].n); faults++; continue; }
    struct shr_job j = { 0, 0, t[n].w, t[n].h, t[n].ten, colh, (size_t)ah * 128 }; double b, ms; int runs = argc > 1 ? atoi(argv[1]) : 40; double busy = 0; int gap = getenv("GAP") ? atoi(getenv("GAP")) : 0;   /* GAP: rest so many microseconds between pictures, as a player does */
    for (int i = 0; i < runs; i++) { b = now(); if (shr_run(s, a, &o, &j)) { puts("run failed"); return 1; } busy += now() - b; if (gap) usleep(gap); }
    ms = busy / runs; double worst = 0, sx = (double)t[n].w / t[n].W, sy = (double)t[n].h / t[n].H, k = (t[n].T ? (t[n].ten ? 64. : 256.) : (t[n].ten ? .25 : 1.) * 257.);
    int wide = t[n].T ? 2 : 1, same = 1; uint8_t *cp[2] = { malloc((size_t)o.w * o.h * 2 + 64), malloc((size_t)(o.w + 1) * (o.h + 1) + 64) }; uint32_t pi[2] = { o.w * wide, (o.w + 1) / 2 * 2 * wide }; double r0 = now(); int rr = shr_read(s, &o, cp, pi, o.w, o.h); r0 = now() - r0;
    for (int i = 0; i < 2; i++) { uint16_t *q = back(&o, i); for (size_t z = 0; z < (size_t)(i ? o.w / 2 * (o.h / 2) : o.w * o.h) && !rr; z++) for (int c = 0; c <= i; c++) { size_t at = z * (1 + i) + c; int v = wide == 2 ? ((uint16_t *)cp[i])[at] : cp[i][at] * 257; if (abs(v - q[z * 2 + c]) > (wide == 2 ? 0 : 128)) same = 0; } int w = i ? o.w / 2 : o.w, h = i ? o.h / 2 : o.h;
      for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) for (int c = 0; c <= i; c++) { double e = fabs(q[((size_t)y * w + x) * 2 + c] - k * want(t[n].ten, i, c, (x + .5) * sx - (i ? .25 * sx + .25 : .5), (y + .5) * sy - .5, t[n].w, t[n].h)); if (e > worst) worst = e; }
      free(q); }
    int ok = worst <= (t[n].T ? 40 : 200) && same && !rr; free(cp[0]); free(cp[1]); faults += !ok; printf("%s  %-36s %5.2f ms, biggest difference %.2f steps of %s; copied back in %.1f ms%s\n", ok ? "ok   " : "FAULT", t[n].n, ms, worst / (t[n].T ? 64 : 257), t[n].T ? "1023" : "255", r0, rr ? " FAILED" : same ? ", the same" : ", NOT the same"); shr_forget(s, a); shr_drop(s, &o); free(px); close(fd);
  }
  shr_close(s); printf("%d faults\n", faults); return faults != 0;
}
