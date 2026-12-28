// rpihevc_drv_video.c - a small VA-API driver for the HEVC decoder of the Raspberry Pi 5 (rpi-hevc-dec).
// Any VA-API program (FFmpeg, ...) hands over the parsed stream; this turns it into V4L2 stateless requests.
// Pictures stay in the chip's own column layout (SAND128) and can be exported as dmabuf for the GPU.
// 8 and 10 bit 4:2:0, up to 4096x4096. No admin rights, no installation: see README.
#define _GNU_SOURCE
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_dec_hevc.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
#include <va/va_backend_vpp.h>
#include "shrink.h"
#include <linux/videodev2.h>
#include <linux/media.h>
#include <linux/dma-buf.h>
#include <drm/drm_fourcc.h>
#include <drm/drm.h>
#include <drm/v3d_drm.h>
#include <arm_neon.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FCC_NC12 v4l2_fourcc('N','C','1','2')   /* 8 bit, 128 byte columns, one buffer  */
#define FCC_NC30 v4l2_fourcc('N','C','3','0')   /* 10 bit, 3 samples in 32 bits, same   */
#define OUT V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define CAP V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
#define NSLOT 6
#define NCAP 32
#define NSLICE 600
#define ALIGN(x,a) (((x)+(a)-1)/(a)*(a))

enum { CFG0 = 0x100, CTX0 = 0x1000, IMG0 = 0x2000, SURF0 = 0x4000, BUF0 = 0x100000 };
enum { NCFG = 32, NCTX = 32, NIMG = 256, NSURF = 1024, NBUF = 8192 };

struct slot { uint8_t *map; size_t size; int rfd, queued; };
struct cap  { int used, pending, err, dfd; uint8_t *map; size_t size; uint64_t ts; int owner; struct shr_src *gpu; };
struct dec {
  int refs, vfd, mfd, w, h, ten, ah, colh, streaming, dead, ncap, next;
  size_t size; uint64_t n; struct shr *shr;
  struct slot s[NSLOT]; struct cap c[NCAP];
};
struct cfg  { int used; VAProfile p; };
struct surf { int used, w, h, ten; struct dec *d; int ci; struct shr_dst *small; };   /* small: made by the graphics chip */
struct vbuf { int used; VABufferType t; unsigned size, n; uint8_t *data; };
struct img  { int used; VAImage v; };
struct ctx  {
  int used, cfg, w, h, vpp; struct dec *d; VAProcPipelineParameterBuffer pipe; VARectangle part; int have_pipe, have_part;
  int cur, slot, have_pic, have_iq, npend, ns, bad; size_t len;
  VAPictureParameterBufferHEVC pp; VAIQMatrixBufferHEVC iq;
  VASliceParameterBufferHEVC pend[NSLICE];
  struct v4l2_ctrl_hevc_slice_params sl[NSLICE];
};
struct drv {
  pthread_mutex_t m; char vdev[64], mdev[64];
  struct cfg cfg[NCFG]; struct ctx *ctx[NCTX]; struct img img[NIMG];
  struct surf surf[NSURF]; struct vbuf buf[NBUF]; int nextbuf; struct shr *shr; int shr_tried;
};
#define D struct drv *g = c->pDriverData
#define LOCK pthread_mutex_lock(&g->m)
#define UNLOCK pthread_mutex_unlock(&g->m)

static void msg(const char *f, ...) {
  static int on = -1; if (on < 0) on = getenv("RPIHEVC_QUIET") == NULL;
  if (!on) return;
  va_list a; va_start(a, f); fprintf(stderr, "rpihevc: "); vfprintf(stderr, f, a); fputc('\n', stderr); va_end(a);
}
static int xioctl(int fd, unsigned long r, void *a) {
  int e; do e = ioctl(fd, r, a); while (e < 0 && errno == EINTR); return e;
}
static struct surf *S(struct drv *g, VASurfaceID id) {
  unsigned i = id - SURF0; return i < NSURF && g->surf[i].used ? &g->surf[i] : NULL;
}
static struct vbuf *B(struct drv *g, VABufferID id) {
  unsigned i = id - BUF0; return i < NBUF && g->buf[i].used ? &g->buf[i] : NULL;
}
static struct ctx *C(struct drv *g, VAContextID id) {
  unsigned i = id - CTX0; return i < NCTX ? g->ctx[i] : NULL;
}

/* ------------------------------------------------------------------ the V4L2 side */

static void dec_unref(struct dec *d) {
  if (!d || --d->refs) return;
  if (d->streaming) for (int i = 0; i < NSLOT; i++) if (d->s[i].queued) {   /* let the chip finish first: the kernel complains if it is closed in the middle of a picture */
    struct pollfd p = { .fd = d->s[i].rfd, .events = POLLPRI }; poll(&p, 1, 300);
  }
  int t = OUT; if (d->streaming) xioctl(d->vfd, VIDIOC_STREAMOFF, &t);
  t = CAP;     if (d->streaming) xioctl(d->vfd, VIDIOC_STREAMOFF, &t);
  for (int i = 0; i < NSLOT; i++) { if (d->s[i].map) munmap(d->s[i].map, d->s[i].size); if (d->s[i].rfd > 0) close(d->s[i].rfd); }
  for (int i = 0; i < d->ncap; i++) { shr_forget(d->shr, d->c[i].gpu); if (d->c[i].map) munmap(d->c[i].map, d->c[i].size); if (d->c[i].dfd > 0) close(d->c[i].dfd); }
  close(d->vfd); close(d->mfd); free(d);
}

static int find_dev(struct drv *g) {
  for (int i = 0; i < 64; i++) {                      /* the video node */
    char p[64]; snprintf(p, sizeof p, "/dev/video%d", i);
    if (access(p, F_OK)) continue;
    int fd = open(p, O_RDWR | O_NONBLOCK | O_CLOEXEC); if (fd < 0) continue;
    struct v4l2_capability q = {0}; int ok = !xioctl(fd, VIDIOC_QUERYCAP, &q) && !strcmp((char *)q.driver, "rpi-hevc-dec");
    close(fd); if (ok) { strcpy(g->vdev, p); break; }
  }
  for (int i = 0; i < 16; i++) {                      /* its request node */
    char p[64]; snprintf(p, sizeof p, "/dev/media%d", i);
    int fd = open(p, O_RDWR | O_CLOEXEC); if (fd < 0) continue;
    struct media_device_info q = {0}; int ok = !xioctl(fd, MEDIA_IOC_DEVICE_INFO, &q) && !strcmp(q.driver, "rpi-hevc-dec");
    if (!ok) ok = !strcmp(q.model, "rpi-hevc-dec");
    close(fd); if (ok) { strcpy(g->mdev, p); break; }
  }
  return g->vdev[0] && g->mdev[0] ? 0 : -1;
}

static void fill_sps(struct v4l2_ctrl_hevc_sps *o, const VAPictureParameterBufferHEVC *p) {
  memset(o, 0, sizeof *o);
#define X(a,b) o->a = p->b
  X(pic_width_in_luma_samples, pic_width_in_luma_samples); X(pic_height_in_luma_samples, pic_height_in_luma_samples);
  X(bit_depth_luma_minus8, bit_depth_luma_minus8); X(bit_depth_chroma_minus8, bit_depth_chroma_minus8);
  X(log2_max_pic_order_cnt_lsb_minus4, log2_max_pic_order_cnt_lsb_minus4);
  X(sps_max_dec_pic_buffering_minus1, sps_max_dec_pic_buffering_minus1);
  X(log2_min_luma_coding_block_size_minus3, log2_min_luma_coding_block_size_minus3);
  X(log2_diff_max_min_luma_coding_block_size, log2_diff_max_min_luma_coding_block_size);
  X(log2_min_luma_transform_block_size_minus2, log2_min_transform_block_size_minus2);
  X(log2_diff_max_min_luma_transform_block_size, log2_diff_max_min_transform_block_size);
  X(max_transform_hierarchy_depth_inter, max_transform_hierarchy_depth_inter);
  X(max_transform_hierarchy_depth_intra, max_transform_hierarchy_depth_intra);
  X(num_short_term_ref_pic_sets, num_short_term_ref_pic_sets); X(num_long_term_ref_pics_sps, num_long_term_ref_pic_sps);
  o->chroma_format_idc = p->pic_fields.bits.chroma_format_idc;
  o->sps_max_sub_layers_minus1 = 6;    /* not in VA-API; 6 only means "always keep the motion vectors" */
#define F(b,f) if (b) o->flags |= f
  if (p->pic_fields.bits.pcm_enabled_flag) {
    X(pcm_sample_bit_depth_luma_minus1, pcm_sample_bit_depth_luma_minus1); X(pcm_sample_bit_depth_chroma_minus1, pcm_sample_bit_depth_chroma_minus1);
    X(log2_min_pcm_luma_coding_block_size_minus3, log2_min_pcm_luma_coding_block_size_minus3);
    X(log2_diff_max_min_pcm_luma_coding_block_size, log2_diff_max_min_pcm_luma_coding_block_size);
    o->flags |= V4L2_HEVC_SPS_FLAG_PCM_ENABLED;
    F(p->pic_fields.bits.pcm_loop_filter_disabled_flag, V4L2_HEVC_SPS_FLAG_PCM_LOOP_FILTER_DISABLED);
  }
  F(p->pic_fields.bits.separate_colour_plane_flag, V4L2_HEVC_SPS_FLAG_SEPARATE_COLOUR_PLANE);
  F(p->pic_fields.bits.scaling_list_enabled_flag, V4L2_HEVC_SPS_FLAG_SCALING_LIST_ENABLED);
  F(p->pic_fields.bits.amp_enabled_flag, V4L2_HEVC_SPS_FLAG_AMP_ENABLED);
  F(p->pic_fields.bits.strong_intra_smoothing_enabled_flag, V4L2_HEVC_SPS_FLAG_STRONG_INTRA_SMOOTHING_ENABLED);
  F(p->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag, V4L2_HEVC_SPS_FLAG_SAMPLE_ADAPTIVE_OFFSET);
  F(p->slice_parsing_fields.bits.long_term_ref_pics_present_flag, V4L2_HEVC_SPS_FLAG_LONG_TERM_REF_PICS_PRESENT);
  F(p->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag, V4L2_HEVC_SPS_FLAG_SPS_TEMPORAL_MVP_ENABLED);
}

