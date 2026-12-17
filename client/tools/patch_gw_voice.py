#!/usr/bin/env python3
"""Patch the adapted stream_gw.cpp copy for native PS4 voice.

Original PS5 sources are never modified; the Makefile generates
build/adapted/stream_gw.cpp (data-dir sed) and then runs this script.
Insertions are anchored and verified: if an anchor is missing the
build fails loudly instead of silently producing a gateway without
voice hooks.

Added:
- #include "ps4_voice.h"
- VOICE_SERVER_UPDATE dispatch -> ps4_voice_on_server_update()
- VOICE_STATE_UPDATE dispatch -> ps4_voice_on_voice_state()
- READY dispatch -> ps4_voice_on_ready(self uid)
- ps4_gw_send_voice_state(): gateway OP 4 on the main WS (native join,
  replacing the PS5 ShellUI/Game Base bridge for this client)
- ps4_gw_ready_self()
"""
import sys

path = sys.argv[1]
src = open(path).read()
orig = src


def insert_after(anchor, text, what):
    global src
    if text.strip() in src:
        return
    i = src.find(anchor)
    if i < 0:
        raise SystemExit(f"patch_gw_voice: anchor not found for {what}: {anchor!r}")
    j = i + len(anchor)
    src = src[:j] + text + src[j:]


def insert_before(anchor, text, what):
    global src
    if text.strip() in src:
        return
    i = src.find(anchor)
    if i < 0:
        raise SystemExit(f"patch_gw_voice: anchor not found for {what}: {anchor!r}")
    src = src[:i] + text + src[i:]


insert_after('#include "stream_ws.h"\n',
             '#include "ps4_voice.h"\n', "include")

# READY: tell the voice module who we are (before voice-state scans).
insert_after('std::string sid = jstr(d, "session_id");\n',
             '                            ps4_voice_on_ready(uid.c_str());\n',
             "ready hook")

# Every voice state (self + participants) feeds the native voice module.
insert_after('} else if (evt == "VOICE_STATE_UPDATE") {\n',
             '                            ps4_voice_on_voice_state(\n'
             '                                jstr(d, "user_id").c_str(),\n'
             '                                jstr(d, "guild_id").c_str(),\n'
             '                                jstr(d, "channel_id").c_str(),\n'
             '                                jstr(d, "session_id").c_str());\n',
             "voice state hook")

# VOICE_SERVER_UPDATE did not exist in the PS5 gateway (Game Base owned
# voice); add it next to STREAM_SERVER_UPDATE. Token is passed only to
# the voice module, never logged here.
insert_before('} else if (evt == "STREAM_SERVER_UPDATE") {',
              '} else if (evt == "VOICE_SERVER_UPDATE") {\n'
              '                            slog("[gw] VOICE_SERVER_UPDATE guild=%s endpoint=%s\\n",\n'
              '                                 jstr(d, "guild_id").c_str(),\n'
              '                                 jstr(d, "endpoint").c_str());\n'
              '                            ps4_voice_on_server_update(\n'
              '                                jstr(d, "guild_id").c_str(),\n'
              '                                jstr(d, "endpoint").c_str(),\n'
              '                                jstr(d, "token").c_str());\n'
              '                        ',
              "voice server update")

# Public helpers for ps4_voice.cpp, appended at the end of the file.
helpers = r'''
/* ---- Native PS4 voice helpers (added by tools/patch_gw_voice.py) ---- */
extern "C" int ps4_gw_send_voice_state(const char *guild_id,
                                       const char *channel_id,
                                       int self_mute, int self_deaf) {
    stream_ws_t *ws = NULL;
    g_lock();
    ws = g_main_ws;
    int ready = g_st.gw_ready;
    g_unlock();
    if (!ws || !ready) {
        slog("[voice] OP 4 not sent: gateway not ready (ws=%d ready=%d)\n",
             ws != NULL, ready);
        return -1;
    }
    json vsu = {
        {"op", 4},
        {"d", {
            {"guild_id", (guild_id && guild_id[0]) ? json(guild_id)
                                                   : json(nullptr)},
            {"channel_id", (channel_id && channel_id[0])
                               ? json(channel_id) : json(nullptr)},
            {"self_mute", self_mute != 0},
            {"self_deaf", self_deaf != 0},
            {"self_video", false}
        }}
    };
    ws_send_json(ws, vsu);
    slog("[voice] gateway OP 4 sent guild=%s chan=%s mute=%d deaf=%d\n",
         guild_id ? guild_id : "", channel_id ? channel_id : "(leave)",
         self_mute, self_deaf);
    return 0;
}

extern "C" int ps4_gw_ready_self(char *user_id_out, int cap) {
    if (!user_id_out || cap < 2) return -1;
    g_lock();
    int ready = g_st.gw_ready && g_st.user_id[0];
    if (ready) snprintf(user_id_out, (size_t)cap, "%s", g_st.user_id);
    g_unlock();
    return ready ? 0 : -1;
}
'''
if "ps4_gw_send_voice_state" not in src:
    src += helpers

if src == orig:
    print("patch_gw_voice: already patched")
else:
    open(path, "w").write(src)
    print("patch_gw_voice: patched", path)
