#include "sound_mac.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAP_RING 65536
#define TAP_MASK (TAP_RING - 1)

struct sm_tap {
    float *ring;
    _Atomic uint64_t written;
    _Atomic uint64_t read;
    _Atomic uint64_t last_sound_ns;
    uint64_t opened_ns;
};

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

struct sm_tap *sm_tap_new(int32_t pid, bool mute) {
    (void)pid;
    (void)mute;
    struct sm_tap *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->ring = calloc(TAP_RING, 8);
    if (!t->ring) { free(t); return NULL; }
    t->opened_ns = now_ns();
    return t;
}

void sm_tap_free(struct sm_tap *t) {
    if (!t) return;
    free(t->ring);
    free(t);
}

void sm_tap_put(struct sm_tap *t, const float *in, size_t samples) {
    uint64_t frames = samples / 2;
    if (!frames) return;
    bool loud = false;
    for (size_t i = 0; i < frames * 2; i++) {
        if (in[i] != 0.0f) { loud = true; break; }
    }
    if (loud) atomic_store_explicit(&t->last_sound_ns, now_ns(), memory_order_relaxed);

    uint64_t w = atomic_load_explicit(&t->written, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&t->read, memory_order_acquire);
    uint64_t free_space = TAP_RING - (w - r);
    if (frames > free_space) frames = free_space;
    uint64_t at = w & TAP_MASK;
    uint64_t piece = TAP_RING - at < frames ? TAP_RING - at : frames;
    memcpy(t->ring + 2 * at, in, piece * 8);
    memcpy(t->ring, in + 2 * piece, (frames - piece) * 8);
    atomic_store_explicit(&t->written, w + frames, memory_order_release);
}

uint64_t sm_tap_read(struct sm_tap *t, float *out, size_t samples) {
    uint64_t want = samples / 2;
    uint64_t r = atomic_load_explicit(&t->read, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&t->written, memory_order_acquire);
    uint64_t have = w - r;
    if (want > have) want = have;
    uint64_t at = r & TAP_MASK;
    uint64_t piece = TAP_RING - at < want ? TAP_RING - at : want;
    memcpy(out, t->ring + 2 * at, piece * 8);
    memcpy(out + 2 * piece, t->ring, (want - piece) * 8);
    atomic_store_explicit(&t->read, r + want, memory_order_release);
    return want;
}

void sm_tap_state(struct sm_tap *t, struct sm_tap_state *out) {
    uint64_t now = now_ns();
    uint64_t w = atomic_load_explicit(&t->written, memory_order_acquire);
    uint64_t r = atomic_load_explicit(&t->read, memory_order_acquire);
    uint64_t loud = atomic_load_explicit(&t->last_sound_ns, memory_order_relaxed);
    out->waiting = w - r;
    out->quiet_ms = loud ? (now > loud ? (now - loud) / 1000000ull : 0) : UINT64_MAX;
    out->open_ms = (now - t->opened_ns) / 1000000ull;
    out->error = 0;
    out->open = false;
}
