#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "civetweb.h"
#include "canteen.h"
#include "crypto.h"
#include "database.h"
#include "queue.h"
#ifdef QUEUELESS_USE_PG
#include "pg_util.h"
#endif

#ifdef _WIN32
#include <windows.h>
static CRITICAL_SECTION wsLock;
#else
#include <pthread.h>
static pthread_mutex_t wsLock = PTHREAD_MUTEX_INITIALIZER;
#endif

static volatile sig_atomic_t keepRunning = 1;

static void handleShutdownSignal(int sig)
{
    (void)sig;
    keepRunning = 0;
}

static int equalsIgnoreCase(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a != '\0' && *b != '\0')
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static const char *getAllowedOrigin(void)
{
    const char *origin = getenv("QUEUELESS_ALLOWED_ORIGIN");
    return (origin != NULL && origin[0] != '\0') ? origin : NULL;
}

static int isSecureCookieEnabled(struct mg_connection *conn)
{
    const char *force = getenv("QUEUELESS_SECURE_COOKIES");
    if (force != NULL && strcmp(force, "1") == 0)
        return 1;

    if (conn != NULL)
    {
        const char *proto = mg_get_header(conn, "X-Forwarded-Proto");
        if (proto != NULL && equalsIgnoreCase(proto, "https"))
            return 1;
    }
    return 0;
}

static int isHeadlessMode(void)
{
    const char *v = getenv("QUEUELESS_HEADLESS");
    return v != NULL && strcmp(v, "1") == 0;
}

#define MAX_TOKEN_LEN       32
#define MAX_SERVICE_LEN     24
#define MAX_BODY_LEN        512
#define MAX_WS_CLIENTS      32
#define SESSION_TTL_SECONDS (7 * 24 * 60 * 60)

static char signingSecret[128] = {0};

/* ---------- WebSocket registry ---------- */
static int wsLockInitialized = 0;
static struct mg_connection *wsClients[MAX_WS_CLIENTS];
static unsigned long wsEventVersion = 0;

static void initWsLock(void)
{
    if (!wsLockInitialized)
    {
#ifdef _WIN32
        InitializeCriticalSection(&wsLock);
#endif
        memset(wsClients, 0, sizeof(wsClients));
        wsLockInitialized = 1;
    }
}

static void lockWs(void)
{
    if (!wsLockInitialized) return;
#ifdef _WIN32
    EnterCriticalSection(&wsLock);
#else
    pthread_mutex_lock(&wsLock);
#endif
}

static void unlockWs(void)
{
    if (!wsLockInitialized) return;
#ifdef _WIN32
    LeaveCriticalSection(&wsLock);
#else
    pthread_mutex_unlock(&wsLock);
#endif
}

static int wsConnectHandler(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const char *allowedOrigin = getAllowedOrigin();
    if (allowedOrigin != NULL)
    {
        const char *origin = mg_get_header(conn, "Origin");
        if (origin != NULL && origin[0] != '\0' && strcmp(origin, allowedOrigin) != 0)
            return 1;
    }

    int hasSlot = 0;
    lockWs();
    for (int i = 0; i < MAX_WS_CLIENTS; i++)
    {
        if (wsClients[i] == NULL)
        {
            hasSlot = 1;
            break;
        }
    }
    unlockWs();
    return hasSlot ? 0 : 1;
}

static void wsReadyHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    unsigned long version = 0;
    int stored = 0;

    lockWs();
    for (int i = 0; i < MAX_WS_CLIENTS; i++)
    {
        if (wsClients[i] == NULL)
        {
            wsClients[i] = conn;
            stored = 1;
            break;
        }
    }
    version = wsEventVersion;
    unlockWs();

    if (!stored) return;

    int paused = isServicePaused("general");
    char hello[160];
    int len = snprintf(hello, sizeof(hello),
                       "{\"type\":\"connected\",\"version\":%lu,\"paused\":%s}",
                       version, paused ? "true" : "false");
    if (len > 0)
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, hello, (size_t)len);
}

static int wsDataHandler(struct mg_connection *conn, int bits,
                         char *data, size_t dataLen, void *cbdata)
{
    (void)cbdata;
    int opcode = bits & 0x0F;

    if (opcode == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE)
    {
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, data, dataLen);
        return 0;
    }

    if (opcode == MG_WEBSOCKET_OPCODE_PING)
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_PONG, data, dataLen);

    return 1;
}

static void wsCloseHandler(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    lockWs();
    for (int i = 0; i < MAX_WS_CLIENTS; i++)
    {
        if (wsClients[i] == conn)
            wsClients[i] = NULL;
    }
    unlockWs();
}

static void broadcastQueueEvent(const char *eventName, const char *serviceCode)
{
    const char *safeService =
        (serviceCode != NULL && serviceCode[0] != '\0') ? serviceCode : "general";
    int paused = isServicePaused(safeService);
    char payload[224];

    lockWs();
    wsEventVersion++;
    int len = snprintf(payload, sizeof(payload),
                       "{\"type\":\"queue_updated\",\"event\":\"%s\","
                       "\"service\":\"%s\",\"version\":%lu,\"paused\":%s}",
                       eventName ? eventName : "change",
                       safeService,
                       wsEventVersion,
                       paused ? "true" : "false");

    if (len > 0)
    {
        for (int i = 0; i < MAX_WS_CLIENTS; i++)
        {
            if (wsClients[i] != NULL)
            {
                int written = mg_websocket_write(wsClients[i],
                                                 MG_WEBSOCKET_OPCODE_TEXT,
                                                 payload, (size_t)len);
                if (written <= 0)
                    wsClients[i] = NULL;
            }
        }
    }
    unlockWs();
}

/* ---------- Growable JSON buffer & escaping ---------- */
typedef struct
{
    char *data;
    size_t len;
    size_t cap;
    int failed;
} JsonBuf;

static int jsonBufInit(JsonBuf *buf, size_t initialCap)
{
    buf->data = (char *)malloc(initialCap);
    buf->len = 0;
    buf->cap = buf->data ? initialCap : 0;
    buf->failed = buf->data ? 0 : 1;
    if (buf->data)
        buf->data[0] = '\0';
    return !buf->failed;
}

static void jsonBufFree(JsonBuf *buf)
{
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

static int jsonBufAppendf(JsonBuf *buf, const char *fmt, ...)
{
    if (buf->failed) return 0;

    va_list args;
    va_start(args, fmt);
    int needed = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (needed < 0)
    {
        buf->failed = 1;
        return 0;
    }

    size_t required = buf->len + (size_t)needed + 1;
    if (required > buf->cap)
    {
        size_t newCap = buf->cap ? buf->cap * 2 : 1024;
        while (newCap < required)
            newCap *= 2;
        char *resized = (char *)realloc(buf->data, newCap);
        if (!resized)
        {
            buf->failed = 1;
            return 0;
        }
        buf->data = resized;
        buf->cap = newCap;
    }

    va_start(args, fmt);
    vsnprintf(buf->data + buf->len, (size_t)needed + 1, fmt, args);
    va_end(args);

    buf->len += (size_t)needed;
    return 1;
}

static void jsonEscapeString(const char *src, char *dst, size_t dstSize)
{
    if (dst == NULL || dstSize == 0) return;
    size_t out = 0;
    for (size_t i = 0; src && src[i] != '\0' && out + 2 < dstSize; i++)
    {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\')
        {
            dst[out++] = '\\';
            dst[out++] = (char)c;
        }
        else if (c == '\n')
        {
            dst[out++] = '\\';
            dst[out++] = 'n';
        }
        else if (c == '\r')
        {
            dst[out++] = '\\';
            dst[out++] = 'r';
        }
        else if (c == '\t')
        {
            dst[out++] = '\\';
            dst[out++] = 't';
        }
        else if (c >= 0x20)
        {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
}

/* ---------- HTTP response helpers ---------- */
static int sendJsonWithCookie(struct mg_connection *conn, int statusCode,
                              const char *statusText, const char *body,
                              const char *setCookieHeader)
{
    unsigned long bodyLength = (unsigned long)strlen(body);
    const char *allowedOrigin = getAllowedOrigin();
    char corsHeaders[384] = {0};

    if (allowedOrigin != NULL)
    {
        snprintf(corsHeaders, sizeof(corsHeaders),
                 "Access-Control-Allow-Origin: %s\r\n"
                 "Vary: Origin\r\n"
                 "Access-Control-Allow-Credentials: true\r\n"
                 "Access-Control-Allow-Headers: Content-Type, Authorization, X-Staff-Key\r\n"
                 "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n",
                 allowedOrigin);
    }

    if (setCookieHeader != NULL && setCookieHeader[0] != '\0')
    {
        mg_printf(conn,
                  "HTTP/1.1 %d %s\r\n"
                  "Content-Type: application/json\r\n"
                  "Cache-Control: no-store\r\n"
                  "X-Content-Type-Options: nosniff\r\n"
                  "X-Frame-Options: DENY\r\n"
                  "Referrer-Policy: same-origin\r\n"
                  "%s"
                  "Set-Cookie: %s\r\n"
                  "Content-Length: %lu\r\n"
                  "Connection: close\r\n\r\n"
                  "%s",
                  statusCode, statusText, corsHeaders, setCookieHeader, bodyLength, body);
    }
    else
    {
        mg_printf(conn,
                  "HTTP/1.1 %d %s\r\n"
                  "Content-Type: application/json\r\n"
                  "Cache-Control: no-store\r\n"
                  "X-Content-Type-Options: nosniff\r\n"
                  "X-Frame-Options: DENY\r\n"
                  "Referrer-Policy: same-origin\r\n"
                  "%s"
                  "Content-Length: %lu\r\n"
                  "Connection: close\r\n\r\n"
                  "%s",
                  statusCode, statusText, corsHeaders, bodyLength, body);
    }

    return statusCode;
}

static int sendJson(struct mg_connection *conn, int statusCode,
                    const char *statusText, const char *body)
{
    return sendJsonWithCookie(conn, statusCode, statusText, body, NULL);
}

static int healthHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0 &&
        strcmp(request->request_method, "HEAD") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"status\":\"error\",\"error\":\"GET or HEAD required\"}");
    }

    if (!isDatabaseHealthy())
    {
        return sendJson(conn, 503, "Service Unavailable",
                        "{\"status\":\"degraded\",\"service\":\"queueless\",\"db\":\"error\"}");
    }

    return sendJson(conn, 200, "OK",
                    "{\"status\":\"ok\",\"service\":\"queueless\",\"db\":\"ok\"}");
}

