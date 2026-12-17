#include "ps4_audio.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* ~384 KiB: mai sullo stack. */
static ps4_mix_ring_t ring;

static void test_resample_constant(void)
{
    ps4_resampler_t r;
    int16_t in[256];
    int16_t out[768];
    int i;

    ps4_resampler_init(&r);
    assert(r.started == 0);

    for (i = 0; i < 256; i++)
        in[i] = 1000;
    ps4_resample_16k_to_48k(&r, in, out);
    for (i = 0; i < 768; i++)
        assert(out[i] == 1000);
    assert(r.started == 1);
    assert(r.last == 1000);

    /* secondo blocco, costante diversa: parte dal valore precedente */
    for (i = 0; i < 256; i++)
        in[i] = -2000;
    ps4_resample_16k_to_48k(&r, in, out);
    assert(out[0] == 1000);
    assert(out[1] == 0);
    assert(out[2] == -1000);
    for (i = 3; i < 768; i++)
        assert(out[i] == -2000);

    /* estremi senza overflow */
    ps4_resampler_init(&r);
    for (i = 0; i < 256; i++)
        in[i] = (i & 1) ? 32767 : -32768;
    ps4_resample_16k_to_48k(&r, in, out);
    assert(out[0] == -32768);
    assert(out[3] == -32768);
    assert(out[6] == 32767);
}

static void test_resample_ramp_continuity(void)
{
    ps4_resampler_t r;
    int16_t in[256];
    int16_t out1[768];
    int16_t out2[768];
    int i;

    /* rampa continua su due blocchi: passo ingresso 30, uscita 10 */
    ps4_resampler_init(&r);
    for (i = 0; i < 256; i++)
        in[i] = (int16_t)(i * 30);
    ps4_resample_16k_to_48k(&r, in, out1);
    for (i = 0; i < 256; i++)
        in[i] = (int16_t)((256 + i) * 30);
    ps4_resample_16k_to_48k(&r, in, out2);

    /* avvio: prev = in[0], primi tre campioni piatti */
    assert(out1[0] == 0 && out1[1] == 0 && out1[2] == 0);
    assert(out1[3] == 0 && out1[4] == 10 && out1[5] == 20);
    assert(out1[6] == 30);
    for (i = 4; i < 768; i++)
        assert(out1[i] - out1[i - 1] == 10);
    /* confine tra blocchi: stesso passo, nessun click/duplicato */
    assert(out1[767] == 7640);
    assert(out2[0] == 7650);
    assert(out2[0] - out1[767] == 10);
    for (i = 1; i < 768; i++)
        assert(out2[i] - out2[i - 1] == 10);

    /* rampa negativa con delta non divisibile per 3: monotona,
     * arrotondamento simmetrico (0 -> -2: 0, -1, -1, poi -2) */
    ps4_resampler_init(&r);
    in[0] = 0;
    for (i = 1; i < 256; i++)
        in[i] = -2;
    ps4_resample_16k_to_48k(&r, in, out1);
    assert(out1[0] == 0 && out1[1] == 0 && out1[2] == 0);
    assert(out1[3] == 0 && out1[4] == -1 && out1[5] == -1);
    assert(out1[6] == -2);
    for (i = 1; i < 768; i++)
        assert(out1[i] <= out1[i - 1]);
}

