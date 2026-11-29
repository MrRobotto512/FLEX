/* The 3840x2160 screen and the console's own video decoder.
 *
 * Decoder: libSceVideodec2 takes one access unit (Annex B: start codes and
 * parameter sets in the stream, which FFmpeg's "mp4 to Annex B" filter
 * provides) and gives back finished pictures in display order, in memory the
 * caller lends it. Measured on a PS5 (firmware 13.60): 4K HEVC at 25 Mbit/s
 * takes 8.5 ms a picture, 8-bit and 10-bit alike. Its interface isn't
 * published; the layouts below follow how working homebrew calls it.
 *
 * Screen: SDL's PS5 port owns the video output and registers two 1920x1080
 * buffers on it. A second pair, 3840x2160, is registered here on the same
 * output (the app's start code notes the handle SDL opened); whichever was
 * flipped last is what the television shows, so the menus stay SDL's and a
 * playing picture is ours. The buffers are "tiled": pixels sit in 512x128
 * blocks in a scrambled order, the one SDL's port uses (SDL_ps5tilemap.c,
 * John Tornblom, zlib licence).
 *
 * A picture becomes RGB on the CPU, on a few threads (4 ms for 4K). Pictures
 * the CPU decoded (1080p and below) are scaled to exactly twice their size on
 * the way: luma through a 4-tap Catmull-Rom filter in each direction, after a
 * sharpening step that may not leave the range of the pixel's neighbours (so
 * edges get steeper without halos); chroma bilinear. */

#include "hw4k.h"

#include <libavcodec/bsf.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "app.h"
#include "blackbox.h"

/* ---------- the system's side ---------- */

typedef struct {
    uint64_t size;
    uint32_t resource_type, codec_type, profile, max_level;
    int32_t max_width, max_height, max_dpb_frames;
    uint32_t pipeline_depth;
    uint64_t compute_queue, cpu_affinity;
    int32_t cpu_priority;
    uint32_t optimize_progressive, check_memory_type, reserved;
} dec_config;

typedef struct {
    uint64_t size, cpu_size;
    void *cpu;
    uint64_t gpu_size;
    void *gpu;
    uint64_t cpu_gpu_size;
    void *cpu_gpu;
    uint64_t max_frame_size;
    uint32_t frame_alignment, reserved;
} dec_memory;

typedef struct {
    uint64_t size;
    uint16_t pipe_id, queue_id;
    uint8_t check_memory_type, reserved0;
    uint16_t reserved1;
} compute_config;

typedef struct {
    uint64_t size, cpu_gpu_size;
    void *cpu_gpu;
} compute_memory;

typedef struct {
    uint64_t size;
    void *au;
    uint64_t au_size, pts, dts, attached;
} dec_input;

typedef struct {
    uint64_t size;
    void *buffer;
    uint64_t buffer_size;
    uint32_t accepted, reserved;
} dec_frame;

typedef struct {
    uint64_t size;
    uint8_t valid, error, picture_count, padding;
    uint32_t codec, width, pitch, height, reserved;
    void *buffer;
    uint64_t buffer_size;
    uint32_t frame_format, pitch_bytes;
} dec_output;

typedef struct {
    void *data;
    uint64_t junk[3];
} vo_buffer;

/* Called, never asked for their address: a call binds on first use, after
 * the decoder's module is loaded; an address would be fixed up at start. */
int sceSysmoduleLoadModule(uint32_t id);
int sceVideodec2QueryComputeMemoryInfo(compute_memory *m);
int sceVideodec2AllocateComputeQueue(const compute_config *c, const compute_memory *m, void **queue);
int sceVideodec2QueryDecoderMemoryInfo(const dec_config *c, dec_memory *m);
int sceVideodec2CreateDecoder(const dec_config *c, const dec_memory *m, void **decoder);
int sceVideodec2DeleteDecoder(void *decoder);
int sceVideodec2Reset(void *decoder);
int sceVideodec2Decode(void *decoder, dec_input *in, dec_frame *frame, dec_output *out);
int sceVideodec2Flush(void *decoder, dec_frame *frame, dec_output *out);

size_t sceKernelGetDirectMemorySize(void);
int sceKernelAllocateDirectMemory(long start, long end, size_t len, size_t align, int type, long *phys);
int sceKernelAllocateMainDirectMemory(size_t len, size_t align, int type, long *phys);
int sceKernelReleaseDirectMemory(long phys, size_t len);
int sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, long phys, size_t align);
int sceKernelMapNamedFlexibleMemory(void **addr, size_t len, int prot, int flags, const char *name);
int sceKernelMunmap(void *addr, size_t len);
int sceKernelCreateEqueue(void **queue, const char *name);
int sceKernelWaitEqueue(void *queue, void *ev, int n, int *out, unsigned *timeout);
int sceVideoOutAddFlipEvent(void *queue, int handle, void *data);
int sceVideoOutSubmitFlip(int handle, int index, uint32_t mode, int64_t arg);
void sceVideoOutSetBufferAttribute2(void *attr, uint64_t format, uint32_t tiling, uint32_t w, uint32_t h, uint64_t a,
                                    uint32_t b, uint64_t c);
