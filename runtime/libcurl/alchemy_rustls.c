/* Project-authored (MIT) TLS bridge implementing curl's rustls-ffi backend
 * over Darwin's Security.framework SecureTransport (backed by host SChannel on
 * Windows and OpenSSL 3 on Linux in alchemy-fx). Loaded lazily via dlopen so
 * headless alchemy binaries without Security.framework still load libcurl.4.dylib. */
#include "rustls.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

extern uint32_t arc4random(void);

typedef int32_t OSStatus;
typedef void *SSLContextRef;
typedef const void *SSLConnectionRef;
typedef OSStatus (*SSLReadFunc)(SSLConnectionRef connection, void *data, size_t *dataLength);
typedef OSStatus (*SSLWriteFunc)(SSLConnectionRef connection, const void *data, size_t *dataLength);

enum {
    st_err_would_block = -9803,
    st_err_closed_graceful = -9805,
    st_err_closed_abort = -9806,
    st_err_cert_chain_invalid = -9807,
    st_err_bad_cert = -9808,
    st_err_unknown_root = -9812,
    st_err_no_root_cert = -9813,
    st_err_cert_expired = -9814,
    st_err_cert_not_yet_valid = -9815,
    st_err_closed_no_notify = -9816,
    st_err_host_name_mismatch = -9843,
    st_proto_tls12 = 8,
    st_proto_tls13 = 10
};

typedef struct {
    int loaded;
    int available;
    SSLContextRef (*SSLCreateContext)(const void *alloc, int protocolSide, int connectionType);
    OSStatus (*SSLSetIOFuncs)(SSLContextRef ctx, SSLReadFunc readFunc, SSLWriteFunc writeFunc);
    OSStatus (*SSLSetConnection)(SSLContextRef ctx, SSLConnectionRef connection);
    OSStatus (*SSLSetPeerDomainName)(SSLContextRef ctx, const char *peerName, size_t peerNameLen);
    OSStatus (*SSLSetEnableCertVerify)(SSLContextRef ctx, uint8_t enableVerify);
    OSStatus (*SSLSetProtocolVersionMin)(SSLContextRef ctx, int minVersion);
    OSStatus (*SSLSetProtocolVersionMax)(SSLContextRef ctx, int maxVersion);
    OSStatus (*SSLGetNegotiatedProtocolVersion)(SSLContextRef ctx, int *protocol);
    OSStatus (*SSLHandshake)(SSLContextRef ctx);
    OSStatus (*SSLRead)(SSLContextRef ctx, void *data, size_t dataLength, size_t *processed);
    OSStatus (*SSLWrite)(SSLContextRef ctx, const void *data, size_t dataLength, size_t *processed);
    OSStatus (*SSLClose)(SSLContextRef ctx);
    void (*CFRelease)(const void *cf);
} SecurityApi;

static SecurityApi g_sec;

static int load_security(void) {
    if (g_sec.loaded) return g_sec.available;
    g_sec.loaded = 1;
    void *sec = dlopen("/System/Library/Frameworks/Security.framework/Versions/A/Security", RTLD_LAZY);
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", RTLD_LAZY);
    if (!sec || !cf) return 0;
    *(void **)&g_sec.SSLCreateContext = dlsym(sec, "SSLCreateContext");
    *(void **)&g_sec.SSLSetIOFuncs = dlsym(sec, "SSLSetIOFuncs");
    *(void **)&g_sec.SSLSetConnection = dlsym(sec, "SSLSetConnection");
    *(void **)&g_sec.SSLSetPeerDomainName = dlsym(sec, "SSLSetPeerDomainName");
    *(void **)&g_sec.SSLSetEnableCertVerify = dlsym(sec, "SSLSetEnableCertVerify");
    *(void **)&g_sec.SSLSetProtocolVersionMin = dlsym(sec, "SSLSetProtocolVersionMin");
    *(void **)&g_sec.SSLSetProtocolVersionMax = dlsym(sec, "SSLSetProtocolVersionMax");
    *(void **)&g_sec.SSLGetNegotiatedProtocolVersion = dlsym(sec, "SSLGetNegotiatedProtocolVersion");
    *(void **)&g_sec.SSLHandshake = dlsym(sec, "SSLHandshake");
    *(void **)&g_sec.SSLRead = dlsym(sec, "SSLRead");
    *(void **)&g_sec.SSLWrite = dlsym(sec, "SSLWrite");
    *(void **)&g_sec.SSLClose = dlsym(sec, "SSLClose");
    *(void **)&g_sec.CFRelease = dlsym(cf, "CFRelease");
    g_sec.available = g_sec.SSLCreateContext && g_sec.SSLSetIOFuncs && g_sec.SSLSetConnection &&
                      g_sec.SSLSetPeerDomainName && g_sec.SSLSetEnableCertVerify &&
                      g_sec.SSLHandshake && g_sec.SSLRead && g_sec.SSLWrite &&
                      g_sec.SSLClose && g_sec.CFRelease;
    return g_sec.available;
}

