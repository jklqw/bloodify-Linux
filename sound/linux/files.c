#include "sound_mac.h"
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RATE 44100.0
#define MOST_CHANNELS 32
#define BLOCK 4096
#define RUN_UP 4096
#define WARMUP 16384

struct sm_file {
    AVFormatContext *fmt;
    AVCodecContext *dec;
    AVPacket *pkt;
    AVFrame *frame;
    SwrContext *to_flt;
    SwrContext *resampler;
    int stream_idx;
    double rate;
    uint32_t channels;
    int64_t start_pts, first_pkt_pts;
    bool start_pts_set, first_pkt_set;
    int64_t native_frames;
    int64_t our_step, native_step;
    int64_t length, at;
    float mix[MOST_CHANNELS][2];

    // Decoded stereo float samples at file's native rate, waiting to be resampled or returned.
    float *nat_buf;
    size_t nat_cap, nat_head, nat_tail;

    // Resampled stereo float samples at 44.1 kHz, waiting to be returned.
    float *out_buf;
    size_t out_cap, out_head, out_tail;

    float *conv_scratch;
    size_t conv_cap;

    bool eof_pkt;
    bool eof_dec;
    bool eof_resamp;
};

static int64_t gcd(int64_t a, int64_t b) {
    while (b) { int64_t t = a % b; a = b; b = t; }
    return a;
}

static uint32_t format_fourcc(enum AVCodecID id) {
    switch (id) {
    case AV_CODEC_ID_MP3: return 0x2E6D7033u; // ".mp3"
    case AV_CODEC_ID_AAC:
    case AV_CODEC_ID_AAC_LATM: return 0x61616320u; // "aac "
    case AV_CODEC_ID_ALAC: return 0x616C6163u; // "alac"
    case AV_CODEC_ID_FLAC: return 0x666C6163u; // "flac"
    default: {
        const char *name = avcodec_get_name(id);
        if (name && strncmp(name, "pcm_", 4) == 0) return 0x6C70636Du; // "lpcm"
        return 0;
    }
    }
}

static void speaker_weight(enum AVChannel ch, float *l, float *r) {
    const float half = 0.70710678f;
    switch (ch) {
    case AV_CHAN_FRONT_LEFT:
    case AV_CHAN_STEREO_LEFT: *l = 1.0f; break;
    case AV_CHAN_FRONT_RIGHT:
    case AV_CHAN_STEREO_RIGHT: *r = 1.0f; break;
    case AV_CHAN_FRONT_CENTER: *l = *r = half; break;
    case AV_CHAN_BACK_LEFT:
    case AV_CHAN_SIDE_LEFT:
    case AV_CHAN_FRONT_LEFT_OF_CENTER:
    case AV_CHAN_WIDE_LEFT: *l = half; break;
    case AV_CHAN_BACK_RIGHT:
    case AV_CHAN_SIDE_RIGHT:
    case AV_CHAN_FRONT_RIGHT_OF_CENTER:
    case AV_CHAN_WIDE_RIGHT: *r = half; break;
    case AV_CHAN_BACK_CENTER: *l = *r = 0.5f; break;
    default: break;
    }
}

static void plan_mix(struct sm_file *f) {
    memset(f->mix, 0, sizeof f->mix);
    if (f->channels == 1) { f->mix[0][0] = f->mix[0][1] = 1.0f; return; }
    if (f->channels == 2) { f->mix[0][0] = f->mix[1][1] = 1.0f; return; }

    AVChannelLayout layout = {0};
    bool has_layout = (f->dec->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC);
    if (has_layout) av_channel_layout_copy(&layout, &f->dec->ch_layout);
    else av_channel_layout_default(&layout, (int)f->channels);

    float total[2] = {0.0f, 0.0f};
    for (uint32_t c = 0; c < f->channels; c++) {
        enum AVChannel ch = av_channel_layout_channel_from_index(&layout, c);
        speaker_weight(ch, &f->mix[c][0], &f->mix[c][1]);
        total[0] += f->mix[c][0];
        total[1] += f->mix[c][1];
    }
    av_channel_layout_uninit(&layout);

    if (total[0] == 0.0f || total[1] == 0.0f) {
        memset(f->mix, 0, sizeof f->mix);
        f->mix[0][0] = f->mix[1][1] = 1.0f;
        return;
    }
    float most = total[0] > total[1] ? total[0] : total[1];
    for (uint32_t c = 0; c < f->channels; c++) {
        f->mix[c][0] /= most;
        f->mix[c][1] /= most;
    }
}

