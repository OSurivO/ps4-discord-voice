/* Host-only fakes for HTTP/logic test of src/main.c. No Discord traffic. */
#include <stdio.h>
#include <string.h>
#include "remote_auth.h"
#include "stream_gw.h"
#include "vault.h"

static enum ra_state g_ra = RA_IDLE;
int remote_auth_start(void) { g_ra = RA_QR_READY; return 0; }
void remote_auth_stop(void) { g_ra = RA_IDLE; }
void remote_auth_get_status(struct ra_snapshot *out) {
    memset(out, 0, sizeof(*out));
    out->state = g_ra;
    snprintf(out->qr_url, sizeof(out->qr_url), "https://discord.com/ra/host-test");
}
int remote_auth_take_result(char *t, size_t tc, char *u, size_t uc) {
    (void)t; (void)tc; (void)u; (void)uc; return -1;
}
int remote_auth_get_captcha(char *s, size_t sc, char *r, size_t rc) {
    (void)s; (void)sc; (void)r; (void)rc; return -1;
}
int remote_auth_submit_captcha(const char *k) { (void)k; return -1; }

int vault_load(struct vault_creds *out) { memset(out, 0, sizeof(*out)); return -1; }
int vault_save(const struct vault_creds *c) { (void)c; return 0; }
void vault_zero(struct vault_creds *c) { memset(c, 0, sizeof(*c)); }

int qr_render_svg(const char *text, char *out, size_t cap) {
    (void)text;
    return snprintf(out, cap, "<svg xmlns=\"http://www.w3.org/2000/svg\"></svg>");
}
int stream_gw_start(void) { return 0; }
void stream_gw_stop_all(void) {}
void stream_gw_get_status(stream_status_t *out) {
    memset(out, 0, sizeof(*out));
    out->gw_connected = 1; out->gw_ready = 1;
    snprintf(out->username, sizeof(out->username), "host-test");
}
int stream_gw_get_channels_json(char *out, size_t cap) {
    return snprintf(out, cap,
        "{\"guilds\":[{\"id\":\"1\",\"name\":\"Test\",\"channels\":"
        "[{\"id\":\"2\",\"name\":\"voice\",\"cat\":\"\"}]}]}");
}

/* Fake native voice for host UI test: records join/leave/mute, no audio. */
#include "ps4_voice.h"
static ps4_voice_status_t g_vs = {.phase = "idle", .mic_type = 1,
                                  .mic_silent_state = -999};
int ps4_voice_join(const char *guild_id, const char *channel_id) {
    if (!guild_id[0] || !channel_id[0]) return -1;
    snprintf(g_vs.phase, sizeof(g_vs.phase), "op4_sent");
    snprintf(g_vs.guild_id, sizeof(g_vs.guild_id), "%s", guild_id);
    snprintf(g_vs.channel_id, sizeof(g_vs.channel_id), "%s", channel_id);
    g_vs.want_join = 1;
    return 0;
}
int ps4_voice_leave(void) {
    snprintf(g_vs.phase, sizeof(g_vs.phase), "idle");
    g_vs.want_join = 0;
    return 0;
}
int ps4_voice_set_mute_deaf(int mute, int deaf) {
    g_vs.mute = mute; g_vs.deaf = deaf; return 0;
}
int ps4_voice_set_mic_type(int type) {
    if (type != 0 && type != 1) return -1;
    g_vs.mic_type = type; return 0;
}
void ps4_voice_get_status(ps4_voice_status_t *out) { *out = g_vs; }
void ps4_voice_shutdown(void) { g_vs.want_join = 0; }
void ps4_voice_audio_init(void){}