static void fill_pps(struct v4l2_ctrl_hevc_pps *o, const VAPictureParameterBufferHEVC *p) {
  memset(o, 0, sizeof *o);
  X(num_extra_slice_header_bits, num_extra_slice_header_bits);
  X(num_ref_idx_l0_default_active_minus1, num_ref_idx_l0_default_active_minus1); X(num_ref_idx_l1_default_active_minus1, num_ref_idx_l1_default_active_minus1);
  X(init_qp_minus26, init_qp_minus26); X(diff_cu_qp_delta_depth, diff_cu_qp_delta_depth);
  X(pps_cb_qp_offset, pps_cb_qp_offset); X(pps_cr_qp_offset, pps_cr_qp_offset);
  X(pps_beta_offset_div2, pps_beta_offset_div2); X(pps_tc_offset_div2, pps_tc_offset_div2);
  X(log2_parallel_merge_level_minus2, log2_parallel_merge_level_minus2);
  if (p->pic_fields.bits.tiles_enabled_flag) {
    o->flags |= V4L2_HEVC_PPS_FLAG_TILES_ENABLED;
    X(num_tile_columns_minus1, num_tile_columns_minus1); X(num_tile_rows_minus1, num_tile_rows_minus1);
    memcpy(o->column_width_minus1, p->column_width_minus1, 19); memcpy(o->row_height_minus1, p->row_height_minus1, 21);
  }
#define P(b,f) F(p->pic_fields.bits.b, V4L2_HEVC_PPS_FLAG_##f)
#define Q(b,f) F(p->slice_parsing_fields.bits.b, V4L2_HEVC_PPS_FLAG_##f)
  P(sign_data_hiding_enabled_flag, SIGN_DATA_HIDING_ENABLED); P(constrained_intra_pred_flag, CONSTRAINED_INTRA_PRED);
  P(transform_skip_enabled_flag, TRANSFORM_SKIP_ENABLED); P(cu_qp_delta_enabled_flag, CU_QP_DELTA_ENABLED);
  P(weighted_pred_flag, WEIGHTED_PRED); P(weighted_bipred_flag, WEIGHTED_BIPRED); P(transquant_bypass_enabled_flag, TRANSQUANT_BYPASS_ENABLED);
  P(entropy_coding_sync_enabled_flag, ENTROPY_CODING_SYNC_ENABLED); P(loop_filter_across_tiles_enabled_flag, LOOP_FILTER_ACROSS_TILES_ENABLED);
  P(pps_loop_filter_across_slices_enabled_flag, PPS_LOOP_FILTER_ACROSS_SLICES_ENABLED);
  Q(dependent_slice_segments_enabled_flag, DEPENDENT_SLICE_SEGMENT_ENABLED); Q(output_flag_present_flag, OUTPUT_FLAG_PRESENT);
  Q(cabac_init_present_flag, CABAC_INIT_PRESENT); Q(pps_slice_chroma_qp_offsets_present_flag, PPS_SLICE_CHROMA_QP_OFFSETS_PRESENT);
  Q(deblocking_filter_override_enabled_flag, DEBLOCKING_FILTER_OVERRIDE_ENABLED); Q(pps_disable_deblocking_filter_flag, PPS_DISABLE_DEBLOCKING_FILTER);
  Q(lists_modification_present_flag, LISTS_MODIFICATION_PRESENT); Q(slice_segment_header_extension_present_flag, SLICE_SEGMENT_HEADER_EXTENSION_PRESENT);
}

static struct dec *dec_open(struct drv *g, const VAPictureParameterBufferHEVC *p) {
  struct dec *d = calloc(1, sizeof *d); if (!d) return NULL;
  d->refs = 1; d->w = p->pic_width_in_luma_samples; d->h = p->pic_height_in_luma_samples; d->ten = p->bit_depth_luma_minus8 == 2;
  d->vfd = open(g->vdev, O_RDWR | O_NONBLOCK | O_CLOEXEC); d->mfd = open(g->mdev, O_RDWR | O_CLOEXEC);
  if (d->vfd < 0 || d->mfd < 0) { msg("open %s/%s: %s", g->vdev, g->mdev, strerror(errno)); goto fail; }

  struct v4l2_format f = { .type = OUT };
  f.fmt.pix_mp.width = d->w; f.fmt.pix_mp.height = d->h; f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_HEVC_SLICE; f.fmt.pix_mp.num_planes = 1;
  size_t in = ALIGN((size_t)d->w * d->h * 3 / 2, 65536);        /* no coded picture is larger than the raw one */
  f.fmt.pix_mp.plane_fmt[0].sizeimage = in < 1 << 20 ? 1 << 20 : in;
  if (xioctl(d->vfd, VIDIOC_S_FMT, &f)) { msg("S_FMT in: %s", strerror(errno)); goto fail; }
  size_t insize = f.fmt.pix_mp.plane_fmt[0].sizeimage;

  struct v4l2_ctrl_hevc_sps sps; fill_sps(&sps, p);
  struct v4l2_ext_control e = { .id = V4L2_CID_STATELESS_HEVC_SPS, .size = sizeof sps, .ptr = &sps };
  struct v4l2_ext_controls es = { .which = V4L2_CTRL_WHICH_CUR_VAL, .count = 1, .controls = &e };
  if (xioctl(d->vfd, VIDIOC_S_EXT_CTRLS, &es)) { msg("this stream is not supported by the chip: %s", strerror(errno)); goto fail; }

  memset(&f, 0, sizeof f); f.type = CAP;
  f.fmt.pix_mp.width = d->w; f.fmt.pix_mp.height = d->h; f.fmt.pix_mp.pixelformat = d->ten ? FCC_NC30 : FCC_NC12; f.fmt.pix_mp.num_planes = 1;
  if (xioctl(d->vfd, VIDIOC_S_FMT, &f) || f.fmt.pix_mp.pixelformat != (unsigned)(d->ten ? FCC_NC30 : FCC_NC12)) { msg("S_FMT out: %s", strerror(errno)); goto fail; }
  d->colh = f.fmt.pix_mp.plane_fmt[0].bytesperline; d->ah = f.fmt.pix_mp.height; d->size = f.fmt.pix_mp.plane_fmt[0].sizeimage;
  size_t cols = d->ten ? (d->w + 95) / 96 : (d->w + 127) / 128;      /* everything that reads a picture later relies on this */
  if (d->ah < d->h || d->colh < d->ah + (d->ah + 1) / 2 || cols * 128 * d->colh > d->size) { msg("the chip's picture layout is not the expected one"); goto fail; }

  struct v4l2_requestbuffers r = { .count = NSLOT, .type = OUT, .memory = V4L2_MEMORY_MMAP };
  if (xioctl(d->vfd, VIDIOC_REQBUFS, &r) || r.count < NSLOT) { msg("REQBUFS: %s", strerror(errno)); goto fail; }
  for (int i = 0; i < NSLOT; i++) {
    struct v4l2_plane pl = {0}; struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .index = i, .length = 1, .m.planes = &pl };
    if (xioctl(d->vfd, VIDIOC_QUERYBUF, &b)) goto fail;
    void *m = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, d->vfd, pl.m.mem_offset);
    if (m == MAP_FAILED) { msg("mmap in: %s", strerror(errno)); goto fail; }
    d->s[i].map = m; d->s[i].size = pl.length < insize ? pl.length : insize;
    if (xioctl(d->mfd, MEDIA_IOC_REQUEST_ALLOC, &d->s[i].rfd)) { msg("request: %s", strerror(errno)); goto fail; }
  }
  return d;
fail:
  if (d->vfd < 0) d->vfd = open("/dev/null", O_RDONLY);
  if (d->mfd < 0) d->mfd = open("/dev/null", O_RDONLY);
  dec_unref(d); return NULL;
}

static int cap_new(struct dec *d) {                    /* one more picture buffer, made when it is needed */
  for (int i = 0; i < d->ncap; i++) if (!d->c[i].used && !d->c[i].pending) { d->c[i].used = 1; return i; }
  if (d->ncap == NCAP) return -1;
  struct v4l2_create_buffers cb = { .count = 1, .memory = V4L2_MEMORY_MMAP, .format.type = CAP };
  if (xioctl(d->vfd, VIDIOC_G_FMT, &cb.format) || xioctl(d->vfd, VIDIOC_CREATE_BUFS, &cb) || cb.count != 1) { msg("CREATE_BUFS: %s", strerror(errno)); return -1; }
  int i = cb.index; if (i >= NCAP) return -1;
  struct v4l2_exportbuffer x = { .type = CAP, .index = i, .plane = 0, .flags = O_RDWR | O_CLOEXEC };
  if (xioctl(d->vfd, VIDIOC_EXPBUF, &x)) { msg("EXPBUF: %s", strerror(errno)); return -1; }
  memset(&d->c[i], 0, sizeof d->c[i]); d->c[i].dfd = x.fd; d->c[i].size = d->size; d->c[i].used = 1; d->ncap = i + 1;
  return i;
}