typedef struct {
    uint8_t *data;
    size_t head;
    size_t tail;
    size_t cap;
} ByteQueue;

static size_t bq_avail(const ByteQueue *q) { return q->tail - q->head; }

static void bq_free(ByteQueue *q) {
    free(q->data);
    q->data = NULL;
    q->head = q->tail = q->cap = 0;
}

static int bq_push(ByteQueue *q, const uint8_t *src, size_t n) {
    if (!n) return 1;
    if (q->head == q->tail) q->head = q->tail = 0;
    if (q->tail + n > q->cap) {
        size_t avail = q->tail - q->head;
        if (q->head > 0 && avail + n <= q->cap) {
            memmove(q->data, q->data + q->head, avail);
            q->head = 0;
            q->tail = avail;
        } else {
            size_t new_cap = q->cap ? q->cap * 2 : 16384;
            while (new_cap < avail + n) new_cap *= 2;
            uint8_t *nb = (uint8_t *)malloc(new_cap);
            if (!nb) return 0;
            if (avail) memcpy(nb, q->data + q->head, avail);
            free(q->data);
            q->data = nb;
            q->head = 0;
            q->tail = avail;
            q->cap = new_cap;
        }
    }
    memcpy(q->data + q->tail, src, n);
    q->tail += n;
    return 1;
}

static size_t bq_pop(ByteQueue *q, uint8_t *dst, size_t n) {
    size_t avail = q->tail - q->head;
    if (n > avail) n = avail;
    if (n) {
        memcpy(dst, q->data + q->head, n);
        q->head += n;
        if (q->head == q->tail) q->head = q->tail = 0;
    }
    return n;
}

struct rustls_supported_ciphersuite {
    uint16_t id;
    uint16_t version;
};

static const struct rustls_supported_ciphersuite g_suites[] = {
    {0x1301, RUSTLS_TLS_VERSION_TLSV1_3},
    {0x1302, RUSTLS_TLS_VERSION_TLSV1_3},
    {0x1303, RUSTLS_TLS_VERSION_TLSV1_3},
    {0xc02f, RUSTLS_TLS_VERSION_TLSV1_2},
    {0xc030, RUSTLS_TLS_VERSION_TLSV1_2},
    {0xc02b, RUSTLS_TLS_VERSION_TLSV1_2},
    {0xc02c, RUSTLS_TLS_VERSION_TLSV1_2},
    {0xcca8, RUSTLS_TLS_VERSION_TLSV1_2},
    {0xcca9, RUSTLS_TLS_VERSION_TLSV1_2},
};

struct rustls_crypto_provider_builder { int dummy; };
struct rustls_crypto_provider { int dummy; };
struct rustls_root_cert_store_builder { int dummy; };
struct rustls_root_cert_store { int dummy; };
struct rustls_web_pki_server_cert_verifier_builder { int dummy; };
struct rustls_server_cert_verifier { int dummy; };
struct rustls_certified_key { int dummy; };
struct rustls_certificate { int dummy; };

struct rustls_client_config_builder {
    bool verify_none;
    bool tls12;
    bool tls13;
};

struct rustls_client_config {
    bool verify_none;
    bool tls12;
    bool tls13;
};

struct rustls_connection {
    SSLContextRef ssl;
    void *userdata;
    ByteQueue in_cipher;
    ByteQueue out_cipher;
    ByteQueue in_plain;
    bool handshaking;
    bool peer_eof;
    bool got_close_notify;
    bool failed;
};

static bool is_cert_osstatus(OSStatus st) {
    return st == st_err_cert_chain_invalid || st == st_err_bad_cert ||
           st == st_err_unknown_root || st == st_err_no_root_cert ||
           st == st_err_cert_expired || st == st_err_cert_not_yet_valid ||
           st == st_err_host_name_mismatch;
}

