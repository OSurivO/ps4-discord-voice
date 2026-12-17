/* Discord PS4 reduced client — step 2: login + gateway + native voice.
 *
 * Resident daemon + minimal phone remote on :8099. QR login, encrypted
 * vault in /data/discord-ps4/, gateway, guild/voice-channel listing and
 * native voice join (OP 4 + voice WS/UDP/DAVE/Opus, USB headset RX/TX,
 * mute/deafen). Go Live is a later step and the UI says so. No
 * Soundboard/Music/watch/overlay/TV app. Token never reaches log or
 * frontend. Voice is compiled, NOT yet hardware-tested on PS4. */
#define _DEFAULT_SOURCE 1
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ps4_voice.h"
#include "qr_svg.h"
#include "remote_auth.h"
#include "stream_gw.h"
#include "stream_log.h"
#include "vault.h"

#define CLIENT_VERSION "0.4.2-voice"
#define HTTP_PORT 8099
#ifdef PS4_HOST
#define DATA_DIR "/tmp/discord-ps4-client"
#else
#define DATA_DIR "/data/discord-ps4"
#endif
#define LOG_PATH DATA_DIR "/client.log"

static volatile int g_stop;
static int g_listen_fd = -1;
static time_t g_started;
static pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_logged_in;          /* vault has credentials */
static char g_username[64];
static int g_gw_started;
static char g_last_action[160] = "avvio";

static void set_action(const char *s) {
    pthread_mutex_lock(&g_state_mtx);
    snprintf(g_last_action, sizeof(g_last_action), "%s", s);
    pthread_mutex_unlock(&g_state_mtx);
    slog("[main] %s\n", s);
}

/* Plugin diagnostics: GoldHEN plugin in game may not write /data log
   (v7 hardware: notification ok, no plugin.log), so plugin v9 sends
   "[seq] line" UDP to 127.0.0.1:8096 and resends last 32 lines every
   ~5 s. We log each new seq once and expose last lines on phone page. */
#define PLUGIN_DIAG_PORT 8096
#define PLUGIN_DIAG_LINES 16
static pthread_mutex_t g_diag_mtx = PTHREAD_MUTEX_INITIALIZER;
static char g_diag_lines[PLUGIN_DIAG_LINES][192];
static int g_diag_n;              /* lines stored (ring, oldest first) */
static long g_diag_last_seq;
static long g_diag_count;         /* new lines received */
static time_t g_diag_last_at;
static void *plugin_diag_thread(void *arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { slog("[plugin-diag] socket failed errno=%d\n", errno); return NULL; }
    struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PLUGIN_DIAG_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        slog("[plugin-diag] bind :%d failed errno=%d\n", PLUGIN_DIAG_PORT, errno);
        close(fd); return NULL;
    }
    struct timeval tv = {1, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    slog("[plugin-diag] listening UDP :%d\n", PLUGIN_DIAG_PORT);
    while (!g_stop) {
        char buf[512];
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) continue;
        buf[n] = '\0';
        while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) buf[--n] = '\0';
        long seq = -1; const char *line = buf;
        if (buf[0] == '[') { char *end; seq = strtol(buf + 1, &end, 10);
            if (end && *end == ']') line = end + 1; while (*line == ' ') line++; }
        pthread_mutex_lock(&g_diag_mtx);
        int is_new = seq < 0 || seq > g_diag_last_seq;
        if (is_new) {
            if (seq > g_diag_last_seq) g_diag_last_seq = seq;
            g_diag_count++; g_diag_last_at = time(NULL);
            if (g_diag_n == PLUGIN_DIAG_LINES) {
                memmove(g_diag_lines[0], g_diag_lines[1],
                        (PLUGIN_DIAG_LINES - 1) * sizeof(g_diag_lines[0]));
                g_diag_n--;
            }
            snprintf(g_diag_lines[g_diag_n++], sizeof(g_diag_lines[0]), "%s", line);
        } else {
            g_diag_last_at = time(NULL); /* resend: plugin still alive */
        }
        pthread_mutex_unlock(&g_diag_mtx);
        if (is_new) slog("[plugin-diag] %s\n", line);
    }
    close(fd);
    return NULL;
}