static int reap(struct dec *d) {                       /* collect finished pictures; 1 if there was one */
  int got = 0;
  for (;;) {
    struct v4l2_plane pl = {0}; struct v4l2_buffer b = { .type = CAP, .memory = V4L2_MEMORY_MMAP, .length = 1, .m.planes = &pl };
    if (xioctl(d->vfd, VIDIOC_DQBUF, &b)) return got;
    if (b.index < NCAP) { d->c[b.index].pending = 0; d->c[b.index].err = !!(b.flags & V4L2_BUF_FLAG_ERROR); }
    got = 1;
  }
}

/* lock held; let go of it while waiting so that decoding continues */
static int cap_wait(struct drv *g, struct dec *d, int i, uint64_t ns) {
  struct timespec t0, t; clock_gettime(CLOCK_MONOTONIC, &t0); d->refs++;
  int ok = 1;
  while (d->c[i].pending) {
    if (reap(d)) continue;
    int fd = d->vfd; UNLOCK;
    struct pollfd p = { .fd = fd, .events = POLLIN }; poll(&p, 1, 20);
    if (p.revents & POLLERR) usleep(300);
    LOCK;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if ((uint64_t)((t.tv_sec - t0.tv_sec) * 1000000000LL + t.tv_nsec - t0.tv_nsec) > ns) { reap(d); ok = !d->c[i].pending; break; }
  }
  dec_unref(d); return ok;
}

static int slot_get(struct dec *d) {
  int i = d->next; struct slot *s = &d->s[i];
  if (s->queued) {
    struct pollfd p = { .fd = s->rfd, .events = POLLPRI };
    if (poll(&p, 1, 2000) <= 0) { msg("the chip did not answer"); d->dead = 1; return -1; }
    struct v4l2_plane pl = {0}; struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .length = 1, .m.planes = &pl };
    if (xioctl(d->vfd, VIDIOC_DQBUF, &b)) { msg("DQBUF in: %s", strerror(errno)); d->dead = 1; return -1; }
    if (xioctl(s->rfd, MEDIA_REQUEST_IOC_REINIT, NULL)) { msg("REINIT: %s", strerror(errno)); d->dead = 1; return -1; }
    s->queued = 0;
  }
  return i;
}

/* FFmpeg counts the slice header after removing the 00 00 03 escape bytes; the chip wants the place in the raw data */
static unsigned raw_offset(const uint8_t *p, unsigned n, unsigned off) {
  unsigned i = 0, got = 0, z = 0;
  while (i < n && got < off) {
    if (z >= 2 && p[i] == 3) { z = 0; i++; continue; }
    z = p[i] ? 0 : z + 1; i++; got++;
  }
  if (z >= 2 && i < n && p[i] == 3) i++;
  return i;
}

/* Kernels disagree on bit_size. For these two picture formats Raspberry Pi's kernels (6.12, 6.18, their 7.0) count from the start of the buffer;
   Ubuntu's 7.0.0-1024-raspi counts the slice alone. The first way on the second kind of kernel always fails loudly, but the second way on the first
   kind can quietly cut off the end of a slice. So the first way is tried first, the first picture is waited for, and only if that picture then
   works the other way is the other way kept. RPIHEVC_OLD_BITS=1 or 0 decides it by hand. */
static int bits_old = 1, bits_known;

static int fill_slice(struct ctx *x, struct v4l2_ctrl_hevc_slice_params *o, const VASliceParameterBufferHEVC *p, const uint8_t *nal, size_t base, const int8_t *map) {
  memset(o, 0, sizeof *o);
  unsigned hdr = raw_offset(nal, p->slice_data_size, p->slice_data_byte_offset);
  if (hdr >= p->slice_data_size || p->num_ref_idx_l0_active_minus1 > 14 || p->num_ref_idx_l1_active_minus1 > 14) return -1;   /* nothing after the header, or more references than there can be */
  o->data_byte_offset = base + hdr; o->bit_size = 8 * (p->slice_data_size - hdr) - 1;
  if (bits_old) o->bit_size += 8 * o->data_byte_offset;
  o->nal_unit_type = nal[0] >> 1 & 63; o->nuh_temporal_id_plus1 = nal[1] & 7;
  o->slice_type = p->LongSliceFlags.fields.slice_type; o->colour_plane_id = p->LongSliceFlags.fields.color_plane_id;
  o->slice_pic_order_cnt = x->pp.CurrPic.pic_order_cnt;
  X(num_ref_idx_l0_active_minus1, num_ref_idx_l0_active_minus1); X(num_ref_idx_l1_active_minus1, num_ref_idx_l1_active_minus1);
  o->collocated_ref_idx = p->collocated_ref_idx == 0xff ? 0 : p->collocated_ref_idx;
  X(five_minus_max_num_merge_cand, five_minus_max_num_merge_cand); X(slice_qp_delta, slice_qp_delta);
  X(slice_cb_qp_offset, slice_cb_qp_offset); X(slice_cr_qp_offset, slice_cr_qp_offset);
  X(slice_beta_offset_div2, slice_beta_offset_div2); X(slice_tc_offset_div2, slice_tc_offset_div2);
  o->slice_segment_addr = p->slice_segment_address;
  for (int i = 0; i < 15; i++) {
    int a = p->RefPicList[0][i], b = p->RefPicList[1][i];
    o->ref_idx_l0[i] = a < 15 && map[a] >= 0 ? map[a] : 0; o->ref_idx_l1[i] = b < 15 && map[b] >= 0 ? map[b] : 0;
  }
  struct v4l2_hevc_pred_weight_table *w = &o->pred_weight_table;
  w->luma_log2_weight_denom = p->luma_log2_weight_denom; w->delta_chroma_log2_weight_denom = p->delta_chroma_log2_weight_denom;
  memcpy(w->delta_luma_weight_l0, p->delta_luma_weight_l0, 15); memcpy(w->delta_luma_weight_l1, p->delta_luma_weight_l1, 15);
  memcpy(w->luma_offset_l0, p->luma_offset_l0, 15); memcpy(w->luma_offset_l1, p->luma_offset_l1, 15);
  memcpy(w->delta_chroma_weight_l0, p->delta_chroma_weight_l0, 30); memcpy(w->delta_chroma_weight_l1, p->delta_chroma_weight_l1, 30);
  memcpy(w->chroma_offset_l0, p->ChromaOffsetL0, 30); memcpy(w->chroma_offset_l1, p->ChromaOffsetL1, 30);
#define L(b,f) F(p->LongSliceFlags.fields.b, V4L2_HEVC_SLICE_PARAMS_FLAG_##f)
  L(slice_sao_luma_flag, SLICE_SAO_LUMA); L(slice_sao_chroma_flag, SLICE_SAO_CHROMA); L(slice_temporal_mvp_enabled_flag, SLICE_TEMPORAL_MVP_ENABLED);
  L(mvd_l1_zero_flag, MVD_L1_ZERO); L(cabac_init_flag, CABAC_INIT); L(collocated_from_l0_flag, COLLOCATED_FROM_L0);
  L(slice_deblocking_filter_disabled_flag, SLICE_DEBLOCKING_FILTER_DISABLED);
  L(slice_loop_filter_across_slices_enabled_flag, SLICE_LOOP_FILTER_ACROSS_SLICES_ENABLED); L(dependent_slice_segment_flag, DEPENDENT_SLICE_SEGMENT);
  return 0;
}

/* ------------------------------------------------------------------ decoding calls */

static VAStatus BeginPicture(VADriverContextP c, VAContextID id, VASurfaceID t) {
  D; LOCK; struct ctx *x = C(g, id); VAStatus r = VA_STATUS_SUCCESS;
  if (!x) r = VA_STATUS_ERROR_INVALID_CONTEXT; else if (!S(g, t)) r = VA_STATUS_ERROR_INVALID_SURFACE;
  else { x->cur = t; x->have_pic = x->have_iq = x->npend = x->ns = x->bad = x->have_pipe = 0; x->len = 0; x->slot = -1; }
  UNLOCK; return r;
}

static VAStatus picture(struct drv *g, struct ctx *x) {          /* picture parameters came in: get the chip ready */
  const VAPictureParameterBufferHEVC *p = &x->pp; struct dec *d = x->d; int ten = p->bit_depth_luma_minus8 == 2;
  if (p->pic_fields.bits.chroma_format_idc != 1 || p->bit_depth_luma_minus8 != p->bit_depth_chroma_minus8 || (p->bit_depth_luma_minus8 && !ten)) return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
  if (p->pic_width_in_luma_samples < 16 || p->pic_height_in_luma_samples < 16 || p->pic_width_in_luma_samples > 4096 || p->pic_height_in_luma_samples > 4096) return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
  if (p->pic_fields.bits.tiles_enabled_flag && (p->num_tile_columns_minus1 > 19 || p->num_tile_rows_minus1 > 21)) return VA_STATUS_ERROR_INVALID_PARAMETER;
  if (d && (d->dead || d->w != p->pic_width_in_luma_samples || d->h != p->pic_height_in_luma_samples || d->ten != ten)) { dec_unref(d); d = x->d = NULL; }
  if (!d && !(d = x->d = dec_open(g, p))) return VA_STATUS_ERROR_DECODING_ERROR;
  x->slot = slot_get(d); if (x->slot < 0) return VA_STATUS_ERROR_HW_BUSY;
  x->have_pic = 1; return VA_STATUS_SUCCESS;
}

