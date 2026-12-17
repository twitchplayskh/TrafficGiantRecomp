/* Video decoding for the cut-scenes (AVI: MPEG-4 Part 2 video, MP3 audio). One implementation
 * on FFmpeg (vdec_ffmpeg.c, built where FFmpeg is available: the Mac release bundles a minimal
 * one), and a stand-in without it (vdec_none.c) that makes the game skip its videos. */
#pragma once
#include <stdint.h>

typedef struct Vdec Vdec;
/* opens hostpath; fills the video's size, frame duration and length (100 ns units) */
Vdec *vdec_open(const char *hostpath, int *w, int *h, int64_t *frame_dur, int64_t *duration, int *has_audio);
/* the next frame as 32-bit XRGB rows; 0 at the end. *ts: its presentation time (100 ns) */
int vdec_frame(Vdec *v, int64_t *ts, const uint8_t **rgb, int *pitch);
void vdec_seek(Vdec *v, int64_t ts);
void vdec_audio(Vdec *v, int on);           /* start / stop the soundtrack (plays on its own) */
void vdec_close(Vdec *v);
