/* PS4 log + notification for the reduced Discord client.
 * slog/log_redact interface matches stream/stream_log.h of the PS5 client,
 * but the notification request uses the PS4 layout already used by the P0
 * probe (probe/src/main.c), not the PS5 one. Log lines are redacted before
 * they reach file/stdout: registered secrets and long token-like runs are
 * masked. The token itself is never logged by callers. */
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "stream_log.h"

static FILE *g_log_fp;
static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;
static char g_secret[256];
static pthread_mutex_t g_secret_mtx = PTHREAD_MUTEX_INITIALIZER;

void log_redact_secret(const char *s) {
    if (!s || !s[0]) return;
    pthread_mutex_lock(&g_secret_mtx);
    snprintf(g_secret, sizeof(g_secret), "%s", s);
    pthread_mutex_unlock(&g_secret_mtx);
}

static int is_token_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
}

size_t log_redact(const char *in, char *out, size_t cap) {
    if (!in || !out || cap == 0) return 0;
    char secret[256];
    pthread_mutex_lock(&g_secret_mtx);
    snprintf(secret, sizeof(secret), "%s", g_secret);
    pthread_mutex_unlock(&g_secret_mtx);
    size_t slen = strlen(secret);
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < cap;) {
        if (slen >= 8 && strncmp(in + i, secret, slen) == 0) {
            const char *m = "<redacted>";
            for (size_t k = 0; m[k] && o + 1 < cap; k++) out[o++] = m[k];
            i += slen;
            continue;
        }
        if (is_token_char(in[i])) {
            size_t j = i;
            int digits = 0, letters = 0;
            while (in[j] && is_token_char(in[j])) {
                if (in[j] >= '0' && in[j] <= '9') digits++;
                else if (in[j] != '-' && in[j] != '_' && in[j] != '.') letters++;
                j++;
            }
            size_t run = j - i;
            /* Discord tokens / snowflake ids / hex blobs: mask long runs.
             * Short words, paths fragments and numbers stay readable. */
            if ((run >= 24 && letters > 0) || (run >= 17 && run <= 20 && digits == (int)run)) {
                const char *m = digits == (int)run ? "<id>" : "<redacted>";
                for (size_t k = 0; m[k] && o + 1 < cap; k++) out[o++] = m[k];
            } else {
                for (size_t k = i; k < j && o + 1 < cap; k++) out[o++] = in[k];
            }
            i = j;
            continue;
        }
        out[o++] = in[i++];
    }
    out[o] = '\0';
    return o;
}

void stream_log_init(const char *path) {
    mkdir("/data/discord-ps4", 0700);
    pthread_mutex_lock(&g_log_mtx);
    if (g_log_fp) fclose(g_log_fp);
    g_log_fp = path ? fopen(path, "wb") : NULL;
    pthread_mutex_unlock(&g_log_mtx);
}

void stream_log_close(void) {
    pthread_mutex_lock(&g_log_mtx);
    if (g_log_fp) { fclose(g_log_fp); g_log_fp = NULL; }
    pthread_mutex_unlock(&g_log_mtx);
}

void slog(const char *fmt, ...) {
    char raw[1024], msg[1024];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(raw, sizeof(raw), fmt, ap);
    va_end(ap);
    if (len >= (int)sizeof(raw)) raw[sizeof(raw) - 2] = '\n';
    log_redact(raw, msg, sizeof(msg));
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    char line[1100];
    snprintf(line, sizeof(line), "[%5ld.%03ld] %s",
             (long)ts.tv_sec, (long)(ts.tv_nsec / 1000000L), msg);
    pthread_mutex_lock(&g_log_mtx);
    fputs(line, stdout);
    fflush(stdout);
    if (g_log_fp) { fputs(line, g_log_fp); fflush(g_log_fp); }
    pthread_mutex_unlock(&g_log_mtx);
}

#ifndef PS4_HOST
typedef struct {
    int32_t type, req_id, priority, msg_id, target_id, user_id;
    int32_t unk1, unk2, app_id, error_num, unk3;
    unsigned char use_icon_image_uri;
    char message[1024];
    char icon_uri[1024];
    char unk[1024];
} ps4_notification_t;
extern int32_t sceKernelSendNotificationRequest(int32_t device,
                                                ps4_notification_t *req,
                                                size_t size, int32_t blocking);
#endif

void dng_notify(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
#ifndef PS4_HOST
    ps4_notification_t req;
    memset(&req, 0, sizeof(req));
    req.target_id = -1;
    req.user_id = -1;
    req.app_id = -1;
    snprintf(req.message, sizeof(req.message), "%s", msg);
    int32_t rc = sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
    slog("[notify] rc=0x%08x %s\n", (uint32_t)rc, msg);
#else
    slog("[notify-host] %s\n", msg);
#endif
}
