/* Fill the PS5 client's libressl_dyn function table (g_ssl) from the
 * statically linked BoringSSL instead of PS5's libSceLibreSsl3.sprx.
 * remote_auth.c (QR login) and vault.c keep their original code paths.
 *
 * Two entries have no direct BoringSSL symbol and are translated:
 *  - SSL_ctrl(SET_TLSEXT_HOST)  -> SSL_set_tlsext_host_name
 *  - EVP_PKEY_CTX_ctrl(RSA padding / OAEP md / MGF1 md)
 *                               -> EVP_PKEY_CTX_set_rsa_* */
#include <stddef.h>
#include <string.h>

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>

#include "libressl_dyn.h"
#include "stream_log.h"

struct libressl_api g_ssl;
char g_ssl_err[160];

static long shim_ssl_ctrl(void *ssl, int cmd, long larg, void *parg) {
    (void)larg;
    if (cmd == LSSL_SSL_CTRL_SET_TLSEXT_HOST)
        return SSL_set_tlsext_host_name((SSL *)ssl, (const char *)parg) ? 1 : 0;
    slog("[ssl] SSL_ctrl cmd=%d not supported on PS4 shim\n", cmd);
    return 0;
}

static int shim_pkey_ctx_ctrl(void *ctx, int keytype, int optype, int cmd,
                              int p1, void *p2) {
    (void)keytype; (void)optype;
    EVP_PKEY_CTX *c = (EVP_PKEY_CTX *)ctx;
    switch (cmd) {
    case LSSL_EVP_PKEY_CTRL_RSA_PADDING:
        return EVP_PKEY_CTX_set_rsa_padding(c, p1);
    case LSSL_EVP_PKEY_CTRL_RSA_OAEP_MD:
        return EVP_PKEY_CTX_set_rsa_oaep_md(c, (const EVP_MD *)p2);
    case LSSL_EVP_PKEY_CTRL_RSA_MGF1_MD:
        return EVP_PKEY_CTX_set_rsa_mgf1_md(c, (const EVP_MD *)p2);
    default:
        slog("[ssl] EVP_PKEY_CTX_ctrl cmd=0x%x not supported on PS4 shim\n", cmd);
        return 0;
    }
}

int libressl_init(void) {
    if (g_ssl.loaded) return 0;
    memset(&g_ssl, 0, sizeof(g_ssl));
    g_ssl.TLS_client_method = (const void *(*)(void))TLS_client_method;
    g_ssl.SSL_CTX_new = (void *(*)(const void *))SSL_CTX_new;
    g_ssl.SSL_CTX_free = (void (*)(void *))SSL_CTX_free;
    g_ssl.SSL_new = (void *(*)(void *))SSL_new;
    g_ssl.SSL_free = (void (*)(void *))SSL_free;
    g_ssl.SSL_set_fd = (int (*)(void *, int))SSL_set_fd;
    g_ssl.SSL_ctrl = shim_ssl_ctrl;
    g_ssl.SSL_connect = (int (*)(void *))SSL_connect;
    g_ssl.SSL_read = (int (*)(void *, void *, int))SSL_read;
    g_ssl.SSL_write = (int (*)(void *, const void *, int))SSL_write;
    g_ssl.SSL_pending = (int (*)(const void *))SSL_pending;

    g_ssl.RSA_new = (void *(*)(void))RSA_new;
    g_ssl.RSA_free = (void (*)(void *))RSA_free;
    g_ssl.BN_new = (void *(*)(void))BN_new;
    g_ssl.BN_free = (void (*)(void *))BN_free;
    g_ssl.BN_set_word = (int (*)(void *, unsigned long))BN_set_word;
    g_ssl.RSA_generate_key_ex =
        (int (*)(void *, int, void *, void *))RSA_generate_key_ex;
    g_ssl.EVP_PKEY_new = (void *(*)(void))EVP_PKEY_new;
    g_ssl.EVP_PKEY_free = (void (*)(void *))EVP_PKEY_free;
    g_ssl.EVP_PKEY_assign = (int (*)(void *, int, void *))EVP_PKEY_assign;
    g_ssl.i2d_PUBKEY = (int (*)(void *, unsigned char **))i2d_PUBKEY;
    g_ssl.EVP_PKEY_CTX_new = (void *(*)(void *, void *))EVP_PKEY_CTX_new;
    g_ssl.EVP_PKEY_CTX_free = (void (*)(void *))EVP_PKEY_CTX_free;
    g_ssl.EVP_PKEY_decrypt_init = (int (*)(void *))EVP_PKEY_decrypt_init;
    g_ssl.EVP_PKEY_CTX_ctrl = shim_pkey_ctx_ctrl;
    g_ssl.EVP_PKEY_decrypt =
        (int (*)(void *, unsigned char *, size_t *, const unsigned char *, size_t))
            EVP_PKEY_decrypt;

    g_ssl.EVP_sha256 = (const void *(*)(void))EVP_sha256;
    g_ssl.SHA256 = (unsigned char *(*)(const unsigned char *, size_t, unsigned char *))SHA256;
    g_ssl.RAND_bytes = (int (*)(unsigned char *, int))RAND_bytes;

    g_ssl.EVP_CIPHER_CTX_new = (void *(*)(void))EVP_CIPHER_CTX_new;
    g_ssl.EVP_CIPHER_CTX_free = (void (*)(void *))EVP_CIPHER_CTX_free;
    g_ssl.EVP_aes_256_gcm = (const void *(*)(void))EVP_aes_256_gcm;
    g_ssl.EVP_EncryptInit_ex =
        (int (*)(void *, const void *, void *, const unsigned char *, const unsigned char *))
            EVP_EncryptInit_ex;
    g_ssl.EVP_EncryptUpdate =
        (int (*)(void *, unsigned char *, int *, const unsigned char *, int))
            EVP_EncryptUpdate;
    g_ssl.EVP_EncryptFinal_ex =
        (int (*)(void *, unsigned char *, int *))EVP_EncryptFinal_ex;
    g_ssl.EVP_DecryptInit_ex =
        (int (*)(void *, const void *, void *, const unsigned char *, const unsigned char *))
            EVP_DecryptInit_ex;
    g_ssl.EVP_DecryptUpdate =
        (int (*)(void *, unsigned char *, int *, const unsigned char *, int))
            EVP_DecryptUpdate;
    g_ssl.EVP_DecryptFinal_ex =
        (int (*)(void *, unsigned char *, int *))EVP_DecryptFinal_ex;
    g_ssl.EVP_CIPHER_CTX_ctrl =
        (int (*)(void *, int, int, void *))EVP_CIPHER_CTX_ctrl;

    g_ssl.loaded = 1;
    g_ssl.mod_handle = -1;
    slog("[ssl] BoringSSL shim ready (PS4 static)\n");
    return 0;
}

/* BoringSSL was compiled against glibc-style errno; payload libc uses
 * FreeBSD __error(). Same thread-local int either way. */
int *__error(void);
int *__errno_location(void) { return __error(); }