static bool ensure_cap(float **buf, size_t *cap, size_t need_floats) {
    if (*cap >= need_floats) return true;
    size_t nc = *cap ? *cap : 4096;
    while (nc < need_floats) nc *= 2;
    float *p = realloc(*buf, nc * sizeof(float));
    if (!p) return false;
    *buf = p;
    *cap = nc;
    return true;
}

static int init_resampler(struct sm_file *f) {
    if (f->resampler) swr_free(&f->resampler);
    if (f->rate == RATE) return 0;
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    int e = swr_alloc_set_opts2(&f->resampler,
                                &stereo, AV_SAMPLE_FMT_FLT, (int)RATE,
                                &stereo, AV_SAMPLE_FMT_FLT, (int)f->rate,
                                0, NULL);
    if (e < 0) return e;
    av_opt_set_int(f->resampler, "filter_size", 256, 0);
    av_opt_set_int(f->resampler, "phase_shift", 14, 0);
    av_opt_set_double(f->resampler, "cutoff", 0.95, 0);
    e = swr_init(f->resampler);
    if (e < 0) { swr_free(&f->resampler); return e; }
    return 0;
}

// Decodes one AVFrame from the codec, returning >0 on frame, 0 on EOF, <0 on error.
static int decode_frame(struct sm_file *f) {
    while (!f->eof_dec) {
        int r = avcodec_receive_frame(f->dec, f->frame);
        if (r == 0) {
            if (!f->start_pts_set) {
                int64_t ts = (f->frame->best_effort_timestamp != AV_NOPTS_VALUE)
                                 ? f->frame->best_effort_timestamp
                                 : f->frame->pts;
                if (ts != AV_NOPTS_VALUE) f->start_pts = ts;
                f->start_pts_set = true;
            }
            return 1;
        }
        if (r == AVERROR_EOF) { f->eof_dec = true; return 0; }
        if (r != AVERROR(EAGAIN)) return r;

        while (!f->eof_pkt) {
            r = av_read_frame(f->fmt, f->pkt);
            if (r == AVERROR_EOF) {
                f->eof_pkt = true;
                avcodec_send_packet(f->dec, NULL);
                break;
            }
            if (r < 0) return r;
            if (f->pkt->stream_index != f->stream_idx) {
                av_packet_unref(f->pkt);
                continue;
            }
            if (!f->first_pkt_set) {
                int64_t p0 = f->pkt->pts != AV_NOPTS_VALUE ? f->pkt->pts : f->pkt->dts;
                if (p0 != AV_NOPTS_VALUE) { f->first_pkt_pts = p0; f->first_pkt_set = true; }
            }
            r = avcodec_send_packet(f->dec, f->pkt);
            av_packet_unref(f->pkt);
            if (r < 0 && r != AVERROR(EAGAIN)) return r;
            break;
        }
    }
    return 0;
}

// Appends stereo float frames [skip .. fr->nb_samples) from f->frame into f->nat_buf.
static int push_frame_stereo(struct sm_file *f, int skip) {
    int n = f->frame->nb_samples;
    if (skip >= n) return 0;
    size_t ch = f->channels;
    if (!ensure_cap(&f->conv_scratch, &f->conv_cap, (size_t)n * ch)) return AVERROR(ENOMEM);

    const float *src = NULL;
    if (f->frame->format == AV_SAMPLE_FMT_FLT) {
        src = (const float *)f->frame->data[0];
    } else {
        if (!f->to_flt) {
            AVChannelLayout lay = {0};
            if (f->frame->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC)
                av_channel_layout_copy(&lay, &f->frame->ch_layout);
            else
                av_channel_layout_default(&lay, (int)ch);
            int e = swr_alloc_set_opts2(&f->to_flt,
                                        &lay, AV_SAMPLE_FMT_FLT, f->frame->sample_rate,
                                        &lay, (enum AVSampleFormat)f->frame->format, f->frame->sample_rate,
                                        0, NULL);
            av_channel_layout_uninit(&lay);
            if (e < 0) return e;
            e = swr_init(f->to_flt);
            if (e < 0) return e;
        }
        uint8_t *dst[1] = {(uint8_t *)f->conv_scratch};
        int got = swr_convert(f->to_flt, dst, n, (const uint8_t *const *)f->frame->extended_data, n);
        if (got < 0) return got;
        n = got;
        if (skip >= n) return 0;
        src = f->conv_scratch;
    }

    int count = n - skip;
    if (f->nat_head == f->nat_tail) f->nat_head = f->nat_tail = 0;
    else if (f->nat_head > 8192) {
        size_t rem = f->nat_tail - f->nat_head;
        memmove(f->nat_buf, f->nat_buf + f->nat_head * 2, rem * 2 * sizeof(float));
        f->nat_head = 0;
        f->nat_tail = rem;
    }
    if (!ensure_cap(&f->nat_buf, &f->nat_cap, (f->nat_tail + (size_t)count) * 2)) return AVERROR(ENOMEM);

    float *o = f->nat_buf + f->nat_tail * 2;
    const float *s = src + (size_t)skip * ch;
    if (ch == 2) {
        memcpy(o, s, (size_t)count * 8);
    } else if (ch == 1) {
        for (int i = 0; i < count; i++) o[i * 2] = o[i * 2 + 1] = s[i];
    } else {
        for (int i = 0; i < count; i++, s += ch) {
            float l = 0.0f, r = 0.0f;
            for (size_t c = 0; c < ch; c++) {
                l += s[c] * f->mix[c][0];
                r += s[c] * f->mix[c][1];
            }
            o[i * 2] = l;
            o[i * 2 + 1] = r;
        }
    }
    f->nat_tail += (size_t)count;
    return 0;
}