static VAStatus RenderPicture(VADriverContextP c, VAContextID id, VABufferID *bl, int n) {
  D; LOCK; struct ctx *x = C(g, id); VAStatus r = x ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_CONTEXT;
  for (int i = 0; i < n && r == VA_STATUS_SUCCESS; i++) {
    struct vbuf *b = B(g, bl[i]); if (!b) { r = VA_STATUS_ERROR_INVALID_BUFFER; break; }
    if (x->vpp) {
      if (b->t != VAProcPipelineParameterBufferType || b->size < sizeof x->pipe) { r = VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE; break; }
      memcpy(&x->pipe, b->data, sizeof x->pipe); x->have_pipe = 1; if ((x->have_part = x->pipe.surface_region != NULL)) x->part = *x->pipe.surface_region;
      const VARectangle *q = x->pipe.output_region; struct surf *t = S(g, x->cur);      /* the whole new picture, no filters, no turning */
      if (x->pipe.num_filters || x->pipe.rotation_state || x->pipe.mirror_state || !t || (q && (q->x || q->y || q->width != t->w || q->height != t->h))) r = VA_STATUS_ERROR_UNIMPLEMENTED;
      continue;
    }
    if (b->t == VAPictureParameterBufferType) { memcpy(&x->pp, b->data, sizeof x->pp); r = picture(g, x); }
    else if (b->t == VAIQMatrixBufferType) { memcpy(&x->iq, b->data, sizeof x->iq); x->have_iq = 1; }
    else if (b->t == VASliceParameterBufferType) {
      for (unsigned k = 0; k < b->n; k++) {
        if (x->npend + x->ns >= NSLICE) { r = VA_STATUS_ERROR_MAX_NUM_EXCEEDED; break; }
        memcpy(&x->pend[x->npend++], b->data + (size_t)k * b->size, sizeof x->pend[0]);
      }
    } else if (b->t == VASliceDataBufferType) {
      if (!x->have_pic) { r = VA_STATUS_ERROR_OPERATION_FAILED; break; }
      struct slot *s = &x->d->s[x->slot]; size_t len = (size_t)b->size * b->n;
      if (x->len + len > s->size) { msg("coded picture too large"); r = VA_STATUS_ERROR_NOT_ENOUGH_BUFFER; break; }
      int8_t map[15]; int m = 0; for (int k = 0; k < 15; k++) { const VAPictureHEVC *q = &x->pp.ReferenceFrames[k]; map[k] = q->picture_id == VA_INVALID_ID || q->flags & VA_PICTURE_HEVC_INVALID ? -1 : m++; }
      for (int k = 0; k < x->npend; k++) {
        const VASliceParameterBufferHEVC *p = &x->pend[k];
        if (p->slice_data_size < 3 || (size_t)p->slice_data_offset + p->slice_data_size > len) { r = VA_STATUS_ERROR_INVALID_PARAMETER; break; }
        if (fill_slice(x, &x->sl[x->ns], p, b->data + p->slice_data_offset, x->len + p->slice_data_offset, map)) { r = VA_STATUS_ERROR_INVALID_PARAMETER; break; }
        x->ns++;
      }
      x->npend = 0; memcpy(s->map + x->len, b->data, len); x->len += len;
    }
  }
  if (r != VA_STATUS_SUCCESS && x) x->bad = 1;
  UNLOCK; return r;
}

/* video processing: a smaller NV12 or P010 copy of a decoded picture. The lock is held on the way in and out, not while the graphics chip works. */
static VAStatus shrink(struct drv *g, struct ctx *x) {
  struct surf *o = S(g, x->cur), *s = x->have_pipe ? S(g, x->pipe.surface) : NULL; if (!o || !s || !s->d || x->bad || o == s) return VA_STATUS_ERROR_OPERATION_FAILED;
  struct dec *d = s->d; struct cap *k = &d->c[s->ci]; if (k->pending && !cap_wait(g, d, s->ci, 2000000000ull)) return VA_STATUS_ERROR_TIMEDOUT;
  if (!g->shr && !g->shr_tried) { g->shr_tried = 1; g->shr = shr_open(); if (!g->shr) msg("no Vulkan on the graphics chip: pictures cannot be made smaller"); }
  if (!g->shr) return VA_STATUS_ERROR_UNIMPLEMENTED;
  if (!k->gpu) { d->shr = g->shr; if (!(k->gpu = shr_import(g->shr, k->dfd, d->size))) { msg("the graphics chip refused a picture"); return VA_STATUS_ERROR_ALLOCATION_FAILED; } }
  if (o->d) { o->d->c[o->ci].used = 0; dec_unref(o->d); o->d = NULL; }
  if (!o->small) {
    if (!(o->small = calloc(1, sizeof *o->small))) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    o->small->w = o->w; o->small->h = o->h; o->small->ten = o->ten;
    if (shr_target(g->shr, o->small)) { free(o->small); o->small = NULL; msg("no room for a new picture"); return VA_STATUS_ERROR_ALLOCATION_FAILED; }
  }
  struct shr_job j = { 0, 0, d->w, d->h, d->ten, d->colh, (size_t)d->ah * 128 };
  if (x->have_part) { j.x = x->part.x; j.y = x->part.y; j.w = x->part.width; j.h = x->part.height; } else { j.w = s->w < d->w ? s->w : d->w; j.h = s->h < d->h ? s->h : d->h; }
  if (!j.x && !j.y && j.w > 2 * o->w && j.w <= 2 * o->w + 3 && j.h >= 2 * o->h && j.h <= 2 * o->h + 3) j.w = 2 * o->w;    /* nearly half: leave out up to three rows or columns */
  if (!j.x && !j.y && j.w == 2 * o->w && j.h > 2 * o->h && j.h <= 2 * o->h + 3) j.h = 2 * o->h;                             /* and take the quick way */
  if (j.x < 0 || j.y < 0 || j.w < 2 || j.h < 2 || j.x + j.w > d->w || j.y + j.h > d->h) return VA_STATUS_ERROR_INVALID_PARAMETER;
  struct shr_src *q = k->gpu; struct shr_dst *t = o->small; struct shr *h = g->shr; d->refs++; UNLOCK; int bad = shr_run(h, q, t, &j); LOCK; dec_unref(d);
  return bad ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
}