static void refresh_vault_state(void) {
    struct vault_creds creds;
    memset(&creds, 0, sizeof(creds));
    int ok = vault_load(&creds) == 0 && creds.token[0];
    pthread_mutex_lock(&g_state_mtx);
    g_logged_in = ok;
    snprintf(g_username, sizeof(g_username), "%s", ok ? creds.username : "");
    pthread_mutex_unlock(&g_state_mtx);
    if (ok) log_redact_secret(creds.token);
    vault_zero(&creds);
}

static int start_gateway(void) {
    refresh_vault_state();
    pthread_mutex_lock(&g_state_mtx);
    int logged = g_logged_in;
    pthread_mutex_unlock(&g_state_mtx);
    if (!logged) {
        set_action("gateway non avviato: login QR necessario");
        return -1;
    }
    int rc = stream_gw_start();
    pthread_mutex_lock(&g_state_mtx);
    g_gw_started = rc == 0;
    pthread_mutex_unlock(&g_state_mtx);
    set_action(rc == 0 ? "gateway Discord avviato"
                       : "gateway Discord non avviato (vedi log)");
    return rc;
}

/* After QR success: take token once, save to vault, start gateway. */
static void poll_login_result(void) {
    struct ra_snapshot snap;
    remote_auth_get_status(&snap);
    if (snap.state != RA_SUCCESS) return;
    char token[256], user[64];
    if (remote_auth_take_result(token, sizeof(token), user, sizeof(user)) != 0)
        return;
    log_redact_secret(token);
    struct vault_creds creds;
    memset(&creds, 0, sizeof(creds));
    creds.raw_mode = 1;
    snprintf(creds.token, sizeof(creds.token), "%s", token);
    snprintf(creds.username, sizeof(creds.username), "%s", user);
    memset(token, 0, sizeof(token));
    int rc = vault_save(&creds);
    vault_zero(&creds);
    if (rc != 0) {
        set_action("login riuscito ma salvataggio vault fallito");
        return;
    }
    set_action("login QR riuscito, credenziali salvate nel vault");
    dng_notify("Discord PS4: login riuscito");
    start_gateway();
}

static void json_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; in && in[i] && o + 7 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        else out[o++] = (char)c;
    }
    out[o] = '\0';
}

static const char *ra_state_name(enum ra_state s) {
    switch (s) {
    case RA_IDLE: return "idle";
    case RA_CONNECTING: return "connecting";
    case RA_QR_READY: return "qr_ready";
    case RA_SCANNED: return "scanned";
    case RA_SUCCESS: return "success";
    case RA_ERROR: return "error";
    case RA_CANCELLED: return "cancelled";
    case RA_CAPTCHA: return "captcha";
    }
    return "unknown";
}

