/* The 3840x2160 screen and the console's own video decoder (the app build
 * only; see hw4k.c). Pictures above 1080p are decoded by the hardware and
 * shown as they are; smaller ones, decoded on the CPU as before, are scaled
 * up to the 4K screen here, sharpened. */

#ifndef FLEX_HW4K_H
#define FLEX_HW4K_H

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <stdint.h>

#define HW4K_W 3840
#define HW4K_H 2160

typedef struct Hw4k Hw4k;

/* hw4k_screen_ready: the 4K screen could be set up (asked once; main thread). */
int hw4k_screen_ready(void);

/* hw4k_open sets the hardware decoder up for a stream, or returns NULL when
 * the stream isn't for it (1080p and below, a codec the decoder doesn't take)
 * or the console refuses; the caller then decodes on the CPU as before. */
Hw4k *hw4k_open(const AVStream *st);

/* hw4k_send hands the decoder one packet (NULL at the end of the stream, to
 * get the pictures it still holds); hw4k_receive then gives the pictures that
 * came out, in display order: 1 for each, 0 when there are no more. A picture
 * is an AVFrame over the decoder's own memory (luma, then interleaved chroma;
 * 10-bit ones as 16-bit values 0..1023): unref it as usual. Its pts is the
 * packet's, in the stream's time base. */
void hw4k_send(Hw4k *h, const AVPacket *pkt);
int hw4k_receive(Hw4k *h, AVFrame *out);

/* hw4k_flush forgets everything in flight (after a seek). */
void hw4k_flush(Hw4k *h);
void hw4k_close(Hw4k *h);

/* hw4k_is_frame: f came from hw4k_receive. */
int hw4k_is_frame(const AVFrame *f);

typedef struct {
    int x, y, w, h;          /* where the picture goes, in screen pixels (may hang over the edges) */
    const uint32_t *overlay; /* NULL, or 1920x1080 ARGB drawn on top, each pixel over 2x2 of the screen */
    int saturation, brightness, contrast; /* percent, -30..30, percent */
    int matrix;              /* 0 BT.709, 1 BT.601, 2 BT.2020 */
    int full_range;
    int sharpen;             /* CPU-decoded pictures: 0..100 */
} Hw4kShow;

/* hw4k_present converts a picture to RGB and puts it on the 4K screen, the
 * rest black, then waits for the screen's refresh as SDL_RenderPresent does.
 * A hardware picture is fitted to the rectangle (nearest pixel); a
 * CPU-decoded one (8-bit 4:2:0, three planes) is scaled to exactly twice its
 * size, so the rectangle must be that. Returns the milliseconds the picture
 * took to prepare, or -1 if the screen refused. Main thread only. */
double hw4k_present(const AVFrame *f, const Hw4kShow *s);

#endif
