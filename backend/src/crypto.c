/*
 * Portable cryptographic primitives for QueueLess (zero external deps):
 *   - FIPS 180-4 SHA-256
 *   - RFC 2104 HMAC-SHA256
 *   - RFC 2898 PBKDF2-HMAC-SHA256
 *   - OS CSPRNG (BCryptGenRandom on Windows, /dev/urandom on POSIX)
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypto.h"

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

typedef struct
{
    uint32_t state[8];
    uint64_t bitLen;
    uint8_t buffer[64];
    size_t bufLen;
} Sha256Ctx;

static void sha256Transform(Sha256Ctx *ctx, const uint8_t block[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
    {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++)
    {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (int i = 0; i < 64; i++)
    {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256Init(Sha256Ctx *ctx)
{
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitLen = 0;
    ctx->bufLen = 0;
}

static void sha256Update(Sha256Ctx *ctx, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        ctx->buffer[ctx->bufLen++] = data[i];
        if (ctx->bufLen == 64)
        {
            sha256Transform(ctx, ctx->buffer);
            ctx->bitLen += 512;
            ctx->bufLen = 0;
        }
    }
}

static void sha256Final(Sha256Ctx *ctx, uint8_t out[QL_SHA256_DIGEST_SIZE])
{
    ctx->bitLen += (uint64_t)ctx->bufLen * 8u;
    ctx->buffer[ctx->bufLen++] = 0x80u;

    if (ctx->bufLen > 56)
    {
        while (ctx->bufLen < 64)
            ctx->buffer[ctx->bufLen++] = 0;
        sha256Transform(ctx, ctx->buffer);
        ctx->bufLen = 0;
    }

    while (ctx->bufLen < 56)
        ctx->buffer[ctx->bufLen++] = 0;

    for (int i = 0; i < 8; i++)
    {
        ctx->buffer[56 + i] = (uint8_t)((ctx->bitLen >> (56 - i * 8)) & 0xFFu);
    }

    sha256Transform(ctx, ctx->buffer);

    for (int i = 0; i < 8; i++)
    {
        out[i * 4] = (uint8_t)((ctx->state[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = (uint8_t)((ctx->state[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = (uint8_t)((ctx->state[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = (uint8_t)(ctx->state[i] & 0xFFu);
    }
}

void ql_sha256(const uint8_t *data, size_t len, uint8_t out[QL_SHA256_DIGEST_SIZE])
{
    Sha256Ctx ctx;
    sha256Init(&ctx);
    if (data != NULL && len > 0)
        sha256Update(&ctx, data, len);
    sha256Final(&ctx, out);
}

void ql_hmac_sha256(const uint8_t *key, size_t keyLen,
                    const uint8_t *msg, size_t msgLen,
                    uint8_t out[QL_SHA256_DIGEST_SIZE])
{
    uint8_t keyBlock[64];
    memset(keyBlock, 0, sizeof(keyBlock));

    if (key != NULL && keyLen > 64)
        ql_sha256(key, keyLen, keyBlock);
    else if (key != NULL && keyLen > 0)
        memcpy(keyBlock, key, keyLen);

    uint8_t ipad[64];
    uint8_t opad[64];
    for (int i = 0; i < 64; i++)
    {
        ipad[i] = keyBlock[i] ^ 0x36u;
        opad[i] = keyBlock[i] ^ 0x5cu;
    }

    uint8_t innerHash[QL_SHA256_DIGEST_SIZE];
    Sha256Ctx inner;
    sha256Init(&inner);
    sha256Update(&inner, ipad, 64);
    if (msg != NULL && msgLen > 0)
        sha256Update(&inner, msg, msgLen);
    sha256Final(&inner, innerHash);

    Sha256Ctx outer;
    sha256Init(&outer);
    sha256Update(&outer, opad, 64);
    sha256Update(&outer, innerHash, QL_SHA256_DIGEST_SIZE);
    sha256Final(&outer, out);

    memset(keyBlock, 0, sizeof(keyBlock));
    memset(ipad, 0, sizeof(ipad));
    memset(opad, 0, sizeof(opad));
    memset(innerHash, 0, sizeof(innerHash));
}

void ql_pbkdf2_sha256(const uint8_t *password, size_t passwordLen,
                      const uint8_t *salt, size_t saltLen,
                      uint32_t iterations,
                      uint8_t *out, size_t outLen)
{
    uint32_t blockCount = (uint32_t)((outLen + QL_SHA256_DIGEST_SIZE - 1) /
                                     QL_SHA256_DIGEST_SIZE);

    size_t saltBlockLen = saltLen + 4;
    uint8_t *saltBlock = (uint8_t *)malloc(saltBlockLen);
    if (saltBlock == NULL)
    {
        memset(out, 0, outLen);
        return;
    }
    if (salt != NULL && saltLen > 0)
        memcpy(saltBlock, salt, saltLen);

    for (uint32_t block = 1; block <= blockCount; block++)
    {
        saltBlock[saltLen] = (uint8_t)((block >> 24) & 0xFFu);
        saltBlock[saltLen + 1] = (uint8_t)((block >> 16) & 0xFFu);
        saltBlock[saltLen + 2] = (uint8_t)((block >> 8) & 0xFFu);
        saltBlock[saltLen + 3] = (uint8_t)(block & 0xFFu);

        uint8_t u[QL_SHA256_DIGEST_SIZE];
        uint8_t t[QL_SHA256_DIGEST_SIZE];

        ql_hmac_sha256(password, passwordLen, saltBlock, saltBlockLen, u);
        memcpy(t, u, QL_SHA256_DIGEST_SIZE);

        for (uint32_t iter = 1; iter < iterations; iter++)
        {
            uint8_t nextU[QL_SHA256_DIGEST_SIZE];
            ql_hmac_sha256(password, passwordLen, u, QL_SHA256_DIGEST_SIZE, nextU);
            memcpy(u, nextU, QL_SHA256_DIGEST_SIZE);
            for (size_t k = 0; k < QL_SHA256_DIGEST_SIZE; k++)
                t[k] ^= u[k];
        }

        size_t offset = (size_t)(block - 1) * QL_SHA256_DIGEST_SIZE;
        size_t toCopy = outLen - offset;
        if (toCopy > QL_SHA256_DIGEST_SIZE)
            toCopy = QL_SHA256_DIGEST_SIZE;
        memcpy(out + offset, t, toCopy);
    }

    memset(saltBlock, 0, saltBlockLen);
    free(saltBlock);
}

int ql_random_bytes(uint8_t *out, size_t len)
{
    if (out == NULL || len == 0)
        return 0;

#ifdef _WIN32
    NTSTATUS status = BCryptGenRandom(NULL, out, (ULONG)len,
                                      BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return status == 0;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return 0;

    size_t filled = 0;
    while (filled < len)
    {
        ssize_t n = read(fd, out + filled, len - filled);
        if (n <= 0)
        {
            close(fd);
            return 0;
        }
        filled += (size_t)n;
    }
    close(fd);
    return 1;
#endif
}

void ql_hex_encode(const uint8_t *in, size_t len, char *out, size_t outSize)
{
    static const char HEX[] = "0123456789abcdef";
    if (out == NULL || outSize == 0)
        return;

    size_t maxBytes = (outSize - 1) / 2;
    size_t count = len < maxBytes ? len : maxBytes;
    for (size_t i = 0; i < count; i++)
    {
        out[i * 2] = HEX[(in[i] >> 4) & 0x0Fu];
        out[i * 2 + 1] = HEX[in[i] & 0x0Fu];
    }
    out[count * 2] = '\0';
}

static int hexNibble(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

int ql_hex_decode(const char *hex, uint8_t *out, size_t expectedBytes)
{
    if (hex == NULL || out == NULL)
        return 0;

    if (strlen(hex) != expectedBytes * 2)
        return 0;

    for (size_t i = 0; i < expectedBytes; i++)
    {
        int hi = hexNibble(hex[i * 2]);
        int lo = hexNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

int ql_constant_time_equals(const uint8_t *a, const uint8_t *b, size_t len)
{
    if (a == NULL || b == NULL)
        return 0;

    volatile unsigned char diff = 0;
    for (size_t i = 0; i < len; i++)
        diff |= (unsigned char)(a[i] ^ b[i]);

    return diff == 0;
}

int ql_secure_str_equals(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
        return 0;

    size_t lenA = strlen(a);
    size_t lenB = strlen(b);
    size_t maxLen = lenA > lenB ? lenA : lenB;
    volatile unsigned char diff = (lenA == lenB) ? 0 : 1;

    for (size_t i = 0; i < maxLen; i++)
    {
        unsigned char ca = i < lenA ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lenB ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }

    return diff == 0;
}

/* Format: pbkdf2_sha256$<iterations>$<saltHex>$<hashHex> */
int ql_hash_password(const char *password, char *outFormatted, size_t outSize)
{
    if (password == NULL || outFormatted == NULL || outSize < 128)
        return 0;

    uint8_t salt[QL_SALT_SIZE];
    if (!ql_random_bytes(salt, sizeof(salt)))
        return 0;

    uint8_t derived[QL_SHA256_DIGEST_SIZE];
    ql_pbkdf2_sha256((const uint8_t *)password, strlen(password),
                     salt, sizeof(salt),
                     QL_PASSWORD_ITERATIONS,
                     derived, sizeof(derived));

    char saltHex[QL_SALT_SIZE * 2 + 1];
    char hashHex[QL_SHA256_DIGEST_SIZE * 2 + 1];
    ql_hex_encode(salt, sizeof(salt), saltHex, sizeof(saltHex));
    ql_hex_encode(derived, sizeof(derived), hashHex, sizeof(hashHex));

    int written = snprintf(outFormatted, outSize,
                           "pbkdf2_sha256$%u$%s$%s",
                           (unsigned int)QL_PASSWORD_ITERATIONS,
                           saltHex, hashHex);

    memset(derived, 0, sizeof(derived));
    return written > 0 && (size_t)written < outSize;
}

