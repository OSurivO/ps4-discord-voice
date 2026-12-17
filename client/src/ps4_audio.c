#include "ps4_audio.h"

#include <math.h>
#include <string.h>

/* round(n / 3), simmetrico per n negativo. |n| <= 2*65535: niente overflow. */
static int32_t round_div3(int32_t n)
{
    if (n >= 0)
        return (n + 1) / 3;
    return -((-n + 1) / 3);
}

void ps4_resampler_init(ps4_resampler_t *r)
{
    if (!r)
        return;
    r->last = 0;
    r->started = 0;
}

void ps4_resample_16k_to_48k(ps4_resampler_t *r, const int16_t *in256, int16_t *out768)
{
    int i;
    int32_t prev;

    if (!r || !in256 || !out768)
        return;

    prev = r->started ? (int32_t)r->last : (int32_t)in256[0];
    for (i = 0; i < 256; i++) {
        int32_t cur = (int32_t)in256[i];
        int32_t delta = cur - prev;
        out768[i * 3 + 0] = (int16_t)prev;
        out768[i * 3 + 1] = (int16_t)(prev + round_div3(delta));
        out768[i * 3 + 2] = (int16_t)(prev + round_div3(delta * 2));
        prev = cur;
    }
    r->last = in256[255];
    r->started = 1;
}

int16_t ps4_clip_i32(int32_t v)
{
    if (v > 32767)
        return 32767;
    if (v < -32768)
        return -32768;
    return (int16_t)v;
}

void ps4_mix_add_i32(int32_t *dst_stereo, const int16_t *src_stereo, int frames, int gain_q8)
{
    size_t i;
    size_t n;

    if (!dst_stereo || !src_stereo || frames <= 0 || gain_q8 == 0)
        return;

    n = (size_t)frames * 2u;
    for (i = 0; i < n; i++) {
        /* prodotto in int64: gain_q8 arbitrario non deve overfloware */
        int64_t prod = (int64_t)src_stereo[i] * (int64_t)gain_q8;
        int64_t scaled;
        int64_t sum;
        if (prod >= 0)
            scaled = (prod + 128) >> 8;
        else
            scaled = -((-prod + 128) >> 8);
        sum = (int64_t)dst_stereo[i] + scaled;
        if (sum > INT32_MAX)
            sum = INT32_MAX;
        else if (sum < INT32_MIN)
            sum = INT32_MIN;
        dst_stereo[i] = (int32_t)sum;
    }
}

void ps4_mix_ring_init(ps4_mix_ring_t *ring)
{
    if (!ring)
        return;
    memset(ring, 0, sizeof(*ring));
}

int ps4_mix_ring_push_at(ps4_mix_ring_t *ring, uint64_t pos, const int16_t *src_stereo, int frames)
{
    int i;

    if (!ring || !src_stereo || frames <= 0)
        return -1;

    if (!ring->started) {
        /* Prima push: la timeline parte da qui. */
        ring->read_pos = pos;
        ring->started = 1;
    } else if (pos < ring->read_pos) {
        uint64_t late = ring->read_pos - pos;
        if (late >= (uint64_t)frames) {
            ring->late_drops++;
            return -1;
        }
        /* Parzialmente in ritardo: scarta la parte gia' passata. */
        src_stereo += (size_t)late * 2u;
        frames -= (int)late;
        pos = ring->read_pos;
    }

    if (pos - ring->read_pos >= (uint64_t)PS4_MIX_RING_FRAMES) {
        /* Discontinuita' in avanti di almeno un anello: risincronizza
         * sul nuovo audio invece di aliasare quello non letto. */
        memset(ring->buf, 0, sizeof(ring->buf));
        ring->read_pos = pos;
        ring->resyncs++;
    }

    /* Non scrivere oltre la finestra [read_pos, read_pos+CAP): la coda
     * aliaserebbe modulo i frame piu' vicini alla lettura. */
    {
        uint64_t room = (uint64_t)PS4_MIX_RING_FRAMES - (pos - ring->read_pos);
        if ((uint64_t)frames > room)
            frames = (int)room;
    }

    for (i = 0; i < frames; i++) {
        size_t idx = (size_t)((pos + (uint64_t)i) % (uint64_t)PS4_MIX_RING_FRAMES);
        int64_t l = (int64_t)ring->buf[idx * 2 + 0] + (int64_t)src_stereo[i * 2 + 0];
        int64_t r = (int64_t)ring->buf[idx * 2 + 1] + (int64_t)src_stereo[i * 2 + 1];
        if (l > INT32_MAX)
            l = INT32_MAX;
        else if (l < INT32_MIN)
            l = INT32_MIN;
        if (r > INT32_MAX)
            r = INT32_MAX;
        else if (r < INT32_MIN)
            r = INT32_MIN;
        ring->buf[idx * 2 + 0] = (int32_t)l;
        ring->buf[idx * 2 + 1] = (int32_t)r;
    }
    return 0;
}