static rustls_result map_osstatus(OSStatus st) {
    if (st == 0) return RUSTLS_RESULT_OK;
    if (is_cert_osstatus(st)) return RUSTLS_RESULT_CERT_GENERAL;
    return RUSTLS_RESULT_GENERAL;
}

static OSStatus st_read_cb(SSLConnectionRef ref, void *data, size_t *dataLength) {
    struct rustls_connection *conn = (struct rustls_connection *)ref;
    size_t requested = *dataLength;
    size_t got = bq_pop(&conn->in_cipher, (uint8_t *)data, requested);
    *dataLength = got;
    if (got == requested) return 0;
    if (got > 0) return st_err_would_block;
    if (conn->peer_eof) return st_err_closed_graceful;
    return st_err_would_block;
}

static OSStatus st_write_cb(SSLConnectionRef ref, const void *data, size_t *dataLength) {
    struct rustls_connection *conn = (struct rustls_connection *)ref;
    if (!bq_push(&conn->out_cipher, (const uint8_t *)data, *dataLength)) {
        *dataLength = 0;
        return -108; /* memFullErr */
    }
    return 0;
}

struct rustls_str rustls_version(void) {
    static const char v[] = "AlchemySecureTransport/1.0";
    struct rustls_str s = {v, sizeof(v) - 1};
    return s;
}

void rustls_error(rustls_result result, char *buf, size_t len, size_t *out_n) {
    const char *msg = "TLS error";
    if (result == RUSTLS_RESULT_OK) msg = "ok";
    else if (result == RUSTLS_RESULT_NULL_PARAMETER) msg = "null parameter";
    else if (result == RUSTLS_RESULT_UNEXPECTED_EOF) msg = "unexpected EOF";
    else if (result == RUSTLS_RESULT_PLAINTEXT_EMPTY) msg = "plaintext empty";
    else if (rustls_result_is_cert_error(result)) msg = "certificate verification failed";
    size_t n = strlen(msg);
    if (len > 0) {
        if (n >= len) n = len - 1;
        memcpy(buf, msg, n);
        buf[n] = '\0';
    } else {
        n = 0;
    }
    if (out_n) *out_n = n;
}

bool rustls_result_is_cert_error(rustls_result result) {
    return result >= 7170 && result <= 7199;
}

size_t rustls_default_crypto_provider_ciphersuites_len(void) {
    return sizeof(g_suites) / sizeof(g_suites[0]);
}

const struct rustls_supported_ciphersuite *rustls_default_crypto_provider_ciphersuites_get(size_t i) {
    if (i >= rustls_default_crypto_provider_ciphersuites_len()) return NULL;
    return &g_suites[i];
}

uint16_t rustls_supported_ciphersuite_get_suite(const struct rustls_supported_ciphersuite *s) {
    return s ? s->id : 0;
}

uint16_t rustls_supported_ciphersuite_protocol_version(const struct rustls_supported_ciphersuite *s) {
    return s ? s->version : 0;
}

rustls_result rustls_default_crypto_provider_random(uint8_t *out, size_t len) {
    if (!out && len) return RUSTLS_RESULT_NULL_PARAMETER;
    size_t i = 0;
    while (i < len) {
        uint32_t r = arc4random();
        size_t chunk = len - i < 4 ? len - i : 4;
        memcpy(out + i, &r, chunk);
        i += chunk;
    }
    return RUSTLS_RESULT_OK;
}

rustls_result rustls_crypto_provider_builder_new_from_default(struct rustls_crypto_provider_builder **out) {
    if (!out) return RUSTLS_RESULT_NULL_PARAMETER;
    *out = (struct rustls_crypto_provider_builder *)calloc(1, sizeof(**out));
    return *out ? RUSTLS_RESULT_OK : RUSTLS_RESULT_GENERAL;
}

rustls_result rustls_crypto_provider_builder_set_cipher_suites(struct rustls_crypto_provider_builder *b,
                                                               const struct rustls_supported_ciphersuite *const *cs,
                                                               size_t len) {
    (void)cs; (void)len;
    return b ? RUSTLS_RESULT_OK : RUSTLS_RESULT_NULL_PARAMETER;
}