static VAStatus EndPicture(VADriverContextP c, VAContextID id) {
  D; LOCK; struct ctx *x = C(g, id); VAStatus r = VA_STATUS_ERROR_DECODING_ERROR;
  if (!x) { UNLOCK; return VA_STATUS_ERROR_INVALID_CONTEXT; }
  if (x->vpp) { r = shrink(g, x); UNLOCK; return r; }
  struct surf *s = S(g, x->cur); struct dec *d = x->d;
  if (!s || x->bad || !x->have_pic || !x->ns || d->dead) goto out;
  if (s->d != d) {                                   /* give the surface a picture buffer of this decoder */
    if (s->d) { s->d->c[s->ci].used = 0; dec_unref(s->d); s->d = NULL; }
    int i = cap_new(d); if (i < 0) { r = VA_STATUS_ERROR_ALLOCATION_FAILED; goto out; }
    s->d = d; s->ci = i; d->refs++;
  }
  struct cap *k = &d->c[s->ci];
  if (k->pending && !cap_wait(g, d, s->ci, 2000000000ull)) goto out;
  k->ts = ++d->n; k->err = 0;

  struct v4l2_ctrl_hevc_sps sps; struct v4l2_ctrl_hevc_pps pps; struct v4l2_ctrl_hevc_decode_params dp; struct v4l2_ctrl_hevc_scaling_matrix sm;
  fill_sps(&sps, &x->pp); fill_pps(&pps, &x->pp); memset(&dp, 0, sizeof dp);
  dp.pic_order_cnt_val = x->pp.CurrPic.pic_order_cnt;
  if (x->pp.slice_parsing_fields.bits.RapPicFlag) dp.flags |= V4L2_HEVC_DECODE_PARAM_FLAG_IRAP_PIC;
  if (x->pp.slice_parsing_fields.bits.IdrPicFlag) dp.flags |= V4L2_HEVC_DECODE_PARAM_FLAG_IDR_PIC;
  for (int i = 0; i < 15; i++) {
    const VAPictureHEVC *q = &x->pp.ReferenceFrames[i]; if (q->picture_id == VA_INVALID_ID || q->flags & VA_PICTURE_HEVC_INVALID) continue;
    int n = dp.num_active_dpb_entries++; struct surf *rs = S(g, q->picture_id);
    dp.dpb[n].timestamp = rs && rs->d == d ? d->c[rs->ci].ts * 1000 : 0; dp.dpb[n].pic_order_cnt_val = q->pic_order_cnt;
    if (q->flags & VA_PICTURE_HEVC_LONG_TERM_REFERENCE) dp.dpb[n].flags = V4L2_HEVC_DPB_ENTRY_LONG_TERM_REFERENCE;
    if (q->flags & VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE) dp.poc_st_curr_before[dp.num_poc_st_curr_before++] = n;
    if (q->flags & VA_PICTURE_HEVC_RPS_ST_CURR_AFTER) dp.poc_st_curr_after[dp.num_poc_st_curr_after++] = n;
    if (q->flags & VA_PICTURE_HEVC_RPS_LT_CURR) dp.poc_lt_curr[dp.num_poc_lt_curr++] = n;
  }
  struct slot *sl; int second = 0;
again:
  sl = &d->s[x->slot];
  struct v4l2_ext_control e[5] = {
    { .id = V4L2_CID_STATELESS_HEVC_SPS, .size = sizeof sps, .ptr = &sps }, { .id = V4L2_CID_STATELESS_HEVC_PPS, .size = sizeof pps, .ptr = &pps },
    { .id = V4L2_CID_STATELESS_HEVC_DECODE_PARAMS, .size = sizeof dp, .ptr = &dp },
    { .id = V4L2_CID_STATELESS_HEVC_SLICE_PARAMS, .size = sizeof x->sl[0] * x->ns, .ptr = x->sl } };
  struct v4l2_ext_controls es = { .which = V4L2_CTRL_WHICH_REQUEST_VAL, .request_fd = sl->rfd, .count = 4, .controls = e };
  if (x->pp.pic_fields.bits.scaling_list_enabled_flag) {
    if (x->have_iq) {
      memcpy(sm.scaling_list_4x4, x->iq.ScalingList4x4, 96); memcpy(sm.scaling_list_8x8, x->iq.ScalingList8x8, 384);
      memcpy(sm.scaling_list_16x16, x->iq.ScalingList16x16, 384); memcpy(sm.scaling_list_32x32, x->iq.ScalingList32x32, 128);
      memcpy(sm.scaling_list_dc_coef_16x16, x->iq.ScalingListDC16x16, 6); memcpy(sm.scaling_list_dc_coef_32x32, x->iq.ScalingListDC32x32, 2);
    } else memset(&sm, 16, sizeof sm);
    e[es.count++] = (struct v4l2_ext_control){ .id = V4L2_CID_STATELESS_HEVC_SCALING_MATRIX, .size = sizeof sm, .ptr = &sm };
  }
  if (xioctl(d->vfd, VIDIOC_S_EXT_CTRLS, &es)) { msg("controls (error at %u of %u): %s", es.error_idx, es.count, strerror(errno)); goto out; }

  struct v4l2_plane pl = { .bytesused = x->len };
  struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .index = x->slot, .length = 1, .m.planes = &pl, .flags = V4L2_BUF_FLAG_REQUEST_FD, .request_fd = sl->rfd };
  b.timestamp.tv_sec = k->ts / 1000000; b.timestamp.tv_usec = k->ts % 1000000;
  if (xioctl(d->vfd, VIDIOC_QBUF, &b)) { msg("QBUF in: %s", strerror(errno)); xioctl(sl->rfd, MEDIA_REQUEST_IOC_REINIT, NULL); goto out; }
  if (xioctl(sl->rfd, MEDIA_REQUEST_IOC_QUEUE, NULL)) { msg("request queue: %s", strerror(errno)); xioctl(sl->rfd, MEDIA_REQUEST_IOC_REINIT, NULL); goto out; }
  sl->queued = 1; d->next = (x->slot + 1) % NSLOT;
  struct v4l2_plane pc = {0}; struct v4l2_buffer bc = { .type = CAP, .memory = V4L2_MEMORY_MMAP, .index = s->ci, .length = 1, .m.planes = &pc };
  if (xioctl(d->vfd, VIDIOC_QBUF, &bc)) { msg("QBUF out: %s", strerror(errno)); d->dead = 1; goto out; }
  k->pending = 1;
  if (!d->streaming) {
    int t = CAP; if (xioctl(d->vfd, VIDIOC_STREAMON, &t)) { msg("STREAMON: %s", strerror(errno)); d->dead = 1; goto out; }
    d->streaming = 1; t = OUT; if (xioctl(d->vfd, VIDIOC_STREAMON, &t)) { msg("STREAMON: %s", strerror(errno)); d->dead = 1; goto out; }
  }
  reap(d); r = VA_STATUS_SUCCESS;
  if (bits_known < 16 && cap_wait(g, d, s->ci, 2000000000ull)) {
    if (!k->err) bits_known = 16;
    else {                                             /* the same picture once more, counted the other way */
      bits_old = !bits_old; if (second) { bits_known++; goto out; }                    /* neither works: the picture is at fault. Ask again with the next one */
      int from = x->slot, to = slot_get(d); if (to < 0) goto out;
      memcpy(d->s[to].map, d->s[from].map, x->len); x->slot = to; second = 1; k->ts = ++d->n; k->err = 0;
      for (int i = 0; i < x->ns; i++) x->sl[i].bit_size += (bits_old ? 8 : -8) * (int)x->sl[i].data_byte_offset;
      goto again;
    }
  }
out:
  UNLOCK; return r;
}

static VAStatus SyncSurface2(VADriverContextP c, VASurfaceID id, uint64_t ns) {
  D; LOCK; struct surf *s = S(g, id); VAStatus r = VA_STATUS_SUCCESS;
  if (!s) r = VA_STATUS_ERROR_INVALID_SURFACE;
  else if (s->d) {
    struct dec *d = s->d; int i = s->ci; if (ns > 3000000000ull) ns = 3000000000ull;
    if (d->c[i].pending && !cap_wait(g, d, i, ns)) r = VA_STATUS_ERROR_TIMEDOUT;
    else if (d->c[i].err) r = VA_STATUS_ERROR_DECODING_ERROR;
  }
  UNLOCK; return r;
}
static VAStatus SyncSurface(VADriverContextP c, VASurfaceID id) { return SyncSurface2(c, id, ~0ull); }

static VAStatus QuerySurfaceStatus(VADriverContextP c, VASurfaceID id, VASurfaceStatus *st) {
  D; LOCK; struct surf *s = S(g, id); if (s && s->d) reap(s->d);
  if (s) *st = s->d && s->d->c[s->ci].pending ? VASurfaceRendering : VASurfaceReady;
  UNLOCK; return s ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SURFACE;
}

/* ------------------------------------------------------------------ reading a picture back (columns -> ordinary rows) */

/* one column, rows y0..y1: the memory is not cached, so read 64 bytes at a time and in order */
static void col10(uint8_t *dst, size_t pitch, const uint8_t *src, int rows, int nwords) {
  const uint16x8_t k = vdupq_n_u16(0xffc0);
  for (int y = 0; y < rows; y++, dst += pitch, src += 128) {
    uint16_t *o = (uint16_t *)dst;
    for (int i = 0; i < nwords; i += 16) {
      uint32x4x4_t w = vld1q_u32_x4((const uint32_t *)src + i);
      for (int h = 0; h < 2; h++, o += 24) {
        uint16x8_t a = vreinterpretq_u16_u32(w.val[2 * h]), b = vreinterpretq_u16_u32(w.val[2 * h + 1]);
        uint16x8_t lo = vuzp1q_u16(a, b), hi = vuzp2q_u16(a, b);
        uint16x8x3_t t = { { vshlq_n_u16(lo, 6), vandq_u16(vshrn_high_n_u32(vshrn_n_u32(w.val[2 * h], 4), w.val[2 * h + 1], 4), k), vandq_u16(vshlq_n_u16(hi, 2), k) } };
        vst3q_u16(o, t);
      }
    }
  }
}
static void col8(uint8_t *dst, size_t pitch, const uint8_t *src, int rows) {
  for (int y = 0; y < rows; y++, dst += pitch, src += 128) {
    vst1q_u8_x4(dst, vld1q_u8_x4(src)); vst1q_u8_x4(dst + 64, vld1q_u8_x4(src + 64));
  }
}
static void plane(uint8_t *dst, size_t pitch, const uint8_t *src, size_t colbytes, int samples, int rows, int ten) {
  int per = ten ? 96 : 128, out = ten ? 192 : 128;
  enum { BAND = 16 };
  for (int y = 0; y < rows; y += BAND) {
    int n = rows - y < BAND ? rows - y : BAND;
    for (int x = 0, k = 0; x < samples; x += per, k++) {
      const uint8_t *s = src + k * colbytes + (size_t)y * 128; uint8_t *o = dst + y * pitch + (size_t)k * out;
      if (samples - x >= per) { if (ten) col10(o, pitch, s, n, 32); else col8(o, pitch, s, n); }
      else {
        uint8_t t[BAND * 192]; if (ten) col10(t, 192, s, n, 32); else col8(t, 128, s, n);
        for (int j = 0; j < n; j++) memcpy(o + j * pitch, t + j * out, (size_t)(samples - x) * (ten ? 2 : 1));
      }
    }
  }
}

/* the kernel's picture memory is not cached, so one core reads it slowly: three share the work */
enum { NCOPY = 3 };
struct part { uint8_t *y, *c; size_t py, pc, cb; const uint8_t *sy, *sc; int w, h, y0, y1, ten; };
static void *copy_part(void *a) {
  struct part *p = a; int c0 = p->y0 / 2, c1 = p->y1 == p->h ? (p->h + 1) / 2 : p->y1 / 2;
  plane(p->y + p->y0 * p->py, p->py, p->sy + p->y0 * 128, p->cb, p->w, p->y1 - p->y0, p->ten);
  plane(p->c + c0 * p->pc, p->pc, p->sc + c0 * 128, p->cb, ALIGN(p->w, 2), c1 - c0, p->ten);
  return NULL;
}
static void copy_picture(struct part p) {
  struct part q[NCOPY]; pthread_t t[NCOPY]; int n = p.h < 256 ? 1 : NCOPY, ok[NCOPY] = {0};
  for (int i = 0; i < n; i++) { q[i] = p; q[i].y0 = p.h * i / n / 16 * 16; q[i].y1 = i == n - 1 ? p.h : p.h * (i + 1) / n / 16 * 16; }
  for (int i = 1; i < n; i++) ok[i] = !pthread_create(&t[i], NULL, copy_part, &q[i]);
  copy_part(&q[0]);
  for (int i = 1; i < n; i++) if (ok[i]) pthread_join(t[i], NULL); else copy_part(&q[i]);
}

static const VAImageFormat fmts[2] = { { .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 }, { .fourcc = VA_FOURCC_P010, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24 } };
static VAStatus QueryImageFormats(VADriverContextP c, VAImageFormat *l, int *n) { memcpy(l, fmts, sizeof fmts); *n = 2; return VA_STATUS_SUCCESS; }