/* ---------- Auth configuration & session helpers ---------- */
static int isRequireAuthEnabled(void)
{
    const char *v = getenv("QUEUELESS_REQUIRE_AUTH");
    return v != NULL && strcmp(v, "1") == 0;
}

static int isStaffKeyConfigured(void)
{
    const char *key = getenv("QUEUELESS_STAFF_KEY");
    return key != NULL && key[0] != '\0';
}

static int isStaffAdminEnvConfigured(void)
{
    const char *email = getenv("QUEUELESS_ADMIN_EMAIL");
    const char *pass = getenv("QUEUELESS_ADMIN_PASSWORD");
    return email != NULL && email[0] != '\0' && pass != NULL && pass[0] != '\0';
}

static int isStaffAuthEnabled(void)
{
    return isStaffKeyConfigured() ||
           isRequireAuthEnabled() ||
           isStaffAdminEnvConfigured() ||
           countStaffUsersInDatabase() > 0;
}

static int extractRawSessionToken(struct mg_connection *conn,
                                  char *out, size_t outSize)
{
    if (out == NULL || outSize < 16) return 0;
    out[0] = '\0';

    const char *auth = mg_get_header(conn, "Authorization");
    if (auth != NULL && strncmp(auth, "Bearer ", 7) == 0)
    {
        const char *tok = auth + 7;
        while (*tok == ' ') tok++;
        if (tok[0] != '\0')
        {
            snprintf(out, outSize, "%s", tok);
            return 1;
        }
    }

    const char *cookie = mg_get_header(conn, "Cookie");
    if (cookie != NULL && cookie[0] != '\0')
    {
        int len = mg_get_cookie(cookie, "ql_session", out, outSize);
        if (len > 0)
            return 1;
    }

    return 0;
}

static int getCurrentUser(struct mg_connection *conn, UserRecord *outUser)
{
    char rawToken[128];
    if (!extractRawSessionToken(conn, rawToken, sizeof(rawToken)))
        return 0;

    char hashHex[QL_SHA256_DIGEST_SIZE * 2 + 1];
    ql_hash_session_token(rawToken, hashHex, sizeof(hashHex));
    memset(rawToken, 0, sizeof(rawToken));

    return findUserBySessionHashInDatabase(hashHex, (long long)time(NULL), outUser);
}

static int hasValidStaffKeyHeader(struct mg_connection *conn)
{
    const char *configuredKey = getenv("QUEUELESS_STAFF_KEY");
    if (configuredKey == NULL || configuredKey[0] == '\0')
        return 0;

    const char *providedKey = mg_get_header(conn, "X-Staff-Key");
    return ql_secure_str_equals(configuredKey, providedKey);
}

static int isCallerStaff(struct mg_connection *conn, char *actorOut, size_t actorSize)
{
    UserRecord user;
    if (getCurrentUser(conn, &user) && strcmp(user.role, "staff") == 0)
    {
        if (actorOut) snprintf(actorOut, actorSize, "%s", user.email);
        return 1;
    }

    if (hasValidStaffKeyHeader(conn))
    {
        if (actorOut) snprintf(actorOut, actorSize, "staff_key");
        return 1;
    }

    return 0;
}

static int requireStaffAuth(struct mg_connection *conn, char *actorOut, size_t actorSize)
{
    if (!isStaffAuthEnabled())
    {
        UserRecord user;
        if (getCurrentUser(conn, &user))
        {
            if (actorOut) snprintf(actorOut, actorSize, "%s", user.email);
        }
        else if (actorOut)
        {
            snprintf(actorOut, actorSize, "staff_local");
        }
        return 1;
    }

    if (isCallerStaff(conn, actorOut, actorSize))
        return 1;

    appendAuditLog("unauthorized", "auth_failed", "", "", "Rejected staff API request");
    sendJson(conn, 401, "Unauthorized",
             "{\"success\":false,\"authRequired\":true,"
             "\"error\":\"Staff sign-in or X-Staff-Key required\"}");
    return 0;
}

/* ---------- Request extraction & validation helpers ---------- */
static int readRequestBody(struct mg_connection *conn, char *body, size_t maxLen)
{
    int totalRead = 0;
    int bytesRead;

    while ((size_t)totalRead < maxLen &&
           (bytesRead = mg_read(conn, body + totalRead,
                                maxLen - (size_t)totalRead)) > 0)
    {
        totalRead += bytesRead;
    }

    if ((size_t)totalRead == maxLen)
    {
        char extraByte;
        if (mg_read(conn, &extraByte, 1) > 0)
            return -1;
    }

    body[totalRead] = '\0';
    return totalRead;
}

static int extractJsonStringField(const char *body, const char *fieldName,
                                  char *out, size_t outSize)
{
    char needle[48];
    int nLen = snprintf(needle, sizeof(needle), "\"%s\"", fieldName);
    if (nLen <= 0) return 0;

    const char *key = body;
    while ((key = strstr(key, needle)) != NULL)
    {
        const char *p = key + (size_t)nLen;
        while (*p != '\0' && isspace((unsigned char)*p)) p++;
        if (*p == ':')
        {
            p++;
            while (*p != '\0' && isspace((unsigned char)*p)) p++;
            if (*p != '"') return 0;
            p++;

            size_t i = 0;
            while (*p != '\0' && *p != '"')
            {
                if (*p == '\\' && p[1] != '\0')
                {
                    p++;
                }
                if (i + 1 >= outSize)
                    return -2;
                out[i++] = *p++;
            }
            if (*p != '"') return 0;
            out[i] = '\0';
            return i > 0 ? 1 : 0;
        }
        key += (size_t)nLen;
    }
    return 0;
}

static int extractJsonIntField(const char *body, const char *fieldName,
                               int *outValue)
{
    char needle[48];
    int nLen = snprintf(needle, sizeof(needle), "\"%s\"", fieldName);
    if (nLen <= 0) return 0;

    const char *key = body;
    while ((key = strstr(key, needle)) != NULL)
    {
        const char *p = key + (size_t)nLen;
        while (*p != '\0' && isspace((unsigned char)*p)) p++;
        if (*p == ':')
        {
            p++;
            while (*p != '\0' && isspace((unsigned char)*p)) p++;
            if (!isdigit((unsigned char)*p)) return -1;
            errno = 0;
            char *endPtr = NULL;
            long val = strtol(p, &endPtr, 10);
            if (errno == ERANGE || endPtr == p || val <= 0 || val > INT_MAX)
                return -1;
            *outValue = (int)val;
            return 1;
        }
        key += (size_t)nLen;
    }
    return 0;
}

static void toLowerAscii(char *str)
{
    for (int i = 0; str && str[i] != '\0'; i++)
        str[i] = (char)tolower((unsigned char)str[i]);
}

static int parseTokenWithService(const char *token,
                                 ServiceInfo *outService,
                                 int *outSeq)
{
    if (token == NULL || outService == NULL || outSeq == NULL)
        return 0;

    if (!isupper((unsigned char)token[0]) || !isupper((unsigned char)token[1]))
        return 0;

    char prefix[8];
    prefix[0] = token[0];
    prefix[1] = token[1];
    prefix[2] = '\0';

    if (!findServiceByPrefix(prefix, outService))
        return 0;

    const char *digits = token + 2;
    size_t digitCount = strlen(digits);
    if (digitCount < 3) return 0;

    for (size_t i = 0; i < digitCount; i++)
    {
        if (!isdigit((unsigned char)digits[i]))
            return 0;
    }

    errno = 0;
    char *endPtr = NULL;
    long value = strtol(digits, &endPtr, 10);
    if (errno == ERANGE || endPtr == NULL || *endPtr != '\0' ||
        value <= 0 || value > INT_MAX)
    {
        return 0;
    }

    *outSeq = (int)value;
    return 1;
}

static int parseQueryOrBodyToken(struct mg_connection *conn,
                                 const struct mg_request_info *request,
                                 int allowJsonBody,
                                 ServiceInfo *outService,
                                 int *outSeq,
                                 int *outCounterId)
{
    char token[MAX_TOKEN_LEN] = {0};
    int foundToken = 0;

    if (outCounterId != NULL)
        *outCounterId = 1;

    if (request->query_string != NULL && request->query_string[0] != '\0')
    {
        int varLen = mg_get_var(request->query_string,
                                strlen(request->query_string),
                                "token", token, sizeof(token));
        if (varLen == -2)
        {
            sendJson(conn, 400, "Bad Request",
                     "{\"success\":false,\"error\":\"Invalid token format\"}");
            return 0;
        }
        if (varLen == 0)
        {
            sendJson(conn, 400, "Bad Request",
                     "{\"success\":false,\"error\":\"Token is required\"}");
            return 0;
        }
        if (varLen > 0) foundToken = 1;

        if (outCounterId != NULL)
        {
            char cBuf[12] = {0};
            if (mg_get_var(request->query_string,
                           strlen(request->query_string),
                           "counter", cBuf, sizeof(cBuf)) > 0)
            {
                char *endPtr = NULL;
                long cVal = strtol(cBuf, &endPtr, 10);
                if (endPtr != cBuf && *endPtr == '\0' && cVal >= 1 && cVal <= 10)
                    *outCounterId = (int)cVal;
            }
        }
    }

    if (!foundToken && allowJsonBody)
    {
        char body[MAX_BODY_LEN + 1];
        int len = readRequestBody(conn, body, MAX_BODY_LEN);
        if (len < 0)
        {
            sendJson(conn, 400, "Bad Request",
                     "{\"success\":false,\"error\":\"Request body too large\"}");
            return 0;
        }
        if (len > 0)
        {
            int jrc = extractJsonStringField(body, "token", token, sizeof(token));
            if (jrc == -2)
            {
                sendJson(conn, 400, "Bad Request",
                         "{\"success\":false,\"error\":\"Invalid token format\"}");
                return 0;
            }
            if (jrc > 0) foundToken = 1;

            if (outCounterId != NULL)
            {
                int cVal = 0;
                if (extractJsonIntField(body, "counter", &cVal) == 1 &&
                    cVal >= 1 && cVal <= 10)
                {
                    *outCounterId = cVal;
                }
            }
        }
    }

    if (!foundToken)
    {
        sendJson(conn, 400, "Bad Request",
                 "{\"success\":false,\"error\":\"Token is required\"}");
        return 0;
    }

    if (!parseTokenWithService(token, outService, outSeq))
    {
        sendJson(conn, 400, "Bad Request",
                 "{\"success\":false,\"error\":\"Invalid token format. Expected format like QL001, CN001, XR001, AD001, or LB001\"}");
        return 0;
    }

    return 1;
}

