#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "civetweb.h"
#include "queue.h"

#ifdef _WIN32
#include <windows.h>
static CRITICAL_SECTION wsLock;
#else
#include <pthread.h>
static pthread_mutex_t wsLock = PTHREAD_MUTEX_INITIALIZER;
#endif

#define MAX_TOKEN_LEN  32
#define MAX_BODY_LEN   256
#define MAX_WS_CLIENTS 32

/* Active WebSocket client registry (kept below default 50 worker threads) */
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
    if (!wsLockInitialized)
        return;
#ifdef _WIN32
    EnterCriticalSection(&wsLock);
#else
    pthread_mutex_lock(&wsLock);
#endif
}

static void unlockWs(void)
{
    if (!wsLockInitialized)
        return;
#ifdef _WIN32
    LeaveCriticalSection(&wsLock);
#else
    pthread_mutex_unlock(&wsLock);
#endif
}

/* Reject new WebSocket connections if all slots are busy */
static int wsConnectHandler(const struct mg_connection *conn, void *cbdata)
{
    (void)conn;
    (void)cbdata;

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

    if (!stored)
        return;

    int paused = isQueuePaused();
    char hello[160];
    int len = snprintf(hello, sizeof(hello),
                       "{\"type\":\"connected\",\"version\":%lu,\"paused\":%s}",
                       version, paused ? "true" : "false");
    if (len > 0)
    {
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, hello, (size_t)len);
    }
}

static int wsDataHandler(struct mg_connection *conn, int bits,
                         char *data, size_t dataLen, void *cbdata)
{
    (void)cbdata;
    int opcode = bits & 0x0F;

    if (opcode == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE)
    {
        /* Echo the close frame to complete the RFC 6455 close handshake cleanly */
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, data, dataLen);
        return 0;
    }

    if (opcode == MG_WEBSOCKET_OPCODE_PING)
    {
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_PONG, data, dataLen);
    }

    /* Keep socket open; clients only listen for server-sent invalidation pings */
    return 1;
}

static void wsCloseHandler(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    /* CivetWeb does not free conn until this returns, keeping broadcasts safe */
    lockWs();
    for (int i = 0; i < MAX_WS_CLIENTS; i++)
    {
        if (wsClients[i] == conn)
        {
            wsClients[i] = NULL;
        }
    }
    unlockWs();
}

/*
 * Broadcast a lightweight invalidation event to all connected browsers.
 * Intentionally excludes queue listings so unauthenticated sockets never leak data.
 */
static void broadcastQueueEvent(const char *eventName)
{
    int paused = isQueuePaused();
    char payload[192];

    lockWs();
    wsEventVersion++;
    int len = snprintf(payload, sizeof(payload),
                       "{\"type\":\"queue_updated\",\"event\":\"%s\","
                       "\"version\":%lu,\"paused\":%s}",
                       eventName ? eventName : "change",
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
                {
                    wsClients[i] = NULL;
                }
            }
        }
    }
    unlockWs();
}

/* ---------- Growable JSON buffer (avoids truncation for /api/queue) ---------- */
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
    if (buf->failed)
        return 0;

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

/* ---------- HTTP response & staff authorization helpers ---------- */
static int sendJson(struct mg_connection *conn, int statusCode,
                    const char *statusText, const char *body)
{
    unsigned long bodyLength = (unsigned long)strlen(body);

    mg_printf(conn,
              "HTTP/1.1 %d %s\r\n"
              "Content-Type: application/json\r\n"
              "Cache-Control: no-store\r\n"
              "Content-Length: %lu\r\n"
              "Connection: close\r\n\r\n"
              "%s",
              statusCode, statusText, bodyLength, body);

    return statusCode;
}

static int isStaffAuthEnabled(void)
{
    const char *key = getenv("QUEUELESS_STAFF_KEY");
    return key != NULL && key[0] != '\0';
}

/* Constant-time string comparison for staff key validation */
static int secureEquals(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
        return 0;

    size_t lenA = strlen(a);
    size_t lenB = strlen(b);
    size_t maxLen = lenA > lenB ? lenA : lenB;
    unsigned char diff = (lenA == lenB) ? 0 : 1;

    for (size_t i = 0; i < maxLen; i++)
    {
        unsigned char ca = i < lenA ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lenB ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }

    return diff == 0;
}