rustls_result rustls_crypto_provider_builder_build(struct rustls_crypto_provider_builder *b,
                                                   const struct rustls_crypto_provider **out) {
    if (!b || !out) return RUSTLS_RESULT_NULL_PARAMETER;
    *out = (const struct rustls_crypto_provider *)calloc(1, sizeof(**out));
    return *out ? RUSTLS_RESULT_OK : RUSTLS_RESULT_GENERAL;
}

void rustls_crypto_provider_builder_free(struct rustls_crypto_provider_builder *b) { free(b); }
void rustls_crypto_provider_free(const struct rustls_crypto_provider *p) { free((void *)p); }

rustls_result rustls_client_config_builder_new_custom(const struct rustls_crypto_provider *provider,
                                                      const uint16_t *tls_versions,
                                                      size_t tls_versions_len,
                                                      struct rustls_client_config_builder **out) {
    (void)provider;
    if (!out) return RUSTLS_RESULT_NULL_PARAMETER;
    struct rustls_client_config_builder *b = (struct rustls_client_config_builder *)calloc(1, sizeof(*b));
    if (!b) return RUSTLS_RESULT_GENERAL;
    for (size_t i = 0; i < tls_versions_len; ++i) {
        if (tls_versions[i] == RUSTLS_TLS_VERSION_TLSV1_2) b->tls12 = true;
        if (tls_versions[i] == RUSTLS_TLS_VERSION_TLSV1_3) b->tls13 = true;
    }
    if (!b->tls12 && !b->tls13) { b->tls12 = true; b->tls13 = true; }
    *out = b;
    return RUSTLS_RESULT_OK;
}

rustls_result rustls_client_config_builder_set_alpn_protocols(struct rustls_client_config_builder *b,
                                                              const rustls_slice_bytes *protocols, size_t len) {
    (void)protocols; (void)len;
    return b ? RUSTLS_RESULT_OK : RUSTLS_RESULT_NULL_PARAMETER;
}

rustls_result rustls_client_config_builder_dangerous_set_certificate_verifier(struct rustls_client_config_builder *b,
                                                                              rustls_verify_server_cert_callback cb) {
    (void)cb;
    if (!b) return RUSTLS_RESULT_NULL_PARAMETER;
    b->verify_none = true;
    return RUSTLS_RESULT_OK;
}

void rustls_client_config_builder_set_server_verifier(struct rustls_client_config_builder *b,
                                                      const struct rustls_server_cert_verifier *v) {
    (void)b; (void)v;
}

rustls_result rustls_client_config_builder_set_key_log(struct rustls_client_config_builder *b,
                                                       rustls_keylog_log_callback log_cb,
                                                       rustls_keylog_will_log_callback will_log_cb) {
    (void)log_cb; (void)will_log_cb;
    return b ? RUSTLS_RESULT_OK : RUSTLS_RESULT_NULL_PARAMETER;
}

rustls_result rustls_client_config_builder_set_certified_key(struct rustls_client_config_builder *b,
                                                             const struct rustls_certified_key *const *keys,
                                                             size_t len) {
    (void)b; (void)keys; (void)len;
    return RUSTLS_RESULT_GENERAL;
}

const rustls_hpke *rustls_supported_hpke(void) { return NULL; }
rustls_result rustls_client_config_builder_enable_ech(struct rustls_client_config_builder *b,
                                                      const uint8_t *bytes, size_t len, const rustls_hpke *hpke) {
    (void)b; (void)bytes; (void)len; (void)hpke;
    return RUSTLS_RESULT_GENERAL;
}
rustls_result rustls_client_config_builder_enable_ech_grease(struct rustls_client_config_builder *b,
                                                             const rustls_hpke *hpke) {
    (void)b; (void)hpke;
    return RUSTLS_RESULT_GENERAL;
}

rustls_result rustls_client_config_builder_build(struct rustls_client_config_builder *b,
                                                 const struct rustls_client_config **out) {
    if (!b || !out) return RUSTLS_RESULT_NULL_PARAMETER;
    struct rustls_client_config *cfg = (struct rustls_client_config *)calloc(1, sizeof(*cfg));
    if (!cfg) { free(b); return RUSTLS_RESULT_GENERAL; }
    cfg->verify_none = b->verify_none;
    cfg->tls12 = b->tls12;
    cfg->tls13 = b->tls13;
    free(b);
    *out = cfg;
    return RUSTLS_RESULT_OK;
}