int ql_verify_password(const char *password, const char *storedFormatted)
{
    if (password == NULL || storedFormatted == NULL)
        return 0;

    if (strncmp(storedFormatted, "pbkdf2_sha256$", 14) != 0)
        return 0;

    const char *iterStart = storedFormatted + 14;
    char *endPtr = NULL;
    unsigned long iterVal = strtoul(iterStart, &endPtr, 10);
    if (endPtr == iterStart || *endPtr != '$' ||
        iterVal < 1000 || iterVal > 1000000)
    {
        return 0;
    }

    const char *saltStart = endPtr + 1;
    const char *hashSep = strchr(saltStart, '$');
    if (hashSep == NULL)
        return 0;

    size_t saltHexLen = (size_t)(hashSep - saltStart);
    if (saltHexLen != QL_SALT_SIZE * 2)
        return 0;

    char saltHex[QL_SALT_SIZE * 2 + 1];
    memcpy(saltHex, saltStart, saltHexLen);
    saltHex[saltHexLen] = '\0';

    const char *hashHex = hashSep + 1;
    uint8_t salt[QL_SALT_SIZE];
    uint8_t expectedHash[QL_SHA256_DIGEST_SIZE];
    if (!ql_hex_decode(saltHex, salt, sizeof(salt)) ||
        !ql_hex_decode(hashHex, expectedHash, sizeof(expectedHash)))
    {
        return 0;
    }

    uint8_t derived[QL_SHA256_DIGEST_SIZE];
    ql_pbkdf2_sha256((const uint8_t *)password, strlen(password),
                     salt, sizeof(salt),
                     (uint32_t)iterVal,
                     derived, sizeof(derived));

    int match = ql_constant_time_equals(derived, expectedHash,
                                        QL_SHA256_DIGEST_SIZE);
    memset(derived, 0, sizeof(derived));
    return match;
}