static int isStaffAuthorized(struct mg_connection *conn)
{
    const char *configuredKey = getenv("QUEUELESS_STAFF_KEY");
    if (configuredKey == NULL || configuredKey[0] == '\0')
        return 1;

    const char *providedKey = mg_get_header(conn, "X-Staff-Key");
    return secureEquals(configuredKey, providedKey);
}

static int requireStaffAuth(struct mg_connection *conn)
{
    if (isStaffAuthorized(conn))
        return 1;

    sendJson(conn, 401, "Unauthorized",
             "{\"success\":false,\"authRequired\":true,"
             "\"error\":\"Staff authorization required\"}");
    return 0;
}

/* ---------- Token parsing helpers ---------- */
static int parseTokenString(const char *token, int *outNumber)
{
    if (token == NULL || outNumber == NULL)
        return 0;

    if (token[0] != 'Q' || token[1] != 'L')
        return 0;

    const char *digits = token + 2;
    size_t digitCount = strlen(digits);

    if (digitCount < 3)
        return 0;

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

    *outNumber = (int)value;
    return 1;
}

static int extractTokenFromJsonBody(const char *body, char *out, size_t outSize)
{
    const char *key = strstr(body, "\"token\"");
    if (key == NULL)
        return 0;

    const char *p = key + 7;
    while (*p != '\0' && isspace((unsigned char)*p))
        p++;

    if (*p != ':')
        return 0;
    p++;

    while (*p != '\0' && isspace((unsigned char)*p))
        p++;

    if (*p != '"')
        return 0;
    p++;

    size_t i = 0;
    while (p[i] != '\0' && p[i] != '"')
    {
        if (i + 1 >= outSize)
            return -2;
        out[i] = p[i];
        i++;
    }

    if (p[i] != '"')
        return 0;

    out[i] = '\0';
    return i > 0 ? 1 : 0;
}

static int extractTokenFromRequest(struct mg_connection *conn,
                                   const struct mg_request_info *request,
                                   int allowJsonBody,
                                   char *tokenOut,
                                   size_t tokenOutSize)
{
    tokenOut[0] = '\0';

    if (request->query_string != NULL && request->query_string[0] != '\0')
    {
        int varLen = mg_get_var(request->query_string,
                                strlen(request->query_string),
                                "token", tokenOut, tokenOutSize);

        if (varLen == -2)
            return -1;

        if (varLen == 0)
            return 0;

        if (varLen > 0)
            return 1;
    }

    if (!allowJsonBody)
        return 0;

    char body[MAX_BODY_LEN + 1];
    int totalRead = 0;
    int bytesRead;

    while (totalRead < MAX_BODY_LEN &&
           (bytesRead = mg_read(conn, body + totalRead,
                                (size_t)(MAX_BODY_LEN - totalRead))) > 0)
    {
        totalRead += bytesRead;
    }

    if (totalRead == 0)
        return 0;

    char extraByte;
    if (totalRead == MAX_BODY_LEN && mg_read(conn, &extraByte, 1) > 0)
        return -1;

    body[totalRead] = '\0';

    int jsonRc = extractTokenFromJsonBody(body, tokenOut, tokenOutSize);
    if (jsonRc == -2)
        return -1;

    return jsonRc;
}

/* Shared helper to validate method + extract & parse a token param/body */
static int parseValidatedToken(struct mg_connection *conn,
                               const struct mg_request_info *request,
                               int allowJsonBody,
                               int *outTokenNumber)
{
    char token[MAX_TOKEN_LEN] = {0};
    int extractRc = extractTokenFromRequest(conn, request, allowJsonBody,
                                            token, sizeof(token));

    if (extractRc == 0)
    {
        sendJson(conn, 400, "Bad Request",
                 "{\"success\":false,\"error\":\"Token is required\"}");
        return 0;
    }

    if (extractRc < 0 || !parseTokenString(token, outTokenNumber))
    {
        sendJson(conn, 400, "Bad Request",
                 "{\"success\":false,\"error\":\"Invalid token format. Expected format: QL001\"}");
        return 0;
    }

    return 1;
}

/* ---------- Student APIs ---------- */

