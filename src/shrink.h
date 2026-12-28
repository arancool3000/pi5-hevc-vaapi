// shrink.h - makes a smaller picture out of one of the video chip's pictures, on the graphics chip (Vulkan)
#pragma once
#include <stddef.h>
#include <stdint.h>
struct shr;                                                            /* one per driver */
struct shr_src;                                                        /* a picture of the video chip, as the graphics chip sees it */
struct shr_dst { int w, h, ten, fd[2]; uint32_t off[2], pitch[2]; size_t size[2]; uint64_t mod; void *p; };   /* the smaller picture */
struct shr_job { int x, y, w, h, ten, colh; size_t uv; };              /* which part of the source, and how it lies in memory */
struct shr *shr_open(void);
void shr_close(struct shr *);
struct shr_src *shr_import(struct shr *, int dmabuf, size_t size);     /* the descriptor stays yours */
void shr_forget(struct shr *, struct shr_src *);
int  shr_target(struct shr *, struct shr_dst *);                       /* set w, h and ten first */
void shr_drop(struct shr *, struct shr_dst *);
int  shr_run(struct shr *, struct shr_src *, struct shr_dst *, const struct shr_job *);   /* returns when the picture is ready */
int  shr_read(struct shr *, struct shr_dst *, uint8_t *const plane[2], const uint32_t pitch[2], int w, int h);   /* copy a finished picture to normal memory */
