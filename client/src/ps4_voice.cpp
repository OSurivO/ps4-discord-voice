/* Native Discord voice session for the reduced PS4 client.
 *
 * Join flow (no Game Base/ShellUI bridge):
 *   gateway OP 4 -> VOICE_STATE_UPDATE (session_id) +
 *   VOICE_SERVER_UPDATE (endpoint/token) -> voice WS identify ->
 *   READY (SSRC/IP/port) -> UDP IP discovery -> OP 1 SELECT_PROTOCOL
 *   (opus only) -> OP 4 SESSION_DESCRIPTION -> DAVE (group=channel id)
 *   -> RTP Opus both ways.
 * RX: DAVE decrypt -> Opus decode (per-SSRC decoder) -> mix ring ->
 *     sceAudioOut 48 kHz stereo grain 256 (USB headset route).
 * TX: sceAudioIn 16 kHz grain 256 -> resample 48 kHz -> Opus encode
 *     20 ms mono -> DAVE encrypt -> RTP. Muted = nothing sent.
 * Every phase is logged ([voice]) and mirrored in /api/status; nothing
 * here is hardware-verified yet. Token/session secrets never logged. */
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <pthread.h>
#include <set>
#include <string>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>

#include <nlohmann/json.hpp>
#include <opus/opus.h>

extern "C" {
#include "ps4_audio.h"
#include "ps4_voice.h"
#include "stream_dave.h"
#include "stream_log.h"
#include "stream_rtp.h"
#include "stream_ws.h"
}

using json = nlohmann::json;

#ifndef PS4_HOST
extern "C" {
int32_t sceUserServiceInitialize(void *params);
int32_t sceUserServiceGetInitialUser(int32_t *user_id);
int32_t sceUserServiceGetForegroundUser(int32_t *user_id);
int32_t sceUserServiceGetLoginUserIdList(int32_t *list);
int32_t sceUserServiceGetRegisteredUserIdList(int32_t *list);
int32_t sceAudioOutInit(void);
int32_t sceAudioOutOpen(int32_t user_id, int32_t port_type, int32_t index,
                        uint32_t grain, uint32_t sample_rate, uint32_t format);
int32_t sceAudioOutOutput(int32_t handle, const void *samples);
int32_t sceAudioOutClose(int32_t handle);
int32_t sceAudioInInit(void);
int32_t sceAudioInOpen(int32_t user_id, uint32_t type, uint32_t index,
                       uint32_t grain, uint32_t sample_rate, uint32_t format);
int32_t sceAudioInInput(int32_t handle, void *samples);
int32_t sceAudioInGetSilentState(int32_t handle);
int32_t sceAudioInClose(int32_t handle);
int32_t sceSysmoduleLoadModuleInternal(uint32_t id);
int32_t sceAudioOutGetPortState(int32_t handle, void *state);
int32_t sceAudioOutSetVolume(int32_t handle, int32_t flag, int32_t *vol);
}
#endif

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

/* ---- shared state (g_mtx) ---- */
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static ps4_voice_status_t g_st;
static std::string g_self_uid;
static std::string g_endpoint, g_voice_token, g_session_id;
static std::string g_server_guild;
static std::set<std::string> g_participants; /* user ids in target channel */
static uint64_t g_gen = 0;                   /* bumped per join/leave */
static pthread_t g_thr;
static int g_thr_running = 0;
static std::atomic<int> g_stop{0};
static std::atomic<int> g_session_ready{0};
static std::atomic<int> g_mute{0};
static std::atomic<int> g_deaf{0};
static std::atomic<int> g_mic_type{1};
static std::atomic<uint64_t> g_gen_atomic{0};

/* Live session objects shared with the mic thread (g_media_mtx). */
static pthread_mutex_t g_media_mtx = PTHREAD_MUTEX_INITIALIZER;
static stream_ws_t *g_vws = NULL;
static stream_rtp_t *g_rtp = NULL;
static stream_dave_t *g_dave = NULL;
static uint32_t g_own_ssrc = 0;
static int g_speaking_sent = -1;

/* Mix ring: ~384 KiB, static on purpose. */
static ps4_mix_ring_t g_ring;
static pthread_mutex_t g_ring_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_ring_ready = 0;

static void set_phase_locked(const char *phase, const char *err = NULL) {
    snprintf(g_st.phase, sizeof(g_st.phase), "%s", phase);
    if (err) snprintf(g_st.last_error, sizeof(g_st.last_error), "%s", err);
    slog("[voice] phase=%s%s%s\n", phase, err ? " error=" : "",
         err ? err : "");
}
static void set_phase(const char *phase, const char *err = NULL) {
    pthread_mutex_lock(&g_mtx);
    set_phase_locked(phase, err);
    pthread_mutex_unlock(&g_mtx);
}

static bool valid_id(const char *s) {
    if (!s || !s[0] || strlen(s) > 20) return false;
    for (const char *p = s; *p; p++)
        if (!isdigit((unsigned char)*p)) return false;
    return true;
}

/* ---- JSON helpers (same null-safe style as stream_gw.cpp) ---- */
static const json *jfind(const json &j, const char *key) {
    if (!j.is_object()) return nullptr;
    auto it = j.find(key);
    return it == j.end() ? nullptr : &*it;
}
static std::string jstr(const json &j, const char *key) {
    const json *v = jfind(j, key);
    return (v && v->is_string()) ? v->get<std::string>() : std::string();
}
static int64_t jint(const json &j, const char *key, int64_t def = 0) {
    const json *v = jfind(j, key);
    if (!v || !v->is_number()) return def;
    return v->is_number_float() ? (int64_t)v->get<double>()
                                : v->get<int64_t>();
}
static uint32_t ju32(const json &j, const char *key) {
    int64_t v = jint(j, key, 0);
    return v < 0 ? 0 : (uint32_t)v;
}
static bool jsecret_key(const json &d, uint8_t out[32]) {
    const json *v = jfind(d, "secret_key");
    if (!v || !v->is_array() || v->size() != 32) return false;
    for (int i = 0; i < 32; i++) {
        if (!(*v)[i].is_number()) return false;
        int64_t n = (*v)[i].get<int64_t>();
        if (n < 0 || n > 255) return false;
        out[i] = (uint8_t)n;
    }
    return true;
}
static void ws_send_json(stream_ws_t *ws, const json &j) {
    if (!ws) return;
    std::string s = j.dump();
    stream_ws_send_text(ws, s.c_str(), s.size());
}
static void ws_send_dave_bin(stream_ws_t *ws, uint8_t op,
                             const uint8_t *payload, size_t len) {
    if (!ws) return;
    std::vector<uint8_t> buf(1 + len);
    buf[0] = op;
    if (len && payload) memcpy(buf.data() + 1, payload, len);
    stream_ws_send_binary(ws, buf.data(), buf.size());
}