static int build_status_json(char *out, size_t cap) {
    poll_login_result();
    struct ra_snapshot snap;
    remote_auth_get_status(&snap);
    stream_status_t st;
    memset(&st, 0, sizeof(st));
    stream_gw_get_status(&st);
    pthread_mutex_lock(&g_state_mtx);
    int logged = g_logged_in, gw = g_gw_started;
    char user[64], action[160];
    snprintf(user, sizeof(user), "%s", g_username);
    snprintf(action, sizeof(action), "%s", g_last_action);
    pthread_mutex_unlock(&g_state_mtx);
    char e_user[192], e_action[512], e_err[512], e_raerr[384], e_gwuser[192];
    ps4_voice_status_t vs;
    memset(&vs, 0, sizeof(vs));
    ps4_voice_get_status(&vs);
    char e_phase[96], e_verr[640];
    char diag_json[8192]; int diag_off = 0;
    pthread_mutex_lock(&g_diag_mtx);
    diag_off += snprintf(diag_json + diag_off, sizeof(diag_json) - diag_off,
        "{\"count\":%ld,\"last_seq\":%ld,\"age_s\":%lld,\"lines\":[",
        g_diag_count, g_diag_last_seq,
        g_diag_last_at ? (long long)(time(NULL) - g_diag_last_at) : -1LL);
    for (int i = 0; i < g_diag_n; i++) {
        char e_line[640]; json_escape(g_diag_lines[i], e_line, sizeof(e_line));
        diag_off += snprintf(diag_json + diag_off, sizeof(diag_json) - diag_off,
                             "%s\"%s\"", i ? "," : "", e_line);
    }
    diag_off += snprintf(diag_json + diag_off, sizeof(diag_json) - diag_off, "]}");
    pthread_mutex_unlock(&g_diag_mtx);
    json_escape(vs.phase, e_phase, sizeof(e_phase));
    json_escape(vs.last_error, e_verr, sizeof(e_verr));
    json_escape(user, e_user, sizeof(e_user));
    json_escape(action, e_action, sizeof(e_action));
    json_escape(st.last_error, e_err, sizeof(e_err));
    json_escape(snap.error, e_raerr, sizeof(e_raerr));
    json_escape(st.username, e_gwuser, sizeof(e_gwuser));
    int n = snprintf(out, cap,
        "{\"version\":\"%s\",\"uptime_s\":%lld,\"logged_in\":%s,"
        "\"username\":\"%s\",\"gateway_started\":%s,\"gw_connected\":%s,"
        "\"gw_ready\":%s,\"gw_username\":\"%s\",\"in_voice\":%s,"
        "\"login_state\":\"%s\",\"login_error\":\"%s\","
        "\"last_error\":\"%s\",\"last_action\":\"%s\","
        "\"voice_available\":true,\"golive_available\":false,\"plugin_diag\":%s,"
        "\"voice\":{\"phase\":\"%s\",\"guild_id\":\"%s\",\"channel_id\":\"%s\","
        "\"want_join\":%s,\"mute\":%s,\"deaf\":%s,\"mic_type\":%d,"
        "\"speaking\":%s,\"session_ready\":%s,\"audio_out_ok\":%s,"
        "\"audio_in_ok\":%s,\"mic_silent_state\":%d,\"own_ssrc\":%u,"
        "\"dave_version\":%u,\"participants\":%d,"
        "\"rx_rtp_pkts\":%llu,\"rx_opus_frames\":%llu,\"rx_dave_err\":%llu,"
        "\"rx_decode_err\":%llu,\"rx_dropped\":%llu,\"tx_rtp_pkts\":%llu,"
        "\"tx_opus_frames\":%llu,\"tx_dave_err\":%llu,\"tx_encode_err\":%llu,"
        "\"mic_blocks\":%llu,\"mic_peak\":%d,\"mic_rms_x10\":%d,"
        "\"out_grains\":%llu,\"out_underrun_grains\":%llu,"
        "\"last_error\":\"%s\"},"
        "\"note\":\"Passo 2: voice nativo cuffie USB (compilato, da provare su PS4). Go Live non ancora attivo.\"}",
        CLIENT_VERSION, (long long)(time(NULL) - g_started),
        logged ? "true" : "false", e_user, gw ? "true" : "false",
        st.gw_connected ? "true" : "false", st.gw_ready ? "true" : "false",
        e_gwuser, st.in_voice ? "true" : "false",
        ra_state_name(snap.state), e_raerr, e_err, e_action, diag_json,
        e_phase, vs.guild_id, vs.channel_id,
        vs.want_join ? "true" : "false", vs.mute ? "true" : "false",
        vs.deaf ? "true" : "false", vs.mic_type,
        vs.speaking ? "true" : "false",
        vs.session_ready ? "true" : "false",
        vs.audio_out_ok ? "true" : "false",
        vs.audio_in_ok ? "true" : "false", vs.mic_silent_state,
        vs.own_ssrc, vs.dave_version, vs.participants,
        (unsigned long long)vs.rx_rtp_pkts,
        (unsigned long long)vs.rx_opus_frames,
        (unsigned long long)vs.rx_dave_err,
        (unsigned long long)vs.rx_decode_err,
        (unsigned long long)vs.rx_dropped,
        (unsigned long long)vs.tx_rtp_pkts,
        (unsigned long long)vs.tx_opus_frames,
        (unsigned long long)vs.tx_dave_err,
        (unsigned long long)vs.tx_encode_err,
        (unsigned long long)vs.mic_blocks, vs.mic_peak, vs.mic_rms_x10,
        (unsigned long long)vs.out_grains,
        (unsigned long long)vs.out_underrun_grains, e_verr);
    return n < (int)cap ? n : -1;
}