/* POST /api/join — Generate a new queue token */
static int joinHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    Student created;
    int peopleAhead = 0;
    int rc = createQueueToken(&created, &peopleAhead);

    if (rc == QUEUE_PAUSED)
    {
        return sendJson(conn, 503, "Service Unavailable",
                        "{\"success\":false,\"paused\":true,"
                        "\"error\":\"Queue is currently paused by staff\"}");
    }

    if (rc == QUEUE_FULL)
    {
        return sendJson(conn, 409, "Conflict",
                        "{\"success\":false,\"error\":\"Queue is full\"}");
    }

    if (rc != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not create token\"}");
    }

    int estimatedWait = peopleAhead * AVG_SERVICE_TIME;
    char response[256];

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"status\":\"waiting\",\"peopleAhead\":%d,"
             "\"estimatedWait\":%d,\"paused\":false}",
             created.token, created.number, peopleAhead, estimatedWait);

    broadcastQueueEvent("join");
    return sendJson(conn, 200, "OK", response);
}

/* GET /api/status?token=QL001 — Check queue status */
static int statusHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");
    }

    int tokenNumber = 0;
    if (!parseValidatedToken(conn, request, 0, &tokenNumber))
        return 1;

    Student result;
    int peopleAhead = 0;
    int status = getQueueStatus(tokenNumber, &result, &peopleAhead);
    int paused = isQueuePaused();

    if (status == QUEUE_NOT_FOUND)
    {
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");
    }

    char response[256];

    if (status == QUEUE_ALREADY_SERVED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
                 "\"status\":\"served\",\"peopleAhead\":0,"
                 "\"estimatedWait\":0,\"paused\":%s}",
                 result.token, result.number, paused ? "true" : "false");
        return sendJson(conn, 200, "OK", response);
    }

    if (status == QUEUE_ALREADY_CANCELLED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
                 "\"status\":\"cancelled\",\"peopleAhead\":0,"
                 "\"estimatedWait\":0,\"paused\":%s}",
                 result.token, result.number, paused ? "true" : "false");
        return sendJson(conn, 200, "OK", response);
    }

    if (status == QUEUE_ALREADY_SKIPPED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
                 "\"status\":\"skipped\",\"peopleAhead\":0,"
                 "\"estimatedWait\":0,\"paused\":%s}",
                 result.token, result.number, paused ? "true" : "false");
        return sendJson(conn, 200, "OK", response);
    }

    if (status != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not read token status\"}");
    }

    int estimatedWait = peopleAhead * AVG_SERVICE_TIME;

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"status\":\"waiting\",\"peopleAhead\":%d,"
             "\"estimatedWait\":%d,\"paused\":%s}",
             result.token, result.number, peopleAhead, estimatedWait,
             paused ? "true" : "false");

    return sendJson(conn, 200, "OK", response);
}

/* POST /api/cancel — Cancel a waiting or skipped queue token */
static int cancelHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    int tokenNumber = 0;
    if (!parseValidatedToken(conn, request, 1, &tokenNumber))
        return 1;

    Student cancelled;
    memset(&cancelled, 0, sizeof(cancelled));

    int rc = cancelQueueToken(tokenNumber, &cancelled);

    if (rc == QUEUE_NOT_FOUND)
    {
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");
    }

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
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not cancel token\"}");
    }

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"status\":\"cancelled\",\"message\":\"Token cancelled successfully\"}",
             cancelled.token, cancelled.number);

    broadcastQueueEvent("cancel");
    return sendJson(conn, 200, "OK", response);
}

/* ---------- Staff Operations APIs ---------- */