static int parseServiceCodeParam(struct mg_connection *conn,
                                 const struct mg_request_info *request,
                                 int allowJsonBody,
                                 char *serviceOut,
                                 size_t serviceOutSize,
                                 int *outIntParam,
                                 const char *intFieldName)
{
    snprintf(serviceOut, serviceOutSize, "general");

    if (request->query_string != NULL && request->query_string[0] != '\0')
    {
        char tmp[MAX_SERVICE_LEN] = {0};
        int varLen = mg_get_var(request->query_string,
                                strlen(request->query_string),
                                "service", tmp, sizeof(tmp));
        if (varLen == -2)
        {
            sendJson(conn, 400, "Bad Request",
                     "{\"success\":false,\"error\":\"Invalid service code\"}");
            return 0;
        }
        if (varLen > 0)
        {
            toLowerAscii(tmp);
            snprintf(serviceOut, serviceOutSize, "%s", tmp);
        }

        if (outIntParam != NULL && intFieldName != NULL)
        {
            char numBuf[16] = {0};
            if (mg_get_var(request->query_string,
                           strlen(request->query_string),
                           intFieldName, numBuf, sizeof(numBuf)) > 0)
            {
                char *endPtr = NULL;
                long val = strtol(numBuf, &endPtr, 10);
                if (endPtr == numBuf || *endPtr != '\0' || val < 1 || val > 100)
                {
                    sendJson(conn, 400, "Bad Request",
                             "{\"success\":false,\"error\":\"Invalid numeric parameter\"}");
                    return 0;
                }
                *outIntParam = (int)val;
            }
        }
    }

    if (allowJsonBody)
    {
        char body[MAX_BODY_LEN + 1];
        int len = readRequestBody(conn, body, MAX_BODY_LEN);
        if (len < 0)
        {
            sendJson(conn, 400, "Bad Request",
                     "{\"success\":false,\"error\":\"Request body too large\"}");
            return 0;
        }
        if (len > 0)
        {
            char tmp[MAX_SERVICE_LEN] = {0};
            int jrc = extractJsonStringField(body, "service", tmp, sizeof(tmp));
            if (jrc > 0)
            {
                toLowerAscii(tmp);
                snprintf(serviceOut, serviceOutSize, "%s", tmp);
            }
            if (outIntParam != NULL && intFieldName != NULL)
            {
                int val = 0;
                int irc = extractJsonIntField(body, intFieldName, &val);
                if (irc == -1)
                {
                    sendJson(conn, 400, "Bad Request",
                             "{\"success\":false,\"error\":\"Invalid numeric parameter\"}");
                    return 0;
                }
                if (irc == 1) *outIntParam = val;
            }
        }
    }

    ServiceInfo svc;
    if (!findServiceByCode(serviceOut, &svc))
    {
        sendJson(conn, 400, "Bad Request",
                 "{\"success\":false,\"error\":\"Unknown service code\"}");
        return 0;
    }

    return 1;
}

static long long getLocalMidnightUnix(void)
{
    time_t now = time(NULL);
    struct tm *lt = localtime(&now);
    if (lt == NULL) return (long long)now;

    struct tm start = *lt;
    start.tm_hour = 0;
    start.tm_min = 0;
    start.tm_sec = 0;
    return (long long)mktime(&start);
}

/* ---------- Auth APIs ---------- */

/* POST /api/auth/register — Disabled: students enter as guest without login; single staff account only */
static int registerHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    appendAuditLog("blocked", "auth_failed", "", "", "Blocked self-registration attempt");
    return sendJson(conn, 403, "Forbidden",
                    "{\"success\":false,\"error\":\"Student signup is disabled. Students enter directly as guest without login; only the single staff account can sign in.\"}");
}

/* POST /api/auth/login — Authenticate user with PBKDF2-HMAC-SHA256 */
static int loginHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    char body[MAX_BODY_LEN + 1];
    int len = readRequestBody(conn, body, MAX_BODY_LEN);
    if (len <= 0)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Email and password are required\"}");
    }

    char email[128] = {0};
    char password[140] = {0};

    if (extractJsonStringField(body, "email", email, sizeof(email)) != 1 ||
        extractJsonStringField(body, "password", password, sizeof(password)) != 1)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Email and password are required\"}");
    }
    toLowerAscii(email);

    UserRecord user;
    char storedHash[192] = {0};
    int found = findUserByEmailInDatabase(email, &user, storedHash, sizeof(storedHash));
    int valid = found && ql_verify_password(password, storedHash);
    memset(password, 0, sizeof(password));
    memset(storedHash, 0, sizeof(storedHash));

    if (!valid)
    {
        appendAuditLog(email, "auth_failed", "", "", "Invalid login credentials");
        return sendJson(conn, 401, "Unauthorized",
                        "{\"success\":false,\"error\":\"Invalid email or password\"}");
    }

    if (strcmp(user.role, "staff") != 0)
    {
        appendAuditLog(email, "auth_failed", "", "", "Non-staff login rejected");
        return sendJson(conn, 403, "Forbidden",
                        "{\"success\":false,\"error\":\"Only the staff account can sign in. Students enter directly as guest.\"}");
    }

    long long now = (long long)time(NULL);
    deleteExpiredSessionsInDatabase(now);

    char rawSession[QL_SESSION_TOKEN_BYTES * 2 + 1];
    char sessionHash[QL_SHA256_DIGEST_SIZE * 2 + 1];
    if (!ql_generate_session_token(rawSession, sizeof(rawSession),
                                   sessionHash, sizeof(sessionHash)) ||
        !createSessionInDatabase(sessionHash, user.id, now, now + SESSION_TTL_SECONDS))
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not create session\"}");
    }

    appendAuditLog(user.email, "login", "", "", user.role);

    char escName[180], escEmail[260];
    jsonEscapeString(user.name, escName, sizeof(escName));
    jsonEscapeString(user.email, escEmail, sizeof(escEmail));

    char cookieHeader[224];
    snprintf(cookieHeader, sizeof(cookieHeader),
             "ql_session=%s; Path=/; HttpOnly; SameSite=Strict%s; Max-Age=%d",
             rawSession,
             isSecureCookieEnabled(conn) ? "; Secure" : "",
             SESSION_TTL_SECONDS);

    char response[768];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"sessionToken\":\"%s\","
             "\"user\":{\"id\":%d,\"name\":\"%s\",\"email\":\"%s\",\"role\":\"%s\"}}",
             rawSession, user.id, escName, escEmail, user.role);

    memset(rawSession, 0, sizeof(rawSession));
    return sendJsonWithCookie(conn, 200, "OK", response, cookieHeader);
}

/* POST /api/auth/logout */
static int logoutHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    UserRecord user;
    int hadUser = getCurrentUser(conn, &user);

    char rawToken[128];
    if (extractRawSessionToken(conn, rawToken, sizeof(rawToken)))
    {
        char hashHex[QL_SHA256_DIGEST_SIZE * 2 + 1];
        ql_hash_session_token(rawToken, hashHex, sizeof(hashHex));
        memset(rawToken, 0, sizeof(rawToken));
        deleteSessionInDatabase(hashHex);
    }

    if (hadUser)
        appendAuditLog(user.email, "logout", "", "", "Signed out");

    char clearCookie[128];
    snprintf(clearCookie, sizeof(clearCookie),
             "ql_session=; Path=/; HttpOnly; SameSite=Strict%s; Max-Age=0",
             isSecureCookieEnabled(conn) ? "; Secure" : "");

    return sendJsonWithCookie(conn, 200, "OK",
                              "{\"success\":true,\"message\":\"Signed out\"}",
                              clearCookie);
}

/* GET /api/auth/me — Current user + their own tokens */
static int meHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");
    }

    UserRecord user;
    if (!getCurrentUser(conn, &user))
    {
        return sendJson(conn, 401, "Unauthorized",
                        "{\"success\":false,\"error\":\"Not signed in\"}");
    }

    char escName[180], escEmail[260];
    jsonEscapeString(user.name, escName, sizeof(escName));
    jsonEscapeString(user.email, escEmail, sizeof(escEmail));

    JsonBuf json;
    if (!jsonBufInit(&json, 1024))
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory error\"}");
    }

    jsonBufAppendf(&json,
                   "{\"success\":true,\"user\":{\"id\":%d,\"name\":\"%s\","
                   "\"email\":\"%s\",\"role\":\"%s\"},\"myTokens\":[",
                   user.id, escName, escEmail, user.role);

    ServiceInfo svcList[MAX_SERVICES];
    int svcCount = 0;
    getServiceList(svcList, MAX_SERVICES, &svcCount);

    Student *snapshot = (Student *)malloc(sizeof(Student) * MAX_STUDENTS);
    int emitted = 0;
    if (snapshot != NULL)
    {
        for (int s = 0; s < svcCount; s++)
        {
            int count = 0, paused = 0;
            if (getServiceQueueSnapshot(svcList[s].code, snapshot, MAX_STUDENTS,
                                        &count, &paused, NULL, NULL) != QUEUE_OK)
                continue;

            for (int i = count - 1; i >= 0 && emitted < 20; i--)
            {
                if (snapshot[i].ownerUserId != user.id) continue;
                if (emitted > 0) jsonBufAppendf(&json, ",");

                const char *st = snapshot[i].active == TOKEN_WAITING ? "waiting"
                               : snapshot[i].active == TOKEN_SERVED ? "served"
                               : snapshot[i].active == TOKEN_SKIPPED ? "skipped"
                               : "cancelled";

                char sig[16];
                ql_compute_ticket_signature(signingSecret, snapshot[i].token,
                                            sig, sizeof(sig));
                jsonBufAppendf(&json,
                               "{\"token\":\"%s\",\"service\":\"%s\","
                               "\"status\":\"%s\",\"verifyCode\":\"%s\"}",
                               snapshot[i].token, svcList[s].code, st, sig);
                emitted++;
            }
        }
        free(snapshot);
    }

    jsonBufAppendf(&json, "]}");
    if (json.failed)
    {
        jsonBufFree(&json);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Format error\"}");
    }

    sendJson(conn, 200, "OK", json.data);
    jsonBufFree(&json);
    return 1;
}

/* ---------- Public / Student Queue APIs ---------- */