// Produces more 44.1 kHz stereo frames into f->out_buf. Returns >0 if produced, 0 on EOF, <0 on error.
static int fill_out(struct sm_file *f) {
    if (f->out_head == f->out_tail) f->out_head = f->out_tail = 0;
    else if (f->out_head > 8192) {
        size_t rem = f->out_tail - f->out_head;
        memmove(f->out_buf, f->out_buf + f->out_head * 2, rem * 2 * sizeof(float));
        f->out_head = 0;
        f->out_tail = rem;
    }

    if (!f->resampler) {
        if (f->nat_head == f->nat_tail) {
            int r = decode_frame(f);
            if (r <= 0) return r;
            r = push_frame_stereo(f, 0);
            av_frame_unref(f->frame);
            if (r < 0) return r;
        }
        size_t avail = f->nat_tail - f->nat_head;
        if (!avail) return 0;
        if (!ensure_cap(&f->out_buf, &f->out_cap, (f->out_tail + avail) * 2)) return AVERROR(ENOMEM);
        memcpy(f->out_buf + f->out_tail * 2, f->nat_buf + f->nat_head * 2, avail * 8);
        f->out_tail += avail;
        f->nat_head = f->nat_tail = 0;
        return 1;
    }

    while (!f->eof_resamp) {
        if (f->nat_head < f->nat_tail) {
            int in_n = (int)(f->nat_tail - f->nat_head);
            int out_cap = (int)av_rescale_rnd(swr_get_delay(f->resampler, (int64_t)f->rate) + in_n,
                                              (int64_t)RATE, (int64_t)f->rate, AV_ROUND_UP) + 64;
            if (!ensure_cap(&f->out_buf, &f->out_cap, (f->out_tail + (size_t)out_cap) * 2)) return AVERROR(ENOMEM);
            uint8_t *dst[1] = {(uint8_t *)(f->out_buf + f->out_tail * 2)};
            const uint8_t *src[1] = {(const uint8_t *)(f->nat_buf + f->nat_head * 2)};
            int got = swr_convert(f->resampler, dst, out_cap, src, in_n);
            f->nat_head = f->nat_tail = 0;
            if (got < 0) return got;
            if (got > 0) { f->out_tail += (size_t)got; return 1; }
            continue;
        }
        if (!f->eof_dec) {
            int r = decode_frame(f);
            if (r < 0) return r;
            if (r > 0) {
                r = push_frame_stereo(f, 0);
                av_frame_unref(f->frame);
                if (r < 0) return r;
                continue;
            }
        }
        // Flush resampler at EOF
        int out_cap = BLOCK;
        if (!ensure_cap(&f->out_buf, &f->out_cap, (f->out_tail + (size_t)out_cap) * 2)) return AVERROR(ENOMEM);
        uint8_t *dst[1] = {(uint8_t *)(f->out_buf + f->out_tail * 2)};
        int got = swr_convert(f->resampler, dst, out_cap, NULL, 0);
        if (got < 0) return got;
        if (got > 0) { f->out_tail += (size_t)got; return 1; }
        f->eof_resamp = true;
    }
    return 0;
}