/* GET /api/queue — Full queue snapshot for Staff Dashboard */
static int queueHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "GET") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");
    }

    if (!requireStaffAuth(conn))
        return 1;

    Student snapshot[MAX_STUDENTS];
    int count = 0;
    int paused = 0;

    if (getQueueSnapshot(snapshot, MAX_STUDENTS, &count, &paused) != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not load queue\"}");
    }

    int waitingCount = 0;
    int servedCount = 0;
    int cancelledCount = 0;
    int skippedCount = 0;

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
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory allocation failed\"}");
    }

    jsonBufAppendf(&json,
                   "{\"success\":true,\"paused\":%s,\"authRequired\":%s,"
                   "\"avgServiceTime\":%d,"
                   "\"counts\":{\"waiting\":%d,\"served\":%d,"
                   "\"cancelled\":%d,\"skipped\":%d,\"total\":%d},",
                   paused ? "true" : "false",
                   isStaffAuthEnabled() ? "true" : "false",
                   AVG_SERVICE_TIME,
                   waitingCount, servedCount, cancelledCount,
                   skippedCount, count);

    /* Active waiting tokens in queue order */
    jsonBufAppendf(&json, "\"activeQueue\":[");
    int position = 0;
    for (int i = 0; i < count; i++)
    {
        if (snapshot[i].active != TOKEN_WAITING)
            continue;

        if (position > 0)
            jsonBufAppendf(&json, ",");

        int peopleAhead = position;
        int estimatedWait = peopleAhead * AVG_SERVICE_TIME;
        position++;

        jsonBufAppendf(&json,
                       "{\"number\":%d,\"token\":\"%s\",\"status\":\"waiting\","
                       "\"position\":%d,\"peopleAhead\":%d,\"estimatedWait\":%d}",
                       snapshot[i].number, snapshot[i].token,
                       position, peopleAhead, estimatedWait);
    }
    jsonBufAppendf(&json, "],");

    /* Skipped tokens */
    jsonBufAppendf(&json, "\"skipped\":[");
    int emitted = 0;
    for (int i = 0; i < count; i++)
    {
        if (snapshot[i].active != TOKEN_SKIPPED)
            continue;

        if (emitted > 0)
            jsonBufAppendf(&json, ",");

        jsonBufAppendf(&json,
                       "{\"number\":%d,\"token\":\"%s\",\"status\":\"skipped\"}",
                       snapshot[i].number, snapshot[i].token);
        emitted++;
    }
    jsonBufAppendf(&json, "],");

    /* Completed tokens (served + cancelled), most recent first */
    jsonBufAppendf(&json, "\"completed\":[");
    emitted = 0;
    for (int i = count - 1; i >= 0; i--)
    {
        if (snapshot[i].active != TOKEN_SERVED &&
            snapshot[i].active != TOKEN_CANCELLED)
        {
            continue;
        }

        if (emitted > 0)
            jsonBufAppendf(&json, ",");

        const char *statusStr =
            snapshot[i].active == TOKEN_SERVED ? "served" : "cancelled";

        jsonBufAppendf(&json,
                       "{\"number\":%d,\"token\":\"%s\",\"status\":\"%s\"}",
                       snapshot[i].number, snapshot[i].token, statusStr);
        emitted++;
    }
    jsonBufAppendf(&json, "]}");

    if (json.failed)
    {
        jsonBufFree(&json);
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not format queue response\"}");
    }

    sendJson(conn, 200, "OK", json.data);
    jsonBufFree(&json);
    return 1;
}

/* POST /api/call-next — Call the next waiting token and mark it as served */
static int callNextHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    if (!requireStaffAuth(conn))
        return 1;

    Student called;
    int rc = callNextToken(&called);

    if (rc == QUEUE_EMPTY)
    {
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"No waiting tokens in queue\"}");
    }

    if (rc != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not call next token\"}");
    }

    char response[256];

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"status\":\"served\",\"message\":\"Now serving %s\"}",
             called.token, called.number, called.token);

    broadcastQueueEvent("call_next");
    return sendJson(conn, 200, "OK", response);
}

/* POST /api/serve — Mark a specific waiting or skipped token as served */
static int serveHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    if (!requireStaffAuth(conn))
        return 1;

    int tokenNumber = 0;
    if (!parseValidatedToken(conn, request, 1, &tokenNumber))
        return 1;

    Student served;
    memset(&served, 0, sizeof(served));

    int rc = serveQueueToken(tokenNumber, &served);

    if (rc == QUEUE_NOT_FOUND)
    {
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");
    }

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
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not mark token as served\"}");
    }

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"status\":\"served\",\"message\":\"Token marked as served\"}",
             served.token, served.number);

    broadcastQueueEvent("serve");
    return sendJson(conn, 200, "OK", response);
}

