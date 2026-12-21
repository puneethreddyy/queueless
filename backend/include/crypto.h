#ifndef CRYPTO_H
#define CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#define QL_SHA256_DIGEST_SIZE 32
#define QL_PASSWORD_ITERATIONS 100000
#define QL_SALT_SIZE 16
#define QL_SESSION_TOKEN_BYTES 32

void ql_sha256(const uint8_t *data, size_t len, uint8_t out[QL_SHA256_DIGEST_SIZE]);
void ql_hmac_sha256(const uint8_t *key, size_t keyLen,
                    const uint8_t *msg, size_t msgLen,
                    uint8_t out[QL_SHA256_DIGEST_SIZE]);
void ql_pbkdf2_sha256(const uint8_t *password, size_t passwordLen,
                      const uint8_t *salt, size_t saltLen,
                      uint32_t iterations,
                      uint8_t *out, size_t outLen);

int ql_random_bytes(uint8_t *out, size_t len);
void ql_hex_encode(const uint8_t *in, size_t len, char *out, size_t outSize);
int ql_hex_decode(const char *hex, uint8_t *out, size_t expectedBytes);

int ql_constant_time_equals(const uint8_t *a, const uint8_t *b, size_t len);
int ql_secure_str_equals(const char *a, const char *b);

/* High-level QueueLess helpers */
int ql_hash_password(const char *password, char *outFormatted, size_t outSize);
int ql_verify_password(const char *password, const char *storedFormatted);
int ql_generate_session_token(char *rawHexOut, size_t rawHexSize,
                              char *hashHexOut, size_t hashHexSize);
void ql_hash_session_token(const char *rawToken, char *hashHexOut, size_t hashHexSize);
void ql_compute_ticket_signature(const char *secretHex, const char *token,
                                 char *sigOut, size_t sigSize);

#endif