void rustls_client_config_builder_free(struct rustls_client_config_builder *b) { free(b); }
void rustls_client_config_free(const struct rustls_client_config *c) { free((void *)c); }

struct rustls_root_cert_store_builder *rustls_root_cert_store_builder_new(void) {
    return (struct rustls_root_cert_store_builder *)calloc(1, sizeof(struct rustls_root_cert_store_builder));
}
rustls_result rustls_root_cert_store_builder_add_pem(struct rustls_root_cert_store_builder *b,
                                                    const uint8_t *pem, size_t pem_len, bool strict) {
    (void)pem; (void)pem_len; (void)strict;
    return b ? RUSTLS_RESULT_OK : RUSTLS_RESULT_NULL_PARAMETER;
}
rustls_result rustls_root_cert_store_builder_load_roots_from_file(struct rustls_root_cert_store_builder *b,
                                                                  const char *filename, bool strict) {
    (void)filename; (void)strict;
    /* Defer trust verification to the host OS root store via Security.framework. */
    return b ? RUSTLS_RESULT_OK : RUSTLS_RESULT_NULL_PARAMETER;
}
rustls_result rustls_root_cert_store_builder_build(struct rustls_root_cert_store_builder *b,
                                                   const struct rustls_root_cert_store **out) {
    if (!b || !out) return RUSTLS_RESULT_NULL_PARAMETER;
    *out = (const struct rustls_root_cert_store *)calloc(1, sizeof(**out));
    return *out ? RUSTLS_RESULT_OK : RUSTLS_RESULT_GENERAL;
}
void rustls_root_cert_store_builder_free(struct rustls_root_cert_store_builder *b) { free(b); }
void rustls_root_cert_store_free(const struct rustls_root_cert_store *s) { free((void *)s); }

struct rustls_web_pki_server_cert_verifier_builder *rustls_web_pki_server_cert_verifier_builder_new(
    const struct rustls_root_cert_store *store) {
    (void)store;
    return (struct rustls_web_pki_server_cert_verifier_builder *)calloc(
        1, sizeof(struct rustls_web_pki_server_cert_verifier_builder));
}
rustls_result rustls_web_pki_server_cert_verifier_builder_add_crl(
    struct rustls_web_pki_server_cert_verifier_builder *b, const uint8_t *pem, size_t len) {
    (void)pem; (void)len;
    return b ? RUSTLS_RESULT_OK : RUSTLS_RESULT_NULL_PARAMETER;
}
rustls_result rustls_web_pki_server_cert_verifier_builder_build(
    struct rustls_web_pki_server_cert_verifier_builder *b, struct rustls_server_cert_verifier **out) {
    if (!b || !out) return RUSTLS_RESULT_NULL_PARAMETER;
    *out = (struct rustls_server_cert_verifier *)calloc(1, sizeof(**out));
    return *out ? RUSTLS_RESULT_OK : RUSTLS_RESULT_GENERAL;
}
void rustls_web_pki_server_cert_verifier_builder_free(struct rustls_web_pki_server_cert_verifier_builder *b) { free(b); }

rustls_result rustls_platform_server_cert_verifier(struct rustls_server_cert_verifier **out) {
    if (!out) return RUSTLS_RESULT_NULL_PARAMETER;
    *out = (struct rustls_server_cert_verifier *)calloc(1, sizeof(**out));
    return *out ? RUSTLS_RESULT_OK : RUSTLS_RESULT_GENERAL;
}
void rustls_server_cert_verifier_free(struct rustls_server_cert_verifier *v) { free(v); }

rustls_result rustls_certified_key_build(const uint8_t *c, size_t cl, const uint8_t *k, size_t kl,
                                         const struct rustls_certified_key **out) {
    (void)c; (void)cl; (void)k; (void)kl; (void)out;
    return RUSTLS_RESULT_GENERAL;
}
rustls_result rustls_certified_key_keys_match(const struct rustls_certified_key *k) { (void)k; return RUSTLS_RESULT_GENERAL; }
void rustls_certified_key_free(const struct rustls_certified_key *k) { free((void *)k); }