static int servicesHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");
    }

    ServiceInfo list[MAX_SERVICES];
    int svcCount = 0;
    if (getServiceList(list, MAX_SERVICES, &svcCount) != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not load services\"}");
    }

    Student *snapshot = (Student *)malloc(sizeof(Student) * MAX_STUDENTS);
    if (snapshot == NULL)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory allocation failed\"}");
    }

    JsonBuf json;
    if (!jsonBufInit(&json, 2048))
    {
        free(snapshot);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory allocation failed\"}");
    }

    jsonBufAppendf(&json,
                   "{\"success\":true,\"requireAuth\":%s,\"staffAuthRequired\":%s,\"staffKeyEnabled\":%s,\"services\":[",
                   isRequireAuthEnabled() ? "true" : "false",
                   isStaffAuthEnabled() ? "true" : "false",
                   isStaffKeyConfigured() ? "true" : "false");

    for (int i = 0; i < svcCount; i++)
    {
        if (i > 0) jsonBufAppendf(&json, ",");

        int rowCount = 0, paused = 0;
        WaitEstimateInfo est;
        getServiceQueueSnapshot(list[i].code, snapshot, MAX_STUDENTS,
                                &rowCount, &paused, NULL, &est);

        int waiting = 0, served = 0, skipped = 0;
        for (int j = 0; j < rowCount; j++)
        {
            if (snapshot[j].active == TOKEN_WAITING) waiting++;
            else if (snapshot[j].active == TOKEN_SERVED) served++;
            else if (snapshot[j].active == TOKEN_SKIPPED) skipped++;
        }

        int nextWait = computeEstimatedWaitMinutes(waiting, &est);
        jsonBufAppendf(&json,
                       "{\"code\":\"%s\",\"prefix\":\"%s\",\"name\":\"%s\","
                       "\"description\":\"%s\",\"paused\":%s,"
                       "\"activeCounters\":%d,\"waiting\":%d,\"skipped\":%d,\"served\":%d,"
                       "\"baseAvgMinutes\":%d,\"avgMinutes\":%.1f,"
                       "\"estimateSource\":\"%s\",\"sampleCount\":%d,"
                       "\"nextWaitMinutes\":%d}",
                       list[i].code, list[i].prefix, list[i].name,
                       list[i].description, paused ? "true" : "false",
                       est.activeCounters, waiting, skipped, served,
                       est.baseAvgMinutes, est.avgMinutes,
                       est.isHistorical ? "historical" : "baseline",
                       est.sampleCount, nextWait);
    }

    jsonBufAppendf(&json, "]}");
    free(snapshot);

    if (json.failed)
    {
        jsonBufFree(&json);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not format services\"}");
    }

    sendJson(conn, 200, "OK", json.data);
    jsonBufFree(&json);
    return 1;
}

static int joinHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    UserRecord user;
    int signedIn = getCurrentUser(conn, &user);
    if (isRequireAuthEnabled() && !signedIn)
    {
        return sendJson(conn, 401, "Unauthorized",
                        "{\"success\":false,\"error\":\"Please sign in to join a queue\"}");
    }

    if (isRequireAuthEnabled() && signedIn && strcmp(user.role, "staff") == 0)
    {
        return sendJson(conn, 403, "Forbidden",
                        "{\"success\":false,\"error\":\"Staff accounts cannot join queues as students\"}");
    }

    char serviceCode[MAX_SERVICE_LEN];
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode), NULL, NULL))
    {
        return 1;
    }

    ServiceInfo svc;
    findServiceByCode(serviceCode, &svc);

    Student created;
    int peopleAhead = 0, estimatedWait = 0;
    WaitEstimateInfo est;
    int rc = createServiceTokenWithOwner(serviceCode, signedIn ? user.id : 0,
                                         &created, &peopleAhead,
                                         &estimatedWait, &est);

    if (rc == QUEUE_PAUSED)
    {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "{\"success\":false,\"service\":\"%s\",\"paused\":true,"
                 "\"error\":\"Queue for %s is currently paused by staff\"}",
                 serviceCode, svc.name);
        return sendJson(conn, 503, "Service Unavailable", msg);
    }
    if (rc == QUEUE_FULL)
        return sendJson(conn, 409, "Conflict",
                        "{\"success\":false,\"error\":\"Queue is full\"}");
    if (rc != QUEUE_OK)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not create token\"}");

    char sig[16];
    ql_compute_ticket_signature(signingSecret, created.token, sig, sizeof(sig));
    appendAuditLog(signedIn ? user.email : "anonymous", "join", svc.code,
                   created.token, "Joined queue");

    char response[480];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"service\":\"%s\",\"serviceName\":\"%s\",\"prefix\":\"%s\","
             "\"status\":\"waiting\",\"peopleAhead\":%d,"
             "\"estimatedWait\":%d,\"activeCounters\":%d,"
             "\"avgMinutes\":%.1f,\"estimateSource\":\"%s\","
             "\"sampleCount\":%d,\"paused\":false,"
             "\"verifyCode\":\"%s\"}",
             created.token, created.serviceSeq,
             svc.code, svc.name, svc.prefix,
             peopleAhead, estimatedWait, est.activeCounters,
             est.avgMinutes, est.isHistorical ? "historical" : "baseline",
             est.sampleCount, sig);

    broadcastQueueEvent("join", svc.code);
    return sendJson(conn, 200, "OK", response);
}

static int statusHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");
    }

    ServiceInfo svc;
    int seq = 0;
    if (!parseQueryOrBodyToken(conn, request, 0, &svc, &seq, NULL))
        return 1;

    Student result;
    int peopleAhead = 0, estimatedWait = 0;
    WaitEstimateInfo est;
    int status = getTokenStatusByCode(svc.code, seq, &result,
                                      &peopleAhead, &estimatedWait, &est);
    int paused = isServicePaused(svc.code);

    if (status == QUEUE_NOT_FOUND)
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");

    const char *statusStr = NULL;
    if (status == QUEUE_OK) statusStr = "waiting";
    else if (status == QUEUE_ALREADY_SERVED) statusStr = "served";
    else if (status == QUEUE_ALREADY_CANCELLED) statusStr = "cancelled";
    else if (status == QUEUE_ALREADY_SKIPPED) statusStr = "skipped";
    else
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not read token status\"}");

    /* Strictly isolate student tokens when REQUIRE_AUTH is enabled */
    if (isRequireAuthEnabled())
    {
        char staffActor[128] = {0};
        int callerIsStaff = isCallerStaff(conn, staffActor, sizeof(staffActor));
        UserRecord user;
        int signedIn = getCurrentUser(conn, &user);

        if (!signedIn && !callerIsStaff)
        {
            return sendJson(conn, 401, "Unauthorized",
                            "{\"success\":false,\"error\":\"Please sign in to view token status\"}");
        }

        if (!callerIsStaff &&
            (result.ownerUserId == 0 || user.id != result.ownerUserId))
        {
            appendAuditLog(user.email, "auth_failed", svc.code, result.token,
                           "Blocked status check of another user's token");
            return sendJson(conn, 403, "Forbidden",
                            "{\"success\":false,\"error\":\"You can only view your own token status\"}");
        }
    }

    char sig[16] = {0};
    ql_compute_ticket_signature(signingSecret, result.token, sig, sizeof(sig));

    char response[480];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"service\":\"%s\",\"serviceName\":\"%s\",\"prefix\":\"%s\","
             "\"status\":\"%s\",\"peopleAhead\":%d,\"estimatedWait\":%d,"
             "\"activeCounters\":%d,\"avgMinutes\":%.1f,"
             "\"estimateSource\":\"%s\",\"sampleCount\":%d,"
             "\"counterId\":%d,\"paused\":%s,"
             "\"verifyCode\":\"%s\"}",
             result.token, result.serviceSeq,
             svc.code, svc.name, svc.prefix,
             statusStr,
             status == QUEUE_OK ? peopleAhead : 0,
             status == QUEUE_OK ? estimatedWait : 0,
             est.activeCounters, est.avgMinutes,
             est.isHistorical ? "historical" : "baseline",
             est.sampleCount,
             result.counterId,
             paused ? "true" : "false",
             sig);

    return sendJson(conn, 200, "OK", response);
}

static int cancelHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    ServiceInfo svc;
    int seq = 0;
    if (!parseQueryOrBodyToken(conn, request, 1, &svc, &seq, NULL))
        return 1;

    /* Look up existing record first to enforce ownership */
    Student existing;
    int aheadDummy = 0;
    int stRc = getTokenStatusByCode(svc.code, seq, &existing, &aheadDummy, NULL, NULL);
    if (stRc == QUEUE_NOT_FOUND)
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");

    char staffActor[128] = {0};
    int callerIsStaff = isCallerStaff(conn, staffActor, sizeof(staffActor));
    UserRecord user;
    int signedIn = getCurrentUser(conn, &user);

    if (isRequireAuthEnabled() && !signedIn && !callerIsStaff)
    {
        return sendJson(conn, 401, "Unauthorized",
                        "{\"success\":false,\"error\":\"Please sign in to cancel your token\"}");
    }

    if (existing.ownerUserId > 0 && !callerIsStaff &&
        (!signedIn || user.id != existing.ownerUserId))
    {
        appendAuditLog(signedIn ? user.email : "anonymous", "auth_failed",
                       svc.code, existing.token, "Blocked cancel of another user's token");
        return sendJson(conn, 403, "Forbidden",
                        "{\"success\":false,\"error\":\"Only the token owner or staff can cancel this token\"}");
    }

    Student cancelled;
    memset(&cancelled, 0, sizeof(cancelled));
    int rc = cancelServiceToken(svc.code, seq, &cancelled);

    char response[256];
    if (rc == QUEUE_ALREADY_SERVED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":false,\"token\":\"%s\",\"status\":\"served\","
                 "\"error\":\"Token has already been served\"}",
                 cancelled.token);
        return sendJson(conn, 409, "Conflict", response);
    }
    if (rc == QUEUE_ALREADY_CANCELLED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":false,\"token\":\"%s\",\"status\":\"cancelled\","
                 "\"error\":\"Token is already cancelled\"}",
                 cancelled.token);
        return sendJson(conn, 409, "Conflict", response);
    }
    if (rc != QUEUE_OK)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not cancel token\"}");

    const char *actor = callerIsStaff ? staffActor : (signedIn ? user.email : "anonymous");
    appendAuditLog(actor, "cancel", svc.code, cancelled.token, "Cancelled token");

    if (strcmp(svc.code, "canteen") == 0)
        canteenSyncOrderStatusByToken(cancelled.token, "cancelled", actor, NULL, 0);

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"service\":\"%s\",\"status\":\"cancelled\","
             "\"message\":\"Token cancelled successfully\"}",
             cancelled.token, cancelled.serviceSeq, svc.code);

    broadcastQueueEvent("cancel", svc.code);
    return sendJson(conn, 200, "OK", response);
}

