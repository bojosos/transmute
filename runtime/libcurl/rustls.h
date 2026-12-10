/* Project-authored (MIT) rustls-ffi C API declarations for Alchemy's guest
 * libcurl runtime (backed by Security.framework SecureTransport at run time). */
#ifndef ALCHEMY_LIBCURL_RUSTLS_H
#define ALCHEMY_LIBCURL_RUSTLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t rustls_result;
typedef int rustls_io_result;

enum {
    RUSTLS_RESULT_OK = 7000,
    RUSTLS_RESULT_IO = 7001,
    RUSTLS_RESULT_NULL_PARAMETER = 7002,
    RUSTLS_RESULT_INVALID_DNS_NAME_ERROR = 7003,
    RUSTLS_RESULT_PANIC = 7004,
    RUSTLS_RESULT_CERTIFICATE_PARSE_ERROR = 7005,
    RUSTLS_RESULT_PRIVATE_KEY_PARSE_ERROR = 7006,
    RUSTLS_RESULT_INSUFFICIENT_SIZE = 7007,
    RUSTLS_RESULT_NOT_FOUND = 7008,
    RUSTLS_RESULT_INVALID_PARAMETER = 7009,
    RUSTLS_RESULT_UNEXPECTED_EOF = 7010,
    RUSTLS_RESULT_PLAINTEXT_EMPTY = 7011,
    RUSTLS_RESULT_CERT_INVALID_ENCODING = 7171,
    RUSTLS_RESULT_CERT_GENERAL = 7175,
    RUSTLS_RESULT_GENERAL = 7200
};

#define RUSTLS_TLS_VERSION_TLSV1_2 0x0303U
#define RUSTLS_TLS_VERSION_TLSV1_3 0x0304U

typedef struct rustls_str {
    const char *data;
    size_t len;
} rustls_str;

typedef struct rustls_slice_bytes {
    const uint8_t *data;
    size_t len;
} rustls_slice_bytes;

typedef struct rustls_certificate rustls_certificate;
typedef struct rustls_certified_key rustls_certified_key;
typedef struct rustls_client_config rustls_client_config;
typedef struct rustls_client_config_builder rustls_client_config_builder;
typedef struct rustls_connection rustls_connection;
typedef struct rustls_crypto_provider rustls_crypto_provider;
typedef struct rustls_crypto_provider_builder rustls_crypto_provider_builder;
typedef struct rustls_hpke rustls_hpke;
typedef struct rustls_root_cert_store rustls_root_cert_store;
typedef struct rustls_root_cert_store_builder rustls_root_cert_store_builder;
typedef struct rustls_server_cert_verifier rustls_server_cert_verifier;
typedef struct rustls_supported_ciphersuite rustls_supported_ciphersuite;
typedef struct rustls_web_pki_server_cert_verifier_builder rustls_web_pki_server_cert_verifier_builder;

typedef struct rustls_verify_server_cert_params {
    rustls_slice_bytes end_entity_cert_der;
    const void *intermediate_certs_der;
    const void *ocsp_response;
    rustls_str server_name;
} rustls_verify_server_cert_params;

typedef int (*rustls_read_callback)(void *userdata, uint8_t *buf, uintptr_t n, uintptr_t *out_n);
typedef int (*rustls_write_callback)(void *userdata, const uint8_t *buf, uintptr_t n, uintptr_t *out_n);
typedef uint32_t (*rustls_verify_server_cert_callback)(void *userdata, const rustls_verify_server_cert_params *params);
typedef void (*rustls_keylog_log_callback)(struct rustls_str label, const uint8_t *client_random,
                                           size_t client_random_len, const uint8_t *secret, size_t secret_len);
typedef void (*rustls_keylog_will_log_callback)(struct rustls_str label);

struct rustls_str rustls_version(void);
void rustls_error(rustls_result result, char *buf, size_t len, size_t *out_n);
bool rustls_result_is_cert_error(rustls_result result);

size_t rustls_default_crypto_provider_ciphersuites_len(void);
const struct rustls_supported_ciphersuite *rustls_default_crypto_provider_ciphersuites_get(size_t i);
uint16_t rustls_supported_ciphersuite_get_suite(const struct rustls_supported_ciphersuite *supported_ciphersuite);
uint16_t rustls_supported_ciphersuite_protocol_version(const struct rustls_supported_ciphersuite *supported_ciphersuite);
rustls_result rustls_default_crypto_provider_random(uint8_t *out, size_t len);

rustls_result rustls_crypto_provider_builder_new_from_default(struct rustls_crypto_provider_builder **builder_out);
rustls_result rustls_crypto_provider_builder_set_cipher_suites(struct rustls_crypto_provider_builder *builder,
                                                               const struct rustls_supported_ciphersuite *const *ciphersuites,
                                                               size_t len);
rustls_result rustls_crypto_provider_builder_build(struct rustls_crypto_provider_builder *builder,
                                                   const struct rustls_crypto_provider **provider_out);
void rustls_crypto_provider_builder_free(struct rustls_crypto_provider_builder *builder);
void rustls_crypto_provider_free(const struct rustls_crypto_provider *provider);

rustls_result rustls_client_config_builder_new_custom(const struct rustls_crypto_provider *provider,
                                                      const uint16_t *tls_versions,
                                                      size_t tls_versions_len,
                                                      struct rustls_client_config_builder **builder_out);
rustls_result rustls_client_config_builder_set_alpn_protocols(struct rustls_client_config_builder *builder,
                                                              const rustls_slice_bytes *protocols,
                                                              size_t len);