/* ---- audio out thread: mix ring -> sceAudioOut grain 256 ---- */
static int32_t get_user_id(void) {
#ifdef PS4_HOST
    return 0x10000000;
#else
    static int32_t uid = -1;
    static pthread_mutex_t uid_mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&uid_mtx);
    if (uid >= 0) { int32_t r = uid; pthread_mutex_unlock(&uid_mtx); return r; }
    int32_t rc = sceUserServiceInitialize(NULL);
    slog("[voice] sceUserServiceInitialize rc=0x%08x\n", (uint32_t)rc);
    uid = -1;
    { int32_t list[4] = {-1,-1,-1,-1};
      rc = sceUserServiceGetLoginUserIdList(list);
      slog("[voice] GetLoginUserIdList rc=0x%08x ids=0x%08x,0x%08x,0x%08x,0x%08x\n", (uint32_t)rc, (uint32_t)list[0], (uint32_t)list[1], (uint32_t)list[2], (uint32_t)list[3]);
      for (int i=0;i<4;i++) if (list[i] > 0) { uid = list[i]; break; } }
    if (uid < 0) {
        int32_t list[16]; for (int i=0;i<16;i++) list[i]=-1;
        rc = sceUserServiceGetRegisteredUserIdList(list);
        slog("[voice] GetRegisteredUserIdList rc=0x%08x first=0x%08x,0x%08x,0x%08x,0x%08x\n", (uint32_t)rc, (uint32_t)list[0], (uint32_t)list[1], (uint32_t)list[2], (uint32_t)list[3]);
        for (int i=0;i<16;i++) if (list[i] > 0) { uid = list[i]; break; }
    }
    if (uid < 0) {
        rc = sceUserServiceGetInitialUser(&uid);
        slog("[voice] GetInitialUser rc=0x%08x user=0x%08x\n", (uint32_t)rc, (uint32_t)uid);
    }
    if (uid < 0) { uid = 0x10000000; slog("[voice] user id fallback 0x10000000\n"); }
    int32_t r = uid;
    pthread_mutex_unlock(&uid_mtx);
    return r;
#endif
}

static int32_t g_out_handle = -1;
static int g_out_grain = 256;
static int32_t g_in_handle = -1;
static int g_in_type = 1;

extern "C" void ps4_voice_audio_init(void) {
#ifdef PS4_HOST
    slog("[voice] audio init skipped (host)\n");
#else
    slog("[voice] audio init start (main thread)\n");
    int32_t uid = get_user_id();
    slog("[voice] audio init user=0x%08x\n", (uint32_t)uid);
    int32_t rc = sceSysmoduleLoadModuleInternal(0x80000001);
    slog("[voice] load libSceAudioOut rc=0x%08x\n", (uint32_t)rc);
    rc = sceSysmoduleLoadModuleInternal(0x80000002);
    slog("[voice] load libSceAudioIn rc=0x%08x\n", (uint32_t)rc);
    rc = sceAudioOutInit();
    slog("[voice] sceAudioOutInit rc=0x%08x\n", (uint32_t)rc);
    rc = sceAudioInInit();
    slog("[voice] sceAudioInInit rc=0x%08x\n", (uint32_t)rc);
    /* Probe open combinations once at startup; first success wins and
     * is reused by voice threads via globals. */
    {
        int32_t users[4] = {uid, 0x10000000, 0xff, 0};
        for (int ui = 0; ui < 4 && g_out_handle < 0; ui++)
            for (int port = 0; port < 4 && g_out_handle < 0; port++)
                for (int gi = 0; gi < 2 && g_out_handle < 0; gi++) {
                    uint32_t grain = gi ? 1024 : 256;
                    int32_t h = sceAudioOutOpen(users[ui], port, 0, grain, 48000, 1);
                    slog("[voice] probe AudioOutOpen user=0x%08x port=%d grain=%u -> 0x%08x\n",
                         (uint32_t)users[ui], port, grain, (uint32_t)h);
                    if (h >= 0) { g_out_handle = h; g_out_grain = (int)grain; }
                }
        for (int ui = 0; ui < 4 && g_in_handle < 0; ui++)
            for (int type = 0; type < 6 && g_in_handle < 0; type++)
                for (int idx = 0; idx < 4 && g_in_handle < 0; idx++)
                    for (int fi = 0; fi < 2 && g_in_handle < 0; fi++) {
                        uint32_t freq = fi ? 48000 : 16000;
                        int32_t h = sceAudioInOpen(users[ui], (uint32_t)type, (uint32_t)idx, 256, freq, 0);
                        slog("[voice] probe AudioInOpen user=0x%08x type=%d idx=%d freq=%u -> 0x%08x\n",
                             (uint32_t)users[ui], type, idx, freq, (uint32_t)h);
                        if (h >= 0) { g_in_handle = h; g_in_type = type; }
                    }
        if (g_out_handle >= 0) {
            unsigned char state[64]; memset(state, 0, sizeof(state));
            int32_t prc = sceAudioOutGetPortState(g_out_handle, state);
            slog("[voice] AudioOutGetPortState rc=0x%08x output=%u channel=%u volume=%d flag=0x%llx\n",
                 (uint32_t)prc, (unsigned)*(uint16_t*)state, (unsigned)state[2],
                 (int)*(int16_t*)(state+4), (unsigned long long)*(uint64_t*)(state+8));
            int32_t vol[8] = {32767,32767,32767,32767,32767,32767,32767,32767};
            int32_t vrc = sceAudioOutSetVolume(g_out_handle, 3, vol);
            slog("[voice] AudioOutSetVolume max rc=0x%08x\n", (uint32_t)vrc);
        }
    }
    if (g_out_handle >= 0) {
        static int16_t tone[256 * 2];
        for (int g = 0; g < 375; g++) {
            for (int i = 0; i < 256; i++) {
                double ph = 2 * 3.141592653589793 * 660.0 * (g * 256 + i) / 48000.0;
                int16_t s = (int16_t)(6000 * __builtin_sin(ph));
                tone[i*2] = s; tone[i*2+1] = s;
            }
            sceAudioOutOutput(g_out_handle, tone);
        }
        slog("[voice] test tone 660Hz 2s played\n");
    }
    slog("[voice] audio init done out_handle=%d grain=%d in_handle=%d type=%d\n",
         g_out_handle, g_out_grain, g_in_handle, g_in_type);
#endif
}

static int create_big_thread(pthread_t *th, void *(*fn)(void *), void *arg) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
    int rc = pthread_create(th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    if (rc != 0) rc = pthread_create(th, NULL, fn, arg);
    return rc;
}


/* Plugin audio bridge: GoldHEN plugin in game process owns AudioOut/In.
 * Daemon sends stereo 48k grains UDP 8098, receives mic mono 16k UDP 8097.
 * Disable with file /data/discord-ps4/no_plugin (fallback direct audio). */
