/* Native Discord voice for the reduced PS4 client.
 * Scope: join/leave a guild voice channel from the phone remote,
 * bidirectional Opus/DAVE voice through USB headset. No Soundboard,
 * Music, watching shares, overlay or TV app. Go Live is a later step.
 * Token/session secrets never reach log or frontend. */
#ifndef PS4_VOICE_H
#define PS4_VOICE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char phase[32]; /* idle|op4_sent|wait_server_update|wait_voice_state|
                       ws_connecting|identify_sent|ready|ip_discovery|
                       select_protocol_sent|session_description|
                       dave_epoch|live|leaving|error */
    char guild_id[32];
    char channel_id[32];
    char last_error[192];
    int want_join;
    int mute;
    int deaf;
    int mic_type; /* sceAudioInOpen type: 1 (default) or 0 */
    int speaking;
    int session_ready;
    int audio_out_ok;
    int audio_in_ok;
    int mic_silent_state; /* -999 unknown */
    uint32_t own_ssrc;
    uint32_t dave_version;
    uint64_t rx_rtp_pkts;
    uint64_t rx_opus_frames;
    uint64_t rx_dave_err;
    uint64_t rx_decode_err;
    uint64_t rx_dropped;
    uint64_t tx_rtp_pkts;
    uint64_t tx_opus_frames;
    uint64_t tx_dave_err;
    uint64_t tx_encode_err;
    uint64_t mic_blocks;
    int mic_peak;
    int mic_rms_x10;
    uint64_t out_grains;
    uint64_t out_underrun_grains;
    int participants;
} ps4_voice_status_t;

/* Join (or move to) a guild voice channel. Sends gateway OP 4; the
 * session starts when VOICE_STATE_UPDATE + VOICE_SERVER_UPDATE arrive.
 * Returns 0 if accepted, -1 with last_error set otherwise. */
int ps4_voice_join(const char *guild_id, const char *channel_id);
int ps4_voice_leave(void);
/* Real mute: mic frames are not sent while muted. Deafen: RX is not
 * played. Both are also announced via gateway OP 4. */
int ps4_voice_set_mute_deaf(int mute, int deaf);
/* sceAudioInOpen type for next mic open (1 or 0). Applies on rejoin /
 * mic restart; logged. */
int ps4_voice_set_mic_type(int type);
void ps4_voice_get_status(ps4_voice_status_t *out);
/* Stop session + audio threads (payload shutdown / gateway restart). */
void ps4_voice_shutdown(void);

/* Hooks called by the adapted stream_gw.cpp gateway dispatch. */
void ps4_voice_on_ready(const char *self_user_id);
void ps4_voice_on_voice_state(const char *user_id, const char *guild_id,
                              const char *channel_id,
                              const char *session_id);
void ps4_voice_on_server_update(const char *guild_id, const char *endpoint,
                                const char *token);

/* Implemented inside adapted stream_gw.cpp (owns the main gateway WS).
 * channel_id NULL/empty = leave. Returns 0 if queued on the gateway. */
int ps4_gw_send_voice_state(const char *guild_id, const char *channel_id,
                            int self_mute, int self_deaf);
/* 0 + self user id when gateway is READY, -1 otherwise. */
int ps4_gw_ready_self(char *user_id_out, int cap);

#ifdef __cplusplus
}
#endif
#endif

void ps4_voice_audio_init(void);