/* GET /api/verify?token=CN001&sig=XXXXXXXX — HMAC-SHA256 ticket verification */
static int verifyHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");
    }

    char token[MAX_TOKEN_LEN] = {0};
    char providedSig[24] = {0};

    if (request->query_string == NULL ||
        mg_get_var(request->query_string, strlen(request->query_string),
                   "token", token, sizeof(token)) <= 0 ||
        mg_get_var(request->query_string, strlen(request->query_string),
                   "sig", providedSig, sizeof(providedSig)) <= 0)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Both token and sig are required\"}");
    }

    ServiceInfo svc;
    int seq = 0;
    if (!parseTokenWithService(token, &svc, &seq))
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Invalid token format\"}");
    }

    for (int i = 0; providedSig[i] != '\0'; i++)
        providedSig[i] = (char)toupper((unsigned char)providedSig[i]);

    char expectedSig[16];
    ql_compute_ticket_signature(signingSecret, token, expectedSig, sizeof(expectedSig));
    int sigValid = ql_secure_str_equals(expectedSig, providedSig);

    Student result;
    int peopleAhead = 0;
    int status = getTokenStatusByCode(svc.code, seq, &result, &peopleAhead, NULL, NULL);

    if (!sigValid || status == QUEUE_NOT_FOUND)
    {
        appendAuditLog("verify", "verify_failed", svc.code, token,
                       !sigValid ? "Invalid ticket signature" : "Token not found");
        return sendJson(conn, 200, "OK",
                        "{\"success\":true,\"valid\":false,\"error\":\"Ticket could not be verified\"}");
    }

    const char *statusStr = status == QUEUE_OK ? "waiting"
                          : status == QUEUE_ALREADY_SERVED ? "served"
                          : status == QUEUE_ALREADY_SKIPPED ? "skipped"
                          : "cancelled";

    char response[320];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"valid\":true,\"token\":\"%s\","
             "\"service\":\"%s\",\"serviceName\":\"%s\","
             "\"status\":\"%s\",\"peopleAhead\":%d,\"counterId\":%d}",
             result.token, svc.code, svc.name,
             statusStr, status == QUEUE_OK ? peopleAhead : 0, result.counterId);

    return sendJson(conn, 200, "OK", response);
}

/* ---------- Staff Operations & Analytics APIs ---------- */

static int queueHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor)))
        return 1;

    char serviceCode[MAX_SERVICE_LEN];
    if (!parseServiceCodeParam(conn, request, 0,
                               serviceCode, sizeof(serviceCode), NULL, NULL))
        return 1;

    Student *snapshot = (Student *)malloc(sizeof(Student) * MAX_STUDENTS);
    if (snapshot == NULL)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory allocation failed\"}");

    int count = 0, paused = 0;
    ServiceInfo svc;
    WaitEstimateInfo est;
    if (getServiceQueueSnapshot(serviceCode, snapshot, MAX_STUDENTS,
                                &count, &paused, &svc, &est) != QUEUE_OK)
    {
        free(snapshot);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not load queue\"}");
    }

    int waitingCount = 0, servedCount = 0, cancelledCount = 0, skippedCount = 0;
    for (int i = 0; i < count; i++)
    {
        if (snapshot[i].active == TOKEN_WAITING) waitingCount++;
        else if (snapshot[i].active == TOKEN_SERVED) servedCount++;
        else if (snapshot[i].active == TOKEN_CANCELLED) cancelledCount++;
        else if (snapshot[i].active == TOKEN_SKIPPED) skippedCount++;
    }

    JsonBuf json;
    if (!jsonBufInit(&json, 2048))
    {
        free(snapshot);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory allocation failed\"}");
    }

    int avgInt = (int)(est.avgMinutes + 0.5);
    if (avgInt < 1) avgInt = 1;

    jsonBufAppendf(&json,
                   "{\"success\":true,\"service\":\"%s\",\"serviceName\":\"%s\","
                   "\"prefix\":\"%s\",\"paused\":%s,\"authRequired\":%s,"
                   "\"avgServiceTime\":%d,\"avgMinutes\":%.1f,"
                   "\"baseAvgMinutes\":%d,\"activeCounters\":%d,"
                   "\"estimateSource\":\"%s\",\"sampleCount\":%d,"
                   "\"counts\":{\"waiting\":%d,\"served\":%d,"
                   "\"cancelled\":%d,\"skipped\":%d,\"total\":%d},",
                   svc.code, svc.name, svc.prefix,
                   paused ? "true" : "false",
                   isStaffAuthEnabled() ? "true" : "false",
                   avgInt, est.avgMinutes,
                   est.baseAvgMinutes, est.activeCounters,
                   est.isHistorical ? "historical" : "baseline",
                   est.sampleCount,
                   waitingCount, servedCount, cancelledCount,
                   skippedCount, count);

    jsonBufAppendf(&json, "\"activeQueue\":[");
    int position = 0;
    for (int i = 0; i < count; i++)
    {
        if (snapshot[i].active != TOKEN_WAITING) continue;
        if (position > 0) jsonBufAppendf(&json, ",");
        int peopleAhead = position;
        int estimatedWait = computeEstimatedWaitMinutes(peopleAhead, &est);
        position++;
        jsonBufAppendf(&json,
                       "{\"number\":%d,\"token\":\"%s\",\"service\":\"%s\","
                       "\"status\":\"waiting\",\"position\":%d,"
                       "\"peopleAhead\":%d,\"estimatedWait\":%d}",
                       snapshot[i].serviceSeq, snapshot[i].token,
                       svc.code, position, peopleAhead, estimatedWait);
    }
    jsonBufAppendf(&json, "],");

    jsonBufAppendf(&json, "\"skipped\":[");
    int emitted = 0;
    for (int i = 0; i < count; i++)
    {
        if (snapshot[i].active != TOKEN_SKIPPED) continue;
        if (emitted > 0) jsonBufAppendf(&json, ",");
        jsonBufAppendf(&json,
                       "{\"number\":%d,\"token\":\"%s\",\"service\":\"%s\",\"status\":\"skipped\"}",
                       snapshot[i].serviceSeq, snapshot[i].token, svc.code);
        emitted++;
    }
    jsonBufAppendf(&json, "],");

    jsonBufAppendf(&json, "\"completed\":[");
    emitted = 0;
    for (int i = count - 1; i >= 0; i--)
    {
        if (snapshot[i].active != TOKEN_SERVED && snapshot[i].active != TOKEN_CANCELLED)
            continue;
        if (emitted > 0) jsonBufAppendf(&json, ",");
        const char *statusStr = snapshot[i].active == TOKEN_SERVED ? "served" : "cancelled";
        jsonBufAppendf(&json,
                       "{\"number\":%d,\"token\":\"%s\",\"service\":\"%s\","
                       "\"status\":\"%s\",\"counterId\":%d}",
                       snapshot[i].serviceSeq, snapshot[i].token,
                       svc.code, statusStr, snapshot[i].counterId);
        emitted++;
    }
    jsonBufAppendf(&json, "]}");
    free(snapshot);

    if (json.failed)
    {
        jsonBufFree(&json);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Format error\"}");
    }

    sendJson(conn, 200, "OK", json.data);
    jsonBufFree(&json);
    return 1;
}

static int callNextHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor)))
        return 1;

    char serviceCode[MAX_SERVICE_LEN];
    int counterId = 1;
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode),
                               &counterId, "counter"))
        return 1;

    Student called;
    int rc = callNextForService(serviceCode, counterId, &called);

    if (rc == QUEUE_EMPTY)
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"No waiting tokens in queue\"}");
    if (rc != QUEUE_OK)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not call next token\"}");

    char det[64];
    snprintf(det, sizeof(det), "Served at Counter %d", called.counterId);
    appendAuditLog(actor, "call_next", serviceCode, called.token, det);

    if (strcmp(serviceCode, "canteen") == 0)
        canteenSyncOrderStatusByToken(called.token, "served", actor, NULL, 0);

    char response[256];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"service\":\"%s\",\"counterId\":%d,\"status\":\"served\","
             "\"message\":\"Now serving %s at Counter %d\"}",
             called.token, called.serviceSeq,
             serviceCode, called.counterId,
             called.token, called.counterId);

    broadcastQueueEvent("call_next", serviceCode);
    return sendJson(conn, 200, "OK", response);
}

static int serveHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor)))
        return 1;

    ServiceInfo svc;
    int seq = 0, counterId = 1;
    if (!parseQueryOrBodyToken(conn, request, 1, &svc, &seq, &counterId))
        return 1;

    Student served;
    memset(&served, 0, sizeof(served));
    int rc = serveServiceToken(svc.code, seq, counterId, &served);

    if (rc == QUEUE_NOT_FOUND)
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");

    char response[256];
    if (rc == QUEUE_ALREADY_SERVED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":false,\"token\":\"%s\",\"status\":\"served\","
                 "\"error\":\"Token has already been served\"}",
                 served.token);
        return sendJson(conn, 409, "Conflict", response);
    }
    if (rc == QUEUE_ALREADY_CANCELLED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":false,\"token\":\"%s\",\"status\":\"cancelled\","
                 "\"error\":\"Cannot serve a cancelled token\"}",
                 served.token);
        return sendJson(conn, 409, "Conflict", response);
    }
    if (rc != QUEUE_OK)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not mark token as served\"}");

    char det[64];
    snprintf(det, sizeof(det), "Served at Counter %d", served.counterId);
    appendAuditLog(actor, "serve", svc.code, served.token, det);

    if (strcmp(svc.code, "canteen") == 0)
        canteenSyncOrderStatusByToken(served.token, "served", actor, NULL, 0);

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"service\":\"%s\",\"counterId\":%d,\"status\":\"served\","
             "\"message\":\"Token marked as served at Counter %d\"}",
             served.token, served.serviceSeq,
             svc.code, served.counterId, served.counterId);

    broadcastQueueEvent("serve", svc.code);
    return sendJson(conn, 200, "OK", response);
}

static int skipHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor)))
        return 1;

    ServiceInfo svc;
    int seq = 0;
    if (!parseQueryOrBodyToken(conn, request, 1, &svc, &seq, NULL))
        return 1;

    Student skipped;
    memset(&skipped, 0, sizeof(skipped));
    int rc = skipServiceToken(svc.code, seq, &skipped);

    if (rc == QUEUE_NOT_FOUND)
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");

    char response[256];
    if (rc == QUEUE_ALREADY_SERVED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":false,\"token\":\"%s\",\"status\":\"served\","
                 "\"error\":\"Cannot skip a served token\"}",
                 skipped.token);
        return sendJson(conn, 409, "Conflict", response);
    }
    if (rc == QUEUE_ALREADY_CANCELLED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":false,\"token\":\"%s\",\"status\":\"cancelled\","
                 "\"error\":\"Cannot skip a cancelled token\"}",
                 skipped.token);
        return sendJson(conn, 409, "Conflict", response);
    }
    if (rc == QUEUE_ALREADY_SKIPPED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":false,\"token\":\"%s\",\"status\":\"skipped\","
                 "\"error\":\"Token is already skipped\"}",
                 skipped.token);
        return sendJson(conn, 409, "Conflict", response);
    }
    if (rc != QUEUE_OK)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not skip token\"}");

    appendAuditLog(actor, "skip", svc.code, skipped.token, "Skipped waiting token");

    if (strcmp(svc.code, "canteen") == 0)
        canteenSyncOrderStatusByToken(skipped.token, "skipped", actor, NULL, 0);

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"service\":\"%s\",\"status\":\"skipped\","
             "\"message\":\"Token skipped\"}",
             skipped.token, skipped.serviceSeq, svc.code);

    broadcastQueueEvent("skip", svc.code);
    return sendJson(conn, 200, "OK", response);
}