void ql_hash_session_token(const char *rawToken, char *hashHexOut, size_t hashHexSize)
{
    uint8_t digest[QL_SHA256_DIGEST_SIZE];
    ql_sha256((const uint8_t *)rawToken, rawToken ? strlen(rawToken) : 0, digest);
    ql_hex_encode(digest, sizeof(digest), hashHexOut, hashHexSize);
}

int ql_generate_session_token(char *rawHexOut, size_t rawHexSize,
                              char *hashHexOut, size_t hashHexSize)
{
    if (rawHexSize < QL_SESSION_TOKEN_BYTES * 2 + 1 ||
        hashHexSize < QL_SHA256_DIGEST_SIZE * 2 + 1)
    {
        return 0;
    }

    uint8_t raw[QL_SESSION_TOKEN_BYTES];
    if (!ql_random_bytes(raw, sizeof(raw)))
        return 0;

    ql_hex_encode(raw, sizeof(raw), rawHexOut, rawHexSize);
    ql_hash_session_token(rawHexOut, hashHexOut, hashHexSize);
    memset(raw, 0, sizeof(raw));
    return 1;
}

void ql_compute_ticket_signature(const char *secretHex, const char *token,
                                 char *sigOut, size_t sigSize)
{
    if (sigOut == NULL || sigSize < 9)
        return;

    uint8_t mac[QL_SHA256_DIGEST_SIZE];
    ql_hmac_sha256((const uint8_t *)(secretHex ? secretHex : ""),
                   secretHex ? strlen(secretHex) : 0,
                   (const uint8_t *)(token ? token : ""),
                   token ? strlen(token) : 0,
                   mac);

    char fullHex[QL_SHA256_DIGEST_SIZE * 2 + 1];
    ql_hex_encode(mac, 4, fullHex, sizeof(fullHex));
    for (int i = 0; i < 8; i++)
        sigOut[i] = (char)toupper((unsigned char)fullHex[i]);
    sigOut[8] = '\0';
}