static int plugin_mode(void){
#ifdef PS4_HOST
    return 0;
#else
    return access("/data/discord-ps4/no_plugin",0)!=0;
#endif
}
static int udp_sock(void){int s=socket(AF_INET,SOCK_DGRAM,0);return s;}
static struct sockaddr_in loop_addr(int port){struct sockaddr_in a={};a.sin_family=AF_INET;a.sin_port=htons(port);a.sin_addr.s_addr=htonl(0x7f000001);return a;}
static void *audio_out_thread(void *arg) {
    uint64_t gen = (uint64_t)(uintptr_t)arg;
#ifdef PS4_HOST
    (void)gen;
    return NULL;
#else
    slog("[voice] audio-out thread start gen=%llu\n", (unsigned long long)gen);
    int32_t rc = 0;
    int32_t handle = g_out_handle;
    slog("[voice] sceAudioOutOpen handle=%d (0x%08x)\n", handle,
         (uint32_t)handle);
    pthread_mutex_lock(&g_mtx);
    g_st.audio_out_ok = handle >= 0;
    if (handle < 0)
        snprintf(g_st.last_error, sizeof(g_st.last_error),
                 "AudioOut non aperto (0x%08x): cuffie USB?",
                 (uint32_t)handle);
    pthread_mutex_unlock(&g_mtx);
    int pm = plugin_mode();
    int udp = pm ? udp_sock() : -1;
    struct sockaddr_in pdest = loop_addr(8098);
    slog("[voice] audio-out plugin_mode=%d udp=%d\n", pm, udp);
    if (handle < 0 && !pm) return NULL;
    static int16_t grain[1024 * 2];
    uint64_t grains = 0, errors = 0;
    struct timespec pace_ts;
    clock_gettime(CLOCK_MONOTONIC, &pace_ts);
    uint64_t pace_next_us = (uint64_t)pace_ts.tv_sec * 1000000ULL +
                            (uint64_t)(pace_ts.tv_nsec / 1000);
    while (!g_stop.load() && gen == g_gen_atomic.load()) {
        pthread_mutex_lock(&g_ring_mtx);
        int nonzero = 0;
        for (int gi = 0; gi < g_out_grain / 256; gi++)
            nonzero |= ps4_mix_ring_read_grain(&g_ring, grain + gi * 512);
        uint64_t under = g_ring.underrun_grains;
        pthread_mutex_unlock(&g_ring_mtx);
        if (g_deaf.load()) memset(grain, 0, (size_t)g_out_grain * 4);
        int32_t out;
        if (pm) { out = (int32_t)sendto(udp, grain, 256*4, 0, (struct sockaddr*)&pdest, sizeof(pdest)); if(out>0) out=0; }
        else out = sceAudioOutOutput(handle, grain);
        grains++;
        /* Pacing fallback: if Output does not block for the grain
         * duration (256/48000 = 5.33 ms), sleep the remainder so we
         * do not spin through the mix ring. */
        pace_next_us += 5333 * (g_out_grain / 256);
        clock_gettime(CLOCK_MONOTONIC, &pace_ts);
        uint64_t now_us = (uint64_t)pace_ts.tv_sec * 1000000ULL +
                          (uint64_t)(pace_ts.tv_nsec / 1000);
        if (pace_next_us > now_us + 500)
            usleep((useconds_t)(pace_next_us - now_us));
        else if (now_us > pace_next_us + 100000)
            pace_next_us = now_us; /* fell behind: resync, no burst */
        if (out < 0) {
            errors++;
            slog("[voice] sceAudioOutOutput rc=0x%08x grains=%llu\n",
                 (uint32_t)out, (unsigned long long)grains);
            if (errors > 5) break;
            usleep(20000);
        }
        if ((grains % 938) == 0) { /* ~5 s */
            pthread_mutex_lock(&g_mtx);
            g_st.out_grains = grains;
            g_st.out_underrun_grains = under;
            pthread_mutex_unlock(&g_mtx);
            slog("[voice] audio-out grains=%llu underrun=%llu last_nonzero=%d gen=%llu\n",
                 (unsigned long long)grains, (unsigned long long)under,
                 nonzero, (unsigned long long)gen);
        }
    }
    rc = 0; /* keep probed handle for next join */
    slog("[voice] sceAudioOutClose rc=0x%08x grains=%llu errors=%llu\n",
         (uint32_t)rc, (unsigned long long)grains,
         (unsigned long long)errors);
    pthread_mutex_lock(&g_mtx);
    g_st.out_grains = grains;
    g_st.audio_out_ok = 0;
    pthread_mutex_unlock(&g_mtx);
    return NULL;
#endif
}

/* ---- mic thread: sceAudioIn 16k -> 48k -> Opus -> DAVE -> RTP ---- */
static void send_speaking(int speaking) {
    pthread_mutex_lock(&g_media_mtx);
    stream_ws_t *ws = g_vws;
    uint32_t ssrc = g_own_ssrc;
    int changed = g_speaking_sent != speaking;
    if (changed) g_speaking_sent = speaking;
    pthread_mutex_unlock(&g_media_mtx);
    if (!ws || !changed) return;
    ws_send_json(ws, {{"op", 5},
                      {"d", {{"speaking", speaking ? 1 : 0},
                             {"delay", 0},
                             {"ssrc", ssrc}}}});
    slog("[voice] OP 5 speaking=%d ssrc=%u\n", speaking, ssrc);
    pthread_mutex_lock(&g_mtx);
    g_st.speaking = speaking;
    pthread_mutex_unlock(&g_mtx);
}

