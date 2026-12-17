/* Honest stubs for PS5-only / excluded features referenced by the reused
 * stream_gw.cpp monolith. Scope agreed with the user: NO Soundboard, NO
 * Music, NO watching other people's shares, NO overlay, NO TV app, and no
 * PS5 Game Base/ShellUI bridge. Every stub fails cleanly and logs (rate
 * limited) instead of pretending success. Go Live capture (avcap) is a
 * later step gated on the P0 probe firmware result, so it also fails
 * cleanly here rather than faking a stream. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

#include "presence.h"
#include "stream_avcap.h"
#include "stream_log.h"
#include "stream_overlay_video.h"
#include "stream_soundboard.h"
#include "stream_user_volume.h"
#include "stream_watch_media.h"

static void stub_log(const char *what) {
    static struct timespec last;
    static char last_what[64];
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long dt = (now.tv_sec - last.tv_sec) * 1000 +
              (now.tv_nsec - last.tv_nsec) / 1000000;
    if (strcmp(last_what, what) != 0 || dt > 30000) {
        slog("[ps4-stub] %s: not available in reduced PS4 client\n", what);
        snprintf(last_what, sizeof(last_what), "%s", what);
        last = now;
    }
}

/* ---- PS5 daemon bridge (Game Base / SceDiscordDaemon cave) ---- */
/* mdbg_copyout is provided by the ps4-payload-sdk crt1 (nid.c); the PS5
 * bridge cave is never registered on PS4, so stream_gw never calls it. */
int ps5_bridge_write(pid_t pid, uintptr_t addr, const void *buf, size_t len) {
    (void)pid; (void)addr; (void)buf; (void)len;
    stub_log("ps5_bridge_write (PS5 bridge)");
    return -1;
}

/* ---- Presence (Rich Presence / game detection): off on PS4 for now ---- */
int presence_detect_game(char *tid_out, size_t tid_cap, char *name_out,
                         size_t name_cap, uint32_t *app_id_out) {
    if (tid_out && tid_cap) tid_out[0] = '\0';
    if (name_out && name_cap) name_out[0] = '\0';
    if (app_id_out) *app_id_out = 0;
    return 0;
}
uint32_t presence_focused_app_id(void) { return 0; }

/* ---- Overlay video: excluded ---- */
void overlay_video_set_keyframe_callback(overlay_video_keyframe_fn fn, void *ud) {
    (void)fn; (void)ud;
}
void overlay_video_stop(const char *reason) { (void)reason; }
int overlay_video_is_enabled(void) { return 0; }
void overlay_video_session_reset(uint64_t gen, const char *uid, const char *name) {
    (void)gen; (void)uid; (void)name;
}
void overlay_video_invalidate(const char *reason) { (void)reason; }
void overlay_video_push_au(const uint8_t *au, size_t len, uint32_t ts,
                           uint64_t rx_ms, int kf, uint64_t gen) {
    (void)au; (void)len; (void)ts; (void)rx_ms; (void)kf; (void)gen;
    stub_log("overlay_video_push_au (overlay excluded)");
}
void overlay_video_set_quality_info(const char *preset, int w, int h, int fps,
                                    int br, const char *codec,
                                    const char *layer, int lq, int limited,
                                    const char *reason) {
    (void)preset; (void)w; (void)h; (void)fps; (void)br; (void)codec;
    (void)layer; (void)lq; (void)limited; (void)reason;
}
int overlay_video_get_json(char *out, size_t cap) {
    if (!out || cap < 32) return -1;
    int n = snprintf(out, cap, "{\"enabled\":false,\"available\":false}");
    return n < (int)cap ? n : -1;
}
int overlay_video_take_quality_refresh(void) { return 0; }

/* ---- Soundboard: excluded ---- */
void soundboard_note_voice_state(int known, int mute, int self_mute, int deaf,
                                 int self_deaf, int suppress) {
    (void)known; (void)mute; (void)self_mute; (void)deaf;
    (void)self_deaf; (void)suppress;
}
void soundboard_invalidate_guild(const char *guild_id) { (void)guild_id; }

/* ---- Per-person volume (PS5 native executor): not in this step ---- */
void user_volume_sync(int in_voice, const char *self_id,
                      const user_volume_participant_t *parts, int count,
                      const char *reason) {
    (void)in_voice; (void)self_id; (void)parts; (void)count; (void)reason;
}
int user_volume_lookup(const char *user_id, int *percent, char *status,
                       size_t status_cap) {
    (void)user_id;
    if (percent) *percent = USER_VOLUME_DEFAULT;
    if (status && status_cap) snprintf(status, status_cap, "unavailable_ps4");
    return 0;
}