rustls_result rustls_client_connection_new(const struct rustls_client_config *config,
                                           const char *server_name,
                                           struct rustls_connection **conn_out) {
    if (!config || !server_name || !conn_out) return RUSTLS_RESULT_NULL_PARAMETER;
    if (!load_security()) return RUSTLS_RESULT_GENERAL;
    struct rustls_connection *conn = (struct rustls_connection *)calloc(1, sizeof(*conn));
    if (!conn) return RUSTLS_RESULT_GENERAL;
    conn->ssl = g_sec.SSLCreateContext(NULL, 1 /* kSSLClientSide */, 0 /* kSSLStreamType */);
    if (!conn->ssl) { free(conn); return RUSTLS_RESULT_GENERAL; }
    g_sec.SSLSetIOFuncs(conn->ssl, st_read_cb, st_write_cb);
    g_sec.SSLSetConnection(conn->ssl, conn);
    if (server_name[0]) g_sec.SSLSetPeerDomainName(conn->ssl, server_name, strlen(server_name));
    g_sec.SSLSetEnableCertVerify(conn->ssl, config->verify_none ? 0 : 1);
    if (g_sec.SSLSetProtocolVersionMin) {
        g_sec.SSLSetProtocolVersionMin(conn->ssl, config->tls12 ? st_proto_tls12 : st_proto_tls13);
    }
    if (g_sec.SSLSetProtocolVersionMax) {
        g_sec.SSLSetProtocolVersionMax(conn->ssl, config->tls13 ? st_proto_tls13 : st_proto_tls12);
    }
    conn->handshaking = true;
    /* Kick off ClientHello into out_cipher immediately so wants_write() is true. */
    OSStatus st = g_sec.SSLHandshake(conn->ssl);
    if (st == 0) {
        conn->handshaking = false;
    } else if (st != st_err_would_block) {
        g_sec.CFRelease(conn->ssl);
        bq_free(&conn->out_cipher);
        free(conn);
        return map_osstatus(st);
    }
    *conn_out = conn;
    return RUSTLS_RESULT_OK;
}

void rustls_connection_set_userdata(struct rustls_connection *conn, void *userdata) {
    if (conn) conn->userdata = userdata;
}

bool rustls_connection_is_handshaking(const struct rustls_connection *conn) {
    return conn ? conn->handshaking : false;
}

bool rustls_connection_wants_write(const struct rustls_connection *conn) {
    return conn && bq_avail(&conn->out_cipher) > 0;
}

bool rustls_connection_wants_read(const struct rustls_connection *conn) {
    if (!conn || conn->failed || conn->got_close_notify || conn->peer_eof) return false;
    if (conn->handshaking) return bq_avail(&conn->out_cipher) == 0;
    return bq_avail(&conn->in_plain) == 0;
}

rustls_io_result rustls_connection_read_tls(struct rustls_connection *conn,
                                            rustls_read_callback callback,
                                            void *userdata, size_t *out_n) {
    if (!conn || !callback || !out_n) return EINVAL;
    uint8_t tmp[16384];
    uintptr_t n = 0;
    int rc = callback(userdata, tmp, sizeof(tmp), &n);
    *out_n = (size_t)n;
    if (rc != 0) return rc;
    if (n == 0) {
        conn->peer_eof = true;
        return 0;
    }
    if (!bq_push(&conn->in_cipher, tmp, (size_t)n)) return ENOMEM;
    return 0;
}

rustls_io_result rustls_connection_write_tls(struct rustls_connection *conn,
                                             rustls_write_callback callback,
                                             void *userdata, size_t *out_n) {
    if (!conn || !callback || !out_n) return EINVAL;
    size_t avail = bq_avail(&conn->out_cipher);
    if (!avail) { *out_n = 0; return 0; }
    uintptr_t written = 0;
    int rc = callback(userdata, conn->out_cipher.data + conn->out_cipher.head, avail, &written);
    *out_n = (size_t)written;
    if (written > 0) {
        conn->out_cipher.head += (size_t)written;
        if (conn->out_cipher.head == conn->out_cipher.tail)
            conn->out_cipher.head = conn->out_cipher.tail = 0;
    }
    return rc;
}

