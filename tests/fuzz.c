// fuzz.c - feeds broken video to the driver and uses the pictures in every way there is. Build with "make fuzz": the address checker then watches
// each memory access in the driver.   ./tests/fuzz clip.mkv ROUNDS SEED
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define MAXP 40
static uint32_t x; static uint32_t rnd(uint32_t n) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return n ? x % n : 0; }
static long pics, shrunk, copied, given, refused, rounds;
static enum AVPixelFormat pick(AVCodecContext *c, const enum AVPixelFormat *f) { for (; *f != -1; f++) if (*f == AV_PIX_FMT_VAAPI) return *f; return AV_PIX_FMT_NONE; }
static AVPacket *spoil(const AVPacket *a, const AVPacket *b) {
  AVPacket *p = av_packet_alloc(); av_new_packet(p, a->size); memcpy(p->data, a->data, a->size); p->pts = a->pts; p->dts = a->dts; p->flags = a->flags; int n;
  static int calm = -1; if (calm < 0) calm = getenv("CALM") ? atoi(getenv("CALM")) : 1;      /* CALM=n: n times fewer broken pictures; 0: none */
  if (!calm || rnd(calm)) return p;
  switch (rnd(8)) {
    case 0: case 1: break;                                                               /* left alone, so that later pictures have something to refer to */
    case 2: n = 1 + rnd(4); while (n--) p->data[4 + rnd(p->size > 68 ? 64 : p->size - 4)] ^= 1 << rnd(8); break;   /* the headers */
    case 3: n = 1 + rnd(200); while (n--) p->data[rnd(p->size)] = rnd(256); break;
    case 4: av_shrink_packet(p, 5 + rnd(p->size - 5)); break;
    case 5: { int o = rnd(p->size), l = rnd(p->size - o); memset(p->data + o, rnd(2) ? 0 : 255, l); break; }
    case 6: { int o = rnd(p->size), l = p->size - o < b->size ? p->size - o : b->size; memcpy(p->data + o, b->data, l); break; }     /* the start of another picture in the middle */
    case 7: { int l = rnd(24) + 6; if (l < p->size) { uint32_t k = l - 4; p->data[0] = k >> 24; p->data[1] = k >> 16; p->data[2] = k >> 8; p->data[3] = k; av_shrink_packet(p, l); } break; }   /* hardly more than a header */
  }
  return p;
}
static void use(VADisplay d, VAContextID cx, const AVFrame *f) {
  VASurfaceID s = (VASurfaceID)(uintptr_t)f->data[3]; pics++;
  if (!rnd(3)) { AVFrame *t = av_frame_alloc(); if (av_hwframe_transfer_data(t, f, 0) >= 0) { volatile uint8_t z = t->data[0][(t->height - 1) * t->linesize[0] + t->width - 1]; (void)z; copied++; } av_frame_free(&t); }
  if (!rnd(3)) { VADRMPRIMESurfaceDescriptor e; if (!vaExportSurfaceHandle(d, s, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, VA_EXPORT_SURFACE_READ_ONLY | (rnd(2) ? VA_EXPORT_SURFACE_SEPARATE_LAYERS : VA_EXPORT_SURFACE_COMPOSED_LAYERS), &e)) { for (unsigned i = 0; i < e.num_objects; i++) close(e.objects[i].fd); given++; } }
  if (!rnd(2)) {
    int w = rnd(2) ? f->width / 2 : 1 + rnd(2200), h = rnd(2) ? f->height / 2 : 1 + rnd(1300), ten = rnd(2); VASurfaceID o; VASurfaceAttrib a = { VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_SETTABLE, { VAGenericValueTypeInteger, { .i = ten ? VA_FOURCC_P010 : VA_FOURCC_NV12 } } };
    if (vaCreateSurfaces(d, ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, w, h, &o, 1, &a, 1)) { refused++; return; }
    VARectangle r = { rnd(4) ? 0 : rnd(4000) - 1000, rnd(4) ? 0 : rnd(3000) - 800, rnd(4) ? f->width : rnd(5000), rnd(4) ? f->height : rnd(3000) }; VAProcPipelineParameterBuffer p = { .surface = rnd(30) ? s : rnd(0), .surface_region = rnd(3) ? NULL : &r }; VABufferID b;
    int bad = vaCreateBuffer(d, cx, VAProcPipelineParameterBufferType, sizeof p, 1, &p, &b); if (!bad) { bad = vaBeginPicture(d, cx, o) || vaRenderPicture(d, cx, &b, 1); bad |= !!vaEndPicture(d, cx); vaDestroyBuffer(d, b); }
    if (bad) refused++; else {
      shrunk++; VAImageFormat m = { .fourcc = ten ? VA_FOURCC_P010 : VA_FOURCC_NV12 }; VAImage im; if (!vaCreateImage(d, &m, w, h, &im)) { uint8_t *q; if (!vaGetImage(d, o, 0, 0, w, h, im.image_id) && !vaMapBuffer(d, im.buf, (void **)&q)) { volatile uint8_t z = q[im.data_size - 1]; (void)z; copied++; vaUnmapBuffer(d, im.buf); } vaDestroyImage(d, im.image_id); }
    }
    vaDestroySurfaces(d, &o, 1);
  }
}
int main(int argc, char **argv) {
  if (argc < 4) return 2;
  printf("process %d\n", getpid()); fflush(stdout);
  int todo = atoi(argv[2]); x = atoi(argv[3]) * 2654435761u + 1; av_log_set_level(getenv("LOUD") ? AV_LOG_WARNING : AV_LOG_QUIET); AVFormatContext *fc = NULL; if (avformat_open_input(&fc, argv[1], NULL, NULL) || avformat_find_stream_info(fc, NULL) < 0) return 2;
  int st = av_find_best_stream(fc, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0), n = 0; AVPacket *pk[MAXP]; for (pk[0] = av_packet_alloc(); n < MAXP - 1 && av_read_frame(fc, pk[n]) >= 0;) if (pk[n]->stream_index == st && pk[n]->size > 8) pk[++n] = av_packet_alloc(); else av_packet_unref(pk[n]);
  const AVCodec *co = avcodec_find_decoder(AV_CODEC_ID_HEVC); AVBufferRef *hw = NULL; VADisplay d = NULL; VAConfigID cf; VAContextID cx = 0;
  for (rounds = 0; rounds < todo; rounds++) {
    alarm(30);                                                                             /* a hang ends the program with a signal */
    if (rounds % 25 == 0) { if (hw) { vaDestroyContext(d, cx); vaDestroyConfig(d, cf); av_buffer_unref(&hw); } if (av_hwdevice_ctx_create(&hw, AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD128", NULL, 0) < 0) { puts("no driver"); return 1; }
      d = ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)hw->data)->hwctx)->display; if (vaCreateConfig(d, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &cf) || vaCreateContext(d, cf, 1920, 1080, VA_PROGRESSIVE, NULL, 0, &cx)) { puts("no video processing"); return 1; } }
    AVCodecContext *c = avcodec_alloc_context3(co); avcodec_parameters_to_context(c, fc->streams[st]->codecpar); c->get_format = pick; c->hw_device_ctx = av_buffer_ref(hw); c->thread_count = 1; c->flags |= AV_CODEC_FLAG_OUTPUT_CORRUPT;   /* go on after a missing picture, as players do */ c->extra_hw_frames = getenv("SPARE") ? atoi(getenv("SPARE")) : 12;
    if (!rnd(6) && c->extradata_size > 30 && !(getenv("CALM") && !atoi(getenv("CALM")))) for (int k = 1 + rnd(3); k--;) c->extradata[23 + rnd(c->extradata_size - 23)] ^= 1 << rnd(8);    /* sizes, depths and tools of the whole film */
    if (avcodec_open2(c, co, NULL) >= 0) { AVFrame *f = av_frame_alloc();
      for (int i = 0; i <= n; i++) { AVPacket *p = i < n ? spoil(pk[i], pk[rnd(n)]) : NULL; if (i < n && !rnd(12) && !(getenv("CALM") && !atoi(getenv("CALM")))) { av_packet_free(&p); continue; } avcodec_send_packet(c, p); while (avcodec_receive_frame(c, f) >= 0) { if (f->format == AV_PIX_FMT_VAAPI) use(d, cx, f); av_frame_unref(f); } av_packet_free(&p); }
      av_frame_free(&f); }
    avcodec_free_context(&c);
  }
  if (hw) { vaDestroyContext(d, cx); vaDestroyConfig(d, cf); av_buffer_unref(&hw); }
  for (int i = 0; i <= n; i++) av_packet_free(&pk[i]);
  avformat_close_input(&fc); printf("%ld rounds: %ld pictures, %ld copied back, %ld made smaller, %ld handed over, %ld requests refused\n", rounds, pics, copied, shrunk, given, refused); return 0;
}