/* ---- Watching other people's shares: excluded ---- */
watch_h264_t *watch_h264_create(watch_h264_au_cb cb, void *ud) {
    (void)cb; (void)ud;
    stub_log("watch_h264_create (watch excluded)");
    return NULL;
}
void watch_h264_destroy(watch_h264_t *h) { (void)h; }
void watch_h264_reset(watch_h264_t *h) { (void)h; }
void watch_h264_push(watch_h264_t *h, uint8_t pt, uint16_t seq, uint32_t ts,
                     int marker, const uint8_t *payload, size_t len,
                     uint64_t now_ms) {
    (void)h; (void)pt; (void)seq; (void)ts; (void)marker;
    (void)payload; (void)len; (void)now_ms;
}
int watch_h264_missing(watch_h264_t *h, uint16_t *out, int cap, uint64_t now_ms) {
    (void)h; (void)out; (void)cap; (void)now_ms;
    return 0;
}
int watch_h264_tick(watch_h264_t *h, uint64_t now_ms) {
    (void)h; (void)now_ms;
    return 0;
}
int watch_h264_take_pli_needed(watch_h264_t *h, uint64_t now_ms) {
    (void)h; (void)now_ms;
    return 0;
}
void watch_h264_get_stats(watch_h264_t *h, watch_h264_stats_t *out) {
    (void)h;
    if (out) memset(out, 0, sizeof(*out));
}
int watch_quality_preset_parse(const char *name, watch_quality_preset_t *out) {
    (void)name; (void)out;
    return -1;
}
const watch_quality_target_t *watch_quality_target(watch_quality_preset_t preset) {
    static const watch_quality_target_t t = {
        WATCH_QUALITY_AUTO, "auto", 0, 0, 0, 0, 0, 0
    };
    (void)preset;
    return &t;
}
int watch_quality_layer_quality(const watch_quality_layer_t *layer) {
    (void)layer;
    return -1;
}
int watch_quality_pick_layer(const watch_quality_layer_t *layers, int count,
                             watch_quality_preset_t preset) {
    (void)layers; (void)count; (void)preset;
    stub_log("watch_quality_pick_layer (watch excluded)");
    return -1;
}
void watch_media_reset(void) {}
void watch_media_set_active(int active) { (void)active; }
void watch_media_set_keyframe_request_callback(
    watch_media_keyframe_request_cb cb, void *ud) { (void)cb; (void)ud; }
void watch_media_invalidate_video(void) {}
int watch_media_push_video(const uint8_t *au, size_t len, uint32_t ts,
                           uint64_t arrival_ms) {
    (void)au; (void)len; (void)ts; (void)arrival_ms;
    stub_log("watch_media_push_video (watch excluded)");
    return -1;
}
int watch_media_push_audio(const uint8_t *opus, size_t len, uint32_t ts,
                           uint64_t arrival_ms) {
    (void)opus; (void)len; (void)ts; (void)arrival_ms;
    return -1;
}
void watch_media_get_stats(watch_media_stats_t *out) {
    if (out) memset(out, 0, sizeof(*out));
}
size_t watch_media_copy_sps_pps(uint8_t *out, size_t cap) {
    (void)out; (void)cap;
    return 0;
}
void watch_media_tick(uint64_t now_ms) { (void)now_ms; }

/* ---- Gameplay capture (Go Live): later step, fails cleanly now ---- */
stream_avcap_t *stream_avcap_open(const stream_avcap_cfg_t *cfg) {
    (void)cfg;
    stub_log("stream_avcap_open (PS4 capture not implemented yet)");
    return NULL;
}
void stream_avcap_close(stream_avcap_t *cap) { (void)cap; }
void stream_avcap_request_keyframe(stream_avcap_t *cap) { (void)cap; }
int stream_avcap_read_video(stream_avcap_t *cap, uint8_t *out, size_t cap_len,
                            int *is_keyframe, uint64_t *pts_us) {
    (void)cap; (void)out; (void)cap_len; (void)is_keyframe; (void)pts_us;
    return -1;
}
int stream_avcap_ensure_audio(stream_avcap_t *cap) { (void)cap; return 0; }
int stream_avcap_read_audio_opus(stream_avcap_t *cap, uint8_t *out, size_t cap_len) {
    (void)cap; (void)out; (void)cap_len;
    return -1;
}