int sceVideoOutRegisterBuffers2(int handle, int set, int first, vo_buffer *buffers, int count, void *attr, int a,
                                void *b);

enum { MODULE_VIDEODEC2 = 207, CODEC_H264 = 1, CODEC_HEVC = 0x000ee049 };
enum { CPU_RW = 0x03, GPU_RW = 0x30 };

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static size_t up16k(size_t n) { return (n + 0x3fff) & ~(size_t)0x3fff; }

typedef struct {
    void *addr;
    long phys;
    size_t size;
} block;

static int take(block *b, size_t size, int prot) {
    b->addr = NULL, b->phys = -1, b->size = up16k(size);
    int r = sceKernelAllocateDirectMemory(0, (long)sceKernelGetDirectMemorySize(), b->size, 0x4000, 12, &b->phys);
    if (r == 0) r = sceKernelMapDirectMemory(&b->addr, b->size, prot, 0, b->phys, 0x4000);
    return r;
}

static void give(block *b) {
    if (b->addr) sceKernelMunmap(b->addr, b->size);
    if (b->phys >= 0) sceKernelReleaseDirectMemory(b->phys, b->size);
    b->addr = NULL, b->phys = -1;
}

/* ---------- the decoder ---------- */

#define SLOTS 24 /* pictures lent to the decoder or waiting to be shown */
#define READY 24
#define PENDING 64
#define INPUT_MAX ((size_t)32 << 20)

enum { SLOT_FREE, SLOT_DECODER, SLOT_OUT };

/* The pictures' memory outlives the decoder while frames still point into it. */
typedef struct {
    pthread_mutex_t mu;
    block mem;
    size_t frame_size;
    char state[SLOTS];
    int out, closing;
} Pool;

struct Hw4k {
    void *decoder;
    block gpu, shared, input;
    void *cpu;
    size_t cpu_size;
    Pool *pool;
    AVBSFContext *bsf;
    AVPacket *pkt;
    int bits16;
    enum AVColorSpace colorspace;
    enum AVColorRange range;
    AVRational sar;
    int64_t pending[PENDING]; /* timestamps of the units in the decoder */
    int npending;
    AVFrame *ready[READY];
    int rhead, rcount;
    int units, pictures, errors;
};

static const char hw_tag;

int hw4k_is_frame(const AVFrame *f) { return f && f->opaque == (void *)&hw_tag && f->buf[0]; }