static void *mic_thread(void *arg) {
    uint64_t gen = (uint64_t)(uintptr_t)arg;
#ifdef PS4_HOST
    return NULL;
#else
    int type = g_mic_type.load();
    slog("[voice] mic thread start gen=%llu type=%d\n", (unsigned long long)gen, type);
    int32_t rc = 0;
    int32_t handle = g_in_handle; type = g_in_type;
    slog("[voice] sceAudioInOpen type=%d handle=%d (0x%08x)\n", type, handle,
         (uint32_t)handle);
    pthread_mutex_lock(&g_mtx);
    g_st.audio_in_ok = handle >= 0;
    g_st.mic_type = type;
    if (handle < 0)
        snprintf(g_st.last_error, sizeof(g_st.last_error),
                 "Microfono non aperto type=%d (0x%08x): prova type 0",
                 type, (uint32_t)handle);
    pthread_mutex_unlock(&g_mtx);
    int pm = plugin_mode();
    int udp = -1;
    if (pm) { udp = udp_sock(); struct sockaddr_in b = loop_addr(8097); int brc = bind(udp,(struct sockaddr*)&b,sizeof(b)); struct timeval tv{1,0}; setsockopt(udp,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv)); slog("[voice] mic plugin_mode=1 udp=%d bind=%d\n", udp, brc); }
    if (handle < 0 && !pm) return NULL;
    int32_t silent = handle >= 0 ? sceAudioInGetSilentState(handle) : -1;
    slog("[voice] sceAudioInGetSilentState=%d (1 puo indicare nessun dispositivo)\n",
         silent);
    pthread_mutex_lock(&g_mtx);
    g_st.mic_silent_state = silent;
    pthread_mutex_unlock(&g_mtx);

    int err = 0;
    OpusEncoder *enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP,
                                           &err);
    if (!enc) {
        slog("[voice] opus_encoder_create failed err=%d\n", err);
        return NULL;
    }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));

    ps4_resampler_t resampler;
    ps4_resampler_init(&resampler);
    ps4_mic_proc_t mic_proc;
    ps4_mic_proc_init(&mic_proc);
    uint64_t stale_dropped = 0;
    int16_t in16[256];
    int16_t pcm48[768];
    int16_t frame[960]; /* 20 ms @48k mono */
    int frame_fill = 0;
    uint32_t rtp_ts = (uint32_t)(now_ms() * 48ULL);
    uint64_t blocks = 0, errors = 0, last_log = now_ms();
    int peak_window = 0;
    long long sumsq_window = 0;
    long long samples_window = 0;
    uint64_t silent_since = 0;
    struct timespec pace_ts;
    clock_gettime(CLOCK_MONOTONIC, &pace_ts);
    uint64_t pace_next_us = (uint64_t)pace_ts.tv_sec * 1000000ULL +
                            (uint64_t)(pace_ts.tv_nsec / 1000);

    while (!g_stop.load() && gen == g_gen_atomic.load()) {
        int32_t in;
        if (pm) { ssize_t n = recvfrom(udp, in16, sizeof(in16), 0, NULL, NULL); in = (n==(ssize_t)sizeof(in16)) ? 0 : -1; if(in<0){ memset(in16,0,sizeof(in16)); in=0; }
            /* Drop stale queued mic blocks: keep only the latest. */
            int16_t newer[256]; ssize_t nn;
            while ((nn = recvfrom(udp, newer, sizeof(newer), MSG_DONTWAIT, NULL, NULL)) == (ssize_t)sizeof(newer)) {
                memcpy(in16, newer, sizeof(in16)); stale_dropped++;
            } }
        else in = sceAudioInInput(handle, in16);
        if (in < 0) {
            errors++;
            slog("[voice] sceAudioInInput rc=0x%08x blocks=%llu\n",
                 (uint32_t)in, (unsigned long long)blocks);
            if (errors > 5) break;
            usleep(20000);
            continue;
        }
        blocks++;
        /* Pacing fallback: 256 samples @16 kHz = 16 ms per block. */
        pace_next_us += 16000;
        clock_gettime(CLOCK_MONOTONIC, &pace_ts);
        uint64_t now_us = (uint64_t)pace_ts.tv_sec * 1000000ULL +
                          (uint64_t)(pace_ts.tv_nsec / 1000);
        if (pace_next_us > now_us + 1000)
            usleep((useconds_t)(pace_next_us - now_us));
        else if (now_us > pace_next_us + 200000)
            pace_next_us = now_us;
        int peak = 0, rms_x10 = 0;
        ps4_pcm_stats(in16, 256, &peak, &rms_x10);
        if (peak > peak_window) peak_window = peak;
        for (int i = 0; i < 256; i++)
            sumsq_window += (long long)in16[i] * in16[i];
        samples_window += 256;

        ps4_resample_16k_to_48k(&resampler, in16, pcm48);
        int off = 0;
        while (off < 768) {
            int take = 960 - frame_fill;
            if (take > 768 - off) take = 768 - off;
            memcpy(frame + frame_fill, pcm48 + off,
                   (size_t)take * sizeof(int16_t));
            frame_fill += take;
            off += take;
            if (frame_fill < 960) break;
            frame_fill = 0;
            rtp_ts += 960;
            if (g_mute.load() || !g_session_ready.load()) {
                if (g_speaking_sent == 1) send_speaking(0);
                continue; /* muted/not ready: frame dropped, never sent */
            }
            ps4_mic_proc_frame(&mic_proc, frame, 960);
            /* Voice activity: peak of this 20 ms frame (post-gate). */
            int fpeak = 0, frms = 0;
            ps4_pcm_stats(frame, 960, &fpeak, &frms);
            uint64_t t = now_ms();
            if (fpeak > 300) {
                silent_since = 0;
                if (g_speaking_sent != 1) send_speaking(1);
            } else if (g_speaking_sent == 1) {
                if (!silent_since) silent_since = t;
                else if (t - silent_since > 400) send_speaking(0);
            }
            uint8_t opus_buf[1500];
            int n = opus_encode(enc, frame, 960, opus_buf,
                                (opus_int32)sizeof(opus_buf));
            if (n < 0) {
                pthread_mutex_lock(&g_mtx);
                g_st.tx_encode_err++;
                pthread_mutex_unlock(&g_mtx);
                if (g_st.tx_encode_err <= 5)
                    slog("[voice] opus_encode err=%d\n", n);
                continue;
            }
            if (n == 0) continue; /* DTX silence */
            pthread_mutex_lock(&g_media_mtx);
            stream_rtp_t *rtp = g_rtp;
            stream_dave_t *dave = g_dave;
            uint32_t ssrc = g_own_ssrc;
            pthread_mutex_unlock(&g_media_mtx);
            if (!rtp || !dave) continue;
            uint8_t enc_buf[1600];
            size_t enc_len = 0;
            int drc = stream_dave_encrypt(dave, 0, ssrc, opus_buf,
                                          (size_t)n, enc_buf,
                                          sizeof(enc_buf), &enc_len);
            if (drc != 0 || enc_len == 0) {
                pthread_mutex_lock(&g_mtx);
                g_st.tx_dave_err++;
                uint64_t c = g_st.tx_dave_err;
                pthread_mutex_unlock(&g_mtx);
                if (c <= 5 || (c % 500) == 0)
                    slog("[voice] mic DAVE encrypt rc=%d (err=%llu)\n", drc,
                         (unsigned long long)c);
                continue;
            }
            int src_rc = stream_rtp_send_opus(rtp, enc_buf, enc_len, rtp_ts);
            pthread_mutex_lock(&g_mtx);
            g_st.tx_opus_frames++;
            if (src_rc >= 0) g_st.tx_rtp_pkts++;
            pthread_mutex_unlock(&g_mtx);
        }
        uint64_t t = now_ms();
        if (t - last_log >= 5000) {
            last_log = t;
            double rms = samples_window
                             ? __builtin_sqrt((double)sumsq_window /
                                              (double)samples_window)
                             : 0.0;
            pthread_mutex_lock(&g_mtx);
            g_st.mic_blocks = blocks;
            g_st.mic_peak = peak_window;
            g_st.mic_rms_x10 = (int)(rms * 10.0);
            uint64_t tx = g_st.tx_rtp_pkts;
            pthread_mutex_unlock(&g_mtx);
            slog("[voice] mic type=%d blocks=%llu peak=%d rms=%.1f mute=%d tx_rtp=%llu errors=%llu stale_dropped=%llu\n",
                 type, (unsigned long long)blocks, peak_window, rms,
                 g_mute.load(), (unsigned long long)tx,
                 (unsigned long long)errors, (unsigned long long)stale_dropped);
            peak_window = 0;
            sumsq_window = 0;
            samples_window = 0;
        }
    }
    if (g_speaking_sent == 1) send_speaking(0);
    opus_encoder_destroy(enc);
    rc = 0; /* keep probed handle */
    slog("[voice] sceAudioInClose rc=0x%08x blocks=%llu errors=%llu\n",
         (uint32_t)rc, (unsigned long long)blocks,
         (unsigned long long)errors);
    pthread_mutex_lock(&g_mtx);
    g_st.mic_blocks = blocks;
    g_st.audio_in_ok = 0;
    pthread_mutex_unlock(&g_mtx);
    return NULL;
#endif
}

/* ---- RX decode state (session thread only) ---- */
struct rx_stream {
    OpusDecoder *dec = NULL;
    std::string user_id;
    uint64_t next_pos = 0;
    int have_pos = 0;
    uint32_t last_ts = 0;
    int have_ts = 0;
};