static void test_clip_and_mix(void)
{
    int32_t dst[6];
    int16_t src[6] = {1000, -1000, 101, -101, 32767, -32768};

    assert(ps4_clip_i32(0) == 0);
    assert(ps4_clip_i32(32767) == 32767);
    assert(ps4_clip_i32(32768) == 32767);
    assert(ps4_clip_i32(100000) == 32767);
    assert(ps4_clip_i32(-32768) == -32768);
    assert(ps4_clip_i32(-32769) == -32768);
    assert(ps4_clip_i32(INT32_MAX) == 32767);
    assert(ps4_clip_i32(INT32_MIN) == -32768);

    memset(dst, 0, sizeof(dst));
    ps4_mix_add_i32(dst, src, 3, 256); /* gain 1.0 */
    assert(dst[0] == 1000 && dst[1] == -1000);
    assert(dst[2] == 101 && dst[3] == -101);
    assert(dst[4] == 32767 && dst[5] == -32768);

    ps4_mix_add_i32(dst, src, 3, 128); /* gain 0.5, round simmetrico */
    assert(dst[0] == 1500 && dst[1] == -1500);
    assert(dst[2] == 152 && dst[3] == -152); /* 101/2 = 50.5 -> 51 */

    ps4_mix_add_i32(dst, src, 3, 0); /* gain 0: no-op */
    assert(dst[0] == 1500 && dst[2] == 152);

    /* accumulo oltre int16, clip solo in lettura */
    memset(dst, 0, sizeof(dst));
    ps4_mix_add_i32(dst, src, 3, 512); /* gain 2.0 */
    assert(dst[4] == 65534 && dst[5] == -65536);
    assert(ps4_clip_i32(dst[4]) == 32767);
    assert(ps4_clip_i32(dst[5]) == -32768);

    /* saturazione int32 */
    dst[0] = INT32_MAX - 10;
    dst[1] = INT32_MIN + 10;
    ps4_mix_add_i32(dst, src, 1, 256);
    assert(dst[0] == INT32_MAX);
    assert(dst[1] == INT32_MIN);
}

static void test_ring_overlap_and_read_clears(void)
{
    int16_t a[8] = {100, -100, 200, -200, 300, -300, 400, -400};
    int16_t b[8] = {50, 50, 50, 50, 50, 50, 50, 50};
    int16_t out[512];
    int nz;
    int i;

    ps4_mix_ring_init(&ring);
    assert(ring.started == 0 && ring.read_pos == 0);

    /* prima push: sincronizza read_pos sul timestamp assoluto */
    assert(ps4_mix_ring_push_at(&ring, 1000, a, 4) == 0);
    assert(ring.started == 1 && ring.read_pos == 1000 && ring.resyncs == 0);

    /* seconda sorgente sovrapposta: somma */
    assert(ps4_mix_ring_push_at(&ring, 1000, b, 4) == 0);

    nz = ps4_mix_ring_read_grain(&ring, out);
    assert(nz == 4);
    assert(out[0] == 150 && out[1] == -50);
    assert(out[2] == 250 && out[3] == -150);
    assert(out[4] == 350 && out[5] == -250);
    assert(out[6] == 450 && out[7] == -350);
    for (i = 8; i < 512; i++)
        assert(out[i] == 0);
    assert(ring.read_pos == 1256);
    assert(ring.underrun_grains == 0);

    /* regione letta azzerata: rileggere (grain successivo) = silenzio */
    nz = ps4_mix_ring_read_grain(&ring, out);
    assert(nz == 0);
    for (i = 0; i < 512; i++)
        assert(out[i] == 0);
    assert(ring.read_pos == 1512);
    assert(ring.underrun_grains == 1);
}

static void test_ring_wrap(void)
{
    static int16_t src[512]; /* 256 frame */
    int16_t out[512];
    int nz;
    int i;

    for (i = 0; i < 256; i++) {
        src[i * 2 + 0] = (int16_t)(i + 1);
        src[i * 2 + 1] = (int16_t)(-(i + 1));
    }

    ps4_mix_ring_init(&ring);
    /* push a cavallo del wrap: ultimi 128 frame + primi 128 */
    assert(ps4_mix_ring_push_at(&ring, PS4_MIX_RING_FRAMES - 128, src, 256) == 0);
    assert(ring.read_pos == (uint64_t)(PS4_MIX_RING_FRAMES - 128));

    nz = ps4_mix_ring_read_grain(&ring, out);
    assert(nz == 256);
    for (i = 0; i < 256; i++) {
        assert(out[i * 2 + 0] == i + 1);
        assert(out[i * 2 + 1] == -(i + 1));
    }
    assert(ring.read_pos == (uint64_t)(PS4_MIX_RING_FRAMES + 128));
    assert(ring.underrun_grains == 0);

    /* anche la parte wrappata e' stata azzerata */
    nz = ps4_mix_ring_read_grain(&ring, out);
    assert(nz == 0);
    assert(ring.underrun_grains == 1);
}