static VAStatus CreateBuffer(VADriverContextP c, VAContextID ctx, VABufferType t, unsigned size, unsigned n, void *data, VABufferID *id);
static VAStatus DestroyBuffer(VADriverContextP c, VABufferID id);

static VAStatus CreateImage(VADriverContextP c, VAImageFormat *f, int w, int h, VAImage *im) {
  D; int ten = f->fourcc == VA_FOURCC_P010; if (!ten && f->fourcc != VA_FOURCC_NV12) return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
  if (w < 1 || h < 1 || w > 8192 || h > 8192) return VA_STATUS_ERROR_INVALID_PARAMETER;
  int i; LOCK; for (i = 0; i < NIMG && g->img[i].used; i++); if (i < NIMG) g->img[i].used = 1; UNLOCK;
  if (i == NIMG) return VA_STATUS_ERROR_ALLOCATION_FAILED;
  memset(im, 0, sizeof *im); im->image_id = IMG0 + i; im->format = ten ? fmts[1] : fmts[0]; im->width = w; im->height = h; im->num_planes = 2;
  im->pitches[0] = im->pitches[1] = ALIGN(w, 64) * (ten ? 2 : 1); im->offsets[1] = im->pitches[0] * ALIGN(h, 2);
  im->data_size = im->offsets[1] + im->pitches[1] * ((h + 1) / 2);
  VAStatus r = CreateBuffer(c, 0, VAImageBufferType, im->data_size, 1, NULL, &im->buf);
  if (r) g->img[i].used = 0; else g->img[i].v = *im;
  return r;
}
static VAStatus DestroyImage(VADriverContextP c, VAImageID id) {
  D; unsigned i = id - IMG0; if (i >= NIMG || !g->img[i].used) return VA_STATUS_ERROR_INVALID_IMAGE;
  DestroyBuffer(c, g->img[i].v.buf); g->img[i].used = 0; return VA_STATUS_SUCCESS;
}
static VAStatus GetImage(VADriverContextP c, VASurfaceID id, int x, int y, unsigned w, unsigned h, VAImageID im) {
  D; VAStatus r = SyncSurface(c, id); if (r) return r;
  unsigned i = im - IMG0; if (i >= NIMG || !g->img[i].used) return VA_STATUS_ERROR_INVALID_IMAGE;
  LOCK; struct surf *s = S(g, id); VAImage *v = &g->img[i].v; struct vbuf *b = B(g, v->buf);
  if (s && b && s->small) {                          /* a picture made smaller by the graphics chip */
    struct shr_dst *k = s->small; int fits = !x && !y && w <= v->width && h <= v->height && (int)w <= k->w && (int)h <= k->h && (v->format.fourcc == VA_FOURCC_P010) == !!k->ten; uint8_t *d = b->data; struct shr *q = g->shr; UNLOCK;
    return !fits || shr_read(q, k, (uint8_t *[2]){ d + v->offsets[0], d + v->offsets[1] }, (uint32_t[2]){ v->pitches[0], v->pitches[1] }, w, h) ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
  }
  if (!s || !b || !s->d || x || y || w > v->width || h > v->height || (int)w > s->d->w || (int)h > ALIGN(s->d->h, 8) || (v->format.fourcc == VA_FOURCC_P010) != s->d->ten) { UNLOCK; return VA_STATUS_ERROR_OPERATION_FAILED; }
  struct dec *d = s->d; struct cap *k = &d->c[s->ci];
  if (!k->map) { void *m = mmap(NULL, k->size, PROT_READ, MAP_SHARED, k->dfd, 0); if (m == MAP_FAILED) { UNLOCK; return VA_STATUS_ERROR_OPERATION_FAILED; } k->map = m; }
  d->refs++; const uint8_t *src = k->map; uint8_t *dst = b->data; int fd = k->dfd; UNLOCK;
  struct dma_buf_sync sy = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ }; xioctl(fd, DMA_BUF_IOCTL_SYNC, &sy);
  size_t cb = (size_t)d->colh * 128;
  copy_picture((struct part){ dst + v->offsets[0], dst + v->offsets[1], v->pitches[0], v->pitches[1], cb, src, src + (size_t)d->ah * 128, w, h, 0, h, d->ten });
  sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ; xioctl(fd, DMA_BUF_IOCTL_SYNC, &sy);
  LOCK; dec_unref(d); UNLOCK; return VA_STATUS_SUCCESS;
}

/* A player asks for a sample picture before anything is decoded (to see whether the desktop takes the layout). It gets a black one. */
static int blank(int w, int h, int ten, int *ah, int *colh, size_t *size) {
  int r = -1, cols = ten ? (w + 95) / 96 : (w + 127) / 128; *ah = ALIGN(h, 16); *colh = *ah * 3 / 2; *size = ALIGN((size_t)cols * 128 * *colh, 4096);
  for (int i = 128; i < 144 && r < 0; i++) {
    char p[32], n[16] = ""; snprintf(p, sizeof p, "/dev/dri/renderD%d", i); int fd = open(p, O_RDWR | O_CLOEXEC); if (fd < 0) continue;
    struct drm_version v = { .name_len = sizeof n - 1, .name = n };
    struct drm_v3d_create_bo b = { .size = *size }; struct drm_v3d_mmap_bo m = {0}; struct drm_prime_handle e = { .flags = O_CLOEXEC | O_RDWR };
    if (!xioctl(fd, DRM_IOCTL_VERSION, &v) && !strcmp(n, "v3d") && !xioctl(fd, DRM_IOCTL_V3D_CREATE_BO, &b)) {
      m.handle = e.handle = b.handle; uint32_t *q = MAP_FAILED;
      if (!xioctl(fd, DRM_IOCTL_V3D_MMAP_BO, &m)) q = mmap(NULL, *size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
      if (q != MAP_FAILED) {
        uint32_t y = ten ? 64u * 0x100401 : 0x10101010, uv = ten ? 512u * 0x100401 : 0x80808080;
        for (size_t k = 0; k < (size_t)cols * 128 * *colh / 4; k++) q[k] = (int)(k * 4 % ((size_t)*colh * 128) / 128) < *ah ? y : uv;
        munmap(q, *size); if (!xioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &e)) r = e.fd;
      }
    }
    close(fd);
  }
  return r;
}