rustls_result rustls_client_config_builder_dangerous_set_certificate_verifier(struct rustls_client_config_builder *builder,
                                                                              rustls_verify_server_cert_callback callback);
void rustls_client_config_builder_set_server_verifier(struct rustls_client_config_builder *builder,
                                                      const struct rustls_server_cert_verifier *verifier);
rustls_result rustls_client_config_builder_set_key_log(struct rustls_client_config_builder *builder,
                                                       rustls_keylog_log_callback log_cb,
                                                       rustls_keylog_will_log_callback will_log_cb);
rustls_result rustls_client_config_builder_set_certified_key(struct rustls_client_config_builder *builder,
                                                             const struct rustls_certified_key *const *certified_keys,
                                                             size_t certified_keys_len);
const rustls_hpke *rustls_supported_hpke(void);
rustls_result rustls_client_config_builder_enable_ech(struct rustls_client_config_builder *builder,
                                                      const uint8_t *ech_config_list_bytes,
                                                      size_t ech_config_list_bytes_len,
                                                      const rustls_hpke *hpke);
rustls_result rustls_client_config_builder_enable_ech_grease(struct rustls_client_config_builder *builder,
                                                             const rustls_hpke *hpke);
rustls_result rustls_client_config_builder_build(struct rustls_client_config_builder *builder,
                                                 const struct rustls_client_config **config_out);
void rustls_client_config_builder_free(struct rustls_client_config_builder *builder);
void rustls_client_config_free(const struct rustls_client_config *config);

struct rustls_root_cert_store_builder *rustls_root_cert_store_builder_new(void);
rustls_result rustls_root_cert_store_builder_add_pem(struct rustls_root_cert_store_builder *builder,
                                                    const uint8_t *pem, size_t pem_len, bool strict);
rustls_result rustls_root_cert_store_builder_load_roots_from_file(struct rustls_root_cert_store_builder *builder,
                                                                  const char *filename, bool strict);
rustls_result rustls_root_cert_store_builder_build(struct rustls_root_cert_store_builder *builder,
                                                   const struct rustls_root_cert_store **store_out);
void rustls_root_cert_store_builder_free(struct rustls_root_cert_store_builder *builder);
void rustls_root_cert_store_free(const struct rustls_root_cert_store *store);

struct rustls_web_pki_server_cert_verifier_builder *rustls_web_pki_server_cert_verifier_builder_new(
    const struct rustls_root_cert_store *store);
rustls_result rustls_web_pki_server_cert_verifier_builder_add_crl(
    struct rustls_web_pki_server_cert_verifier_builder *builder,
    const uint8_t *crl_pem, size_t crl_pem_len);
rustls_result rustls_web_pki_server_cert_verifier_builder_build(
    struct rustls_web_pki_server_cert_verifier_builder *builder,
    struct rustls_server_cert_verifier **verifier_out);
void rustls_web_pki_server_cert_verifier_builder_free(struct rustls_web_pki_server_cert_verifier_builder *builder);

rustls_result rustls_platform_server_cert_verifier(struct rustls_server_cert_verifier **verifier_out);
void rustls_server_cert_verifier_free(struct rustls_server_cert_verifier *verifier);

rustls_result rustls_certified_key_build(const uint8_t *cert_chain, size_t cert_chain_len,
                                         const uint8_t *private_key, size_t private_key_len,
                                         const struct rustls_certified_key **certified_key_out);
rustls_result rustls_certified_key_keys_match(const struct rustls_certified_key *key);
void rustls_certified_key_free(const struct rustls_certified_key *key);

rustls_result rustls_client_connection_new(const struct rustls_client_config *config,
                                           const char *server_name,
                                           struct rustls_connection **conn_out);
void rustls_connection_set_userdata(struct rustls_connection *conn, void *userdata);
bool rustls_connection_is_handshaking(const struct rustls_connection *conn);
bool rustls_connection_wants_read(const struct rustls_connection *conn);
bool rustls_connection_wants_write(const struct rustls_connection *conn);
rustls_io_result rustls_connection_read_tls(struct rustls_connection *conn,
                                            rustls_read_callback callback,
                                            void *userdata, size_t *out_n);
rustls_io_result rustls_connection_write_tls(struct rustls_connection *conn,
                                             rustls_write_callback callback,
                                             void *userdata, size_t *out_n);
rustls_result rustls_connection_process_new_packets(struct rustls_connection *conn);
rustls_result rustls_connection_read(struct rustls_connection *conn, uint8_t *buf, size_t count, size_t *out_n);
rustls_result rustls_connection_write(struct rustls_connection *conn, const uint8_t *buf, size_t count, size_t *out_n);
rustls_result rustls_connection_send_close_notify(struct rustls_connection *conn);
uint16_t rustls_connection_get_protocol_version(const struct rustls_connection *conn);
rustls_str rustls_connection_get_negotiated_ciphersuite_name(const struct rustls_connection *conn);
rustls_str rustls_connection_get_negotiated_key_exchange_group_name(const struct rustls_connection *conn);
void rustls_connection_get_alpn_protocol(const struct rustls_connection *conn, const uint8_t **protocol_out,
                                         size_t *protocol_out_len);
const rustls_certificate *rustls_connection_get_peer_certificate(const struct rustls_connection *conn, size_t i);
rustls_result rustls_certificate_get_der(const rustls_certificate *cert, const uint8_t **out_der_data,
                                         size_t *out_der_len);
void rustls_connection_free(struct rustls_connection *conn);

#endif /* ALCHEMY_LIBCURL_RUSTLS_H */
