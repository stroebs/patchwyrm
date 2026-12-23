/*
 * Patchwyrm cable engine.
 *
 * Moves audio from a cyclic render buffer to a cyclic capture buffer on a
 * single clock, mixing in an auxiliary (bridged input) stream with levels.
 *
 * Plain C, integer only, no allocation, no OS calls: the Windows kernel driver
 * compiles exactly this code, and tests/ exercises it in user mode.
 * The caller serialises access (the driver holds a spin lock).
 */
#ifndef PATCHWYRM_CABLE_ENGINE_H
#define PATCHWYRM_CABLE_ENGINE_H

#include "protocol.h"

typedef signed short       wyrm_s16;
typedef int                wyrm_s32;
typedef unsigned int       wyrm_u32;
typedef long long          wyrm_s64;
typedef unsigned long long wyrm_u64;

#define WYRM_AUX_CAPACITY 16384u /* frames, power of two */
#define WYRM_RAMP_STEP    273    /* Q16 per frame: 0 -> unity in 5 ms */
#define WYRM_MAX_CATCHUP  WYRM_SAMPLE_RATE /* frames processed after a stall */

#define WYRM_NOTIFY_RENDER  1u
#define WYRM_NOTIFY_CAPTURE 2u

typedef struct wyrm_stream {
    void    *buffer;        /* interleaved stereo, s16 or s32 */
    wyrm_u32 frames;        /* buffer length */
    wyrm_u32 bits;          /* 16 or 32 */
    wyrm_u32 position;      /* next frame to process, < frames */
    wyrm_u32 notify_frames; /* 0 = no notifications */
    int      running;
} wyrm_stream;

typedef struct wyrm_gain {
    wyrm_s32 current; /* Q16 */
    wyrm_s32 target;  /* Q16 */
} wyrm_gain;

typedef struct wyrm_cable {
    wyrm_s64 clock_base; /* clock ticks */
    wyrm_s64 clock_freq; /* ticks per second */
    wyrm_u32 clock_done; /* frames already produced since clock_base */
    wyrm_stream render;
    wyrm_stream capture;
    wyrm_gain app_gain;
    wyrm_gain aux_gain;
    wyrm_u32 aux_read, aux_write; /* free running */
    int      aux_primed;
    wyrm_u32 aux_underruns;
    wyrm_u32 peak_app, peak_aux, peak_out;
    wyrm_s32 aux[WYRM_AUX_CAPACITY * WYRM_CHANNELS];
} wyrm_cable;

static __inline wyrm_s32 wyrm_sat32(wyrm_s64 v)
{
    if (v > 2147483647LL) return 2147483647;
    if (v < -2147483647LL - 1) return (wyrm_s32)(-2147483647LL - 1);
    return (wyrm_s32)v;
}

static __inline wyrm_s64 wyrm_scale(wyrm_s32 sample, wyrm_s32 q16)
{
    return ((wyrm_s64)sample * q16) / 65536;
}

static __inline void wyrm_ramp(wyrm_gain *g)
{
    wyrm_s32 d = g->target - g->current;
    if (d > WYRM_RAMP_STEP) d = WYRM_RAMP_STEP;
    if (d < -WYRM_RAMP_STEP) d = -WYRM_RAMP_STEP;
    g->current += d;
}

static __inline void wyrm_peak(wyrm_u32 *peak, wyrm_s32 v)
{
    wyrm_u32 a = v < 0 ? 0u - (wyrm_u32)v : (wyrm_u32)v;
    if (a > *peak) *peak = a;
}

static __inline wyrm_s32 wyrm_load(const wyrm_stream *s, wyrm_u32 ch)
{
    wyrm_u32 i = s->position * WYRM_CHANNELS + ch;
    if (s->bits == 16) return (wyrm_s32)((const wyrm_s16 *)s->buffer)[i] * 65536;
    return ((const wyrm_s32 *)s->buffer)[i];
}

static __inline void wyrm_store(const wyrm_stream *s, wyrm_u32 ch, wyrm_s32 v)
{
    wyrm_u32 i = s->position * WYRM_CHANNELS + ch;
    if (s->bits == 16) {
        /* Round to nearest; a unity-gain s16 -> s16 path stays bit exact. */
        wyrm_s64 r = ((wyrm_s64)v + 32768) >> 16;
        ((wyrm_s16 *)s->buffer)[i] = (wyrm_s16)(r > 32767 ? 32767 : r);
    } else {
        ((wyrm_s32 *)s->buffer)[i] = v;
    }
}

