/* No video decoder in this build: each cut-scene opens as an empty 640x480 video that ends at
 * once, so the game moves straight past it. Builds with FFmpeg use ffmpeg.c instead. */
#include "../vdec.h"
#include <stddef.h>
void rt_log(const char *fmt, ...);
struct Vdec { int unused; };
static struct Vdec g_empty;
Vdec *vdec_open(const char *p, int *w, int *h, int64_t *fd, int64_t *d, int *a) {
    rt_log("video: %s skipped (this build has no video decoder)", p);
    *w = 640; *h = 480; *fd = 400000; *d = 0; *a = 0;
    return &g_empty;
}
int vdec_frame(Vdec *v, int64_t *ts, const uint8_t **rgb, int *pitch) { (void)v; (void)ts; (void)rgb; (void)pitch; return 0; }
void vdec_seek(Vdec *v, int64_t ts) { (void)v; (void)ts; }
void vdec_audio(Vdec *v, int on) { (void)v; (void)on; }
void vdec_close(Vdec *v) { (void)v; }