static int pauseHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor)))
        return 1;

    char serviceCode[MAX_SERVICE_LEN];
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode), NULL, NULL))
        return 1;

    if (setServicePaused(serviceCode, 1) != QUEUE_OK)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not pause queue\"}");

    appendAuditLog(actor, "pause", serviceCode, "", "Paused queue joins");

    char response[160];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"service\":\"%s\",\"paused\":true,\"message\":\"Queue paused\"}",
             serviceCode);

    broadcastQueueEvent("pause", serviceCode);
    return sendJson(conn, 200, "OK", response);
}

static int resumeHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor)))
        return 1;

    char serviceCode[MAX_SERVICE_LEN];
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode), NULL, NULL))
        return 1;

    if (setServicePaused(serviceCode, 0) != QUEUE_OK)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not resume queue\"}");

    appendAuditLog(actor, "resume", serviceCode, "", "Resumed queue joins");

    char response[160];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"service\":\"%s\",\"paused\":false,\"message\":\"Queue resumed\"}",
             serviceCode);

    broadcastQueueEvent("resume", serviceCode);
    return sendJson(conn, 200, "OK", response);
}

static int countersHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor)))
        return 1;

    char serviceCode[MAX_SERVICE_LEN];
    int activeCounters = 0;
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode),
                               &activeCounters, "counters"))
        return 1;

    if (activeCounters < 1 || activeCounters > 10)
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Counters must be between 1 and 10\"}");

    if (setServiceCounters(serviceCode, activeCounters) != QUEUE_OK)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not update counters\"}");

    char det[64];
    snprintf(det, sizeof(det), "Set active counters to %d", activeCounters);
    appendAuditLog(actor, "counters_updated", serviceCode, "", det);

    char response[192];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"service\":\"%s\",\"activeCounters\":%d,"
             "\"message\":\"Active counters updated\"}",
             serviceCode, activeCounters);

    broadcastQueueEvent("counters_updated", serviceCode);
    return sendJson(conn, 200, "OK", response);
}

/* GET /api/analytics?action=all — Daily analytics + hourly breakdown + audit logs */
static int analyticsHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor)))
        return 1;

    char actionFilter[32] = "all";
    if (request->query_string != NULL && request->query_string[0] != '\0')
    {
        mg_get_var(request->query_string, strlen(request->query_string),
                   "action", actionFilter, sizeof(actionFilter));
    }

    long long midnight = getLocalMidnightUnix();
    int hourlyJoins[24] = {0};
    int hourlyServes[24] = {0};

    int totalWaiting = 0, totalServed = 0, totalCancelled = 0, totalSkipped = 0;
    int joinedToday = 0, servedToday = 0, cancelledToday = 0;

    ServiceInfo svcList[MAX_SERVICES];
    int svcCount = 0;
    getServiceList(svcList, MAX_SERVICES, &svcCount);

    Student *snapshot = (Student *)malloc(sizeof(Student) * MAX_STUDENTS);
    if (snapshot == NULL)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory allocation failed\"}");

    JsonBuf json;
    if (!jsonBufInit(&json, 4096))
    {
        free(snapshot);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory allocation failed\"}");
    }

    JsonBuf svcBuf;
    jsonBufInit(&svcBuf, 1536);

    for (int s = 0; s < svcCount; s++)
    {
        int rowCount = 0, paused = 0;
        WaitEstimateInfo est;
        getServiceQueueSnapshot(svcList[s].code, snapshot, MAX_STUDENTS,
                                &rowCount, &paused, NULL, &est);

        int w = 0, sv = 0, c = 0, sk = 0, jToday = 0, svToday = 0;
        for (int i = 0; i < rowCount; i++)
        {
            if (snapshot[i].active == TOKEN_WAITING) w++;
            else if (snapshot[i].active == TOKEN_SERVED) sv++;
            else if (snapshot[i].active == TOKEN_CANCELLED) c++;
            else if (snapshot[i].active == TOKEN_SKIPPED) sk++;

            if (snapshot[i].joinedAt >= midnight)
            {
                jToday++;
                joinedToday++;
                time_t jt = (time_t)snapshot[i].joinedAt;
                struct tm *lt = localtime(&jt);
                if (lt && lt->tm_hour >= 0 && lt->tm_hour < 24)
                    hourlyJoins[lt->tm_hour]++;

                if (snapshot[i].active == TOKEN_CANCELLED)
                    cancelledToday++;
            }

            if (snapshot[i].active == TOKEN_SERVED && snapshot[i].servedAt >= midnight)
            {
                svToday++;
                servedToday++;
                time_t st = (time_t)snapshot[i].servedAt;
                struct tm *lt = localtime(&st);
                if (lt && lt->tm_hour >= 0 && lt->tm_hour < 24)
                    hourlyServes[lt->tm_hour]++;
            }
        }

        totalWaiting += w;
        totalServed += sv;
        totalCancelled += c;
        totalSkipped += sk;

        if (s > 0) jsonBufAppendf(&svcBuf, ",");
        jsonBufAppendf(&svcBuf,
                       "{\"code\":\"%s\",\"prefix\":\"%s\",\"name\":\"%s\","
                       "\"paused\":%s,\"activeCounters\":%d,"
                       "\"waiting\":%d,\"served\":%d,\"cancelled\":%d,\"skipped\":%d,"
                       "\"joinedToday\":%d,\"servedToday\":%d,"
                       "\"avgMinutes\":%.1f,\"estimateSource\":\"%s\",\"sampleCount\":%d}",
                       svcList[s].code, svcList[s].prefix, svcList[s].name,
                       paused ? "true" : "false", est.activeCounters,
                       w, sv, c, sk, jToday, svToday,
                       est.avgMinutes, est.isHistorical ? "historical" : "baseline",
                       est.sampleCount);
    }
    free(snapshot);

    AuditEntry logs[50];
    int logCount = 0;
    loadAuditLogs(actionFilter, logs, 50, &logCount);

    jsonBufAppendf(&json,
                   "{\"success\":true,\"authRequired\":%s,"
                   "\"summary\":{\"totalWaiting\":%d,\"totalServed\":%d,"
                   "\"totalCancelled\":%d,\"totalSkipped\":%d,"
                   "\"joinedToday\":%d,\"servedToday\":%d,\"cancelledToday\":%d},"
                   "\"services\":[%s],\"hourly\":[",
                   isStaffAuthEnabled() ? "true" : "false",
                   totalWaiting, totalServed, totalCancelled, totalSkipped,
                   joinedToday, servedToday, cancelledToday,
                   svcBuf.data ? svcBuf.data : "");
    jsonBufFree(&svcBuf);

    for (int h = 0; h < 24; h++)
    {
        if (h > 0) jsonBufAppendf(&json, ",");
        jsonBufAppendf(&json, "{\"hour\":%d,\"joins\":%d,\"serves\":%d}",
                       h, hourlyJoins[h], hourlyServes[h]);
    }

    jsonBufAppendf(&json, "],\"auditLogs\":[");
    for (int i = 0; i < logCount; i++)
    {
        if (i > 0) jsonBufAppendf(&json, ",");
        char escActor[260], escAction[80], escDetails[400];
        jsonEscapeString(logs[i].actor, escActor, sizeof(escActor));
        jsonEscapeString(logs[i].action, escAction, sizeof(escAction));
        jsonEscapeString(logs[i].details, escDetails, sizeof(escDetails));

        jsonBufAppendf(&json,
                       "{\"id\":%d,\"createdAt\":%lld,\"actor\":\"%s\","
                       "\"action\":\"%s\",\"service\":\"%s\","
                       "\"token\":\"%s\",\"details\":\"%s\"}",
                       logs[i].id, logs[i].createdAt, escActor, escAction,
                       logs[i].serviceCode, logs[i].token, escDetails);
    }
    jsonBufAppendf(&json, "]}");

    if (json.failed)
    {
        jsonBufFree(&json);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Format error\"}");
    }

    sendJson(conn, 200, "OK", json.data);
    jsonBufFree(&json);
    return 1;
}

/* ---------- Canteen Intelligence APIs (CANTEEN ONLY) ---------- */

static int extractJsonDoubleField(const char *body, const char *fieldName,
                                  double *outValue)
{
    char needle[48];
    int nLen = snprintf(needle, sizeof(needle), "\"%s\"", fieldName);
    if (nLen <= 0) return 0;

    const char *key = body;
    while ((key = strstr(key, needle)) != NULL)
    {
        const char *p = key + (size_t)nLen;
        while (*p != '\0' && isspace((unsigned char)*p)) p++;
        if (*p == ':')
        {
            p++;
            while (*p != '\0' && isspace((unsigned char)*p)) p++;
            if (!isdigit((unsigned char)*p) && *p != '-') return -1;
            char *endPtr = NULL;
            double val = strtod(p, &endPtr);
            if (endPtr == p) return -1;
            *outValue = val;
            return 1;
        }
        key += (size_t)nLen;
    }
    return 0;
}

static int extractJsonBoolOrIntField(const char *body, const char *fieldName,
                                     int *outValue)
{
    char needle[48];
    int nLen = snprintf(needle, sizeof(needle), "\"%s\"", fieldName);
    if (nLen <= 0) return 0;

    const char *key = body;
    while ((key = strstr(key, needle)) != NULL)
    {
        const char *p = key + (size_t)nLen;
        while (*p != '\0' && isspace((unsigned char)*p)) p++;
        if (*p == ':')
        {
            p++;
            while (*p != '\0' && isspace((unsigned char)*p)) p++;
            if (strncmp(p, "true", 4) == 0) { *outValue = 1; return 1; }
            if (strncmp(p, "false", 5) == 0) { *outValue = 0; return 1; }
            if (*p == '1') { *outValue = 1; return 1; }
            if (*p == '0') { *outValue = 0; return 1; }
            return -1;
        }
        key += (size_t)nLen;
    }
    return 0;
}