static VAStatus ExportSurfaceHandle(VADriverContextP c, VASurfaceID id, uint32_t mt, uint32_t fl, void *desc) {
  if (mt != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
  D; LOCK; struct surf *s = S(g, id); VADRMPRIMESurfaceDescriptor *o = desc;
  if (!s) { UNLOCK; return VA_STATUS_ERROR_INVALID_SURFACE; }
  if (s->small) {                                    /* an ordinary picture in the graphics chip's own layout, one buffer for each plane */
    const struct shr_dst *k = s->small; int sep = !!(fl & VA_EXPORT_SURFACE_SEPARATE_LAYERS); memset(o, 0, sizeof *o);
    o->fourcc = k->ten ? VA_FOURCC_P010 : VA_FOURCC_NV12; o->width = k->w; o->height = k->h; o->num_objects = 2; o->num_layers = sep ? 2 : 1;
    if (!sep) { o->layers[0].drm_format = k->ten ? DRM_FORMAT_P010 : DRM_FORMAT_NV12; o->layers[0].num_planes = 2; }
    for (int i = 0; i < 2; i++) {
      o->objects[i].fd = fcntl(k->fd[i], F_DUPFD_CLOEXEC, 3); o->objects[i].size = k->size[i]; o->objects[i].drm_format_modifier = k->mod; int l = sep ? i : 0, p = sep ? 0 : i;
      if (sep) { o->layers[i].drm_format = k->ten ? (i ? DRM_FORMAT_GR1616 : DRM_FORMAT_R16) : i ? DRM_FORMAT_GR88 : DRM_FORMAT_R8; o->layers[i].num_planes = 1; }
      o->layers[l].object_index[p] = i; o->layers[l].offset[p] = k->off[i]; o->layers[l].pitch[p] = k->pitch[i];
    }
    UNLOCK; return o->objects[0].fd < 0 || o->objects[1].fd < 0 ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
  }
  struct dec *d = s->d, e; int fd, ten;
  if (d) { fd = fcntl(d->c[s->ci].dfd, F_DUPFD_CLOEXEC, 3); ten = d->ten; }
  else { d = &e; e.w = s->w; e.h = s->h; ten = s->ten; fd = blank(s->w, s->h, ten, &e.ah, &e.colh, &e.size); }
  /* two spellings of one layout: the height of a column inside the modifier, or (as the graphics driver announces it) in the place of the pitch */
  static int plain = -1; if (plain < 0) plain = getenv("RPIHEVC_PLAIN") != NULL;
  memset(o, 0, sizeof *o); o->fourcc = ten ? VA_FOURCC_P010 : VA_FOURCC_NV12; o->width = d->w; o->height = d->h;
  o->num_objects = 1; o->objects[0].fd = fd; o->objects[0].size = d->size; o->objects[0].drm_format_modifier = DRM_FORMAT_MOD_BROADCOM_SAND128_COL_HEIGHT(plain ? 0 : d->colh);
  uint32_t pitch = plain ? d->colh : ten ? (d->w + 95) / 96 * 128 : ALIGN(d->w, 128);
  if (fl & VA_EXPORT_SURFACE_SEPARATE_LAYERS && !ten) {
    o->num_layers = 2;
    for (int i = 0; i < 2; i++) { o->layers[i].drm_format = i ? DRM_FORMAT_GR88 : DRM_FORMAT_R8; o->layers[i].num_planes = 1; o->layers[i].offset[0] = i ? d->ah * 128 : 0; o->layers[i].pitch[0] = pitch; }
  } else {                                           /* three samples share 32 bits, so 10 bit is always one layer */
    o->num_layers = 1; o->layers[0].drm_format = ten ? DRM_FORMAT_P030 : DRM_FORMAT_NV12; o->layers[0].num_planes = 2;
    o->layers[0].offset[1] = d->ah * 128; o->layers[0].pitch[0] = o->layers[0].pitch[1] = pitch;
  }
  UNLOCK; return fd < 0 ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ bookkeeping */

static VAStatus QueryConfigProfiles(VADriverContextP c, VAProfile *l, int *n) { l[0] = VAProfileHEVCMain; l[1] = VAProfileHEVCMain10; l[2] = VAProfileNone; *n = 3; return VA_STATUS_SUCCESS; }
static VAStatus QueryConfigEntrypoints(VADriverContextP c, VAProfile p, VAEntrypoint *l, int *n) {
  if (p == VAProfileNone) { l[0] = VAEntrypointVideoProc; *n = 1; return VA_STATUS_SUCCESS; }
  if (p != VAProfileHEVCMain && p != VAProfileHEVCMain10) { *n = 0; return VA_STATUS_ERROR_UNSUPPORTED_PROFILE; }
  l[0] = VAEntrypointVLD; *n = 1; return VA_STATUS_SUCCESS;
}
static unsigned rt(VAProfile p) { return VA_RT_FORMAT_YUV420 | (p != VAProfileHEVCMain ? VA_RT_FORMAT_YUV420_10 : 0); }
static VAStatus GetConfigAttributes(VADriverContextP c, VAProfile p, VAEntrypoint e, VAConfigAttrib *a, int n) {
  if (p != VAProfileHEVCMain && p != VAProfileHEVCMain10 && p != VAProfileNone) return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
  if (e != (p == VAProfileNone ? VAEntrypointVideoProc : VAEntrypointVLD)) return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
  for (int i = 0; i < n; i++) switch (a[i].type) {
    case VAConfigAttribRTFormat: a[i].value = rt(p); break;
    case VAConfigAttribMaxPictureWidth: case VAConfigAttribMaxPictureHeight: a[i].value = 4096; break;
    case VAConfigAttribDecSliceMode: a[i].value = VA_DEC_SLICE_MODE_NORMAL; break;
    default: a[i].value = VA_ATTRIB_NOT_SUPPORTED;
  }
  return VA_STATUS_SUCCESS;
}
static VAStatus CreateConfig(VADriverContextP c, VAProfile p, VAEntrypoint e, VAConfigAttrib *a, int n, VAConfigID *id) {
  D; if (p != VAProfileHEVCMain && p != VAProfileHEVCMain10 && p != VAProfileNone) return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
  if (e != (p == VAProfileNone ? VAEntrypointVideoProc : VAEntrypointVLD)) return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
  LOCK; int i; for (i = 0; i < NCFG && g->cfg[i].used; i++); if (i < NCFG) { g->cfg[i].used = 1; g->cfg[i].p = p; *id = CFG0 + i; } UNLOCK;
  return i < NCFG ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_ALLOCATION_FAILED;
}
static struct cfg *G(struct drv *g, VAConfigID id) { unsigned i = id - CFG0; return i < NCFG && g->cfg[i].used ? &g->cfg[i] : NULL; }
static VAStatus DestroyConfig(VADriverContextP c, VAConfigID id) { D; struct cfg *f = G(g, id); if (!f) return VA_STATUS_ERROR_INVALID_CONFIG; f->used = 0; return VA_STATUS_SUCCESS; }
static VAStatus QueryConfigAttributes(VADriverContextP c, VAConfigID id, VAProfile *p, VAEntrypoint *e, VAConfigAttrib *a, int *n) {
  D; struct cfg *f = G(g, id); if (!f) return VA_STATUS_ERROR_INVALID_CONFIG;
  *p = f->p; *e = f->p == VAProfileNone ? VAEntrypointVideoProc : VAEntrypointVLD; a[0].type = VAConfigAttribRTFormat; a[0].value = rt(f->p); *n = 1; return VA_STATUS_SUCCESS;
}

static VAStatus CreateSurfaces2(VADriverContextP c, unsigned f, unsigned w, unsigned h, VASurfaceID *l, unsigned n, VASurfaceAttrib *a, unsigned na) {
  D; int ten = f == VA_RT_FORMAT_YUV420_10; if (!ten && f != VA_RT_FORMAT_YUV420) return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
  if (w < 1 || h < 1 || w > 4096 || h > 4096) return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
  for (unsigned i = 0; i < na; i++) if (a[i].type == VASurfaceAttribMemoryType && a[i].flags & VA_SURFACE_ATTRIB_SETTABLE && a[i].value.value.i != VA_SURFACE_ATTRIB_MEM_TYPE_VA) return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
  LOCK; unsigned k = 0;
  for (int i = 0; i < NSURF && k < n; i++) if (!g->surf[i].used) { g->surf[i] = (struct surf){ .used = 1, .w = w, .h = h, .ten = ten }; l[k++] = SURF0 + i; }
  if (k < n) while (k) g->surf[l[--k] - SURF0].used = 0;
  UNLOCK; return k == n ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_ALLOCATION_FAILED;
}
static VAStatus CreateSurfaces(VADriverContextP c, int w, int h, int f, int n, VASurfaceID *l) { return CreateSurfaces2(c, f, w, h, l, n, NULL, 0); }
static VAStatus DestroySurfaces(VADriverContextP c, VASurfaceID *l, int n) {
  D; LOCK; for (int i = 0; i < n; i++) { struct surf *s = S(g, l[i]); if (!s) continue; if (s->d) { s->d->c[s->ci].used = 0; dec_unref(s->d); } if (s->small) { shr_drop(g->shr, s->small); free(s->small); } memset(s, 0, sizeof *s); }
  UNLOCK; return VA_STATUS_SUCCESS;
}
static VAStatus QuerySurfaceAttributes(VADriverContextP c, VAConfigID id, VASurfaceAttrib *a, unsigned *n) {
  D; struct cfg *f = G(g, id); if (!f) return VA_STATUS_ERROR_INVALID_CONFIG;
  VASurfaceAttrib t[8]; unsigned k = 0; int vpp = f->p == VAProfileNone; int v[][3] = {
    { VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE, f->p != VAProfileHEVCMain ? VA_FOURCC_P010 : VA_FOURCC_NV12 },
    { VASurfaceAttribMinWidth, VA_SURFACE_ATTRIB_GETTABLE, 32 }, { VASurfaceAttribMinHeight, VA_SURFACE_ATTRIB_GETTABLE, 32 },
    { VASurfaceAttribMaxWidth, VA_SURFACE_ATTRIB_GETTABLE, 4096 }, { VASurfaceAttribMaxHeight, VA_SURFACE_ATTRIB_GETTABLE, 4096 },
    { VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE, VA_SURFACE_ATTRIB_MEM_TYPE_VA | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 },
    { VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE, VA_FOURCC_NV12 } };
  for (unsigned i = 0; i < sizeof v / sizeof *v - !vpp; i++) { t[k] = (VASurfaceAttrib){ .type = v[i][0], .flags = v[i][1] }; t[k].value.type = VAGenericValueTypeInteger; t[k++].value.value.i = v[i][2]; }
  if (a) { if (*n < k) { *n = k; return VA_STATUS_ERROR_MAX_NUM_EXCEEDED; } memcpy(a, t, k * sizeof *t); }
  *n = k; return VA_STATUS_SUCCESS;
}
static VAStatus CreateContext(VADriverContextP c, VAConfigID cf, int w, int h, int fl, VASurfaceID *t, int nt, VAContextID *id) {
  D; struct cfg *f = G(g, cf); if (!f) return VA_STATUS_ERROR_INVALID_CONFIG;
  LOCK; int i; for (i = 0; i < NCTX && g->ctx[i]; i++); if (i < NCTX && (g->ctx[i] = calloc(1, sizeof(struct ctx)))) { g->ctx[i]->w = w; g->ctx[i]->h = h; g->ctx[i]->vpp = f->p == VAProfileNone; *id = CTX0 + i; UNLOCK; return VA_STATUS_SUCCESS; }
  UNLOCK; return VA_STATUS_ERROR_ALLOCATION_FAILED;
}
static VAStatus DestroyContext(VADriverContextP c, VAContextID id) {
  D; LOCK; struct ctx *x = C(g, id); if (x) { dec_unref(x->d); free(x); g->ctx[id - CTX0] = NULL; } UNLOCK; return x ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_CONTEXT;
}

static VAStatus CreateBuffer(VADriverContextP c, VAContextID x, VABufferType t, unsigned size, unsigned n, void *data, VABufferID *id) {
  D; uint8_t *p = malloc((size_t)size * n + 64); if (!p) return VA_STATUS_ERROR_ALLOCATION_FAILED;
  size_t need = t == VAPictureParameterBufferType ? sizeof(VAPictureParameterBufferHEVC) : t == VAIQMatrixBufferType ? sizeof(VAIQMatrixBufferHEVC) : t == VASliceParameterBufferType ? sizeof(VASliceParameterBufferHEVC) : 0;
  if (size < need) { free(p); return VA_STATUS_ERROR_INVALID_PARAMETER; }
  if (data) memcpy(p, data, (size_t)size * n);
  LOCK; int i = -1; for (int k = 0; k < NBUF; k++) { int j = (g->nextbuf + k) % NBUF; if (!g->buf[j].used) { i = j; break; } }
  if (i >= 0) { g->buf[i] = (struct vbuf){ 1, t, size, n, p }; g->nextbuf = i + 1; *id = BUF0 + i; } UNLOCK;
  if (i < 0) free(p);
  return i < 0 ? VA_STATUS_ERROR_ALLOCATION_FAILED : VA_STATUS_SUCCESS;
}
static VAStatus DestroyBuffer(VADriverContextP c, VABufferID id) {
  D; LOCK; struct vbuf *b = B(g, id); if (b) { free(b->data); b->used = 0; } UNLOCK; return b ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_BUFFER;
}
static VAStatus BufferSetNumElements(VADriverContextP c, VABufferID id, unsigned n) { D; struct vbuf *b = B(g, id); if (!b || n > b->n) return VA_STATUS_ERROR_INVALID_BUFFER; b->n = n; return VA_STATUS_SUCCESS; }
static VAStatus MapBuffer(VADriverContextP c, VABufferID id, void **p) { D; struct vbuf *b = B(g, id); if (!b) return VA_STATUS_ERROR_INVALID_BUFFER; *p = b->data; return VA_STATUS_SUCCESS; }
#if VA_CHECK_VERSION(1, 21, 0)
static VAStatus MapBuffer2(VADriverContextP c, VABufferID id, void **p, uint32_t f) { return MapBuffer(c, id, p); }
#endif
static VAStatus UnmapBuffer(VADriverContextP c, VABufferID id) { return VA_STATUS_SUCCESS; }

#define NO return VA_STATUS_ERROR_UNIMPLEMENTED
static VAStatus QuerySurfaceError(VADriverContextP c, VASurfaceID s, VAStatus e, void **i) { NO; }
static VAStatus PutSurface(VADriverContextP c, VASurfaceID s, void *d, short a, short b, unsigned short e, unsigned short f, short h, short i, unsigned short j, unsigned short k, VARectangle *l, unsigned m, unsigned n) { NO; }
static VAStatus DeriveImage(VADriverContextP c, VASurfaceID s, VAImage *i) { return VA_STATUS_ERROR_OPERATION_FAILED; }  /* column layout: use GetImage */
static VAStatus SetImagePalette(VADriverContextP c, VAImageID i, unsigned char *p) { NO; }
static VAStatus PutImage(VADriverContextP c, VASurfaceID s, VAImageID i, int a, int b, unsigned d, unsigned e, int f, int h, unsigned j, unsigned k) { NO; }
static VAStatus QuerySubpictureFormats(VADriverContextP c, VAImageFormat *f, unsigned *a, unsigned *n) { *n = 0; return VA_STATUS_SUCCESS; }
static VAStatus CreateSubpicture(VADriverContextP c, VAImageID i, VASubpictureID *s) { NO; }
static VAStatus DestroySubpicture(VADriverContextP c, VASubpictureID s) { NO; }
static VAStatus SetSubpictureImage(VADriverContextP c, VASubpictureID s, VAImageID i) { NO; }
static VAStatus SetSubpictureChromakey(VADriverContextP c, VASubpictureID s, unsigned a, unsigned b, unsigned d) { NO; }
static VAStatus SetSubpictureGlobalAlpha(VADriverContextP c, VASubpictureID s, float a) { NO; }
static VAStatus AssociateSubpicture(VADriverContextP c, VASubpictureID s, VASurfaceID *t, int n, short a, short b, unsigned short d, unsigned short e, short f, short h, unsigned short i, unsigned short j, unsigned k) { NO; }
static VAStatus DeassociateSubpicture(VADriverContextP c, VASubpictureID s, VASurfaceID *t, int n) { NO; }
static VAStatus QueryDisplayAttributes(VADriverContextP c, VADisplayAttribute *a, int *n) { *n = 0; return VA_STATUS_SUCCESS; }
static VAStatus GetDisplayAttributes(VADriverContextP c, VADisplayAttribute *a, int n) { NO; }
static VAStatus SetDisplayAttributes(VADriverContextP c, VADisplayAttribute *a, int n) { NO; }

static VAStatus Terminate(VADriverContextP c) {
  D; for (int i = 0; i < NSURF; i++) if (g->surf[i].used && g->surf[i].d) dec_unref(g->surf[i].d);
  for (int i = 0; i < NCTX; i++) if (g->ctx[i]) { dec_unref(g->ctx[i]->d); free(g->ctx[i]); }
  for (int i = 0; i < NSURF; i++) if (g->surf[i].used && g->surf[i].small) { shr_drop(g->shr, g->surf[i].small); free(g->surf[i].small); }
  shr_close(g->shr);
  for (int i = 0; i < NBUF; i++) if (g->buf[i].used) free(g->buf[i].data);
  pthread_mutex_destroy(&g->m); free(g); c->pDriverData = NULL; return VA_STATUS_SUCCESS;
}

static VAStatus QueryVideoProcFilters(VADriverContextP c, VAContextID x, VAProcFilterType *f, unsigned *n) { *n = 0; return VA_STATUS_SUCCESS; }
static VAStatus QueryVideoProcFilterCaps(VADriverContextP c, VAContextID x, VAProcFilterType t, void *f, unsigned *n) { *n = 0; return VA_STATUS_ERROR_UNSUPPORTED_FILTER; }
static VAStatus QueryVideoProcPipelineCaps(VADriverContextP c, VAContextID x, VABufferID *f, unsigned n, VAProcPipelineCaps *p) {
  static VAProcColorStandardType std[] = { VAProcColorStandardNone, VAProcColorStandardBT601, VAProcColorStandardBT709, VAProcColorStandardBT2020, VAProcColorStandardExplicit };   /* colours pass through unchanged */
  if (n) return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
  memset(p, 0, sizeof *p); p->input_color_standards = p->output_color_standards = std; p->num_input_color_standards = p->num_output_color_standards = sizeof std / sizeof *std;
  p->max_input_width = p->max_input_height = p->max_output_width = p->max_output_height = 4096; p->min_input_width = p->min_input_height = p->min_output_width = p->min_output_height = 32; return VA_STATUS_SUCCESS;
}

/* libva looks for __vaDriverInit_1_N with its own N, then for lower ones. The tables only ever grew at the end, so one program can answer to all of them. */
static VAStatus init(VADriverContextP c);
#define OLD(n) VAStatus __vaDriverInit_1_##n(VADriverContextP c) __attribute__((visibility("default"))); VAStatus __vaDriverInit_1_##n(VADriverContextP c) { return init(c); }
OLD(10) OLD(11) OLD(12) OLD(13) OLD(14) OLD(15) OLD(16) OLD(17) OLD(18) OLD(19) OLD(20) OLD(21) OLD(22) OLD(23)
#if VA_MINOR_VERSION > 23
#define INIT2(n) OLD(n)
INIT2(VA_MINOR_VERSION)
#endif
static VAStatus init(VADriverContextP c) {
  struct drv *g = calloc(1, sizeof *g); if (!g) return VA_STATUS_ERROR_ALLOCATION_FAILED;
  const char *ob = getenv("RPIHEVC_OLD_BITS"); if (ob) { bits_old = *ob != '0'; bits_known = 16; }
  if (find_dev(g)) { msg("no Raspberry Pi HEVC decoder that this user may open"); free(g); return VA_STATUS_ERROR_OPERATION_FAILED; }
  pthread_mutex_init(&g->m, NULL); c->pDriverData = g;
  c->version_major = VA_MAJOR_VERSION; c->version_minor = VA_MINOR_VERSION; c->max_profiles = 3; c->max_entrypoints = 1; c->max_attributes = 8;
  c->max_image_formats = 2; c->max_subpic_formats = 1; c->max_display_attributes = 1; c->str_vendor = "Raspberry Pi 5 HEVC through V4L2 requests (rpihevc 1)";
  struct VADriverVTable *v = c->vtable;
#define V(n) v->va##n = n
  V(Terminate); V(QueryConfigProfiles); V(QueryConfigEntrypoints); V(GetConfigAttributes); V(CreateConfig); V(DestroyConfig); V(QueryConfigAttributes);
  V(CreateSurfaces); V(DestroySurfaces); V(CreateContext); V(DestroyContext); V(CreateBuffer); V(BufferSetNumElements); V(MapBuffer); V(UnmapBuffer); V(DestroyBuffer);
  V(BeginPicture); V(RenderPicture); V(EndPicture); V(SyncSurface); V(QuerySurfaceStatus); V(QuerySurfaceError); V(PutSurface); V(QueryImageFormats); V(CreateImage); V(DeriveImage);
  V(DestroyImage); V(SetImagePalette); V(GetImage); V(PutImage); V(QuerySubpictureFormats); V(CreateSubpicture); V(DestroySubpicture); V(SetSubpictureImage); V(SetSubpictureChromakey);
  V(SetSubpictureGlobalAlpha); V(AssociateSubpicture); V(DeassociateSubpicture); V(QueryDisplayAttributes); V(GetDisplayAttributes); V(SetDisplayAttributes);
  V(CreateSurfaces2); V(QuerySurfaceAttributes); V(ExportSurfaceHandle); V(SyncSurface2);
#if VA_CHECK_VERSION(1, 21, 0)
  V(MapBuffer2);
#endif
  if (c->vtable_vpp) { c->vtable_vpp->vaQueryVideoProcFilters = QueryVideoProcFilters; c->vtable_vpp->vaQueryVideoProcFilterCaps = QueryVideoProcFilterCaps; c->vtable_vpp->vaQueryVideoProcPipelineCaps = QueryVideoProcPipelineCaps; }
  return VA_STATUS_SUCCESS;
}