static void pool_free(Pool *p) {
    give(&p->mem);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

static void slot_release(void *opaque, uint8_t *data) {
    Pool *p = opaque;
    pthread_mutex_lock(&p->mu);
    size_t i = (size_t)(data - (uint8_t *)p->mem.addr) / p->frame_size;
    if (i < SLOTS) p->state[i] = SLOT_FREE;
    int last = --p->out == 0 && p->closing;
    pthread_mutex_unlock(&p->mu);
    if (last) pool_free(p);
}

static int slot_of(const Pool *p, const void *buffer) {
    if (!buffer || (const char *)buffer < (const char *)p->mem.addr) return -1;
    size_t off = (size_t)((const char *)buffer - (const char *)p->mem.addr);
    return off < p->frame_size * SLOTS && off % p->frame_size == 0 ? (int)(off / p->frame_size) : -1;
}

/* A slot to lend with the next call; waits a moment when all are in use. */
static int slot_take(Pool *p) {
    for (int tries = 0; tries < 200; tries++) {
        pthread_mutex_lock(&p->mu);
        for (int i = 0; i < SLOTS; i++)
            if (p->state[i] == SLOT_FREE) {
                pthread_mutex_unlock(&p->mu);
                return i;
            }
        pthread_mutex_unlock(&p->mu);
        usleep(5000);
    }
    return -1;
}

static int64_t pending_pop(Hw4k *h) {
    if (!h->npending) return AV_NOPTS_VALUE;
    int m = 0;
    for (int i = 1; i < h->npending; i++)
        if (h->pending[i] < h->pending[m]) m = i;
    int64_t pts = h->pending[m];
    h->pending[m] = h->pending[--h->npending];
    return pts;
}

/* settle accounts for one Decode or Flush call: the slot the decoder kept, the picture it gave. */
static void settle(Hw4k *h, int offered, const dec_frame *fr, const dec_output *o) {
    Pool *p = h->pool;
    int slot = o->valid ? slot_of(p, o->buffer) : -1;
    pthread_mutex_lock(&p->mu);
    if (fr->accepted && offered != slot) p->state[offered] = SLOT_DECODER;
    if (slot >= 0) p->state[slot] = SLOT_OUT, p->out++;
    pthread_mutex_unlock(&p->mu);
    if (!o->valid) return;
    int64_t pts = pending_pop(h);
    if (slot < 0) {
        if (h->errors++ < 5) bb_log("hw4k: a picture came back outside the lent memory");
        return;
    }
    AVFrame *f = h->rcount < READY ? h->ready[(h->rhead + h->rcount) % READY] : NULL;
    AVBufferRef *ref = f ? av_buffer_create(o->buffer, (int)p->frame_size, slot_release, p, AV_BUFFER_FLAG_READONLY) : NULL;
    if (!ref) {
        slot_release(p, o->buffer);
        return;
    }
    f->buf[0] = ref;
    f->format = h->bits16 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12; /* the 10-bit values sit low, unlike real P010 */
    f->width = (int)o->width;
    f->height = (int)o->height;
    f->data[0] = o->buffer;
    f->data[1] = (uint8_t *)o->buffer + (size_t)o->pitch_bytes * o->height;
    f->linesize[0] = f->linesize[1] = (int)o->pitch_bytes;
    f->pts = f->best_effort_timestamp = pts;
    f->colorspace = h->colorspace;
    f->color_range = h->range;
    f->sample_aspect_ratio = h->sar;
    f->opaque = (void *)&hw_tag;
    h->rcount++;
    h->pictures++;
}

static dec_frame lend(Hw4k *h, int slot) {
    dec_frame fr = {.size = sizeof fr, .buffer = (char *)h->pool->mem.addr + h->pool->frame_size * (size_t)slot};
    fr.buffer_size = h->pool->frame_size;
    return fr;
}

static void forget(Hw4k *h) {
    Pool *p = h->pool;
    pthread_mutex_lock(&p->mu);
    for (int i = 0; i < SLOTS; i++)
        if (p->state[i] == SLOT_DECODER) p->state[i] = SLOT_FREE;
    pthread_mutex_unlock(&p->mu);
    h->npending = 0;
}

static void decode_unit(Hw4k *h, const AVPacket *pkt) {
    int offered = slot_take(h->pool);
    if (offered < 0 || (size_t)pkt->size > INPUT_MAX) {
        if (h->errors++ < 5) bb_log("hw4k: unit skipped: %s", offered < 0 ? "no free picture buffer" : "too big");
        return;
    }
    memcpy(h->input.addr, pkt->data, (size_t)pkt->size);
    dec_input in = {.size = sizeof in, .au = h->input.addr, .au_size = (uint64_t)pkt->size};
    int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    in.pts = (uint64_t)pts;
    in.dts = UINT64_MAX;
    dec_frame fr = lend(h, offered);
    dec_output out = {.size = sizeof out};
    int r = sceVideodec2Decode(h->decoder, &in, &fr, &out);
    h->units++;
    if (r != 0 || out.error) {
        if (h->errors++ < 5) bb_log("hw4k: unit %d refused: rc=%08x error=%u, %d bytes", h->units, (unsigned)r, out.error, pkt->size);
        sceVideodec2Reset(h->decoder); /* carries on at the next keyframe */
        forget(h);
        return;
    }
    if (h->npending == PENDING) pending_pop(h);
    h->pending[h->npending++] = pts;
    settle(h, offered, &fr, &out);
}

void hw4k_send(Hw4k *h, const AVPacket *pkt) {
    if (pkt) {
        if (av_packet_ref(h->pkt, pkt) != 0 || av_bsf_send_packet(h->bsf, h->pkt) != 0) {
            av_packet_unref(h->pkt);
            return;
        }
    } else {
        av_bsf_send_packet(h->bsf, NULL);
    }
    while (av_bsf_receive_packet(h->bsf, h->pkt) == 0) {
        decode_unit(h, h->pkt);
        av_packet_unref(h->pkt);
    }
    if (pkt) return;
    for (int i = 0; i < SLOTS; i++) { /* the end: what the decoder still holds */
        int offered = slot_take(h->pool);
        if (offered < 0) break;
        dec_frame fr = lend(h, offered);
        dec_output out = {.size = sizeof out};
        if (sceVideodec2Flush(h->decoder, &fr, &out) != 0 || !out.valid) break;
        settle(h, offered, &fr, &out);
    }
    av_bsf_flush(h->bsf);
}

int hw4k_receive(Hw4k *h, AVFrame *out) {
    if (!h->rcount) return 0;
    av_frame_unref(out);
    av_frame_move_ref(out, h->ready[h->rhead]);
    h->rhead = (h->rhead + 1) % READY;
    h->rcount--;
    return 1;
}

void hw4k_flush(Hw4k *h) {
    sceVideodec2Reset(h->decoder);
    forget(h);
    while (h->rcount) {
        av_frame_unref(h->ready[h->rhead]);
        h->rhead = (h->rhead + 1) % READY;
        h->rcount--;
    }
    av_bsf_flush(h->bsf);
}

void hw4k_close(Hw4k *h) {
    if (!h) return;
    if (h->decoder) {
        int r = sceVideodec2DeleteDecoder(h->decoder);
        bb_log("hw4k: decoder closed (rc=%08x): %d units in, %d pictures out, %d errors", (unsigned)r, h->units, h->pictures,
               h->errors);
    }
    for (int i = 0; i < READY; i++) av_frame_free(&h->ready[i]);
    give(&h->gpu), give(&h->shared), give(&h->input);
    if (h->cpu) sceKernelMunmap(h->cpu, h->cpu_size);
    if (h->bsf) av_bsf_free(&h->bsf);
    av_packet_free(&h->pkt);
    if (h->pool) {
        Pool *p = h->pool;
        pthread_mutex_lock(&p->mu);
        p->closing = 1;
        int last = p->out == 0;
        pthread_mutex_unlock(&p->mu);
        if (last) pool_free(p);
    }
    free(h);
}

/* The decoder's module and its compute queue, once for the app's life. */
static void *compute_queue(void) {
    static int tried;
    static void *queue;
    static block mem = {.phys = -1};
    if (tried) return queue;
    tried = 1;
    int r = sceSysmoduleLoadModule(MODULE_VIDEODEC2);
    if (r != 0) {
        bb_log("hw4k: the decoder's module didn't load: %08x", (unsigned)r);
        return NULL;
    }
    compute_memory cm = {.size = sizeof cm};
    r = sceVideodec2QueryComputeMemoryInfo(&cm);
    if (r == 0) r = take(&mem, cm.cpu_gpu_size, GPU_RW | CPU_RW);
    if (r == 0) {
        cm.cpu_gpu = mem.addr, cm.cpu_gpu_size = mem.size;
        compute_config cc = {.size = sizeof cc};
        r = sceVideodec2AllocateComputeQueue(&cc, &cm, &queue);
    }
    if (r != 0) {
        bb_log("hw4k: no compute queue for the decoder: %08x", (unsigned)r);
        queue = NULL;
    }
    return queue;
}

Hw4k *hw4k_open(const AVStream *st) {
    const AVCodecParameters *par = st->codecpar;
    int hevc = par->codec_id == AV_CODEC_ID_HEVC;
    if (!hevc && par->codec_id != AV_CODEC_ID_H264) return NULL;
    if (par->height <= 1088 && par->width <= 1920) return NULL; /* the CPU's, as before */
    if (par->width > 3840 || par->height > 2176) return NULL;
    int ten = par->format == AV_PIX_FMT_YUV420P10LE;
    if (par->format != AV_PIX_FMT_YUV420P && par->format != AV_PIX_FMT_YUVJ420P && !(ten && hevc)) return NULL;
    if (access("/data/homebrew/FLEX/hw4k-off.txt", F_OK) == 0) return NULL;
    if (!hw4k_screen_ready()) return NULL;
    void *queue = compute_queue();
    if (!queue) return NULL;

    Hw4k *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->gpu.phys = h->shared.phys = h->input.phys = -1;
    h->bits16 = ten;
    h->colorspace = par->color_space;
    h->range = par->format == AV_PIX_FMT_YUVJ420P ? AVCOL_RANGE_JPEG : par->color_range;
    h->sar = par->sample_aspect_ratio;
    h->pkt = av_packet_alloc();
    for (int i = 0; i < READY; i++) h->ready[i] = av_frame_alloc();

    const AVBitStreamFilter *filter = av_bsf_get_by_name(hevc ? "hevc_mp4toannexb" : "h264_mp4toannexb");
    if (!filter || av_bsf_alloc(filter, &h->bsf) != 0) goto fail;
    avcodec_parameters_copy(h->bsf->par_in, par);
    h->bsf->time_base_in = st->time_base;
    if (av_bsf_init(h->bsf) != 0) goto fail;

    dec_config cfg = {.size = sizeof cfg};
    cfg.resource_type = 1;
    cfg.codec_type = hevc ? CODEC_HEVC : CODEC_H264;
    cfg.profile = hevc ? (ten ? 2 : 1) : 100;
    cfg.max_level = hevc ? 153 : 52;
    cfg.max_width = (par->width + 31) & ~31;
    cfg.max_height = (par->height + 31) & ~31;
    cfg.max_dpb_frames = 7;
    cfg.pipeline_depth = 1;
    cfg.compute_queue = (uint64_t)queue;
    cfg.cpu_affinity = 0x3f;
    cfg.cpu_priority = 700;
    cfg.optimize_progressive = 1;

    dec_memory mem = {.size = sizeof mem};
    int r = sceVideodec2QueryDecoderMemoryInfo(&cfg, &mem);
    if (r != 0 || !mem.cpu_size || !mem.gpu_size || !mem.max_frame_size) {
        bb_log("hw4k: the decoder won't take %s %dx%d: %08x", hevc ? "HEVC" : "H.264", par->width, par->height, (unsigned)r);
        goto fail;
    }
    h->cpu_size = up16k(mem.cpu_size);
    r = sceKernelMapNamedFlexibleMemory(&h->cpu, h->cpu_size, CPU_RW, 0, "FLEX vdec");
    if (r != 0) {
        h->cpu = NULL;
        bb_log("hw4k: no memory for the decoder: %08x", (unsigned)r);
        goto fail;
    }
    mem.cpu = h->cpu;
    r = take(&h->gpu, mem.gpu_size, GPU_RW | 0x02);
    if (r == 0 && mem.cpu_gpu_size) r = take(&h->shared, mem.cpu_gpu_size, GPU_RW | CPU_RW);
    if (r == 0) r = take(&h->input, INPUT_MAX, GPU_RW | CPU_RW);
    if (r != 0) {
        bb_log("hw4k: no graphics memory for the decoder: %08x", (unsigned)r);
        goto fail;
    }
    mem.gpu = h->gpu.addr, mem.gpu_size = h->gpu.size;
    if (mem.cpu_gpu_size) mem.cpu_gpu = h->shared.addr, mem.cpu_gpu_size = h->shared.size;
    r = sceVideodec2CreateDecoder(&cfg, &mem, &h->decoder);
    if (r != 0 || !h->decoder) {
        h->decoder = NULL;
        bb_log("hw4k: the decoder wasn't created: %08x", (unsigned)r);
        goto fail;
    }

    Pool *p = calloc(1, sizeof *p);
    if (!p) goto fail;
    pthread_mutex_init(&p->mu, NULL);
    p->frame_size = up16k(mem.max_frame_size);
    h->pool = p;
    r = take(&p->mem, p->frame_size * SLOTS, GPU_RW | CPU_RW);
    if (r != 0) {
        bb_log("hw4k: no memory for the pictures: %08x", (unsigned)r);
        goto fail;
    }
    sceVideodec2Reset(h->decoder);
    bb_log("hw4k: hardware decoder for %s %dx%d %d-bit; %d picture buffers of %zu KB", hevc ? "HEVC" : "H.264", par->width,
           par->height, ten ? 10 : 8, SLOTS, p->frame_size >> 10);
    return h;

fail:
    hw4k_close(h);
    return NULL;
}

/* ---------- the screen ---------- */

#define TILE_W 512
#define TILE_H 128
#define THREADS 8
#define SRC_MAX 3840 /* widest CPU-decoded picture taken (twice that on screen, cut off at the edges) */

static struct {
    int state; /* 0 not tried, 1 ready, -1 refused */
    int handle;
    void *queue;
    vo_buffer buf[2];
    uint32_t colx[HW4K_W / 4], yoff[TILE_H];
    int idx;
    unsigned shown;
    int key[6], gen, buf_gen[2];
    char buf_overlay[2];

    /* the picture being put up, for the worker threads */
    const AVFrame *f;
    const Hw4kShow *s;
    int hw, skip_outside;
    int ytab[256], rv, gu, gv, bu;
    int16_t xmap[HW4K_W], ymap[HW4K_H]; /* hardware pictures: the source pixel for each screen pixel */
} scr;

/* what one worker needs for the scaler */
typedef struct {
    int16_t hrow[4][2 * SRC_MAX + 8]; /* source rows already widened, x16 */
    int hrow_src[4];
    uint8_t sharp[SRC_MAX + 8];
    uint8_t yv[HW4K_W], uv[HW4K_W / 2], vv[HW4K_W / 2];
} Work;
static Work *work[THREADS];

static uint32_t tile_offset(uint32_t x, uint32_t y) {
    return ((x) & 1u) << 0 | ((x >> 1) & 1u) << 1 | ((y >> 0) & 1u) << 2 | ((y >> 1) & 1u) << 3 | ((y >> 2) & 1u) << 4 |
           ((x >> 2) & 1u) << 5 | (((x >> 3) ^ (y >> 3)) & 1u) << 6 | (((x >> 4) ^ (y >> 4)) & 1u) << 7 |
           (((x >> 6) ^ (y >> 5)) & 1u) << 8 | (((x >> 5) ^ (y >> 6)) & 1u) << 9 | ((y >> 3) & 1u) << 10 |
           ((x >> 4) & 1u) << 11 | ((y >> 6) & 1u) << 12 | ((x >> 6) & 1u) << 13 | ((x >> 7) & 1u) << 14 |
           ((x >> 8) & 1u) << 15;
}

int hw4k_screen_ready(void) {
    if (scr.state) return scr.state > 0;
    scr.state = -1;
    scr.handle = app_video_out();
    if (scr.handle < 0) {
        bb_log("hw4k: no video output to put a 4K screen on");
        return 0;
    }
    for (uint32_t x = 0; x < HW4K_W; x += 4) scr.colx[x / 4] = (x / TILE_W) * (TILE_W * TILE_H) + tile_offset(x % TILE_W, 0);
    for (uint32_t y = 0; y < TILE_H; y++) scr.yoff[y] = tile_offset(0, y);
    size_t pixels = ((HW4K_H - 1) / TILE_H) * (size_t)(TILE_H * HW4K_W) + ((HW4K_W - 1) / TILE_W) * (size_t)(TILE_W * TILE_H) +
                    TILE_W * TILE_H;
    /* one block for both buffers, taken the way SDL takes its own: buffers
     * from separate 16 KB-aligned blocks were refused as "not physically
     * contiguous" (0x80290015) */
    size_t each = (pixels * 4 + 0x1ffff) & ~(size_t)0x1ffff;
    long phys = -1;
    void *addr = NULL;
    int r = sceKernelAllocateMainDirectMemory(each * 2, 0x20000, 3, &phys);
    if (r == 0) r = sceKernelMapDirectMemory(&addr, each * 2, GPU_RW | CPU_RW, 0, phys, 0x20000);
    if (r != 0) {
        bb_log("hw4k: no memory for a 4K screen: %08x", (unsigned)r);
        return 0;
    }
    memset(addr, 0, each * 2);
    scr.buf[0].data = addr;
    scr.buf[1].data = (char *)addr + each;
    for (int i = 0; i < THREADS; i++)
        if (!(work[i] = malloc(sizeof(Work)))) return 0;
    uint8_t attr[80] = {0};
    sceVideoOutSetBufferAttribute2(attr, 0x8000000022000000UL, 0, HW4K_W, HW4K_H, 0, 0, 0);
    /* the second set of buffers on SDL's output: its own two are 0 and 1 */
    r = sceVideoOutRegisterBuffers2(scr.handle, 1, 2, scr.buf, 2, attr, 0, NULL);
    if (r == 0) r = sceKernelCreateEqueue(&scr.queue, "FLEX 4K");
    if (r == 0) r = sceVideoOutAddFlipEvent(scr.queue, scr.handle, NULL);
    if (r != 0) {
        bb_log("hw4k: the console refused a 4K screen beside SDL's: %08x", (unsigned)r);
        return 0;
    }
    scr.buf_gen[0] = scr.buf_gen[1] = -1;
    scr.state = 1;
    bb_log("hw4k: 3840x2160 screen ready");
    return 1;
}

static inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static void color_setup(const Hw4kShow *s) {
    static const int limited[3][4] = {{459, 55, 136, 541}, {409, 100, 208, 516}, {430, 48, 167, 548}};
    const int *m = limited[s->matrix >= 0 && s->matrix < 3 ? s->matrix : 0];
    int ymul = s->full_range ? 256 : 298, yoff = s->full_range ? 0 : 16, cscale = s->full_range ? 224 : 255;
    for (int y = 0; y < 256; y++)
        scr.ytab[y] = ymul * (y - yoff) * s->contrast / 100 + s->brightness * 255 * 256 / 100 + 128;
    int c = s->saturation * s->contrast; /* x 10000 */
    scr.rv = m[0] * cscale / 255 * c / 10000;
    scr.gu = m[1] * cscale / 255 * c / 10000;
    scr.gv = m[2] * cscale / 255 * c / 10000;
    scr.bu = m[3] * cscale / 255 * c / 10000;
}

/* over: ARGB o on top of the screen pixel (R in the low byte). */
static inline uint32_t over(uint32_t px, uint32_t o) {
    uint32_t a = o >> 24, n = 255 - a;
    uint32_t r = (((o >> 16) & 255) * a + (px & 255) * n + 127) / 255;
    uint32_t g = (((o >> 8) & 255) * a + ((px >> 8) & 255) * n + 127) / 255;
    uint32_t b = ((o & 255) * a + ((px >> 16) & 255) * n + 127) / 255;
    return r | g << 8 | b << 16 | 0xff000000u;
}

/* emit_row turns one screen row's luma and chroma (columns xa..xb; chroma one
 * value for two columns) into RGB in the buffer's order, black elsewhere,
 * the overlay on top. */
static void emit_row(const Work *w, int y, int xa, int xb) {
    uint32_t *base = (uint32_t *)scr.buf[scr.idx].data + (size_t)(y / TILE_H) * (TILE_H * HW4K_W);
    uint32_t yo = scr.yoff[y % TILE_H];
    const uint32_t *ov = scr.s->overlay ? scr.s->overlay + (size_t)(y >> 1) * (HW4K_W / 2) : NULL;
    int ga = (xa + 3) / 4, gb = xb / 4; /* quads wholly inside the picture */
    if (ga > gb) ga = gb = 0;
    for (int g = 0; g < HW4K_W / 4; g++) {
        int x0 = g * 4, inside = g >= ga && g < gb;
        int covered = ov && ((ov[x0 >> 1] | ov[(x0 >> 1) + 1]) >> 24);
        if (!inside && !covered && scr.skip_outside && (x0 + 4 <= xa || x0 >= xb)) continue; /* already black */
        uint32_t px[4];
        for (int k = 0; k < 4; k++) {
            int x = x0 + k;
            if (inside || (x >= xa && x < xb)) {
                int c = scr.ytab[w->yv[x]], d = w->uv[x >> 1] - 128, e = w->vv[x >> 1] - 128;
                px[k] = (uint32_t)clamp8((c + scr.rv * e) >> 8) | (uint32_t)clamp8((c - scr.gu * d - scr.gv * e) >> 8) << 8 |
                        (uint32_t)clamp8((c + scr.bu * d) >> 8) << 16 | 0xff000000u;
            } else {
                px[k] = 0xff000000u;
            }
        }
        if (covered) {
            uint32_t o0 = ov[x0 >> 1], o1 = ov[(x0 >> 1) + 1];
            if (o0 >> 24) px[0] = over(px[0], o0), px[1] = over(px[1], o0);
            if (o1 >> 24) px[2] = over(px[2], o1), px[3] = over(px[3], o1);
        }
        memcpy(base + (scr.colx[g] ^ yo), px, 16);
    }
}

/* A hardware picture's row: the nearest source pixel for each screen pixel. */
static void hw_row(Work *w, int y, int xa, int xb) {
    const AVFrame *f = scr.f;
    int sy = scr.ymap[y];
    if (f->format == AV_PIX_FMT_NV12) {
        const uint8_t *yr = f->data[0] + (size_t)sy * f->linesize[0], *cr = f->data[1] + (size_t)(sy / 2) * f->linesize[1];
        for (int x = xa; x < xb; x++) w->yv[x] = yr[scr.xmap[x]];
        for (int x = xa & ~1; x < xb; x += 2) {
            int sx = scr.xmap[x < xa ? xa : x] & ~1;
            w->uv[x >> 1] = cr[sx], w->vv[x >> 1] = cr[sx + 1];
        }
    } else { /* 16-bit values 0..1023 */
        const uint16_t *yr = (const uint16_t *)(f->data[0] + (size_t)sy * f->linesize[0]);
        const uint16_t *cr = (const uint16_t *)(f->data[1] + (size_t)(sy / 2) * f->linesize[1]);
        for (int x = xa; x < xb; x++) w->yv[x] = (uint8_t)clamp8(yr[scr.xmap[x]] >> 2);
        for (int x = xa & ~1; x < xb; x += 2) {
            int sx = scr.xmap[x < xa ? xa : x] & ~1;
            w->uv[x >> 1] = (uint8_t)clamp8(cr[sx] >> 2), w->vv[x >> 1] = (uint8_t)clamp8(cr[sx + 1] >> 2);
        }
    }
}

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* widened returns source row r of a CPU-decoded picture sharpened and at
 * twice its width (x16), from the worker's small cache. A pixel is pushed
 * away from the mean of its four neighbours, but never past the darkest or
 * brightest of them and itself. */
static const int16_t *widened(Work *w, int r) {
    const AVFrame *f = scr.f;
    int fw = f->width, fh = f->height;
    r = clampi(r, 0, fh - 1);
    int slot = r & 3;
    if (w->hrow_src[slot] == r) return w->hrow[slot];
    w->hrow_src[slot] = r;
    const uint8_t *c = f->data[0] + (size_t)r * f->linesize[0];
    const uint8_t *u = f->data[0] + (size_t)(r > 0 ? r - 1 : r) * f->linesize[0];
    const uint8_t *d = f->data[0] + (size_t)(r < fh - 1 ? r + 1 : r) * f->linesize[0];
    uint8_t *s = w->sharp + 2;
    int k = scr.s->sharpen * 256 / 100; /* the push, x256 */
    if (k <= 0) {
        memcpy(s, c, (size_t)fw);
    } else {
        for (int x = 0; x < fw; x++) {
            int v = c[x], l = c[x > 0 ? x - 1 : x], rr = c[x < fw - 1 ? x + 1 : x], a = u[x], b = d[x];
            int lo = v, hi = v;
            if (l < lo) lo = l;
            if (rr < lo) lo = rr;
            if (a < lo) lo = a;
            if (b < lo) lo = b;
            if (l > hi) hi = l;
            if (rr > hi) hi = rr;
            if (a > hi) hi = a;
            if (b > hi) hi = b;
            s[x] = (uint8_t)clampi(v + (((4 * v - l - rr - a - b) * k) >> 10), lo, hi);
        }
    }
    s[-2] = s[-1] = s[0];
    s[fw] = s[fw + 1] = s[fw - 1];
    int16_t *o = w->hrow[slot];
    for (int i = 0; i < fw; i++) { /* Catmull-Rom at a quarter and three quarters between pixels, weights x128 */
        o[2 * i] = (int16_t)((-3 * s[i - 2] + 29 * s[i - 1] + 111 * s[i] - 9 * s[i + 1] + 4) >> 3);
        o[2 * i + 1] = (int16_t)((-9 * s[i - 1] + 111 * s[i] + 29 * s[i + 1] - 3 * s[i + 2] + 4) >> 3);
    }
    return o;
}

/* A CPU-decoded picture's row at twice the size: ry is the row inside the
 * doubled picture, left its first column on screen. */
static void scaled_row(Work *w, int ry, int left, int xa, int xb) {
    const AVFrame *f = scr.f;
    int fw = f->width, fh = f->height;
    static const int wt[2][4] = {{-3, 29, 111, -9}, {-9, 111, 29, -3}};
    int j = ry & 1 ? ry / 2 : ry / 2 - 1; /* the source row just above the sample */
    const int *t = wt[ry & 1];
    const int16_t *h0 = widened(w, j - 1), *h1 = widened(w, j), *h2 = widened(w, j + 1), *h3 = widened(w, j + 2);
    for (int x = xa; x < xb; x++) {
        int cx = x - left;
        w->yv[x] = (uint8_t)clamp8((t[0] * h0[cx] + t[1] * h1[cx] + t[2] * h2[cx] + t[3] * h3[cx] + 1024) >> 11);
    }
    /* chroma: half the source's size, so a quarter of the screen's; bilinear */
    int cw = (fw + 1) / 2, ch = (fh + 1) / 2;
    int cy8 = 2 * ry - 3, y0 = cy8 >= 0 ? cy8 >> 3 : -1, wy = cy8 & 7;
    int ya = clampi(y0, 0, ch - 1), yb = clampi(y0 + 1, 0, ch - 1);
    const uint8_t *ua = f->data[1] + (size_t)ya * f->linesize[1], *ub = f->data[1] + (size_t)yb * f->linesize[1];
    const uint8_t *va = f->data[2] + (size_t)ya * f->linesize[2], *vb = f->data[2] + (size_t)yb * f->linesize[2];
    for (int x = xa & ~1; x < xb; x += 2) {
        int i = (x - left) >> 1, cx4 = 2 * i - 1, x0 = cx4 >= 0 ? cx4 >> 2 : -1, wx = cx4 & 3;
        int p = clampi(x0, 0, cw - 1), q = clampi(x0 + 1, 0, cw - 1);
        int top = ua[p] * (4 - wx) + ua[q] * wx, bot = ub[p] * (4 - wx) + ub[q] * wx;
        w->uv[x >> 1] = (uint8_t)((top * (8 - wy) + bot * wy + 16) >> 5);
        top = va[p] * (4 - wx) + va[q] * wx, bot = vb[p] * (4 - wx) + vb[q] * wx;
        w->vv[x >> 1] = (uint8_t)((top * (8 - wy) + bot * wy + 16) >> 5);
    }
}

static void *band(void *arg) {
    int i = (int)(intptr_t)arg, y0 = (HW4K_H * i / THREADS) & ~1, y1 = (HW4K_H * (i + 1) / THREADS) & ~1;
    Work *w = work[i];
    const Hw4kShow *s = scr.s;
    for (int k = 0; k < 4; k++) w->hrow_src[k] = -1;
    int xa = clampi(s->x, 0, HW4K_W), xb = clampi(s->x + s->w, 0, HW4K_W);
    for (int y = y0; y < y1; y++) {
        int inside = y >= s->y && y < s->y + s->h && xb > xa;
        if (inside && scr.hw) hw_row(w, y, xa, xb);
        else if (inside) scaled_row(w, y - s->y, s->x, xa, xb);
        if (inside) emit_row(w, y, xa, xb);
        else emit_row(w, y, 0, 0);
    }
    return NULL;
}

double hw4k_present(const AVFrame *f, const Hw4kShow *s) {
    if (!hw4k_screen_ready() || !f || !f->data[0] || s->w <= 0 || s->h <= 0) return -1;
    double t0 = now_ms();
    int hw = hw4k_is_frame(f);
    if (!hw && (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P)) return -1;
    if (!hw && (f->width > SRC_MAX || s->w != 2 * f->width || s->h != 2 * f->height)) return -1;
    int key[6] = {s->x, s->y, s->w, s->h, hw ? f->width : 0, hw ? f->height : 0};
    if (memcmp(key, scr.key, sizeof key) != 0) {
        memcpy(scr.key, key, sizeof key);
        scr.gen++;
        for (int x = 0; x < HW4K_W; x++)
            scr.xmap[x] = hw ? (int16_t)clampi((int)(((int64_t)(x - s->x) * f->width + f->width / 2) / s->w), 0, f->width - 1) : 0;
        for (int y = 0; y < HW4K_H; y++)
            scr.ymap[y] = hw ? (int16_t)clampi((int)(((int64_t)(y - s->y) * f->height + f->height / 2) / s->h), 0, f->height - 1) : 0;
    }
    scr.f = f;
    scr.s = s;
    scr.hw = hw;
    scr.skip_outside = scr.buf_gen[scr.idx] == scr.gen && !scr.buf_overlay[scr.idx] && !s->overlay;
    scr.buf_gen[scr.idx] = scr.gen;
    scr.buf_overlay[scr.idx] = s->overlay != NULL;
    color_setup(s);

    pthread_t th[THREADS];
    int started[THREADS] = {0};
    for (intptr_t i = 1; i < THREADS; i++) started[i] = pthread_create(&th[i], NULL, band, (void *)i) == 0;
    band((void *)0);
    for (intptr_t i = 1; i < THREADS; i++) {
        if (started[i]) pthread_join(th[i], NULL);
        else band((void *)i);
    }
    double took = now_ms() - t0;

    uint64_t ev[16]; /* room for one kernel event */
    int got = 0;
    unsigned timeout = 100000; /* microseconds: never hang on a flip that doesn't report */
    int r = sceVideoOutSubmitFlip(scr.handle, 2 + scr.idx, 1, scr.shown++);
    if (r != 0) return -1;
    sceKernelWaitEqueue(scr.queue, ev, 1, &got, &timeout);
    scr.idx ^= 1;
    return took;
}