/* Parse {"items":[{"menuItemId":1,"quantity":2}, ...]} dynamically */
static CanteenOrderRequestItem *parseOrderItemsJson(const char *body, size_t *outCount)
{
    *outCount = 0;
    const char *arr = strstr(body, "\"items\"");
    if (!arr) return NULL;
    arr = strchr(arr, '[');
    if (!arr) return NULL;
    const char *end = strchr(arr, ']');
    if (!end) return NULL;

    size_t cap = 4;
    CanteenOrderRequestItem *list =
        (CanteenOrderRequestItem *)malloc(cap * sizeof(CanteenOrderRequestItem));
    if (!list) return NULL;

    const char *p = arr + 1;
    while (p < end)
    {
        const char *objStart = strchr(p, '{');
        if (!objStart || objStart >= end) break;
        const char *objEnd = strchr(objStart, '}');
        if (!objEnd || objEnd > end) break;

        size_t objLen = (size_t)(objEnd - objStart + 1);
        char *objBuf = (char *)malloc(objLen + 1);
        if (!objBuf) { free(list); *outCount = 0; return NULL; }
        memcpy(objBuf, objStart, objLen);
        objBuf[objLen] = '\0';

        int idVal = 0, qtyVal = 0;
        int gotId = extractJsonIntField(objBuf, "menuItemId", &idVal);
        int gotQty = extractJsonIntField(objBuf, "quantity", &qtyVal);
        free(objBuf);

        if (gotId != 1 || gotQty != 1)
        {
            free(list);
            *outCount = 0;
            return NULL;
        }

        if (*outCount >= cap)
        {
            cap *= 2;
            CanteenOrderRequestItem *tmp = (CanteenOrderRequestItem *)realloc(
                list, cap * sizeof(CanteenOrderRequestItem));
            if (!tmp) { free(list); *outCount = 0; return NULL; }
            list = tmp;
        }
        list[*outCount].menuItemId = idVal;
        list[*outCount].quantity = qtyVal;
        (*outCount)++;

        p = objEnd + 1;
    }

    if (*outCount == 0) { free(list); return NULL; }
    return list;
}

static int canteenMenuHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");

    char *json = canteenBuildMenuJson(0);
    if (!json)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not load canteen menu\"}");

    sendJson(conn, 200, "OK", json);
    free(json);
    return 1;
}

static int canteenOrderHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *request = mg_get_request_info(conn);

    if (strcmp(request->request_method, "GET") == 0)
    {
        char token[MAX_TOKEN_LEN] = {0};
        if (!request->query_string ||
            mg_get_var(request->query_string, strlen(request->query_string),
                       "token", token, sizeof(token)) <= 0)
        {
            return sendJson(conn, 400, "Bad Request",
                            "{\"success\":false,\"error\":\"Token is required\"}");
        }
        ServiceInfo svc;
        int seq = 0;
        if (!parseTokenWithService(token, &svc, &seq) || strcmp(svc.code, "canteen") != 0)
        {
            return sendJson(conn, 400, "Bad Request",
                            "{\"success\":false,\"error\":\"Invalid canteen token format (expected CN001)\"}");
        }
        if (isRequireAuthEnabled())
        {
            Student ownerChk;
            int aheadTmp = 0;
            int stRc = getTokenStatusByCode("canteen", seq, &ownerChk, &aheadTmp, NULL, NULL);
            if (stRc == QUEUE_NOT_FOUND)
                return sendJson(conn, 404, "Not Found",
                                "{\"success\":false,\"error\":\"Canteen order not found\"}");
            char staffActor[128] = {0};
            int callerIsStaff = isCallerStaff(conn, staffActor, sizeof(staffActor));
            UserRecord user;
            int signedIn = getCurrentUser(conn, &user);
            if (!signedIn && !callerIsStaff)
                return sendJson(conn, 401, "Unauthorized",
                                "{\"success\":false,\"error\":\"Please sign in to view order status\"}");
            if (!callerIsStaff && (ownerChk.ownerUserId == 0 || user.id != ownerChk.ownerUserId))
                return sendJson(conn, 403, "Forbidden",
                                "{\"success\":false,\"error\":\"You can only view your own canteen order\"}");
        }
        char sig[16];
        ql_compute_ticket_signature(signingSecret, token, sig, sizeof(sig));
        char *json = canteenBuildOrderStatusJson(token, sig);
        if (!json)
            return sendJson(conn, 404, "Not Found",
                            "{\"success\":false,\"error\":\"Canteen order not found\"}");
        sendJson(conn, 200, "OK", json);
        free(json);
        return 1;
    }

    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET or POST method required\"}");

    UserRecord user;
    int signedIn = getCurrentUser(conn, &user);
    if (isRequireAuthEnabled() && !signedIn)
        return sendJson(conn, 401, "Unauthorized",
                        "{\"success\":false,\"error\":\"Please sign in to place a canteen order\"}");
    if (isRequireAuthEnabled() && signedIn && strcmp(user.role, "staff") == 0)
        return sendJson(conn, 403, "Forbidden",
                        "{\"success\":false,\"error\":\"Staff accounts cannot place student orders\"}");

    char body[4097];
    int len = readRequestBody(conn, body, 4096);
    if (len <= 0)
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Order JSON body is required\"}");

    size_t itemCount = 0;
    CanteenOrderRequestItem *items = parseOrderItemsJson(body, &itemCount);
    if (!items || itemCount == 0)
    {
        free(items);
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Select at least one valid menu item and quantity\"}");
    }

    char token[16] = {0};
    char errMsg[192] = {0};
    int httpCode = canteenPlaceOrder(signedIn ? user.id : 0, items, itemCount,
                                     token, sizeof(token), errMsg, sizeof(errMsg));
    free(items);

    if (httpCode != 200)
    {
        char escErr[256];
        jsonEscapeString(errMsg, escErr, sizeof(escErr));
        char resp[320];
        snprintf(resp, sizeof(resp), "{\"success\":false,\"error\":\"%s\"}", escErr);
        return sendJson(conn, httpCode,
                        httpCode == 409 ? "Conflict" : (httpCode == 503 ? "Service Unavailable" : "Bad Request"),
                        resp);
    }

    appendAuditLog(signedIn ? user.email : "anonymous", "join", "canteen", token, "Placed canteen menu order");
    broadcastQueueEvent("join", "canteen");

    char sig[16];
    ql_compute_ticket_signature(signingSecret, token, sig, sizeof(sig));
    char *json = canteenBuildOrderStatusJson(token, sig);
    if (!json)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Order placed but status unavailable\"}");

    sendJson(conn, 200, "OK", json);
    free(json);
    return 1;
}

static int canteenOrderStatusHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor))) return 1;

    char body[513];
    int len = readRequestBody(conn, body, 512);
    if (len <= 0)
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"JSON body with token and status required\"}");

    char token[MAX_TOKEN_LEN] = {0};
    char newStatus[24] = {0};
    if (extractJsonStringField(body, "token", token, sizeof(token)) != 1 ||
        extractJsonStringField(body, "status", newStatus, sizeof(newStatus)) != 1)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Both token and status are required\"}");
    }

    char errMsg[192] = {0};
    int code = canteenSyncOrderStatusByToken(token, newStatus, actor,
                                             errMsg, sizeof(errMsg));
    if (code != 200)
    {
        char escErr[256];
        jsonEscapeString(errMsg[0] ? errMsg : "Could not update order status", escErr, sizeof(escErr));
        char resp[320];
        snprintf(resp, sizeof(resp), "{\"success\":false,\"error\":\"%s\"}", escErr);
        return sendJson(conn, code, code == 409 ? "Conflict" : (code == 404 ? "Not Found" : "Bad Request"), resp);
    }

    appendAuditLog(actor, newStatus, "canteen", token, "Updated canteen order status");
    broadcastQueueEvent(newStatus, "canteen");

    char resp[192];
    snprintf(resp, sizeof(resp),
             "{\"success\":true,\"token\":\"%s\",\"status\":\"%s\"}",
             token, newStatus);
    return sendJson(conn, 200, "OK", resp);
}

static int canteenDashboardHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor))) return 1;

    char *json = canteenBuildDashboardJson();
    if (!json)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not build canteen dashboard\"}");

    sendJson(conn, 200, "OK", json);
    free(json);
    return 1;
}

static int canteenMetricsHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor))) return 1;

    char *json = canteenBuildMetricsJson();
    if (!json)
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not compute canteen metrics\"}");

    sendJson(conn, 200, "OK", json);
    free(json);
    return 1;
}

static int canteenStationHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor))) return 1;

    char body[257];
    if (readRequestBody(conn, body, 256) <= 0)
        return sendJson(conn, 400, "Bad Request", "{\"success\":false,\"error\":\"JSON body required\"}");

    int id = 0, avail = 1;
    if (extractJsonIntField(body, "id", &id) != 1 ||
        extractJsonBoolOrIntField(body, "available", &avail) != 1)
    {
        return sendJson(conn, 400, "Bad Request", "{\"success\":false,\"error\":\"id and available required\"}");
    }

    char errMsg[128] = {0};
    int code = canteenUpdateStationAvailability(id, avail, errMsg, sizeof(errMsg));
    if (code != 200)
        return sendJson(conn, code, "Not Found", "{\"success\":false,\"error\":\"Station not found\"}");

    appendAuditLog(actor, "station_updated", "canteen", "", avail ? "Station enabled" : "Station unavailable");
    broadcastQueueEvent("station_updated", "canteen");
    return sendJson(conn, 200, "OK", "{\"success\":true}");
}

static int canteenChefHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor))) return 1;

    char body[257];
    if (readRequestBody(conn, body, 256) <= 0)
        return sendJson(conn, 400, "Bad Request", "{\"success\":false,\"error\":\"JSON body required\"}");

    int id = 0, avail = 1, stId = -1;
    if (extractJsonIntField(body, "id", &id) != 1 ||
        extractJsonBoolOrIntField(body, "available", &avail) != 1)
    {
        return sendJson(conn, 400, "Bad Request", "{\"success\":false,\"error\":\"id and available required\"}");
    }
    int parsedSt = 0;
    if (extractJsonIntField(body, "stationId", &parsedSt) == 1)
        stId = parsedSt;

    char errMsg[128] = {0};
    int code = canteenUpdateChef(id, avail, stId, errMsg, sizeof(errMsg));
    if (code != 200)
        return sendJson(conn, code, "Not Found", "{\"success\":false,\"error\":\"Chef not found\"}");

    appendAuditLog(actor, "chef_updated", "canteen", "", avail ? "Chef available" : "Chef unavailable");
    broadcastQueueEvent("chef_updated", "canteen");
    return sendJson(conn, 200, "OK", "{\"success\":true}");
}