static void try_start_locked(void);
static void *voice_session_thread(void *arg) {
    uint64_t gen = (uint64_t)(uintptr_t)arg;
    std::string guild, channel, endpoint, token, session_id, self_uid;
    pthread_mutex_lock(&g_mtx);
    guild = g_st.guild_id;
    channel = g_st.channel_id;
    endpoint = g_endpoint;
    token = g_voice_token;
    session_id = g_session_id;
    self_uid = g_self_uid;
    pthread_mutex_unlock(&g_mtx);
    log_redact_secret(token.c_str());
    log_redact_secret(session_id.c_str());

    set_phase("ws_connecting");
    std::string host = endpoint;
    uint16_t port = 443;
    std::string path = "/";
    auto slash = host.find('/');
    std::string authority = host.substr(0, slash);
    if (slash != std::string::npos) path = host.substr(slash);
    auto colon = authority.rfind(':');
    if (colon != std::string::npos) {
        port = (uint16_t)atoi(authority.c_str() + colon + 1);
        host = authority.substr(0, colon);
    } else {
        host = authority;
    }
    if (path.empty() || path.back() != '/') path += '/';
    path += "?v=8";
    slog("[voice] connecting wss://%s:%u%s guild=%s chan=%s gen=%llu\n",
         host.c_str(), (unsigned)port, path.c_str(), guild.c_str(),
         channel.c_str(), (unsigned long long)gen);

    stream_ws_t *vws = stream_ws_connect(host.c_str(), port, path.c_str());
    if (!vws) {
        set_phase("error", "Connessione voice WS fallita: riprova.");
        goto out_no_ws;
    }
    {
        stream_dave_t *dave = stream_dave_create();
        stream_rtp_t *rtp = NULL;
        uint64_t dave_group_id = strtoull(channel.c_str(), NULL, 10);
        uint32_t own_ssrc = 0;
        uint64_t hb_interval = 15000, last_hb = now_ms();
        int64_t seq_ack = -1;
        int session_ready = 0;
        uint64_t last_log = now_ms();
        std::map<uint32_t, rx_stream> rx;      /* ssrc -> decoder */
        std::map<std::string, uint32_t> ssrc_by_user;
        std::vector<uint8_t> plain(4096);
        int16_t pcm[960 * 2];
        pthread_t out_thr, mic_thr;
        int out_started = 0, mic_started = 0;
        std::string fatal;

        pthread_mutex_lock(&g_media_mtx);
        g_vws = vws;
        g_dave = dave;
        g_speaking_sent = -1;
        pthread_mutex_unlock(&g_media_mtx);
        if (dave) {
            pthread_mutex_lock(&g_mtx);
            for (auto &u : g_participants)
                if (u != self_uid) stream_dave_add_user(dave, u.c_str());
            pthread_mutex_unlock(&g_mtx);
        }

        json ident = {{"op", 0},
                      {"d", {{"server_id", guild},
                             {"user_id", self_uid},
                             {"session_id", session_id},
                             {"token", token},
                             {"video", false},
                             {"streams", json::array()},
                             {"max_dave_protocol_version", 1}}}};
        ws_send_json(vws, ident);
        set_phase("identify_sent");
        slog("[voice] identify sent (server_id=guild, video=false, dave_max=1)\n");

        while (!g_stop.load() && fatal.empty()) {
            uint64_t t = now_ms();
            if (hb_interval > 0 && t - last_hb >= hb_interval) {
                ws_send_json(vws, {{"op", 3},
                                   {"d", {{"t", (uint64_t)time(NULL) * 1000ULL},
                                          {"seq_ack", seq_ack}}}});
                last_hb = t;
            }
            /* Drain RTP. */
            if (rtp && session_ready) {
                for (int i = 0; i < 128; i++) {
                    stream_rtp_packet_t pkt;
                    int rr = stream_rtp_recv(rtp, 0, &pkt);
                    if (rr == 0) break;
                    pthread_mutex_lock(&g_mtx);
                    if (rr < 0) {
                        g_st.rx_dropped++;
                        uint64_t c = g_st.rx_dropped;
                        pthread_mutex_unlock(&g_mtx);
                        if (c <= 5 || (c % 500) == 0)
                            slog("[voice] RTP recv err=%d dropped=%llu\n", rr,
                                 (unsigned long long)c);
                        continue;
                    }
                    g_st.rx_rtp_pkts++;
                    int first = g_st.rx_rtp_pkts == 1;
                    pthread_mutex_unlock(&g_mtx);
                    if (first) {
                        set_phase("live");
                        slog("[voice] first RTP packet pt=%u ssrc=%u len=%zu\n",
                             (unsigned)pkt.payload_type, pkt.ssrc,
                             pkt.payload_len);
                    }
                    if (pkt.is_rtcp) continue;
                    if (pkt.payload_type != 120) {
                        pthread_mutex_lock(&g_mtx);
                        g_st.rx_dropped++;
                        pthread_mutex_unlock(&g_mtx);
                        continue;
                    }
                    if (pkt.ssrc == own_ssrc) continue; /* own echo guard */
                    rx_stream &rs = rx[pkt.ssrc];
                    if (rs.user_id.empty()) {
                        for (auto &kv : ssrc_by_user)
                            if (kv.second == pkt.ssrc) rs.user_id = kv.first;
                        if (rs.user_id.empty())
                            slog("[voice] RTP opus from unannounced ssrc=%u (waiting OP5)\n",
                                 pkt.ssrc);
                    }
                    size_t out_len = 0;
                    int drc = rs.user_id.empty()
                                  ? -100
                                  : stream_dave_decrypt(
                                        dave, 0, rs.user_id.c_str(),
                                        pkt.payload, pkt.payload_len,
                                        plain.data(), plain.size(),
                                        &out_len);
                    if (drc != 0 || out_len == 0) {
                        pthread_mutex_lock(&g_mtx);
                        g_st.rx_dave_err++;
                        uint64_t c = g_st.rx_dave_err;
                        pthread_mutex_unlock(&g_mtx);
                        if (c <= 5 || (c % 500) == 0)
                            slog("[voice] RX DAVE decrypt rc=%d ssrc=%u user_known=%d err=%llu\n",
                                 drc, pkt.ssrc, !rs.user_id.empty(),
                                 (unsigned long long)c);
                        continue;
                    }
                    if (!rs.dec) {
                        int e = 0;
                        rs.dec = opus_decoder_create(48000, 2, &e);
                        if (!rs.dec) {
                            slog("[voice] opus_decoder_create err=%d\n", e);
                            continue;
                        }
                    }
                    int frames = opus_decode(rs.dec, plain.data(),
                                             (opus_int32)out_len, pcm, 960,
                                             0);
                    if (frames < 0) {
                        pthread_mutex_lock(&g_mtx);
                        g_st.rx_decode_err++;
                        uint64_t c = g_st.rx_decode_err;
                        pthread_mutex_unlock(&g_mtx);
                        if (c <= 5)
                            slog("[voice] opus_decode err=%d\n", frames);
                        continue;
                    }
                    pthread_mutex_lock(&g_mtx);
                    g_st.rx_opus_frames++;
                    pthread_mutex_unlock(&g_mtx);
                    if (g_deaf.load()) continue;
                    /* Timeline: per-SSRC next_pos, resync to
                     * read_pos+60ms when drifted/late. */
                    pthread_mutex_lock(&g_ring_mtx);
                    if (!g_ring_ready) {
                        ps4_mix_ring_init(&g_ring);
                        g_ring_ready = 1;
                    }
                    uint64_t target = g_ring.read_pos + 1920; /* 40 ms prebuffer */
                    if (!rs.have_pos || rs.next_pos + 960 < g_ring.read_pos ||
                        rs.next_pos > g_ring.read_pos + 9600) {
                        if (rs.have_pos) g_ring.resyncs++;
                        rs.next_pos = target;
                        rs.have_pos = 1;
                    }
                    ps4_mix_ring_push_at(&g_ring, rs.next_pos, pcm, frames);
                    rs.next_pos += (uint64_t)frames;
                    pthread_mutex_unlock(&g_ring_mtx);
                }
            }
            if (t - last_log >= 5000) {
                last_log = t;
                pthread_mutex_lock(&g_mtx);
                slog("[voice] stats phase=%s rx_rtp=%llu rx_opus=%llu dave_err=%llu dec_err=%llu drop=%llu tx_rtp=%llu mic_peak=%d participants=%d dave_v=%u\n",
                     g_st.phase,
                     (unsigned long long)g_st.rx_rtp_pkts,
                     (unsigned long long)g_st.rx_opus_frames,
                     (unsigned long long)g_st.rx_dave_err,
                     (unsigned long long)g_st.rx_decode_err,
                     (unsigned long long)g_st.rx_dropped,
                     (unsigned long long)g_st.tx_rtp_pkts, g_st.mic_peak,
                     g_st.participants, g_st.dave_version);
                pthread_mutex_unlock(&g_mtx);
            }

            uint8_t op_ws = 0, *buf = NULL;
            size_t len = 0;
            uint16_t close_code = 0;
            int rr = stream_ws_recv(vws, 10, &op_ws, &buf, &len,
                                    &close_code);
            if (rr < 0) {
                slog("[voice] voice WS closed code=%u\n",
                     (unsigned)close_code);
                if (!g_stop.load())
                    fatal = "Connessione vocale chiusa (codice " +
                            std::to_string(close_code) + "): rientra.";
                break;
            }
            if (rr == 0) continue;
            try {
                if (op_ws == WS_OP_BINARY && len >= 3) {
                    uint16_t seq = (uint16_t)(((uint16_t)buf[0] << 8) | buf[1]);
                    uint8_t vop = buf[2];
                    const uint8_t *payload = buf + 3;
                    size_t plen = len - 3;
                    seq_ack = seq;
                    if (vop == 25) {
                        stream_dave_on_external_sender(dave, payload, plen);
                        slog("[voice] DAVE external sender (OP25)\n");
                    } else if (vop == 27) {
                        uint8_t *cw = NULL;
                        size_t cw_len = 0;
                        stream_dave_on_proposals(dave, payload, plen, &cw,
                                                 &cw_len);
                        if (cw && cw_len) {
                            ws_send_dave_bin(vws, 28, cw, cw_len);
                            free(cw);
                        }
                        slog("[voice] DAVE proposals (OP27) cw=%zu\n", cw_len);
                    } else if (vop == 29 || vop == 30) {
                        uint16_t tid = 0;
                        int send_ready = 0, invalid = 0;
                        if (vop == 29)
                            stream_dave_on_commit(dave, payload, plen, &tid,
                                                  &send_ready, &invalid);
                        else
                            stream_dave_on_welcome(dave, payload, plen, &tid,
                                                   &send_ready, &invalid);
                        slog("[voice] DAVE %s tid=%u ready=%d invalid=%d negotiated_v=%u\n",
                             vop == 29 ? "commit" : "welcome", tid,
                             send_ready, invalid,
                             (unsigned)stream_dave_negotiated_version(dave));
                        if (invalid) {
                            ws_send_json(vws, {{"op", 31},
                                               {"d", {{"transition_id", tid}}}});
                            uint8_t *kp = NULL;
                            size_t kp_len = 0;
                            stream_dave_init(
                                dave, stream_dave_negotiated_version(dave),
                                dave_group_id, self_uid.c_str(), 0, own_ssrc,
                                &kp, &kp_len);
                            pthread_mutex_lock(&g_mtx);
                            for (auto &u : g_participants)
                                if (u != self_uid)
                                    stream_dave_add_user(dave, u.c_str());
                            pthread_mutex_unlock(&g_mtx);
                            if (kp && kp_len) {
                                ws_send_dave_bin(vws, 26, kp, kp_len);
                                free(kp);
                            }
                        } else if (send_ready) {
                            ws_send_json(vws, {{"op", 23},
                                               {"d", {{"transition_id", tid}}}});
                        }
                    } else {
                        slog("[voice] binary op=%u len=%zu\n", vop, plen);
                    }
                } else if (op_ws == WS_OP_TEXT) {
                    json msg = json::parse((const char *)buf,
                                           (const char *)buf + len, nullptr,
                                           false);
                    if (!msg.is_discarded() && msg.is_object()) {
                        int vop = (int)jint(msg, "op", -1);
                        if (jfind(msg, "seq"))
                            seq_ack = jint(msg, "seq", seq_ack);
                        static const json kEmpty = json::object();
                        const json *dp = jfind(msg, "d");
                        const json &d = (dp && dp->is_object()) ? *dp : kEmpty;
                        if (vop == 8) { /* HELLO */
                            double hb = dp && jfind(d, "heartbeat_interval")
                                            ? d["heartbeat_interval"].get<double>()
                                            : 0;
                            if (hb > 0) hb_interval = (uint64_t)hb;
                            slog("[voice] HELLO hb=%llu ms\n",
                                 (unsigned long long)hb_interval);
                        } else if (vop == 2) { /* READY */
                            std::string ip = jstr(d, "ip");
                            uint16_t sfu_port = (uint16_t)ju32(d, "port");
                            own_ssrc = ju32(d, "ssrc");
                            const json *modes = jfind(d, "modes");
                            set_phase("ready");
                            slog("[voice] READY sfu=%s:%u own_ssrc=%u modes=%s\n",
                                 ip.c_str(), (unsigned)sfu_port, own_ssrc,
                                 modes ? modes->dump().c_str() : "?");
                            pthread_mutex_lock(&g_mtx);
                            g_st.own_ssrc = own_ssrc;
                            pthread_mutex_unlock(&g_mtx);
                            pthread_mutex_lock(&g_media_mtx);
                            g_own_ssrc = own_ssrc;
                            pthread_mutex_unlock(&g_media_mtx);
                            if (ip.empty() || !sfu_port || !own_ssrc) {
                                fatal = "READY vocale incompleto: riprova.";
                            } else {
                                rtp = stream_rtp_open(ip.c_str(), sfu_port, 0,
                                                      own_ssrc, 0);
                                char my_ip[64] = {0};
                                uint16_t my_port = 0;
                                set_phase("ip_discovery");
                                if (!rtp ||
                                    stream_rtp_ip_discovery(rtp, own_ssrc,
                                                            my_ip,
                                                            &my_port) != 0) {
                                    fatal = "IP discovery UDP fallita (rete/NAT?): riprova.";
                                    slog("[voice] UDP IP discovery FAILED\n");
                                } else {
                                    slog("[voice] IP discovery ok external=%s:%u\n",
                                         my_ip, (unsigned)my_port);
                                    json sp = {
                                        {"op", 1},
                                        {"d", {{"protocol", "udp"},
                                               {"data", {{"address", my_ip},
                                                         {"port", my_port},
                                                         {"mode", "aead_aes256_gcm_rtpsize"}}},
                                               {"codecs", json::array({
                                                   {{"name", "opus"},
                                                    {"type", "audio"},
                                                    {"priority", 1000},
                                                    {"payload_type", 120}}})}}}};
                                    ws_send_json(vws, sp);
                                    set_phase("select_protocol_sent");
                                    slog("[voice] OP 1 SELECT_PROTOCOL sent (opus only)\n");
                                }
                            }
                        } else if (vop == 4) { /* SESSION_DESCRIPTION */
                            uint16_t dave_ver =
                                (uint16_t)ju32(d, "dave_protocol_version");
                            std::string mode = jstr(d, "mode");
                            std::string acodec = jstr(d, "audio_codec");
                            set_phase("session_description");
                            slog("[voice] SESSION_DESCRIPTION mode=%s audio_codec=%s dave_v=%u\n",
                                 mode.c_str(), acodec.c_str(),
                                 (unsigned)dave_ver);
                            uint8_t sk[32];
                            if (!rtp) fatal = "Sessione non pronta (manca READY).";
                            else if (mode != "aead_aes256_gcm_rtpsize")
                                fatal = "Cifratura vocale non supportata: " + mode;
                            else if (!acodec.empty() && acodec != "opus")
                                fatal = "Codec audio non supportato: " + acodec;
                            else if (!jsecret_key(d, sk))
                                fatal = "Chiave vocale mancante/non valida.";
                            else if (stream_rtp_set_key(rtp, sk) != 0)
                                fatal = "Installazione chiave vocale fallita.";
                            if (fatal.empty()) {
                                uint8_t *kp = NULL;
                                size_t kp_len = 0;
                                stream_dave_init(dave, dave_ver,
                                                 dave_group_id,
                                                 self_uid.c_str(), 0,
                                                 own_ssrc, &kp, &kp_len);
                                pthread_mutex_lock(&g_mtx);
                                for (auto &u : g_participants)
                                    if (u != self_uid)
                                        stream_dave_add_user(dave, u.c_str());
                                g_st.dave_version = dave_ver;
                                pthread_mutex_unlock(&g_mtx);
                                if (kp && kp_len) {
                                    ws_send_dave_bin(vws, 26, kp, kp_len);
                                    free(kp);
                                    set_phase("dave_epoch");
                                    slog("[voice] DAVE key package sent OP26 v=%u group=channel\n",
                                         (unsigned)dave_ver);
                                }
                                pthread_mutex_lock(&g_media_mtx);
                                g_rtp = rtp;
                                pthread_mutex_unlock(&g_media_mtx);
                                session_ready = 1;
                                g_session_ready.store(1);
                                if (!out_started &&
                                    create_big_thread(&out_thr,
                                                   audio_out_thread,
                                                   (void *)(uintptr_t)gen) == 0) {
                                    pthread_detach(out_thr);
                                    out_started = 1;
                                }
                                if (!mic_started &&
                                    create_big_thread(&mic_thr, mic_thread,
                                                   (void *)(uintptr_t)gen) == 0) {
                                    pthread_detach(mic_thr);
                                    mic_started = 1;
                                }
                                ws_send_json(vws, {{"op", 15},
                                                   {"d", {{"any", 100}}}});
                                slog("[voice] OP 15 media sink wants any=100 sent\n");
                                slog("[voice] session ready: audio threads out=%d mic=%d (in attesa primo RTP / parla the other participant)\n",
                                     out_started, mic_started);
                            }
                        } else if (vop == 5) { /* SPEAKING */
                            std::string uid = jstr(d, "user_id");
                            uint32_t ssrc = ju32(d, "ssrc");
                            slog("[voice] OP5 speaking user=%s ssrc=%u speaking=%lld\n",
                                 uid.c_str(), ssrc,
                                 (long long)jint(d, "speaking"));
                            if (!uid.empty() && ssrc && uid != self_uid) {
                                ssrc_by_user[uid] = ssrc;
                                rx[ssrc].user_id = uid;
                                stream_dave_add_user(dave, uid.c_str());
                            }
                        } else if (vop == 11) { /* CLIENTS_CONNECT */
                            const json *uids = jfind(d, "user_ids");
                            if (uids && uids->is_array())
                                for (auto &u : *uids)
                                    if (u.is_string()) {
                                        slog("[voice] client connect %s\n",
                                             u.get<std::string>().c_str());
                                        stream_dave_add_user(
                                            dave, u.get<std::string>().c_str());
                                    }
                        } else if (vop == 13) { /* CLIENT_DISCONNECT */
                            std::string uid = jstr(d, "user_id");
                            slog("[voice] client disconnect %s\n", uid.c_str());
                            if (!uid.empty())
                                stream_dave_remove_user(dave, uid.c_str());
                        } else if (vop == 21) {
                            uint16_t tid = (uint16_t)ju32(d, "transition_id");
                            uint16_t pv = (uint16_t)ju32(d, "protocol_version");
                            slog("[voice] DAVE prepare transition tid=%u v=%u\n",
                                 tid, pv);
                            if (stream_dave_prepare_transition(dave, tid, pv))
                                ws_send_json(vws, {{"op", 23},
                                                   {"d", {{"transition_id", tid}}}});
                        } else if (vop == 22) {
                            uint16_t tid = (uint16_t)ju32(d, "transition_id");
                            slog("[voice] DAVE execute transition tid=%u active_v=%u\n",
                                 tid,
                                 (unsigned)stream_dave_active_version(dave));
                            stream_dave_execute_transition(dave, tid);
                            pthread_mutex_lock(&g_mtx);
                            g_st.dave_version =
                                stream_dave_active_version(dave);
                            pthread_mutex_unlock(&g_mtx);
                        } else if (vop == 24) {
                            uint16_t ep = (uint16_t)ju32(d, "epoch");
                            uint16_t pv = (uint16_t)ju32(d, "protocol_version");
                            slog("[voice] DAVE prepare epoch=%u v=%u\n", ep, pv);
                            uint8_t *kp = NULL;
                            size_t kp_len = 0;
                            stream_dave_prepare_epoch(dave, ep, pv, &kp,
                                                      &kp_len);
                            if (kp && kp_len) {
                                ws_send_dave_bin(vws, 26, kp, kp_len);
                                free(kp);
                            }
                            set_phase("dave_epoch");
                        } else if (vop == 14) {
                            slog("[voice] OP14 session update audio_codec=%s mode=%s\n",
                                 jstr(d, "audio_codec").c_str(),
                                 jstr(d, "mode").c_str());
                        } else {
                            slog("[voice] voice op=%d d=%s\n", vop,
                                 d.dump().c_str());
                        }
                    }
                }
            } catch (const std::exception &e) {
                slog("[voice] exception in dispatch (dropped): %s\n", e.what());
            } catch (...) {
                slog("[voice] unknown exception in dispatch (dropped)\n");
            }
            free(buf);
        }
        if (!fatal.empty() && !g_stop.load()) set_phase("error", fatal.c_str());

        g_session_ready.store(0);
        /* Stop audio threads before closing media objects they use. */
        g_stop.store(1);
        usleep(150000);
        pthread_mutex_lock(&g_media_mtx);
        g_vws = NULL;
        g_rtp = NULL;
        g_dave = NULL;
        g_own_ssrc = 0;
        g_speaking_sent = -1;
        pthread_mutex_unlock(&g_media_mtx);
        for (auto &kv : rx)
            if (kv.second.dec) opus_decoder_destroy(kv.second.dec);
        if (rtp) stream_rtp_close(rtp);
        if (dave) stream_dave_destroy(dave);
        stream_ws_close(vws);
    }
out_no_ws:
    pthread_mutex_lock(&g_mtx);
    g_thr_running = 0;
    g_st.session_ready = 0;
    if (gen == g_gen && !g_st.want_join &&
        strcmp(g_st.phase, "error") != 0)
        set_phase_locked("idle");
    if (gen != g_gen && g_st.want_join)
        try_start_locked(); /* join raced our shutdown: start the new one */
    pthread_mutex_unlock(&g_mtx);
    slog("[voice] session thread exit gen=%llu\n", (unsigned long long)gen);
    return NULL;
}