static void test_ring_late_and_partial(void)
{
    int16_t a[8] = {10, 10, 20, 20, 30, 30, 40, 40};
    int16_t out[512];
    int nz;

    ps4_mix_ring_init(&ring);
    assert(ps4_mix_ring_push_at(&ring, 0, a, 4) == 0);
    nz = ps4_mix_ring_read_grain(&ring, out);
    assert(nz == 4);
    assert(ring.read_pos == 256);

    /* interamente nel passato: late drop */
    assert(ps4_mix_ring_push_at(&ring, 0, a, 4) == -1);
    assert(ring.late_drops == 1);
    /* confine esatto pos+frames == read_pos: ancora late */
    assert(ps4_mix_ring_push_at(&ring, 252, a, 4) == -1);
    assert(ring.late_drops == 2);

    /* parzialmente in ritardo: primi 2 frame scartati, resto sommato */
    assert(ps4_mix_ring_push_at(&ring, 254, a, 4) == 0);
    assert(ring.late_drops == 2);
    nz = ps4_mix_ring_read_grain(&ring, out);
    assert(nz == 2);
    assert(out[0] == 30 && out[1] == 30);
    assert(out[2] == 40 && out[3] == 40);
    assert(out[4] == 0 && out[5] == 0);
}

static void test_ring_underrun_first(void)
{
    int16_t a[2] = {777, -777};
    int16_t out[512];

    ps4_mix_ring_init(&ring);
    /* read prima di qualsiasi push: silenzio da read_pos 0 */
    assert(ps4_mix_ring_read_grain(&ring, out) == 0);
    assert(ring.read_pos == 256);
    assert(ring.underrun_grains == 1);

    /* push sulla timeline gia' avviata dalla read */
    assert(ps4_mix_ring_push_at(&ring, 256, a, 1) == 0);
    assert(ring.resyncs == 0);
    assert(ps4_mix_ring_read_grain(&ring, out) == 1);
    assert(out[0] == 777 && out[1] == -777);
    assert(ring.underrun_grains == 1);
}

static void test_ring_resync_and_tail_trim(void)
{
    int16_t a[2] = {111, 111};
    int16_t b[2] = {222, 222};
    int16_t c[8] = {1, 1, 2, 2, 3, 3, 4, 4};
    int16_t out[512];

    ps4_mix_ring_init(&ring);
    assert(ps4_mix_ring_push_at(&ring, 0, a, 1) == 0);
    /* salto in avanti di un anello intero: resync, vecchio audio scartato */
    assert(ps4_mix_ring_push_at(&ring, PS4_MIX_RING_FRAMES, b, 1) == 0);
    assert(ring.resyncs == 1);
    assert(ring.read_pos == (uint64_t)PS4_MIX_RING_FRAMES);
    assert(ps4_mix_ring_read_grain(&ring, out) == 1);
    assert(out[0] == 222 && out[1] == 222);

    /* coda oltre la finestra: non deve aliasare sul primo frame */
    ps4_mix_ring_init(&ring);
    assert(ps4_mix_ring_push_at(&ring, 0, a, 1) == 0);
    assert(ps4_mix_ring_push_at(&ring, PS4_MIX_RING_FRAMES - 1, c, 4) == 0);
    assert(ring.resyncs == 0);
    assert(ps4_mix_ring_read_grain(&ring, out) == 1);
    assert(out[0] == 111 && out[1] == 111); /* non 111+2/3/4 */
}