/* Steps the cursor. Returns 1 when a notification boundary was crossed. */
static __inline int wyrm_step(wyrm_stream *s)
{
    if (++s->position >= s->frames) s->position = 0;
    return s->notify_frames && s->position % s->notify_frames == 0;
}

static __inline void wyrm_cable_init(wyrm_cable *c, wyrm_s64 clock_freq)
{
    unsigned char *p = (unsigned char *)c;
    wyrm_u32 i;
    for (i = 0; i < sizeof(*c); ++i) p[i] = 0;
    c->clock_freq = clock_freq;
    c->app_gain.current = c->app_gain.target = WYRM_GAIN_UNITY;
    c->aux_gain.current = c->aux_gain.target = WYRM_GAIN_UNITY;
}

static __inline wyrm_u32 wyrm_cable_aux_fill(const wyrm_cable *c)
{
    return c->aux_write - c->aux_read;
}

static __inline void wyrm_cable_aux_reset(wyrm_cable *c)
{
    c->aux_read = c->aux_write;
    c->aux_primed = 0;
}

/* Queue bridged input. Returns the number of frames accepted. */
static __inline wyrm_u32 wyrm_cable_aux_push(wyrm_cable *c, const wyrm_s32 *in, wyrm_u32 frames)
{
    wyrm_u32 space = WYRM_AUX_CAPACITY - wyrm_cable_aux_fill(c), i;
    if (frames > space) frames = space;
    for (i = 0; i < frames; ++i) {
        wyrm_u32 w = (c->aux_write + i) & (WYRM_AUX_CAPACITY - 1);
        c->aux[w * 2] = in[i * 2];
        c->aux[w * 2 + 1] = in[i * 2 + 1];
    }
    c->aux_write += frames;
    if (wyrm_cable_aux_fill(c) >= WYRM_AUX_TARGET) c->aux_primed = 1;
    return frames;
}

/*
 * Bring both streams up to clock time `now`. Returns WYRM_NOTIFY_* flags.
 * Call before reading a position and before changing any stream's state.
 */
static __inline wyrm_u32 wyrm_cable_advance(wyrm_cable *c, wyrm_s64 now)
{
    wyrm_u32 flags = 0, n, ch;
    wyrm_s64 due;

    if (!c->render.running && !c->capture.running) {
        c->clock_base = now;
        c->clock_done = 0;
        return 0;
    }
    if (now - c->clock_base > 10 * c->clock_freq) {
        /* Suspended or broken into: drop the gap instead of replaying it. */
        c->clock_base = now - c->clock_freq;
        c->clock_done = 0;
    }
    due = (now - c->clock_base) * WYRM_SAMPLE_RATE / c->clock_freq - c->clock_done;
    if (due <= 0) return 0;
    if (due > WYRM_MAX_CATCHUP) {
        c->clock_done += (wyrm_u32)(due - WYRM_MAX_CATCHUP);
        due = WYRM_MAX_CATCHUP;
    }
    n = (wyrm_u32)due;
    c->clock_done += n;
    /* Rebase by whole seconds so the arithmetic never overflows or drifts. */
    while (c->clock_done >= WYRM_SAMPLE_RATE) {
        c->clock_done -= WYRM_SAMPLE_RATE;
        c->clock_base += c->clock_freq;
    }

    while (n--) {
        int have_aux = 0;
        wyrm_u32 r = 0;

        if (c->capture.running && c->aux_primed) {
            if (c->aux_read == c->aux_write) {
                c->aux_primed = 0;
                c->aux_underruns++;
            } else {
                have_aux = 1;
                r = (c->aux_read++) & (WYRM_AUX_CAPACITY - 1);
            }
        }
        wyrm_ramp(&c->app_gain);
        wyrm_ramp(&c->aux_gain);

        for (ch = 0; ch < WYRM_CHANNELS; ++ch) {
            wyrm_s64 app = 0, aux = 0;
            wyrm_s32 out;
            if (c->render.running) {
                app = wyrm_scale(wyrm_load(&c->render, ch), c->app_gain.current);
                wyrm_peak(&c->peak_app, wyrm_sat32(app));
            }
            if (have_aux) {
                aux = wyrm_scale(c->aux[r * 2 + ch], c->aux_gain.current);
                wyrm_peak(&c->peak_aux, wyrm_sat32(aux));
            }
            out = wyrm_sat32(app + aux);
            wyrm_peak(&c->peak_out, out);
            if (c->capture.running) wyrm_store(&c->capture, ch, out);
        }
        if (c->render.running && wyrm_step(&c->render)) flags |= WYRM_NOTIFY_RENDER;
        if (c->capture.running && wyrm_step(&c->capture)) flags |= WYRM_NOTIFY_CAPTURE;
    }
    return flags;
}

#endif