int ps4_mix_ring_read_grain(ps4_mix_ring_t *ring, int16_t *out_stereo_256)
{
    int i;
    int nonzero = 0;

    if (!ring || !out_stereo_256)
        return 0;

    for (i = 0; i < 256; i++) {
        size_t idx = (size_t)((ring->read_pos + (uint64_t)i) % (uint64_t)PS4_MIX_RING_FRAMES);
        int32_t l = ring->buf[idx * 2 + 0];
        int32_t r = ring->buf[idx * 2 + 1];
        ring->buf[idx * 2 + 0] = 0;
        ring->buf[idx * 2 + 1] = 0;
        out_stereo_256[i * 2 + 0] = ps4_clip_i32(l);
        out_stereo_256[i * 2 + 1] = ps4_clip_i32(r);
        if (l != 0 || r != 0)
            nonzero++;
    }
    ring->read_pos += 256u;
    ring->started = 1;
    if (nonzero == 0)
        ring->underrun_grains++;
    return nonzero;
}

void ps4_pcm_stats(const int16_t *in, int n, int *peak_out, int *rms_x10_out)
{
    int i;
    int peak = 0;
    double sumsq = 0.0;

    if (in && n > 0) {
        for (i = 0; i < n; i++) {
            int32_t v = (int32_t)in[i];
            int32_t a = v < 0 ? -v : v;
            if (a > peak)
                peak = (int)a;
            sumsq += (double)v * (double)v;
        }
    }

    if (peak_out)
        *peak_out = peak;
    if (rms_x10_out) {
        if (in && n > 0)
            *rms_x10_out = (int)(sqrt(sumsq / (double)n) * 10.0 + 0.5);
        else
            *rms_x10_out = 0;
    }
}

void ps4_mic_proc_init(ps4_mic_proc_t *p)
{
    if (p)
        memset(p, 0, sizeof(*p));
}

int ps4_mic_proc_frame(ps4_mic_proc_t *p, int16_t *frame, int n)
{
    int i;
    double sumsq = 0.0;
    int rms;
    int target;

    if (!p || !frame || n <= 0)
        return 0;
    /* High-pass first (in place, Q8 state): y = 0.98*(y + x - x_prev) */
    for (i = 0; i < n; i++) {
        int32_t x = frame[i];
        int32_t y = (251 * (p->hp_prev_out + ((x - p->hp_prev_in) << 8))) >> 8;
        p->hp_prev_in = x;
        p->hp_prev_out = y;
        frame[i] = ps4_clip_i32(y >> 8);
        sumsq += (double)frame[i] * (double)frame[i];
    }
    rms = (int)sqrt(sumsq / (double)n);
    /* Gate: open above 85, close below 55 after 200 ms hangover
     * (frame = 20 ms at 960 samples; scale hangover by n). */
    if (rms > 85) {
        target = 256;
        p->hangover_frames = 10;
    } else if (rms < 55) {
        if (p->hangover_frames > 0) {
            p->hangover_frames--;
            target = 256;
        } else {
            target = 0;
        }
    } else {
        target = p->gate_gain_q8 > 0 ? 256 : 0;
    }
    for (i = 0; i < n; i++) {
        int32_t x;
        /* Fade: attack ~2 ms, release ~20 ms at 48 kHz. */
        if (p->gate_gain_q8 < target) {
            p->gate_gain_q8 += 3;
            if (p->gate_gain_q8 > target)
                p->gate_gain_q8 = target;
        } else if (p->gate_gain_q8 > target) {
            p->gate_gain_q8 -= 1;
            if (p->gate_gain_q8 < target)
                p->gate_gain_q8 = target;
        }
        x = ((int32_t)frame[i] * p->gate_gain_q8) >> 8;
        x = (x * 192) >> 8; /* 0.75 gain: headroom vs clipping */
        if (x > 12000)
            x = 12000 + ((x - 12000) >> 2);
        else if (x < -12000)
            x = -12000 + ((x + 12000) >> 2);
        frame[i] = ps4_clip_i32(x);
    }
    return rms;
}