static void test_ring_clip_on_read(void)
{
    int16_t a[2] = {30000, -30000};
    int16_t out[512];

    ps4_mix_ring_init(&ring);
    assert(ps4_mix_ring_push_at(&ring, 0, a, 1) == 0);
    assert(ps4_mix_ring_push_at(&ring, 0, a, 1) == 0); /* somma 60000 */
    assert(ps4_mix_ring_read_grain(&ring, out) == 1);
    assert(out[0] == 32767 && out[1] == -32768);
}

static void test_stats(void)
{
    int16_t v1[4] = {0, 3000, -4000, 0}; /* RMS = 2500 esatto */
    int16_t v2[4] = {1000, 1000, -1000, -1000};
    int16_t v3[1] = {-32768};
    int16_t v4[2] = {3, 4}; /* RMS = sqrt(12.5) = 3.5355 -> x10 = 35 */
    int peak = -1;
    int rms_x10 = -1;

    ps4_pcm_stats(v1, 4, &peak, &rms_x10);
    assert(peak == 4000);
    assert(rms_x10 == 25000);

    ps4_pcm_stats(v2, 4, &peak, &rms_x10);
    assert(peak == 1000);
    assert(rms_x10 == 10000);

    ps4_pcm_stats(v3, 1, &peak, &rms_x10);
    assert(peak == 32768);
    assert(rms_x10 == 327680);

    ps4_pcm_stats(v4, 2, &peak, &rms_x10);
    assert(peak == 4);
    assert(rms_x10 == 35);

    ps4_pcm_stats(v1, 0, &peak, &rms_x10);
    assert(peak == 0 && rms_x10 == 0);

    /* puntatori di uscita NULL tollerati */
    ps4_pcm_stats(v1, 4, NULL, &rms_x10);
    assert(rms_x10 == 25000);
    ps4_pcm_stats(v1, 4, &peak, NULL);
    assert(peak == 4000);
}

static void test_mic_proc(void)
{
    ps4_mic_proc_t p;
    static int16_t f[960];
    int i, rms, peak;
    /* silence/noise RMS ~30: gate stays closed, output ~0 */
    ps4_mic_proc_init(&p);
    for (i = 0; i < 960; i++) f[i] = (i & 1) ? 40 : -40;
    for (int k = 0; k < 5; k++) rms = ps4_mic_proc_frame(&p, f, 960);
    peak = 0; for (i = 0; i < 960; i++) if (f[i] > peak) peak = f[i];
    assert(peak < 10);
    /* loud speech RMS ~3000: gate opens, no clipping, gain < input */
    ps4_mic_proc_init(&p);
    for (int k = 0; k < 5; k++) {
        for (i = 0; i < 960; i++) f[i] = (i % 48 < 24) ? 20000 : -20000;
        rms = ps4_mic_proc_frame(&p, f, 960);
    }
    assert(rms > 1000);
    peak = 0; for (i = 0; i < 960; i++) { int a = f[i] < 0 ? -f[i] : f[i]; if (a > peak) peak = a; }
    assert(peak > 5000 && peak < 20000);
    /* DC offset removed by high-pass */
    ps4_mic_proc_init(&p);
    for (int k = 0; k < 20; k++) {
        for (i = 0; i < 960; i++) f[i] = 5000;
        rms = ps4_mic_proc_frame(&p, f, 960);
    }
    assert(rms < 85);
}

int main(void)
{
    test_resample_constant();
    test_resample_ramp_continuity();
    test_clip_and_mix();
    test_ring_overlap_and_read_clears();
    test_ring_wrap();
    test_ring_late_and_partial();
    test_ring_underrun_first();
    test_ring_resync_and_tail_trim();
    test_ring_clip_on_read();
    test_stats();
    test_mic_proc();
    printf("audio test OK\n");
    return 0;
}
