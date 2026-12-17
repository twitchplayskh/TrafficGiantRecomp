/* The cut-scene decoder on FFmpeg (see vdec.h). The game's videos are AVI files with MPEG-4
 * Part 2 video and MP3 sound; a minimal FFmpeg (the AVI demuxer, those two decoders, swscale and
 * swresample) is all this needs, and the Mac build links one in.
 *
 * Video frames are decoded when the game asks for the next one. The soundtrack reads the same
 * file through a second demuxer and plays on an SDL audio stream of its own, so neither has to
 * keep the other's packets. */
#include "../vdec.h"
#include <SDL3/SDL.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <stdlib.h>
#include <string.h>

void rt_log(const char *fmt, ...);

#define OUT_RATE 44100

typedef struct {                 /* one demuxer with the decoder for one of its streams */
    AVFormatContext *fmt;
    AVCodecContext *dec;
    int index;
    AVPacket *pkt;
    AVFrame *frame;
    int eof;                     /* the demuxer is done; the decoder is being drained */
} Track;

struct Vdec {
    Track v, a;
    struct SwsContext *sws;
    uint8_t *rgb;
    int w, h, pitch;
    int64_t frame_dur;
    SwrContext *swr;
    SDL_AudioStream *out;
    float *abuf;                 /* converted sound, stereo floats */
    int abuf_n;                  /* its size in sample frames */
    int has_audio;
};

static int track_open(Track *t, const char *path, enum AVMediaType type) {
    memset(t, 0, sizeof *t);
    if (avformat_open_input(&t->fmt, path, NULL, NULL) < 0) return 0;
    if (avformat_find_stream_info(t->fmt, NULL) < 0) return 0;
    const AVCodec *codec = NULL;
    t->index = av_find_best_stream(t->fmt, type, -1, -1, &codec, 0);
    if (t->index < 0 || !codec) return 0;
    for (unsigned k = 0; k < t->fmt->nb_streams; k++)            /* read only this stream */
        if ((int)k != t->index) t->fmt->streams[k]->discard = AVDISCARD_ALL;
    t->dec = avcodec_alloc_context3(codec);
    if (!t->dec || avcodec_parameters_to_context(t->dec, t->fmt->streams[t->index]->codecpar) < 0) return 0;
    t->dec->thread_count = 1;
    if (avcodec_open2(t->dec, codec, NULL) < 0) return 0;
    t->pkt = av_packet_alloc();
    t->frame = av_frame_alloc();
    return t->pkt && t->frame;
}
static void track_close(Track *t) {
    av_frame_free(&t->frame);
    av_packet_free(&t->pkt);
    avcodec_free_context(&t->dec);
    if (t->fmt) avformat_close_input(&t->fmt);
}
/* the next decoded frame of the track into t->frame; 0 at the end */
static int track_next(Track *t) {
    for (;;) {
        int r = avcodec_receive_frame(t->dec, t->frame);
        if (r == 0) return 1;
        if (r == AVERROR_EOF) return 0;
        if (r != AVERROR(EAGAIN)) return 0;
        if (t->eof) return 0;
        r = av_read_frame(t->fmt, t->pkt);
        if (r < 0) { t->eof = 1; avcodec_send_packet(t->dec, NULL); continue; }
        if (t->pkt->stream_index == t->index) avcodec_send_packet(t->dec, t->pkt);
        av_packet_unref(t->pkt);
    }
}
static void track_seek(Track *t, int64_t ts100ns) {
    av_seek_frame(t->fmt, -1, ts100ns / 10, AVSEEK_FLAG_BACKWARD);   /* AV_TIME_BASE: microseconds */
    avcodec_flush_buffers(t->dec);
    t->eof = 0;
}
static int64_t to_100ns(Track *t, int64_t pts) {
    if (pts == AV_NOPTS_VALUE) return 0;
    return av_rescale_q(pts, t->fmt->streams[t->index]->time_base, (AVRational){1, 10000000});
}

/* SDL asks for more sound: decode, convert to float stereo and hand it over */
static void SDLCALL audio_more(void *ud, SDL_AudioStream *s, int additional, int total) {
    Vdec *v = ud;
    (void)total;
    while (additional > 0) {
        if (!track_next(&v->a)) return;
        AVFrame *f = v->a.frame;
        int max = swr_get_out_samples(v->swr, f->nb_samples);
        if (max <= 0) continue;
        if (max > v->abuf_n) {
            float *nb = realloc(v->abuf, (size_t)max * 2 * sizeof(float));
            if (!nb) return;
            v->abuf = nb; v->abuf_n = max;
        }
        uint8_t *o = (uint8_t *)v->abuf;
        int got = swr_convert(v->swr, &o, max, (const uint8_t **)f->extended_data, f->nb_samples);
        if (got <= 0) continue;
        SDL_PutAudioStreamData(s, v->abuf, got * 2 * (int)sizeof(float));
        additional -= got * 2 * (int)sizeof(float);
    }
}