static void try_start_locked(void) {
    if (!g_st.want_join || g_thr_running) return;
    if (g_endpoint.empty() || g_voice_token.empty()) {
        set_phase_locked("wait_server_update");
        return;
    }
    if (g_session_id.empty() || g_self_uid.empty()) {
        set_phase_locked("wait_voice_state");
        return;
    }
    g_stop.store(0);
    g_session_ready.store(0);
    uint64_t gen = g_gen;
    if (create_big_thread(&g_thr, voice_session_thread,
                       (void *)(uintptr_t)gen) == 0) {
        pthread_detach(g_thr);
        g_thr_running = 1;
        slog("[voice] session thread started gen=%llu\n",
             (unsigned long long)gen);
    } else {
        set_phase_locked("error", "pthread_create voice fallita");
    }
}

static void stop_session_locked(const char *why) {
    slog("[voice] stop session (%s) running=%d\n", why, g_thr_running);
    g_stop.store(1);
    g_session_ready.store(0);
    g_endpoint.clear();
    g_voice_token.clear();
    g_session_id.clear();
}

/* ---- public API ---- */
extern "C" int ps4_voice_join(const char *guild_id, const char *channel_id) {
    if (!valid_id(guild_id) || !valid_id(channel_id)) {
        pthread_mutex_lock(&g_mtx);
        set_phase_locked("error", "guild/channel id non validi");
        pthread_mutex_unlock(&g_mtx);
        return -1;
    }
    char self[32] = {0};
    if (ps4_gw_ready_self(self, sizeof(self)) != 0) {
        pthread_mutex_lock(&g_mtx);
        set_phase_locked("error",
                         "Gateway non pronto: fai login QR e aspetta READY");
        pthread_mutex_unlock(&g_mtx);
        return -1;
    }
    pthread_mutex_lock(&g_mtx);
    int same = g_st.want_join && guild_id == std::string(g_st.guild_id) &&
               channel_id == std::string(g_st.channel_id) && g_thr_running;
    g_self_uid = self;
    snprintf(g_st.guild_id, sizeof(g_st.guild_id), "%s", guild_id);
    snprintf(g_st.channel_id, sizeof(g_st.channel_id), "%s", channel_id);
    g_st.want_join = 1;
    g_st.mute = g_mute.load();
    g_st.deaf = g_deaf.load();
    g_st.mic_type = g_mic_type.load();
    g_st.last_error[0] = '\0';
    if (!same) {
        g_gen++;
        g_gen_atomic.store(g_gen);
        stop_session_locked("new join");
        g_participants.clear();
        memset(&g_st.rx_rtp_pkts, 0,
               sizeof(ps4_voice_status_t) -
                   offsetof(ps4_voice_status_t, rx_rtp_pkts));
        g_st.mic_silent_state = -999;
        set_phase_locked("op4_sent");
    }
    pthread_mutex_unlock(&g_mtx);
    slog("[voice] join requested guild=%s chan=%s mute=%d deaf=%d mic_type=%d same=%d\n",
         guild_id, channel_id, g_mute.load(), g_deaf.load(),
         g_mic_type.load(), same);
    if (ps4_gw_send_voice_state(guild_id, channel_id, g_mute.load(),
                                g_deaf.load()) != 0) {
        set_phase("error", "OP 4 non inviato: gateway non pronto");
        return -1;
    }
    if (!same) {
        pthread_mutex_lock(&g_mtx);
        try_start_locked(); /* in case server/state arrived super fast */
        pthread_mutex_unlock(&g_mtx);
    }
    return 0;
}