static const char *INDEX_HTML =
"<!doctype html><html lang=\"it\"><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>Discord PS4</title><style>"
"body{font-family:system-ui,sans-serif;background:#111;color:#eee;margin:16px}"
"button{background:#5865f2;color:#fff;border:0;border-radius:8px;padding:12px 16px;margin:4px;font-size:16px}"
"button.alt{background:#333}.card{background:#1c1c22;border-radius:12px;padding:14px;margin:12px 0}"
"img{background:#fff;padding:8px;border-radius:8px;max-width:260px;width:80%}"
".muted{color:#aaa}li{margin:4px 0}</style></head><body>"
"<h2>Discord PS4</h2><div class=\"card\" id=\"status\">Caricamento…</div>"
"<div class=\"card\"><h3>Login</h3><div id=\"qr\"></div>"
"<button onclick=\"post('/api/login/start')\">Avvia login QR</button>"
"<button class=\"alt\" onclick=\"post('/api/login/stop')\">Annulla login</button></div>"
 "<div class=\"card\"><h3>Voice cuffie USB</h3><div id=\"voice\">—</div>"
"<button class=\"alt\" onclick=\"post('/api/voice/leave')\">Esci dal canale</button>"
"<button class=\"alt\" id=\"muteBtn\" onclick=\"toggleMute()\">Mute</button>"
"<button class=\"alt\" id=\"deafBtn\" onclick=\"toggleDeaf()\">Deafen</button>"
"<p class=\"muted\">Tipo microfono (se non ti sentono, prova l'altro e rientra): "
"<button class=\"alt\" onclick=\"post('/api/voice/mic-type?type=1')\">Tipo 1</button>"
"<button class=\"alt\" onclick=\"post('/api/voice/mic-type?type=0')\">Tipo 0</button></p>"
"<p class=\"muted\">Go Live non ancora attivo.</p></div>"
"<div class=\"card\"><h3>Plugin PS4 (diagnostica)</h3><div id=\"plugin\" class=\"muted\">Nessun segnale dal plugin (apri un gioco con plugin v9).</div></div>"
"<div class=\"card\"><h3>Server e canali vocali</h3><div id=\"channels\" class=\"muted\">—</div></div>"
"<div class=\"card\"><button class=\"alt\" onclick=\"post('/api/gateway/restart')\">Riavvia gateway</button>"
"<a href=\"/api/log\"><button class=\"alt\">Scarica log</button></a>"
"<button class=\"alt\" onclick=\"if(confirm('Terminare il payload?'))post('/api/stop')\">Termina payload</button></div>"
"<script>"
"let curMute=false,curDeaf=false;"
"async function post(p){await fetch(p,{method:'POST'});refresh()}"
"async function toggleMute(){curMute=!curMute;await post('/api/voice/mute?mute='+(curMute?1:0)+'&deaf='+(curDeaf?1:0))}"
"async function toggleDeaf(){curDeaf=!curDeaf;await post('/api/voice/mute?mute='+(curMute?1:0)+'&deaf='+(curDeaf?1:0))}"
"async function refresh(){try{let s=await(await fetch('/api/status')).json();"
"document.getElementById('status').innerHTML="
"'Versione '+s.version+'<br>Login: '+(s.logged_in?('ok ('+s.username+')'):'no')+"
"'<br>Gateway: '+(s.gw_ready?'pronto':s.gw_connected?'connesso':'non connesso')+"
"'<br>Stato login QR: '+s.login_state+(s.login_error?(' — '+s.login_error):'')+"
"'<br><span class=muted>'+s.last_action+'</span>'+"
"(s.last_error?('<br>Errore: '+s.last_error):'')+'<br><span class=muted>'+s.note+'</span>';"
"let v=s.voice||{};curMute=!!v.mute;curDeaf=!!v.deaf;"
"document.getElementById('muteBtn').textContent=v.mute?'Smuta':'Mute';"
"document.getElementById('deafBtn').textContent=v.deaf?'Ascolta':'Deafen';"
"document.getElementById('voice').innerHTML='Fase: <b>'+v.phase+'</b>'"
"+(v.session_ready?' (sessione pronta)':'')+'<br>Partecipanti: '+v.participants"
"+' · DAVE v'+v.dave_version+'<br>Ricevuti: '+v.rx_rtp_pkts+' pkt / '+v.rx_opus_frames+' frame Opus'"
"+' (errori DAVE '+v.rx_dave_err+', decode '+v.rx_decode_err+')'"
"+'<br>Inviati: '+v.tx_rtp_pkts+' pkt · Mic tipo '+v.mic_type+' picco '+v.mic_peak"
"+' RMS '+(v.mic_rms_x10/10)+' blocchi '+v.mic_blocks"
"+'<br>AudioOut '+(v.audio_out_ok?'ok':'—')+' · AudioIn '+(v.audio_in_ok?'ok':'—')"
"+(v.mute?' · <b>MUTATO</b>':'')+(v.deaf?' · <b>DEAFEN</b>':'')+(v.speaking?' · stai parlando':'')"
"+(v.last_error?('<br>Errore voice: '+v.last_error):'');"
"document.getElementById('qr').innerHTML=(s.login_state=='qr_ready'||s.login_state=='scanned')"
"?'<img src=\"/api/login/qr.svg?t='+Date.now()+'\"><p>Scansiona con Discord sul telefono e conferma.</p>':'';"
"let pd=s.plugin_diag||{lines:[]};let esc=t=>t.replace(/&/g,'&amp;').replace(/</g,'&lt;');"
"document.getElementById('plugin').innerHTML=pd.count?('Ultimo segnale '+pd.age_s+'s fa · '+pd.count+' righe<br>'+pd.lines.map(esc).join('<br>')):'Nessun segnale dal plugin (apri un gioco con plugin v9).';"
"let c=await(await fetch('/api/channels')).json();let h='';"
"(c.guilds||[]).forEach(g=>{h+='<b>'+g.name+'</b><ul>';"
"(g.channels||[]).forEach(ch=>{h+='<li>'+(ch.cat?ch.cat+' / ':'')+ch.name+' '"
"+'<button onclick=\"post(\\'/api/voice/join?guild='+g.id+'&channel='+ch.id+'\\')\">Entra</button></li>'});h+='</ul>'});"
"document.getElementById('channels').innerHTML=h||'Nessun canale ancora (gateway non pronto).';"
"}catch(e){document.getElementById('status').textContent='Payload non raggiungibile.'}}"
"refresh();setInterval(refresh,3000);</script></body></html>";