Vdec *vdec_open(const char *path, int *w, int *h, int64_t *frame_dur, int64_t *duration, int *has_audio) {
    av_log_set_level(AV_LOG_ERROR);
    Vdec *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    if (!track_open(&v->v, path, AVMEDIA_TYPE_VIDEO)) {
        rt_log("video: %s cannot be opened", path);
        track_close(&v->v);
        free(v);
        return NULL;
    }
    AVCodecContext *vc = v->v.dec;
    v->w = vc->width; v->h = vc->height;
    v->pitch = v->w * 4;
    v->rgb = av_malloc((size_t)v->pitch * v->h);
    AVStream *st = v->v.fmt->streams[v->v.index];
    AVRational fr = st->avg_frame_rate.num ? st->avg_frame_rate : st->r_frame_rate;
    v->frame_dur = fr.num ? av_rescale(10000000, fr.den, fr.num) : 400000;
    int64_t dur = v->v.fmt->duration != AV_NOPTS_VALUE ? v->v.fmt->duration * 10 : 0;

    /* the soundtrack, through a demuxer of its own */
    if (track_open(&v->a, path, AVMEDIA_TYPE_AUDIO)) {
        AVCodecContext *ac = v->a.dec;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO, in;
        if (ac->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || av_channel_layout_check(&ac->ch_layout) == 0)
            av_channel_layout_default(&in, ac->ch_layout.nb_channels > 0 ? ac->ch_layout.nb_channels : 2);
        else
            av_channel_layout_copy(&in, &ac->ch_layout);
        if (swr_alloc_set_opts2(&v->swr, &stereo, AV_SAMPLE_FMT_FLT, OUT_RATE, &in, ac->sample_fmt,
                                ac->sample_rate, 0, NULL) == 0 && swr_init(v->swr) == 0) {
            SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, OUT_RATE};
            v->out = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_more, v);
        }
        av_channel_layout_uninit(&in);
        v->has_audio = v->out != NULL;
    }
    if (!v->has_audio) { track_close(&v->a); swr_free(&v->swr); }
    if (!v->rgb) { vdec_close(v); return NULL; }

    *w = v->w; *h = v->h; *frame_dur = v->frame_dur; *duration = dur; *has_audio = v->has_audio;
    rt_log("video: %s %dx%d, %.2f fps, %.1f s%s", path, v->w, v->h, 1e7 / (double)v->frame_dur, dur / 1e7,
           v->has_audio ? ", with sound" : "");
    return v;
}

int vdec_frame(Vdec *v, int64_t *ts, const uint8_t **rgb, int *pitch) {
    if (!track_next(&v->v)) return 0;
    AVFrame *f = v->v.frame;
    if (f->width != v->w || f->height != v->h) return 0;      /* the size never changes in these files */
    /* the converter, from the decoder's real pixel format (made on the first frame) */
    v->sws = sws_getCachedContext(v->sws, v->w, v->h, (enum AVPixelFormat)f->format, v->w, v->h, AV_PIX_FMT_BGR0,
                                  SWS_BILINEAR, NULL, NULL, NULL);
    if (!v->sws) return 0;
    uint8_t *dst[4] = {v->rgb};
    int dl[4] = {v->pitch};
    sws_scale(v->sws, (const uint8_t *const *)f->data, f->linesize, 0, v->h, dst, dl);
    *ts = to_100ns(&v->v, f->best_effort_timestamp);
    *rgb = v->rgb;
    *pitch = v->pitch;
    return 1;
}

void vdec_seek(Vdec *v, int64_t ts) {
    track_seek(&v->v, ts);
    if (v->has_audio) {
        SDL_LockAudioStream(v->out);         /* the callback reads the audio track */
        track_seek(&v->a, ts);
        swr_close(v->swr);
        swr_init(v->swr);                  /* drop what it held from before the seek */
        SDL_ClearAudioStream(v->out);
        SDL_UnlockAudioStream(v->out);
    }
}

void vdec_audio(Vdec *v, int on) {
    if (!v->has_audio) return;
    if (on) SDL_ResumeAudioStreamDevice(v->out);
    else SDL_PauseAudioStreamDevice(v->out);
}

void vdec_close(Vdec *v) {
    if (!v) return;
    if (v->out) SDL_DestroyAudioStream(v->out);         /* stops the callback first */
    track_close(&v->a);
    swr_free(&v->swr);
    free(v->abuf);
    track_close(&v->v);
    sws_freeContext(v->sws);
    av_free(v->rgb);
    free(v);
}