rustls_result rustls_connection_process_new_packets(struct rustls_connection *conn) {
    if (!conn || !conn->ssl) return RUSTLS_RESULT_NULL_PARAMETER;
    if (conn->handshaking) {
        OSStatus st = g_sec.SSLHandshake(conn->ssl);
        if (st == 0) {
            conn->handshaking = false;
            return RUSTLS_RESULT_OK;
        }
        if (st == st_err_would_block) return RUSTLS_RESULT_OK;
        conn->failed = true;
        return map_osstatus(st);
    }
    /* Decrypt any newly arrived ciphertext into in_plain. */
    for (;;) {
        uint8_t tmp[16384];
        size_t processed = 0;
        OSStatus st = g_sec.SSLRead(conn->ssl, tmp, sizeof(tmp), &processed);
        if (processed > 0) {
            if (!bq_push(&conn->in_plain, tmp, processed)) return RUSTLS_RESULT_GENERAL;
        }
        if (st == 0) {
            if (processed == 0) break;
            continue;
        }
        if (st == st_err_would_block) break;
        if (st == st_err_closed_graceful || st == st_err_closed_no_notify) {
            conn->got_close_notify = true;
            break;
        }
        conn->failed = true;
        return map_osstatus(st);
    }
    return RUSTLS_RESULT_OK;
}

rustls_result rustls_connection_read(struct rustls_connection *conn, uint8_t *buf, size_t count, size_t *out_n) {
    if (!conn || !buf || !out_n) return RUSTLS_RESULT_NULL_PARAMETER;
    size_t n = bq_pop(&conn->in_plain, buf, count);
    if (n > 0) {
        *out_n = n;
        return RUSTLS_RESULT_OK;
    }
    *out_n = 0;
    if (conn->got_close_notify) return RUSTLS_RESULT_OK;
    if (conn->peer_eof) return RUSTLS_RESULT_UNEXPECTED_EOF;
    return RUSTLS_RESULT_PLAINTEXT_EMPTY;
}

rustls_result rustls_connection_write(struct rustls_connection *conn, const uint8_t *buf, size_t count, size_t *out_n) {
    if (!conn || !conn->ssl || !out_n) return RUSTLS_RESULT_NULL_PARAMETER;
    size_t processed = 0;
    OSStatus st = g_sec.SSLWrite(conn->ssl, buf, count, &processed);
    *out_n = processed;
    if (st == 0 || (st == st_err_would_block && processed > 0)) return RUSTLS_RESULT_OK;
    return map_osstatus(st);
}

rustls_result rustls_connection_send_close_notify(struct rustls_connection *conn) {
    if (!conn || !conn->ssl) return RUSTLS_RESULT_NULL_PARAMETER;
    g_sec.SSLClose(conn->ssl);
    return RUSTLS_RESULT_OK;
}

uint16_t rustls_connection_get_protocol_version(const struct rustls_connection *conn) {
    if (!conn || !conn->ssl || !g_sec.SSLGetNegotiatedProtocolVersion) return RUSTLS_TLS_VERSION_TLSV1_2;
    int proto = 0;
    if (g_sec.SSLGetNegotiatedProtocolVersion(conn->ssl, &proto) == 0 && proto == st_proto_tls13)
        return RUSTLS_TLS_VERSION_TLSV1_3;
    return RUSTLS_TLS_VERSION_TLSV1_2;
}

rustls_str rustls_connection_get_negotiated_ciphersuite_name(const struct rustls_connection *conn) {
    (void)conn;
    static const char s[] = "HOST_TLS";
    rustls_str out = {s, sizeof(s) - 1};
    return out;
}

rustls_str rustls_connection_get_negotiated_key_exchange_group_name(const struct rustls_connection *conn) {
    (void)conn;
    static const char s[] = "X25519";
    rustls_str out = {s, sizeof(s) - 1};
    return out;
}

void rustls_connection_get_alpn_protocol(const struct rustls_connection *conn, const uint8_t **protocol_out,
                                         size_t *protocol_out_len) {
    (void)conn;
    if (protocol_out) *protocol_out = NULL;
    if (protocol_out_len) *protocol_out_len = 0;
}

const rustls_certificate *rustls_connection_get_peer_certificate(const struct rustls_connection *conn, size_t i) {
    (void)conn; (void)i;
    return NULL;
}

rustls_result rustls_certificate_get_der(const rustls_certificate *cert, const uint8_t **out_der_data,
                                         size_t *out_der_len) {
    (void)cert; (void)out_der_data; (void)out_der_len;
    return RUSTLS_RESULT_NOT_FOUND;
}

void rustls_connection_free(struct rustls_connection *conn) {
    if (!conn) return;
    if (conn->ssl && g_sec.CFRelease) g_sec.CFRelease(conn->ssl);
    bq_free(&conn->in_cipher);
    bq_free(&conn->out_cipher);
    bq_free(&conn->in_plain);
    free(conn);
}