static void send_response(int fd, int code, const char *ctype,
                          const char *body, size_t len) {
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, code == 200 ? "OK" : code == 404 ? "Not Found" : "Error",
        ctype, len);
    size_t off = 0;
    while (off < (size_t)n) { ssize_t w = send(fd, hdr + off, (size_t)n - off, 0); if (w <= 0) return; off += (size_t)w; }
    off = 0;
    while (off < len) { ssize_t w = send(fd, body + off, len - off, 0); if (w <= 0) return; off += (size_t)w; }
}
static void send_json(int fd, int code, const char *body) {
    send_response(fd, code, "application/json; charset=utf-8", body, strlen(body));
}

static void handle_client(int fd) {
    char req[4096];
    ssize_t got = recv(fd, req, sizeof(req) - 1, 0);
    if (got <= 0) return;
    req[got] = '\0';
    char method[8] = {0}, path[512] = {0};
    if (sscanf(req, "%7s %511s", method, path) != 2) return;
    char query[384] = {0};
    char *q = strchr(path, '?');
    if (q) { snprintf(query, sizeof(query), "%s", q + 1); *q = '\0'; }

    if (!strcmp(method, "GET") && !strcmp(path, "/")) {
        send_response(fd, 200, "text/html; charset=utf-8",
                      INDEX_HTML, strlen(INDEX_HTML));
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
        char *buf = malloc(32768);
        if (buf && build_status_json(buf, 32768) >= 0) send_json(fd, 200, buf);
        else send_json(fd, 500, "{\"ok\":false}");
        free(buf);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/channels")) {
        size_t cap = 256 * 1024;
        char *buf = malloc(cap);
        int n = buf ? stream_gw_get_channels_json(buf, cap) : -1;
        if (n >= 0) send_response(fd, 200, "application/json; charset=utf-8", buf, (size_t)n);
        else send_json(fd, 200, "{\"guilds\":[]}");
        free(buf);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/login/qr.svg")) {
        struct ra_snapshot snap;
        remote_auth_get_status(&snap);
        size_t cap = 128 * 1024;
        char *buf = malloc(cap);
        int n = (buf && snap.qr_url[0]) ? qr_render_svg(snap.qr_url, buf, cap) : -1;
        if (n > 0) send_response(fd, 200, "image/svg+xml", buf, (size_t)n);
        else send_json(fd, 404, "{\"ok\":false,\"error\":\"qr non pronto\"}");
        free(buf);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/log")) {
        FILE *f = fopen(LOG_PATH, "rb");
        if (!f) { send_json(fd, 404, "{\"ok\":false}"); return; }
        fseek(f, 0, SEEK_END);
        long len = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (len < 0) len = 0;
        if (len > 1024 * 1024) { fseek(f, len - 1024 * 1024, SEEK_SET); len = 1024 * 1024; }
        char *buf = malloc((size_t)len + 1);
        size_t rd = buf ? fread(buf, 1, (size_t)len, f) : 0;
        fclose(f);
        if (buf) send_response(fd, 200, "text/plain; charset=utf-8", buf, rd);
        else send_json(fd, 500, "{\"ok\":false}");
        free(buf);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/login/start")) {
        int rc = remote_auth_start();
        set_action(rc == 0 ? "login QR avviato" : "login QR non avviato");
        send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "{\"ok\":true}" : "{\"ok\":false}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/login/stop")) {
        remote_auth_stop();
        set_action("login QR annullato");
        send_json(fd, 200, "{\"ok\":true}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/voice/join")) {
        char guild[32] = {0}, channel[32] = {0};
        const char *g = strstr(query, "guild=");
        const char *c = strstr(query, "channel=");
        if (g) sscanf(g + 6, "%31[0-9]", guild);
        if (c) sscanf(c + 8, "%31[0-9]", channel);
        int rc = ps4_voice_join(guild, channel);
        set_action(rc == 0 ? "voice: entra nel canale richiesto"
                           : "voice: entra fallito (vedi stato/log)");
        send_json(fd, rc == 0 ? 200 : 409,
                  rc == 0 ? "{\"ok\":true}" : "{\"ok\":false}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/voice/leave")) {
        int rc = ps4_voice_leave();
        set_action("voice: uscita dal canale richiesta");
        send_json(fd, 200, rc == 0 ? "{\"ok\":true}" : "{\"ok\":true,\"note\":\"gateway non pronto\"}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/voice/mute")) {
        int mute = strstr(query, "mute=1") != NULL;
        int deaf = strstr(query, "deaf=1") != NULL;
        int rc = ps4_voice_set_mute_deaf(mute, deaf);
        set_action(mute ? "voice: mute attivo" : "voice: mute disattivo");
        send_json(fd, rc == 0 ? 200 : 409,
                  rc == 0 ? "{\"ok\":true}" : "{\"ok\":false}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/voice/mic-type")) {
        int type = strstr(query, "type=0") ? 0 : 1;
        int rc = ps4_voice_set_mic_type(type);
        set_action(type == 0 ? "voice: mic tipo 0 (rientra per applicare)"
                             : "voice: mic tipo 1 (rientra per applicare)");
        send_json(fd, rc == 0 ? 200 : 400,
                  rc == 0 ? "{\"ok\":true}" : "{\"ok\":false}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/gateway/restart")) {
        ps4_voice_shutdown();
        stream_gw_stop_all();
        int rc = start_gateway();
        send_json(fd, rc == 0 ? 200 : 409,
                  rc == 0 ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"login necessario o gateway non avviato\"}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/stop")) {
        send_json(fd, 200, "{\"ok\":true}");
        set_action("stop richiesto dal telefono");
        g_stop = 1;
        if (g_listen_fd >= 0) shutdown(g_listen_fd, SHUT_RDWR);
    } else {
        send_json(fd, 404, "{\"ok\":false,\"error\":\"not found\"}");
    }
}

