#include "sound_mac.h"
#include <math.h>
#include <pulse/pulseaudio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RATE 44100
#define FADE 441
#define SWEEP 882
#define TAIL 220
#define MOMENTS 256
#define KEPT (3 * RATE)
#define APART _Alignas(128)

struct moment {
    _Atomic uint64_t stamp;
    _Atomic uint64_t first, count, at;
};

struct sm_speaker {
    float *ring;
    uint64_t mask;
    uint64_t room;

    APART _Atomic uint64_t written;
    _Atomic uint64_t flushed;
    _Atomic uint64_t last;
    _Atomic bool playing;
    _Atomic float volume;
    _Atomic uint64_t floor;

    APART _Atomic uint64_t read;
    _Atomic uint64_t moment_count;
    _Atomic uint64_t underruns, missing;
    _Atomic bool quiet;
    _Atomic bool inside;
    _Atomic uint64_t beats;
    float fade;
    float level;
    float before[2];
    float tail[2];
    uint32_t tail_left;
    bool starved;
    uint64_t dropped;
    struct moment moments[MOMENTS];

    APART _Atomic bool gate;
    _Atomic bool hold;
    _Atomic uint64_t forgotten;
    _Atomic bool closing, unplugged;
    _Atomic int32_t error;
    _Atomic uint64_t latency;

    pa_threaded_mainloop *ml;
    pa_context *ctx;
    pa_stream *stream;
};

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void remember(struct sm_speaker *s, uint64_t first, uint64_t count, uint64_t at) {
    if (!count) return;
    uint64_t n = atomic_load_explicit(&s->moment_count, memory_order_relaxed);
    struct moment *m = &s->moments[n % MOMENTS];
    atomic_store_explicit(&m->stamp, 2 * n + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&m->first, first, memory_order_relaxed);
    atomic_store_explicit(&m->count, count, memory_order_relaxed);
    atomic_store_explicit(&m->at, at, memory_order_relaxed);
    atomic_store_explicit(&m->stamp, 2 * n + 2, memory_order_release);
    atomic_store_explicit(&s->moment_count, n + 1, memory_order_release);
}

static float step_fade(struct sm_speaker *s, bool open) {
    const float step = 1.0f / FADE;
    if (open) s->fade = s->fade + step < 1 ? s->fade + step : 1;
    else s->fade = s->fade - step > 0.5f * step ? s->fade - step : 0;
    return s->fade * s->fade * (3 - 2 * s->fade);
}

static float step_level(struct sm_speaker *s, float want) {
    const float step = 1.0f / SWEEP;
    if (s->level < want) s->level = s->level + step < want ? s->level + step : want;
    else if (s->level > want) s->level = s->level - step > want ? s->level - step : want;
    return s->level;
}

static uint32_t play(struct sm_speaker *s, float *out, uint64_t from, uint32_t n, bool open) {
    float want = atomic_load_explicit(&s->volume, memory_order_relaxed);
    if (s->fade == 0) s->level = want;
    uint32_t i = 0;
    while (i < n) {
        if (open && s->fade == 1 && s->level == want) {
            uint64_t at = (from + i) & s->mask;
            uint64_t piece = s->mask + 1 - at < n - i ? s->mask + 1 - at : n - i;
            if (want == 1) memcpy(out + 2 * i, s->ring + 2 * at, piece * 8);
            else for (uint64_t k = 0; k < 2 * piece; k++) out[2 * i + k] = s->ring[2 * at + k] * want;
            i += (uint32_t)piece;
            continue;
        }
        if (!open && s->fade == 0) break;
        float gain = step_fade(s, open) * step_level(s, want);
        const float *in = s->ring + 2 * ((from + i) & s->mask);
        out[2 * i] = in[0] * gain;
        out[2 * i + 1] = in[1] * gain;
        i++;
    }
    return i;
}

static void add_tail(struct sm_speaker *s, float *out, uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to && s->tail_left; i++) {
        float gain = (float)--s->tail_left / TAIL;
        out[2 * i] += s->tail[0] * gain;
        out[2 * i + 1] += s->tail[1] * gain;
    }
}

static void break_off(struct sm_speaker *s, const float *out, uint32_t i) {
    if (s->fade == 0) return;
    s->tail[0] = i ? out[2 * i - 2] : s->before[0];
    s->tail[1] = i ? out[2 * i - 1] : s->before[1];
    s->tail_left = TAIL;
    s->fade = 0;
}