static int64_t pull(struct sm_file *f, float *out, int64_t want, bool clamp_len) {
    if (clamp_len) {
        if (f->at >= f->length) return 0;
        if (want > f->length - f->at) want = f->length - f->at;
    }
    int64_t done = 0;
    while (done < want) {
        if (f->out_head == f->out_tail) {
            int r = fill_out(f);
            if (r < 0) return done ? done : -(int64_t)(-r);
            if (r == 0) {
                if (clamp_len && f->at + done < f->length && (f->length - (f->at + done)) <= 64) {
                    int64_t pad = f->length - (f->at + done);
                    if (pad > want - done) pad = want - done;
                    if (out) memset(out + done * 2, 0, (size_t)pad * 8);
                    done += pad;
                }
                break;
            }
        }
        size_t avail = f->out_tail - f->out_head;
        size_t take = (size_t)(want - done) < avail ? (size_t)(want - done) : avail;
        if (out) memcpy(out + done * 2, f->out_buf + f->out_head * 2, take * 8);
        f->out_head += take;
        done += (int64_t)take;
    }
    f->at += done;
    return done;
}

int32_t sm_file_open(const uint8_t *path, size_t len, struct sm_file_info *info, struct sm_file **out) {
    *out = NULL;
    av_log_set_level(AV_LOG_QUIET);

    char *name = strndup((const char *)path, len);
    if (!name) return -12;
    bool there = access(name, R_OK) == 0;
    if (!there) { free(name); return SM_NO_ENTRY; }

    struct sm_file *f = calloc(1, sizeof *f);
    if (!f) { free(name); return -12; }
    f->stream_idx = -1;

    int e = avformat_open_input(&f->fmt, name, NULL, NULL);
    free(name);
    if (e < 0) { sm_file_close(f); return -2; }

    e = avformat_find_stream_info(f->fmt, NULL);
    if (e < 0) { sm_file_close(f); return -3; }

    const AVCodec *codec = NULL;
    int idx = av_find_best_stream(f->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (idx < 0 || !codec) { sm_file_close(f); return -4; }
    f->stream_idx = idx;

    AVStream *st = f->fmt->streams[idx];
    AVCodecParameters *par = st->codecpar;
    if (par->ch_layout.nb_channels <= 0 || par->ch_layout.nb_channels > MOST_CHANNELS ||
        par->sample_rate < 1000 || par->sample_rate > 1000000) {
        sm_file_close(f);
        return -5;
    }

    f->dec = avcodec_alloc_context3(codec);
    if (!f->dec) { sm_file_close(f); return -12; }
    e = avcodec_parameters_to_context(f->dec, par);
    if (e < 0) { sm_file_close(f); return -6; }
    f->dec->pkt_timebase = st->time_base;
    e = avcodec_open2(f->dec, codec, NULL);
    if (e < 0) { sm_file_close(f); return -7; }

    f->pkt = av_packet_alloc();
    f->frame = av_frame_alloc();
    if (!f->pkt || !f->frame) { sm_file_close(f); return -12; }

    f->rate = (double)par->sample_rate;
    f->channels = (uint32_t)par->ch_layout.nb_channels;
    f->start_pts = (st->start_time != AV_NOPTS_VALUE && st->start_time > 0) ? st->start_time : 0;

    if (st->duration != AV_NOPTS_VALUE && st->duration > 0) {
        f->native_frames = av_rescale_q(st->duration, st->time_base, (AVRational){1, par->sample_rate});
    } else if (f->fmt->duration != AV_NOPTS_VALUE && f->fmt->duration > 0) {
        f->native_frames = av_rescale(f->fmt->duration, par->sample_rate, AV_TIME_BASE);
    } else {
        f->native_frames = 0;
    }

    int64_t whole = (int64_t)(f->rate + 0.5);
    if ((double)whole != f->rate) {
        f->our_step = f->native_step = 0;
    } else {
        int64_t d = gcd(whole, (int64_t)RATE);
        f->our_step = (int64_t)RATE / d;
        f->native_step = whole / d;
    }

    if (f->rate == RATE) f->length = f->native_frames;
    else f->length = (int64_t)llround((double)f->native_frames * RATE / f->rate);

    plan_mix(f);
    e = init_resampler(f);
    if (e < 0) { sm_file_close(f); return -8; }

    info->frames = (uint64_t)(f->length > 0 ? f->length : 0);
    info->rate = f->rate;
    info->channels = f->channels;
    info->format = format_fourcc(par->codec_id);
    int bits = par->bits_per_raw_sample > 0 ? par->bits_per_raw_sample
             : (par->bits_per_coded_sample > 0 ? par->bits_per_coded_sample
                                               : av_get_bits_per_sample(par->codec_id));
    if (info->format == 0x2E6D7033u || info->format == 0x61616320u) bits = 0;
    info->bits = bits > 0 ? (uint32_t)bits : 0;
    int64_t br = par->bit_rate > 0 ? par->bit_rate : f->fmt->bit_rate;
    info->bit_rate = br > 0 ? (uint32_t)br : 0;

    *out = f;
    return 0;
}

void sm_file_close(struct sm_file *f) {
    if (!f) return;
    if (f->resampler) swr_free(&f->resampler);
    if (f->to_flt) swr_free(&f->to_flt);
    if (f->frame) av_frame_free(&f->frame);
    if (f->pkt) av_packet_free(&f->pkt);
    if (f->dec) avcodec_free_context(&f->dec);
    if (f->fmt) avformat_close_input(&f->fmt);
    free(f->nat_buf);
    free(f->out_buf);
    free(f->conv_scratch);
    free(f);
}

int64_t sm_file_read(struct sm_file *f, float *out, size_t samples) {
    return pull(f, out, (int64_t)(samples / 2), true);
}

int32_t sm_file_seek(struct sm_file *f, uint64_t to) {
    int64_t frame = to > (uint64_t)f->length ? f->length : (int64_t)to;
    int64_t from = frame, native = frame;
    if (f->rate != RATE) {
        from = frame > RUN_UP ? frame - RUN_UP : 0;
        if (f->our_step) {
            from -= from % f->our_step;
            native = from / f->our_step * f->native_step;
        } else {
            native = (int64_t)((double)from * f->rate / RATE + 0.5);
        }
    }

    int64_t seek_native = native > WARMUP ? native - WARMUP : 0;
    AVStream *st = f->fmt->streams[f->stream_idx];
    int e;
    if (seek_native == 0) {
        int64_t t0 = f->first_pkt_set ? f->first_pkt_pts
                     : f->start_pts - av_rescale_q(4096, (AVRational){1, (int)f->rate}, st->time_base);
        e = avformat_seek_file(f->fmt, f->stream_idx, INT64_MIN, t0, t0, 0);
        if (e < 0) e = avformat_seek_file(f->fmt, f->stream_idx, INT64_MIN, t0, INT64_MAX, 0);
    } else {
        int64_t seek_ts = f->start_pts + av_rescale_q(seek_native, (AVRational){1, (int)f->rate}, st->time_base);
        e = av_seek_frame(f->fmt, f->stream_idx, seek_ts, AVSEEK_FLAG_BACKWARD);
        if (e < 0) e = avformat_seek_file(f->fmt, f->stream_idx, INT64_MIN, f->first_pkt_set ? f->first_pkt_pts : 0, INT64_MAX, 0);
    }
    if (e < 0) return e;

    avcodec_flush_buffers(f->dec);
    if (f->to_flt) swr_init(f->to_flt);
    e = init_resampler(f);
    if (e < 0) return e;

    f->nat_head = f->nat_tail = 0;
    f->out_head = f->out_tail = 0;
    f->eof_pkt = f->eof_dec = f->eof_resamp = false;

    // Decode forward until exact `native` sample index.
    int64_t cur_native = 0;
    bool synced = (seek_native == 0);
    while (true) {
        int r = decode_frame(f);
        if (r < 0) return r;
        if (r == 0) break;
        int64_t ts = (f->frame->best_effort_timestamp != AV_NOPTS_VALUE)
                         ? f->frame->best_effort_timestamp
                         : f->frame->pts;
        if (ts != AV_NOPTS_VALUE) {
            cur_native = av_rescale_q(ts - f->start_pts, st->time_base, (AVRational){1, (int)f->rate});
            synced = true;
        }
        int nb = f->frame->nb_samples;
        if (synced && cur_native + nb <= native) {
            cur_native += nb;
            av_frame_unref(f->frame);
            continue;
        }
        int skip = 0;
        if (synced && cur_native < native) skip = (int)(native - cur_native);
        r = push_frame_stereo(f, skip);
        av_frame_unref(f->frame);
        if (r < 0) return r;
        break;
    }

    f->at = from;
    if (frame > from) {
        int64_t n = pull(f, NULL, frame - from, false);
        if (n < 0) return (int32_t)n;
    }
    f->at = frame;
    return 0;
}