/* POST /api/skip — Skip a waiting token */
static int skipHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    if (!requireStaffAuth(conn))
        return 1;

    int tokenNumber = 0;
    if (!parseValidatedToken(conn, request, 1, &tokenNumber))
        return 1;

    Student skipped;
    memset(&skipped, 0, sizeof(skipped));

    int rc = skipQueueToken(tokenNumber, &skipped);

    if (rc == QUEUE_NOT_FOUND)
    {
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");
    }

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
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not skip token\"}");
    }

    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"status\":\"skipped\",\"message\":\"Token skipped\"}",
             skipped.token, skipped.number);

    broadcastQueueEvent("skip");
    return sendJson(conn, 200, "OK", response);
}

/* POST /api/pause — Pause accepting new queue joins */
static int pauseHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    if (!requireStaffAuth(conn))
        return 1;

    if (setQueuePaused(1) != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not pause queue\"}");
    }

    broadcastQueueEvent("pause");
    return sendJson(conn, 200, "OK",
                    "{\"success\":true,\"paused\":true,"
                    "\"message\":\"Queue paused\"}");
}

/* POST /api/resume — Resume accepting new queue joins */
static int resumeHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    if (!requireStaffAuth(conn))
        return 1;

    if (setQueuePaused(0) != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not resume queue\"}");
    }

    broadcastQueueEvent("resume");
    return sendJson(conn, 200, "OK",
                    "{\"success\":true,\"paused\":false,"
                    "\"message\":\"Queue resumed\"}");
}

int main(void)
{
    if (!initializeQueue())
    {
        printf("QueueLess database initialization failed!\n");
        return 1;
    }

    initWsLock();

    const char *port = getenv("QUEUELESS_PORT");
    if (port == NULL || port[0] == '\0')
        port = "8080";

    const char *options[] = {
        "listening_ports", port,
        "document_root", "frontend",
        "index_files", "index.html",
        "enable_directory_listing", "no",
        NULL
    };

    struct mg_callbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));

    struct mg_context *ctx = mg_start(&callbacks, NULL, options);

    if (ctx == NULL)
    {
        printf("Failed to start QueueLess server on port %s!\n", port);
        return 1;
    }

    /* Student API endpoints */
    mg_set_request_handler(ctx, "/api/join", joinHandler, NULL);
    mg_set_request_handler(ctx, "/api/status", statusHandler, NULL);
    mg_set_request_handler(ctx, "/api/cancel", cancelHandler, NULL);

    /* Staff Operations API endpoints */
    mg_set_request_handler(ctx, "/api/queue", queueHandler, NULL);
    mg_set_request_handler(ctx, "/api/call-next", callNextHandler, NULL);
    mg_set_request_handler(ctx, "/api/serve", serveHandler, NULL);
    mg_set_request_handler(ctx, "/api/skip", skipHandler, NULL);
    mg_set_request_handler(ctx, "/api/pause", pauseHandler, NULL);
    mg_set_request_handler(ctx, "/api/resume", resumeHandler, NULL);

    /* Real-time WebSocket endpoint */
    mg_set_websocket_handler(ctx, "/ws",
                             wsConnectHandler,
                             wsReadyHandler,
                             wsDataHandler,
                             wsCloseHandler,
                             NULL);

    printf("\n==============================================\n");
    printf("           QUEUELESS WEB SERVER\n");
    printf("==============================================\n");
    printf("Server Status  : RUNNING\n");
    printf("Student Site   : http://localhost:%s\n", port);
    printf("Staff Panel    : http://localhost:%s/staff.html\n", port);
    printf("Live Updates   : ws://localhost:%s/ws\n", port);
    printf("Staff Auth     : %s\n",
           isStaffAuthEnabled() ? "ENABLED (QUEUELESS_STAFF_KEY)" : "DISABLED (local dev mode)");
    printf("----------------------------------------------\n");
    printf("POST /api/join       GET  /api/status\n");
    printf("POST /api/cancel     GET  /api/queue\n");
    printf("POST /api/call-next  POST /api/serve\n");
    printf("POST /api/skip       POST /api/pause\n");
    printf("POST /api/resume\n");
    printf("==============================================\n");
    printf("\nPress ENTER to stop the server...\n");
    fflush(stdout);

    getchar();

    mg_stop(ctx);

    printf("\nQueueLess server stopped.\n");

    return 0;
}