static void render(struct sm_speaker *s, float *out, uint32_t n, uint64_t at) {
    uint64_t read = atomic_load_explicit(&s->read, memory_order_relaxed);
    bool playing = atomic_load_explicit(&s->playing, memory_order_acquire) &&
                   !atomic_load_explicit(&s->hold, memory_order_acquire);
    uint64_t flushed = atomic_load_explicit(&s->flushed, memory_order_acquire);
    uint64_t written = atomic_load_explicit(&s->written, memory_order_acquire);

    uint32_t done = 0;
    bool dropping = flushed != s->dropped;
    if (dropping) {
        uint64_t old = flushed - read;
        uint32_t k = play(s, out, read, old < n ? (uint32_t)old : n, false);
        remember(s, read, k, at);
        add_tail(s, out, 0, k);
        done = k;
        if (s->fade == 0 || k == old) {
            break_off(s, out, k);
            read = s->dropped = flushed;
            dropping = s->starved = false;
        } else {
            read += k;
        }
    }
    if (done < n && !dropping) {
        uint64_t have = written - read;
        uint32_t want = have < n - done ? (uint32_t)have : n - done;
        uint32_t k = play(s, out + 2 * done, read, want, playing);
        remember(s, read, k, at + (uint64_t)done * 1000000000 / RATE);
        add_tail(s, out, done, done + k);
        if (k) s->starved = false;
        read += k;
        done += k;
        bool finished = atomic_load_explicit(&s->last, memory_order_relaxed) == written;
        if (done < n && playing && !finished && read > flushed) {
            if (!s->starved) atomic_fetch_add_explicit(&s->underruns, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&s->missing, n - done, memory_order_relaxed);
            s->starved = true;
        }
    }
    if (done < n) {
        break_off(s, out, done);
        memset(out + 2 * done, 0, (size_t)(n - done) * 8);
        add_tail(s, out, done, n);
    }
    if (n) memcpy(s->before, out + 2 * n - 2, sizeof s->before);
    atomic_store_explicit(&s->quiet, s->fade == 0 && s->tail_left == 0, memory_order_relaxed);
    atomic_store_explicit(&s->read, read, memory_order_release);
}

struct sm_speaker *sm_speaker_new(uint64_t room) {
    uint64_t size = 1024;
    while (size < room + KEPT) size *= 2;
    struct sm_speaker *s = aligned_alloc(128, (sizeof *s + 127) / 128 * 128);
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    s->ring = calloc(size, 8);
    if (!s->ring) { free(s); return NULL; }
    s->mask = size - 1;
    s->room = room;
    s->last = UINT64_MAX;
    s->volume = 1;
    s->quiet = true;
    return s;
}

uint64_t sm_speaker_write(struct sm_speaker *s, const float *in, size_t samples) {
    uint64_t written = atomic_load_explicit(&s->written, memory_order_relaxed);
    uint64_t used = written - atomic_load_explicit(&s->read, memory_order_acquire);
    uint64_t n = samples / 2;
    if (used >= s->room) return 0;
    if (n > s->room - used) n = s->room - used;
    uint64_t at = written & s->mask, piece = s->mask + 1 - at < n ? s->mask + 1 - at : n;
    memcpy(s->ring + 2 * at, in, piece * 8);
    memcpy(s->ring, in + 2 * piece, (n - piece) * 8);
    atomic_store_explicit(&s->written, written + n, memory_order_release);
    return n;
}

void sm_speaker_play(struct sm_speaker *s, bool on) {
    if (on) {
        s->unplugged = false;
        s->error = 0;
    }
    s->playing = on;
}

void sm_speaker_flush(struct sm_speaker *s) {
    atomic_store_explicit(&s->flushed, atomic_load_explicit(&s->written, memory_order_relaxed), memory_order_release);
}

void sm_speaker_finish(struct sm_speaker *s) {
    s->last = atomic_load_explicit(&s->written, memory_order_relaxed);
}

void sm_speaker_volume(struct sm_speaker *s, float volume) {
    s->volume = volume > 1 ? 1 : volume > 0 ? volume : 0;
}