static void *client_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    handle_client(fd);
    close(fd);
    return NULL;
}


static atomic_long g_heartbeat;
static void *watchdog_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(2);
        long hb = atomic_load(&g_heartbeat);
        if (hb && time(NULL) - hb > 12) {
            slog("[watchdog] main bloccato da %ld s: termino il payload (niente riavvio console)\n",
                 (long)(time(NULL) - hb));
            _exit(3);
        }
    }
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    g_started = time(NULL);
    mkdir(DATA_DIR, 0700);
    stream_log_init(LOG_PATH);
    slog("[main] Discord PS4 client %s start (login/gateway/voice, voice NOT hardware-tested yet)\n", CLIENT_VERSION);
    slog("[main] data dir %s, http :%d pid=%d\n", DATA_DIR, HTTP_PORT, (int)getpid());
    { FILE *pf = fopen(DATA_DIR "/pid.txt", "w");
      if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); } }
    atomic_store(&g_heartbeat, time(NULL));
    { pthread_t wth; if (pthread_create(&wth, NULL, watchdog_thread, NULL) == 0) pthread_detach(wth); }
    { pthread_t dth; if (pthread_create(&dth, NULL, plugin_diag_thread, NULL) == 0) pthread_detach(dth); }
    refresh_vault_state();
    pthread_mutex_lock(&g_state_mtx);
    int logged = g_logged_in;
    pthread_mutex_unlock(&g_state_mtx);
    slog("[main] vault credentials: %s\n", logged ? "present" : "absent (QR login needed)");

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0) { slog("[http] socket failed errno=%d\n", errno); return 1; }
    int one = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(HTTP_PORT);
    if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        slog("[http] bind :%d failed errno=%d (client gia attivo?)\n", HTTP_PORT, errno);
        return 2;
    }
    if (listen(g_listen_fd, 8) != 0) {
        slog("[http] listen failed errno=%d\n", errno);
        return 1;
    }
    ps4_voice_audio_init();
    dng_notify("Discord PS4: apri http://<IP-PS4>:%d dal telefono", HTTP_PORT);
    if (logged) start_gateway();

    while (!g_stop) {
        atomic_store(&g_heartbeat, time(NULL));
        fd_set rf; FD_ZERO(&rf); FD_SET(g_listen_fd, &rf);
        struct timeval tv = {1, 0};
        int sel = select(g_listen_fd + 1, &rf, NULL, NULL, &tv);
        poll_login_result();
        if (sel <= 0) continue;
        int fd = accept(g_listen_fd, NULL, NULL);
        if (fd < 0) {
            if (g_stop) break;
            if (errno == EINTR) continue;
            slog("[http] accept errno=%d\n", errno);
            usleep(100000);
            continue;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, (void *)(intptr_t)fd) == 0) {
            pthread_detach(th);
        } else {
            handle_client(fd);
            close(fd);
        }
    }
    slog("[main] stopping\n");
    ps4_voice_shutdown();
    remote_auth_stop();
    stream_gw_stop_all();
    close(g_listen_fd);
    dng_notify("Discord PS4: payload terminato");
    stream_log_close();
    return 0;
}
