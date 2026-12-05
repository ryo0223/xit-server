/*
 * Minimal MPEG-2 video + AAC decode facade for WebAssembly.
 * Built against FFmpeg 6.1.2 libavcodec/libavutil (LGPL-2.1+).
 * One decoder instance of each; single-threaded by construction.
 */
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <stdint.h>
#include <string.h>

static AVCodecContext *vctx = NULL, *actx = NULL;
static AVFrame *vframe = NULL, *aframe = NULL;
static AVPacket *vpkt = NULL, *apkt = NULL;
static float *aout = NULL;
static int aout_cap = 0;
static int aout_samples = 0, aout_channels = 0, aout_rate = 0;
static int aout_pts = 0;

static int ensure_aout(int n) {
    if (n <= aout_cap) return 0;
    float *p = (float *)realloc(aout, (size_t)n * sizeof(float));
    if (!p) return -1;
    aout = p;
    aout_cap = n;
    return 0;
}

int w_init_video_ex(int codec_id, int lowres) {
    const AVCodec *codec = avcodec_find_decoder((enum AVCodecID)codec_id);
    if (!codec) return -1;
    vctx = avcodec_alloc_context3(codec);
    if (!vctx) return -2;
    if (lowres > 0) {
        int max_lr = codec->max_lowres;
        vctx->lowres = (max_lr > 0 && lowres > max_lr) ? max_lr : lowres;
    }
#ifdef __EMSCRIPTEN_PTHREADS__
    vctx->thread_count = 4;
    vctx->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;
#else
    vctx->thread_count = 1;
    vctx->thread_type = 0;
#endif
    if (avcodec_open2(vctx, codec, NULL) < 0) return -3;
    vframe = av_frame_alloc();
    vpkt = av_packet_alloc();
    return (vframe && vpkt) ? 0 : -4;
}

int w_init_video(int codec_id) {
    return w_init_video_ex(codec_id, 0);
}

int w_send_video(const uint8_t *data, int len, int pts, int dts) {
    if (!vctx) return -1;
    av_packet_unref(vpkt);
    if (av_new_packet(vpkt, len) < 0) return -2;
    memcpy(vpkt->data, data, (size_t)len);
    vpkt->pts = pts;
    vpkt->dts = dts;
    return avcodec_send_packet(vctx, vpkt);
}

int w_receive_video(void) {
    if (!vctx) return -1;
    int r = avcodec_receive_frame(vctx, vframe);
    return r < 0 ? r : 1;
}

int w_drain_video(void) {
    if (!vctx) return -1;
    return avcodec_send_packet(vctx, NULL);
}

int w_video_width(void)  { return vframe ? vframe->width : 0; }
int w_video_height(void) { return vframe ? vframe->height : 0; }
int w_video_format(void) { return vframe ? (int)vframe->format : -1; }
int w_video_pts(void)    { return vframe ? (int)vframe->pts : 0; }
int w_video_interlaced(void) {
    return vframe ? ((vframe->flags & AV_FRAME_FLAG_INTERLACED) ? 1 : 0) : 0;
}
uint8_t *w_video_plane(int i) {
    if (!vframe || i < 0 || i > 3) return NULL;
    return vframe->data[i];
}
int w_video_stride(int i) {
    if (!vframe || i < 0 || i > 3) return 0;
    return vframe->linesize[i];
}

static int sf_index(int rate) {
    static const int rates[16] = {96000, 88200, 64000, 48000, 44100, 32000,
                                  24000, 22050, 16000, 12000, 11025, 8000,
                                  7350, 0, 0, 0};
    for (int i = 0; i < 16; ++i) if (rates[i] == rate) return i;
    return 4;
}

/* profile: ADTS profile (0=Main,1=LC,2=SSR,3=LTP); channels: 1..7 */
int w_init_audio(int profile, int sample_rate, int channels) {
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (!codec) return -1;
    actx = avcodec_alloc_context3(codec);
    if (!actx) return -2;
    int sfi = sf_index(sample_rate);
    uint8_t asc[2];
    asc[0] = (uint8_t)(((profile + 1) << 3) | (sfi >> 1));
    asc[1] = (uint8_t)(((sfi & 1) << 7) | (channels << 3));
    actx->extradata = (uint8_t *)av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!actx->extradata) return -3;
    memcpy(actx->extradata, asc, 2);
    actx->extradata_size = 2;
    actx->thread_count = 1;
    av_channel_layout_default(&actx->ch_layout, channels);
    if (avcodec_open2(actx, codec, NULL) < 0) return -4;
    aframe = av_frame_alloc();
    apkt = av_packet_alloc();
    return (aframe && apkt) ? 0 : -5;
}

int w_send_audio(const uint8_t *data, int len, int pts) {
    if (!actx) return -1;
    av_packet_unref(apkt);
    if (av_new_packet(apkt, len) < 0) return -2;
    memcpy(apkt->data, data, (size_t)len);
    apkt->pts = pts;
    return avcodec_send_packet(actx, apkt);
}

int w_receive_audio(void) {
    if (!actx) return -1;
    int r = avcodec_receive_frame(actx, aframe);
    if (r < 0) return r;
    int n = aframe->nb_samples;
    int ch = aframe->ch_layout.nb_channels;
    enum AVSampleFormat fmt = (enum AVSampleFormat)aframe->format;
    if (ensure_aout(n * ch) < 0) return -3;
    for (int c = 0; c < ch; ++c) {
        const uint8_t *src = aframe->extended_data[c];
        if (av_sample_fmt_is_planar(fmt)) {
            if (fmt == AV_SAMPLE_FMT_FLTP) {
                const float *f = (const float *)src;
                for (int i = 0; i < n; ++i) aout[i * ch + c] = f[i];
            } else if (fmt == AV_SAMPLE_FMT_S16P) {
                const int16_t *s = (const int16_t *)src;
                for (int i = 0; i < n; ++i) aout[i * ch + c] = s[i] / 32768.0f;
            } else if (fmt == AV_SAMPLE_FMT_S32P) {
                const int32_t *s = (const int32_t *)src;
                for (int i = 0; i < n; ++i) aout[i * ch + c] = (float)(s[i] / 2147483648.0);
            } else return -4;
        } else {
            if (fmt == AV_SAMPLE_FMT_FLT) {
                const float *f = (const float *)src;
                for (int i = 0; i < n; ++i) aout[i * ch + c] = f[i * ch + c];
            } else if (fmt == AV_SAMPLE_FMT_S16) {
                const int16_t *s = (const int16_t *)src;
                for (int i = 0; i < n; ++i) aout[i * ch + c] = s[i * ch + c] / 32768.0f;
            } else return -4;
        }
    }
    aout_samples = n;
    aout_channels = ch;
    aout_rate = aframe->sample_rate;
    aout_pts = (int)aframe->pts;
    return 1;
}

int w_drain_audio(void) {
    if (!actx) return -1;
    return avcodec_send_packet(actx, NULL);
}

float *w_audio_data(void)   { return aout; }
int w_audio_samples(void)   { return aout_samples; }
int w_audio_channels(void)  { return aout_channels; }
int w_audio_rate(void)      { return aout_rate; }
int w_audio_pts(void)       { return aout_pts; }

int w_close(void) {
    if (vctx) avcodec_free_context(&vctx);
    if (actx) avcodec_free_context(&actx);
    if (vframe) av_frame_free(&vframe);
    if (aframe) av_frame_free(&aframe);
    if (vpkt) av_packet_free(&vpkt);
    if (apkt) av_packet_free(&apkt);
    free(aout);
    aout = NULL;
    return 0;
}