extern "C" int ps4_voice_leave(void) {
    char guild[32];
    pthread_mutex_lock(&g_mtx);
    snprintf(guild, sizeof(guild), "%s", g_st.guild_id);
    g_st.want_join = 0;
    g_gen++;
    g_gen_atomic.store(g_gen);
    stop_session_locked("leave");
    g_participants.clear();
    g_st.participants = 0;
    g_st.speaking = 0;
    set_phase_locked("leaving");
    pthread_mutex_unlock(&g_mtx);
    int rc = ps4_gw_send_voice_state(guild[0] ? guild : NULL, NULL,
                                     g_mute.load(), g_deaf.load());
    set_phase("idle");
    slog("[voice] leave sent rc=%d\n", rc);
    return rc;
}

extern "C" int ps4_voice_set_mute_deaf(int mute, int deaf) {
    g_mute.store(mute ? 1 : 0);
    g_deaf.store(deaf ? 1 : 0);
    pthread_mutex_lock(&g_mtx);
    g_st.mute = mute ? 1 : 0;
    g_st.deaf = deaf ? 1 : 0;
    int want = g_st.want_join;
    char guild[32], channel[32];
    snprintf(guild, sizeof(guild), "%s", g_st.guild_id);
    snprintf(channel, sizeof(channel), "%s", g_st.channel_id);
    pthread_mutex_unlock(&g_mtx);
    slog("[voice] mute=%d deaf=%d (mic %s, rx %s)\n", mute, deaf,
         mute ? "NON inviato" : "inviato", deaf ? "silenzioso" : "udibile");
    if (mute) send_speaking(0);
    if (want && guild[0] && channel[0])
        return ps4_gw_send_voice_state(guild, channel, mute, deaf);
    return 0;
}