static uint64_t sounding(struct sm_speaker *s, uint64_t now) {
    uint64_t late = s->latency;
    now = now > late ? now - late : 0;
    uint64_t count = atomic_load_explicit(&s->moment_count, memory_order_acquire), oldest = 0;
    uint64_t forgotten = atomic_load_explicit(&s->forgotten, memory_order_acquire);
    for (uint64_t k = 1; k + forgotten <= count && k < MOMENTS - 8; k++) {
        struct moment *m = &s->moments[(count - k) % MOMENTS];
        uint64_t stamp = atomic_load_explicit(&m->stamp, memory_order_acquire);
        uint64_t first = atomic_load_explicit(&m->first, memory_order_relaxed);
        uint64_t frames = atomic_load_explicit(&m->count, memory_order_relaxed);
        uint64_t at = atomic_load_explicit(&m->at, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (stamp != 2 * (count - k) + 2 || atomic_load_explicit(&m->stamp, memory_order_relaxed) != stamp) break;
        if (at <= now) {
            uint64_t gone = (now - at) >= 10000000000ull ? frames : (now - at) * RATE / 1000000000ull;
            return first + (gone < frames ? gone : frames);
        }
        oldest = first;
    }
    return oldest;
}

static uint64_t heard_by(struct sm_speaker *s, uint64_t now) {
    uint64_t floor = atomic_load(&s->floor), at;
    do {
        at = sounding(s, now);
        if (at < floor) at = floor;
    } while (!atomic_compare_exchange_strong(&s->floor, &floor, at));
    return at;
}

void sm_speaker_state(struct sm_speaker *s, uint64_t now, struct sm_speaker_state *out) {
    uint64_t at = heard_by(s, now ? now : now_ns()), flushed = s->flushed;
    uint64_t read = s->read, written = s->written;
    out->heard = at > flushed ? at - flushed : 0;
    out->queued = written - (read > flushed ? read : flushed);
    if (out->queued > s->mask + 1) out->queued = s->mask + 1;
    out->underruns = s->underruns;
    out->missing = s->missing;
    out->latency_ns = s->latency;
    out->error = s->error;
    out->playing = s->playing;
    out->unplugged = s->unplugged;
}

void sm_speaker_pull(struct sm_speaker *s, float *out, size_t samples, uint64_t at) {
    render(s, out, (uint32_t)(samples / 2), at);
}

static void go_back(struct sm_speaker *s, uint64_t heard) {
    uint64_t read = s->read, most = s->mask + 1 - s->room;
    if (heard + most < read) heard = read - most;
    if (heard > read) heard = read;
    if (heard < s->dropped) heard = s->dropped;
    s->forgotten = s->moment_count;
    s->floor = heard;
    if (s->dropped != s->flushed) heard = s->dropped = s->flushed;
    s->read = heard;
    s->fade = 0;
    s->tail_left = 0;
    s->before[0] = s->before[1] = 0;
    s->starved = false;
    s->quiet = true;
}

void sm_speaker_unplug(struct sm_speaker *s) {
    s->playing = false;
    s->unplugged = true;
    go_back(s, heard_by(s, now_ns()));
}

// ---- PulseAudio / PipeWire backend ----

static void ctx_state_cb(pa_context *c, void *ud) {
    struct sm_speaker *s = ud;
    switch (pa_context_get_state(c)) {
    case PA_CONTEXT_READY:
    case PA_CONTEXT_FAILED:
    case PA_CONTEXT_TERMINATED:
        pa_threaded_mainloop_signal(s->ml, 0);
        break;
    default: break;
    }
}

static void stream_state_cb(pa_stream *p, void *ud) {
    struct sm_speaker *s = ud;
    switch (pa_stream_get_state(p)) {
    case PA_STREAM_READY:
    case PA_STREAM_FAILED:
    case PA_STREAM_TERMINATED:
        pa_threaded_mainloop_signal(s->ml, 0);
        break;
    default: break;
    }
}

static void stream_latency_cb(pa_stream *p, void *ud) {
    struct sm_speaker *s = ud;
    pa_usec_t usec = 0;
    int neg = 0;
    if (pa_stream_get_latency(p, &usec, &neg) == 0) {
        s->latency = neg ? 0 : (uint64_t)usec * 1000ull;
    }
}

static void stream_write_cb(pa_stream *p, size_t nbytes, void *ud) {
    struct sm_speaker *s = ud;
    if (!atomic_load(&s->gate)) return;
    atomic_store(&s->inside, true);

    pa_usec_t usec = 0;
    int neg = 0;
    if (pa_stream_get_latency(p, &usec, &neg) == 0) {
        s->latency = neg ? 0 : (uint64_t)usec * 1000ull;
    }

    uint64_t base_ns = now_ns();
    uint64_t total_frames = 0;
    while (nbytes >= 8 && atomic_load(&s->gate)) {
        void *buf = NULL;
        size_t len = nbytes;
        if (pa_stream_begin_write(p, &buf, &len) != 0 || !buf || len < 8) break;
        uint32_t frames = (uint32_t)(len / 8);
        size_t bytes = (size_t)frames * 8;
        render(s, (float *)buf, frames, base_ns + total_frames * 1000000000ull / RATE);
        pa_stream_write(p, buf, bytes, NULL, 0, PA_SEEK_RELATIVE);
        total_frames += frames;
        nbytes = nbytes > bytes ? nbytes - bytes : 0;
    }
    atomic_fetch_add_explicit(&s->beats, 1, memory_order_relaxed);
    atomic_store(&s->inside, false);
}

int32_t sm_speaker_connect(struct sm_speaker *s) {
    s->ml = pa_threaded_mainloop_new();
    if (!s->ml) return -1;
    pa_mainloop_api *api = pa_threaded_mainloop_get_api(s->ml);
    s->ctx = pa_context_new(api, "Bloodify");
    if (!s->ctx) { pa_threaded_mainloop_free(s->ml); s->ml = NULL; return -2; }

    pa_context_set_state_callback(s->ctx, ctx_state_cb, s);
    if (pa_context_connect(s->ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) {
        pa_context_unref(s->ctx); s->ctx = NULL;
        pa_threaded_mainloop_free(s->ml); s->ml = NULL;
        return -3;
    }

    pa_threaded_mainloop_lock(s->ml);
    if (pa_threaded_mainloop_start(s->ml) < 0) {
        pa_threaded_mainloop_unlock(s->ml);
        pa_context_unref(s->ctx); s->ctx = NULL;
        pa_threaded_mainloop_free(s->ml); s->ml = NULL;
        return -4;
    }

    while (true) {
        pa_context_state_t st = pa_context_get_state(s->ctx);
        if (st == PA_CONTEXT_READY) break;
        if (!PA_CONTEXT_IS_GOOD(st)) {
            pa_threaded_mainloop_unlock(s->ml);
            sm_speaker_free(s);
            return -5;
        }
        pa_threaded_mainloop_wait(s->ml);
    }

    pa_sample_spec ss = { .format = PA_SAMPLE_FLOAT32LE, .rate = RATE, .channels = 2 };
    s->stream = pa_stream_new(s->ctx, "Music", &ss, NULL);
    if (!s->stream) {
        pa_threaded_mainloop_unlock(s->ml);
        return -6;
    }

    pa_stream_set_state_callback(s->stream, stream_state_cb, s);
    pa_stream_set_write_callback(s->stream, stream_write_cb, s);
    pa_stream_set_latency_update_callback(s->stream, stream_latency_cb, s);

    pa_buffer_attr attr = {
        .maxlength = (uint32_t)-1,
        .tlength = (uint32_t)(2205 * 8), // 50 ms
        .prebuf = 0,
        .minreq = (uint32_t)(512 * 8),
        .fragsize = (uint32_t)-1,
    };
    pa_stream_flags_t flags = PA_STREAM_INTERPOLATE_TIMING | PA_STREAM_AUTO_TIMING_UPDATE | PA_STREAM_ADJUST_LATENCY;

    atomic_store(&s->gate, true);
    if (pa_stream_connect_playback(s->stream, NULL, &attr, flags, NULL, NULL) < 0) {
        atomic_store(&s->gate, false);
        pa_threaded_mainloop_unlock(s->ml);
        return -7;
    }

    while (true) {
        pa_stream_state_t st = pa_stream_get_state(s->stream);
        if (st == PA_STREAM_READY) break;
        if (!PA_STREAM_IS_GOOD(st)) {
            atomic_store(&s->gate, false);
            pa_threaded_mainloop_unlock(s->ml);
            return -8;
        }
        pa_threaded_mainloop_wait(s->ml);
    }

    pa_usec_t usec = 0;
    int neg = 0;
    if (pa_stream_get_latency(s->stream, &usec, &neg) == 0) {
        s->latency = neg ? 0 : (uint64_t)usec * 1000ull;
    }
    pa_threaded_mainloop_unlock(s->ml);
    return 0;
}

void sm_speaker_free(struct sm_speaker *s) {
    if (!s) return;
    if (s->ml) {
        s->playing = false;
        for (int i = 0; i < 6 && atomic_load(&s->gate) && !atomic_load(&s->quiet); i++) usleep(10000);
        pa_threaded_mainloop_lock(s->ml);
        atomic_store(&s->gate, false);
        if (s->stream) {
            pa_stream_set_write_callback(s->stream, NULL, NULL);
            pa_stream_set_state_callback(s->stream, NULL, NULL);
            pa_stream_set_latency_update_callback(s->stream, NULL, NULL);
            pa_stream_disconnect(s->stream);
            pa_stream_unref(s->stream);
            s->stream = NULL;
        }
        if (s->ctx) {
            pa_context_set_state_callback(s->ctx, NULL, NULL);
            pa_context_disconnect(s->ctx);
            pa_context_unref(s->ctx);
            s->ctx = NULL;
        }
        pa_threaded_mainloop_unlock(s->ml);
        pa_threaded_mainloop_stop(s->ml);
        pa_threaded_mainloop_free(s->ml);
        s->ml = NULL;
    }
    free(s->ring);
    free(s);
}