static int canteenMenuUpdateHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");

    char actor[128];
    if (!requireStaffAuth(conn, actor, sizeof(actor))) return 1;

    char body[513];
    if (readRequestBody(conn, body, 512) <= 0)
        return sendJson(conn, 400, "Bad Request", "{\"success\":false,\"error\":\"JSON body required\"}");

    CanteenMenuItem upd;
    memset(&upd, 0, sizeof(upd));
    if (extractJsonIntField(body, "id", &upd.id) != 1)
        return sendJson(conn, 400, "Bad Request", "{\"success\":false,\"error\":\"Menu item id required\"}");

    int hasAvail = extractJsonBoolOrIntField(body, "available", &upd.available) == 1;
    int hasPrice = extractJsonDoubleField(body, "price", &upd.price) == 1;
    int hasIndiv = extractJsonDoubleField(body, "individualPrepMin", &upd.individualPrepMin) == 1;
    int hasBatch = extractJsonDoubleField(body, "batchPrepMin", &upd.batchPrepMin) == 1;
    int hasMaxB = extractJsonIntField(body, "maxBatchCapacity", &upd.maxBatchCapacity) == 1;
    int hasExtra = extractJsonDoubleField(body, "extraQtyMin", &upd.extraQtyMin) == 1;
    int hasHold = extractJsonDoubleField(body, "maxBatchHoldMin", &upd.maxBatchHoldMin) == 1;

    char errMsg[128] = {0};
    int code = canteenUpdateMenuItem(&upd, hasAvail, hasPrice, hasIndiv, hasBatch,
                                     hasMaxB, hasExtra, hasHold, errMsg, sizeof(errMsg));
    if (code != 200)
        return sendJson(conn, code, code == 404 ? "Not Found" : "Bad Request",
                        "{\"success\":false,\"error\":\"Could not update menu item\"}");

    appendAuditLog(actor, "menu_updated", "canteen", "", "Updated canteen menu item");
    broadcastQueueEvent("menu_updated", "canteen");
    return sendJson(conn, 200, "OK", "{\"success\":true}");
}

static void seedAdminFromEnv(void)
{
    const char *email = getenv("QUEUELESS_ADMIN_EMAIL");
    const char *password = getenv("QUEUELESS_ADMIN_PASSWORD");
    if (email == NULL || email[0] == '\0' || password == NULL || password[0] == '\0')
        return;

    /* Enforce strictly ONE staff account across the entire platform */
    if (countStaffUsersInDatabase() > 0)
    {
        printf("Single staff account already exists; skipping seed.\n");
        return;
    }

    char lowerEmail[128];
    snprintf(lowerEmail, sizeof(lowerEmail), "%s", email);
    toLowerAscii(lowerEmail);

    UserRecord existing;
    if (findUserByEmailInDatabase(lowerEmail, &existing, NULL, 0))
        return;

    char hash[192];
    if (!ql_hash_password(password, hash, sizeof(hash)))
        return;

    int newId = 0;
    if (createUserInDatabase("Canteen Admin", lowerEmail, hash, "staff",
                             (long long)time(NULL), &newId) == 1)
    {
        printf("Seeded single staff account: %s\n", lowerEmail);
    }
    memset(hash, 0, sizeof(hash));
}

static int resolveListenPort(char *outPort, size_t outSize)
{
    const char *raw = getenv("PORT");
    if (raw == NULL || raw[0] == '\0')
        raw = getenv("QUEUELESS_PORT");
    if (raw == NULL || raw[0] == '\0')
        raw = "8080";

    char *endPtr = NULL;
    errno = 0;
    long val = strtol(raw, &endPtr, 10);
    if (errno != 0 || endPtr == raw || *endPtr != '\0' || val < 1 || val > 65535)
    {
        fprintf(stderr, "Invalid port configuration: %s (expected 1..65535)\n", raw);
        return 0;
    }

    snprintf(outPort, outSize, "%ld", val);
    return 1;
}

int main(void)
{
    /* Flush logs line-by-line for Docker, Render, Railway, and systemd */
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    signal(SIGINT, handleShutdownSignal);
    signal(SIGTERM, handleShutdownSignal);

    if (!initializeQueue())
    {
        fprintf(stderr, "QueueLess database initialization failed!\n");
        return 1;
    }

    if (!initCanteenModule())
    {
        fprintf(stderr, "Canteen intelligence module initialization failed!\n");
        return 1;
    }

    if (!loadOrCreateSigningSecret(signingSecret, sizeof(signingSecret)))
    {
        fprintf(stderr, "Failed to initialize ticket signing secret!\n");
        return 1;
    }

    seedAdminFromEnv();
    initWsLock();

    char port[16];
    if (!resolveListenPort(port, sizeof(port)))
        return 1;

    const char *host = getenv("QUEUELESS_HOST");
    char listenAddr[96];
    if (host != NULL && host[0] != '\0')
        snprintf(listenAddr, sizeof(listenAddr), "%s:%s", host, port);
    else
        snprintf(listenAddr, sizeof(listenAddr), "%s", port);

    const char *staticDir = getenv("QUEUELESS_STATIC_DIR");
    if (staticDir == NULL || staticDir[0] == '\0')
        staticDir = "frontend";

    const char *options[] = {
        "listening_ports", listenAddr,
        "document_root", staticDir,
        "index_files", "index.html",
        "enable_directory_listing", "no",
        NULL
    };

    struct mg_callbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));

    struct mg_context *ctx = mg_start(&callbacks, NULL, options);
    if (ctx == NULL)
    {
        fprintf(stderr, "Failed to start QueueLess server on %s!\n", listenAddr);
        return 1;
    }

    /* Health check API (used by Docker / Render / Railway / uptime monitors) */
    mg_set_request_handler(ctx, "/api/health", healthHandler, NULL);

    /* Auth APIs */
    mg_set_request_handler(ctx, "/api/auth/register", registerHandler, NULL);
    mg_set_request_handler(ctx, "/api/auth/login", loginHandler, NULL);
    mg_set_request_handler(ctx, "/api/auth/logout", logoutHandler, NULL);
    mg_set_request_handler(ctx, "/api/auth/me", meHandler, NULL);

    /* Public / Student APIs */
    mg_set_request_handler(ctx, "/api/services", servicesHandler, NULL);
    mg_set_request_handler(ctx, "/api/join", joinHandler, NULL);
    mg_set_request_handler(ctx, "/api/status", statusHandler, NULL);
    mg_set_request_handler(ctx, "/api/cancel", cancelHandler, NULL);
    mg_set_request_handler(ctx, "/api/verify", verifyHandler, NULL);

    /* Staff Operations & Analytics APIs */
    mg_set_request_handler(ctx, "/api/queue", queueHandler, NULL);
    mg_set_request_handler(ctx, "/api/call-next", callNextHandler, NULL);
    mg_set_request_handler(ctx, "/api/serve", serveHandler, NULL);
    mg_set_request_handler(ctx, "/api/skip", skipHandler, NULL);
    mg_set_request_handler(ctx, "/api/pause", pauseHandler, NULL);
    mg_set_request_handler(ctx, "/api/resume", resumeHandler, NULL);
    mg_set_request_handler(ctx, "/api/service/counters", countersHandler, NULL);
    mg_set_request_handler(ctx, "/api/analytics", analyticsHandler, NULL);

    /* Canteen Intelligence APIs (CANTEEN ONLY) */
    mg_set_request_handler(ctx, "/api/canteen/menu", canteenMenuHandler, NULL);
    mg_set_request_handler(ctx, "/api/canteen/order", canteenOrderHandler, NULL);
    mg_set_request_handler(ctx, "/api/canteen/order/status", canteenOrderStatusHandler, NULL);
    mg_set_request_handler(ctx, "/api/canteen/dashboard", canteenDashboardHandler, NULL);
    mg_set_request_handler(ctx, "/api/canteen/metrics", canteenMetricsHandler, NULL);
    mg_set_request_handler(ctx, "/api/canteen/station", canteenStationHandler, NULL);
    mg_set_request_handler(ctx, "/api/canteen/chef", canteenChefHandler, NULL);
    mg_set_request_handler(ctx, "/api/canteen/menu/update", canteenMenuUpdateHandler, NULL);

    /* Real-time WebSocket endpoint */
    mg_set_websocket_handler(ctx, "/ws",
                             wsConnectHandler,
                             wsReadyHandler,
                             wsDataHandler,
                             wsCloseHandler,
                             NULL);

    int headless = isHeadlessMode();
    printf("\n==============================================\n");
    printf("           QUEUELESS WEB SERVER\n");
    printf("==============================================\n");
    printf("Server Status  : RUNNING\n");
    printf("Bind Address   : %s\n", listenAddr);
#ifdef QUEUELESS_USE_PG
    printf("DB Engine      : PostgreSQL (libpq)\n");
#else
    printf("DB Engine      : SQLite\n");
#endif
    printf("Database Path  : %s\n", getDatabasePath());
    printf("Static Dir     : %s\n", staticDir);
    printf("Health Check   : /api/health\n");
    printf("Staff Auth     : %s\n",
           isStaffAuthEnabled() ? "ENABLED" : "LOCAL DEV MODE");
    printf("Require Login  : %s\n",
           isRequireAuthEnabled() ? "YES" : "OPTIONAL");
    printf("Secure Cookies : %s\n",
           isSecureCookieEnabled(NULL) ? "FORCED" : "AUTO (X-Forwarded-Proto)");
    printf("Mode           : %s\n", headless ? "HEADLESS (SIGTERM/SIGINT)" : "INTERACTIVE");
    printf("==============================================\n");

    if (headless && !isStaffAuthEnabled())
    {
        fprintf(stderr,
                "WARNING: Running headless with NO staff auth configured! "
                "Set QUEUELESS_ADMIN_EMAIL + QUEUELESS_ADMIN_PASSWORD or QUEUELESS_STAFF_KEY.\n");
    }

    if (headless)
    {
        while (keepRunning)
        {
#ifdef _WIN32
            Sleep(200);
#else
            struct timespec ts = { 0, 200000000L };
            nanosleep(&ts, NULL);
#endif
        }
    }
    else
    {
        printf("\nPress ENTER to stop the server...\n");
        fflush(stdout);
        getchar();
    }

    mg_stop(ctx);
#ifdef QUEUELESS_USE_PG
    pgClose();
#endif
    printf("\nQueueLess server stopped gracefully.\n");
    return 0;
}