extern "C" int ps4_voice_set_mic_type(int type) {
    if (type != 0 && type != 1) return -1;
    g_mic_type.store(type);
    pthread_mutex_lock(&g_mtx);
    g_st.mic_type = type;
    pthread_mutex_unlock(&g_mtx);
    slog("[voice] mic type=%d (applicato alla prossima apertura microfono/rejoin)\n",
         type);
    return 0;
}

extern "C" void ps4_voice_get_status(ps4_voice_status_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_mtx);
    *out = g_st;
    out->session_ready = g_session_ready.load();
    out->mute = g_mute.load();
    out->deaf = g_deaf.load();
    out->mic_type = g_mic_type.load();
    out->participants = (int)g_participants.size();
    pthread_mutex_unlock(&g_mtx);
    pthread_mutex_lock(&g_ring_mtx);
    if (g_ring_ready) out->out_underrun_grains = g_ring.underrun_grains;
    pthread_mutex_unlock(&g_ring_mtx);
}

extern "C" void ps4_voice_shutdown(void) {
    pthread_mutex_lock(&g_mtx);
    g_st.want_join = 0;
    g_gen++;
    g_gen_atomic.store(g_gen);
    stop_session_locked("shutdown");
    set_phase_locked("idle");
    pthread_mutex_unlock(&g_mtx);
    usleep(200000);
}

/* ---- gateway hooks ---- */
extern "C" void ps4_voice_on_ready(const char *self_user_id) {
    if (!self_user_id || !self_user_id[0]) return;
    pthread_mutex_lock(&g_mtx);
    g_self_uid = self_user_id;
    pthread_mutex_unlock(&g_mtx);
    slog("[voice] gateway READY self known\n");
}

extern "C" void ps4_voice_on_voice_state(const char *user_id,
                                         const char *guild_id,
                                         const char *channel_id,
                                         const char *session_id) {
    if (!user_id || !user_id[0]) return;
    pthread_mutex_lock(&g_mtx);
    std::string uid = user_id;
    std::string gid = guild_id ? guild_id : "";
    std::string cid = channel_id ? channel_id : "";
    int is_self = !g_self_uid.empty() && uid == g_self_uid;
    if (g_st.want_join && cid == g_st.channel_id &&
        (gid.empty() || gid == g_st.guild_id)) {
        g_participants.insert(uid);
    } else {
        g_participants.erase(uid);
    }
    g_st.participants = (int)g_participants.size();
    if (is_self) {
        slog("[voice] self VOICE_STATE_UPDATE guild=%s chan=%s session=%s want=%d target=%s/%s\n",
             gid.c_str(), cid.empty() ? "(none)" : cid.c_str(),
             session_id && session_id[0] ? "present" : "absent",
             g_st.want_join, g_st.guild_id, g_st.channel_id);
        if (g_st.want_join && cid == g_st.channel_id && session_id &&
            session_id[0]) {
            g_session_id = session_id;
            log_redact_secret(session_id);
            try_start_locked();
        } else if (g_st.want_join && cid.empty()) {
            stop_session_locked("self left (server)");
            set_phase_locked("error",
                             "Disconnesso dal canale vocale da Discord");
            g_st.want_join = 0;
        } else if (g_st.want_join && !cid.empty() &&
                   cid != g_st.channel_id) {
            stop_session_locked("self moved");
            set_phase_locked("error",
                             "Spostato in un altro canale: premi Entra di nuovo");
            g_st.want_join = 0;
        }
    }
    pthread_mutex_unlock(&g_mtx);
}

extern "C" void ps4_voice_on_server_update(const char *guild_id,
                                           const char *endpoint,
                                           const char *token) {
    pthread_mutex_lock(&g_mtx);
    slog("[voice] VOICE_SERVER_UPDATE guild=%s endpoint=%s token=%s want=%d\n",
         guild_id ? guild_id : "", endpoint ? endpoint : "(null)",
         token && token[0] ? "present" : "absent", g_st.want_join);
    if (token && token[0]) log_redact_secret(token);
    if (!g_st.want_join) {
        pthread_mutex_unlock(&g_mtx);
        return;
    }
    if (guild_id && guild_id[0] && std::string(guild_id) != g_st.guild_id) {
        slog("[voice] server update for other guild ignored\n");
        pthread_mutex_unlock(&g_mtx);
        return;
    }
    if (!endpoint || !endpoint[0] || !token || !token[0]) {
        set_phase_locked("wait_server_update",
                         "Endpoint voice assente (migrazione server?)");
        pthread_mutex_unlock(&g_mtx);
        return;
    }
    g_server_guild = guild_id ? guild_id : "";
    g_endpoint = endpoint;
    g_voice_token = token;
    try_start_locked();
    pthread_mutex_unlock(&g_mtx);
}
