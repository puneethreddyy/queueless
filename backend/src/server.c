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

#define MAX_TOKEN_LEN   32
#define MAX_SERVICE_LEN 24
#define MAX_BODY_LEN    256
#define MAX_WS_CLIENTS  32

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

    int paused = isServicePaused("general");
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
            wsClients[i] = NULL;
    }
    unlockWs();
}

/* Broadcast lightweight invalidation event (no private queue lists leaked) */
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

/* ---------- Growable JSON buffer ---------- */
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

/* ---------- HTTP response & auth helpers ---------- */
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

/* ---------- Request extraction helpers ---------- */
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
    if (nLen <= 0)
        return 0;

    const char *key = body;
    while ((key = strstr(key, needle)) != NULL)
    {
        const char *p = key + (size_t)nLen;
        while (*p != '\0' && isspace((unsigned char)*p))
            p++;
        if (*p == ':')
        {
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
        key += (size_t)nLen;
    }

    return 0;
}

static int extractJsonIntField(const char *body, const char *fieldName,
                               int *outValue)
{
    char needle[48];
    int nLen = snprintf(needle, sizeof(needle), "\"%s\"", fieldName);
    if (nLen <= 0)
        return 0;

    const char *key = body;
    while ((key = strstr(key, needle)) != NULL)
    {
        const char *p = key + (size_t)nLen;
        while (*p != '\0' && isspace((unsigned char)*p))
            p++;
        if (*p == ':')
        {
            p++;
            while (*p != '\0' && isspace((unsigned char)*p))
                p++;
            if (!isdigit((unsigned char)*p))
                return -1;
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

/* Strictly validate token: 2-letter registered uppercase prefix + 3+ ASCII digits */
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
        if (varLen > 0)
            foundToken = 1;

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
            if (jrc > 0)
                foundToken = 1;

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
            for (int i = 0; tmp[i] != '\0'; i++)
                tmp[i] = (char)tolower((unsigned char)tmp[i]);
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
                for (int i = 0; tmp[i] != '\0'; i++)
                    tmp[i] = (char)tolower((unsigned char)tmp[i]);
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
                if (irc == 1)
                    *outIntParam = val;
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

/* ---------- Public / Student APIs ---------- */

/* GET /api/services — List all campus services with live counts & ETA metadata */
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

    jsonBufAppendf(&json, "{\"success\":true,\"services\":[");

    for (int i = 0; i < svcCount; i++)
    {
        if (i > 0)
            jsonBufAppendf(&json, ",");

        int rowCount = 0;
        int paused = 0;
        WaitEstimateInfo est;
        getServiceQueueSnapshot(list[i].code, snapshot, MAX_STUDENTS,
                                &rowCount, &paused, NULL, &est);

        int waiting = 0;
        int served = 0;
        int skipped = 0;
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

/* POST /api/join — Generate a new queue token for a service */
static int joinHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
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
    int peopleAhead = 0;
    int estimatedWait = 0;
    WaitEstimateInfo est;
    int rc = createServiceToken(serviceCode, &created, &peopleAhead,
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
    {
        return sendJson(conn, 409, "Conflict",
                        "{\"success\":false,\"error\":\"Queue is full\"}");
    }

    if (rc != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not create token\"}");
    }

    char response[384];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"service\":\"%s\",\"serviceName\":\"%s\",\"prefix\":\"%s\","
             "\"status\":\"waiting\",\"peopleAhead\":%d,"
             "\"estimatedWait\":%d,\"activeCounters\":%d,"
             "\"avgMinutes\":%.1f,\"estimateSource\":\"%s\","
             "\"sampleCount\":%d,\"paused\":false}",
             created.token, created.serviceSeq,
             svc.code, svc.name, svc.prefix,
             peopleAhead, estimatedWait, est.activeCounters,
             est.avgMinutes, est.isHistorical ? "historical" : "baseline",
             est.sampleCount);

    broadcastQueueEvent("join", svc.code);
    return sendJson(conn, 200, "OK", response);
}

/* GET /api/status?token=QL001 — Check token status for any registered service */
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
    int peopleAhead = 0;
    int estimatedWait = 0;
    WaitEstimateInfo est;
    int status = getTokenStatusByCode(svc.code, seq, &result,
                                      &peopleAhead, &estimatedWait, &est);
    int paused = isServicePaused(svc.code);

    if (status == QUEUE_NOT_FOUND)
    {
        return sendJson(conn, 404, "Not Found",
                        "{\"success\":false,\"error\":\"Token not found\"}");
    }

    const char *statusStr = NULL;
    if (status == QUEUE_OK) statusStr = "waiting";
    else if (status == QUEUE_ALREADY_SERVED) statusStr = "served";
    else if (status == QUEUE_ALREADY_CANCELLED) statusStr = "cancelled";
    else if (status == QUEUE_ALREADY_SKIPPED) statusStr = "skipped";
    else
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not read token status\"}");
    }

    char response[420];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
             "\"service\":\"%s\",\"serviceName\":\"%s\",\"prefix\":\"%s\","
             "\"status\":\"%s\",\"peopleAhead\":%d,\"estimatedWait\":%d,"
             "\"activeCounters\":%d,\"avgMinutes\":%.1f,"
             "\"estimateSource\":\"%s\",\"sampleCount\":%d,"
             "\"counterId\":%d,\"paused\":%s}",
             result.token, result.serviceSeq,
             svc.code, svc.name, svc.prefix,
             statusStr,
             status == QUEUE_OK ? peopleAhead : 0,
             status == QUEUE_OK ? estimatedWait : 0,
             est.activeCounters, est.avgMinutes,
             est.isHistorical ? "historical" : "baseline",
             est.sampleCount,
             result.counterId,
             paused ? "true" : "false");

    return sendJson(conn, 200, "OK", response);
}

/* POST /api/cancel — Cancel a waiting or skipped token */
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

    Student cancelled;
    memset(&cancelled, 0, sizeof(cancelled));
    int rc = cancelServiceToken(svc.code, seq, &cancelled);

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
             "\"service\":\"%s\",\"status\":\"cancelled\","
             "\"message\":\"Token cancelled successfully\"}",
             cancelled.token, cancelled.serviceSeq, svc.code);

    broadcastQueueEvent("cancel", svc.code);
    return sendJson(conn, 200, "OK", response);
}

/* ---------- Staff Operations APIs ---------- */

/* GET /api/queue?service=general — Full queue snapshot for a service */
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

    char serviceCode[MAX_SERVICE_LEN];
    if (!parseServiceCodeParam(conn, request, 0,
                               serviceCode, sizeof(serviceCode), NULL, NULL))
    {
        return 1;
    }

    Student *snapshot = (Student *)malloc(sizeof(Student) * MAX_STUDENTS);
    if (snapshot == NULL)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Memory allocation failed\"}");
    }

    int count = 0;
    int paused = 0;
    ServiceInfo svc;
    WaitEstimateInfo est;

    if (getServiceQueueSnapshot(serviceCode, snapshot, MAX_STUDENTS,
                                &count, &paused, &svc, &est) != QUEUE_OK)
    {
        free(snapshot);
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

    /* Active waiting tokens */
    jsonBufAppendf(&json, "\"activeQueue\":[");
    int position = 0;
    for (int i = 0; i < count; i++)
    {
        if (snapshot[i].active != TOKEN_WAITING)
            continue;

        if (position > 0)
            jsonBufAppendf(&json, ",");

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
                       "{\"number\":%d,\"token\":\"%s\",\"service\":\"%s\",\"status\":\"skipped\"}",
                       snapshot[i].serviceSeq, snapshot[i].token, svc.code);
        emitted++;
    }
    jsonBufAppendf(&json, "],");

    /* Completed tokens (most recent first) */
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
                        "{\"success\":false,\"error\":\"Could not format queue response\"}");
    }

    sendJson(conn, 200, "OK", json.data);
    jsonBufFree(&json);
    return 1;
}

/* POST /api/call-next?service=general&counter=1 */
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

    char serviceCode[MAX_SERVICE_LEN];
    int counterId = 1;
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode),
                               &counterId, "counter"))
    {
        return 1;
    }

    Student called;
    int rc = callNextForService(serviceCode, counterId, &called);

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
             "\"service\":\"%s\",\"counterId\":%d,\"status\":\"served\","
             "\"message\":\"Now serving %s at Counter %d\"}",
             called.token, called.serviceSeq,
             serviceCode, called.counterId,
             called.token, called.counterId);

    broadcastQueueEvent("call_next", serviceCode);
    return sendJson(conn, 200, "OK", response);
}

/* POST /api/serve?token=QL001&counter=1 */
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

    ServiceInfo svc;
    int seq = 0;
    int counterId = 1;
    if (!parseQueryOrBodyToken(conn, request, 1, &svc, &seq, &counterId))
        return 1;

    Student served;
    memset(&served, 0, sizeof(served));
    int rc = serveServiceToken(svc.code, seq, counterId, &served);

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
             "\"service\":\"%s\",\"counterId\":%d,\"status\":\"served\","
             "\"message\":\"Token marked as served at Counter %d\"}",
             served.token, served.serviceSeq,
             svc.code, served.counterId, served.counterId);

    broadcastQueueEvent("serve", svc.code);
    return sendJson(conn, 200, "OK", response);
}

/* POST /api/skip?token=QL001 */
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

    ServiceInfo svc;
    int seq = 0;
    if (!parseQueryOrBodyToken(conn, request, 1, &svc, &seq, NULL))
        return 1;

    Student skipped;
    memset(&skipped, 0, sizeof(skipped));
    int rc = skipServiceToken(svc.code, seq, &skipped);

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
             "\"service\":\"%s\",\"status\":\"skipped\","
             "\"message\":\"Token skipped\"}",
             skipped.token, skipped.serviceSeq, svc.code);

    broadcastQueueEvent("skip", svc.code);
    return sendJson(conn, 200, "OK", response);
}

/* POST /api/pause?service=general */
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

    char serviceCode[MAX_SERVICE_LEN];
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode), NULL, NULL))
    {
        return 1;
    }

    if (setServicePaused(serviceCode, 1) != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not pause queue\"}");
    }

    char response[160];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"service\":\"%s\",\"paused\":true,"
             "\"message\":\"Queue paused\"}",
             serviceCode);

    broadcastQueueEvent("pause", serviceCode);
    return sendJson(conn, 200, "OK", response);
}

/* POST /api/resume?service=general */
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

    char serviceCode[MAX_SERVICE_LEN];
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode), NULL, NULL))
    {
        return 1;
    }

    if (setServicePaused(serviceCode, 0) != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not resume queue\"}");
    }

    char response[160];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"service\":\"%s\",\"paused\":false,"
             "\"message\":\"Queue resumed\"}",
             serviceCode);

    broadcastQueueEvent("resume", serviceCode);
    return sendJson(conn, 200, "OK", response);
}

/* POST /api/service/counters?service=canteen&counters=3 */
static int countersHandler(struct mg_connection *conn, void *cbdata)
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

    char serviceCode[MAX_SERVICE_LEN];
    int activeCounters = 0;
    if (!parseServiceCodeParam(conn, request, 1,
                               serviceCode, sizeof(serviceCode),
                               &activeCounters, "counters"))
    {
        return 1;
    }

    if (activeCounters < 1 || activeCounters > 10)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Counters must be between 1 and 10\"}");
    }

    if (setServiceCounters(serviceCode, activeCounters) != QUEUE_OK)
    {
        return sendJson(conn, 500, "Internal Server Error",
                        "{\"success\":false,\"error\":\"Could not update counters\"}");
    }

    char response[192];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"service\":\"%s\",\"activeCounters\":%d,"
             "\"message\":\"Active counters updated\"}",
             serviceCode, activeCounters);

    broadcastQueueEvent("counters_updated", serviceCode);
    return sendJson(conn, 200, "OK", response);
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

    /* Public / Student APIs */
    mg_set_request_handler(ctx, "/api/services", servicesHandler, NULL);
    mg_set_request_handler(ctx, "/api/join", joinHandler, NULL);
    mg_set_request_handler(ctx, "/api/status", statusHandler, NULL);
    mg_set_request_handler(ctx, "/api/cancel", cancelHandler, NULL);

    /* Staff Operations APIs */
    mg_set_request_handler(ctx, "/api/queue", queueHandler, NULL);
    mg_set_request_handler(ctx, "/api/call-next", callNextHandler, NULL);
    mg_set_request_handler(ctx, "/api/serve", serveHandler, NULL);
    mg_set_request_handler(ctx, "/api/skip", skipHandler, NULL);
    mg_set_request_handler(ctx, "/api/pause", pauseHandler, NULL);
    mg_set_request_handler(ctx, "/api/resume", resumeHandler, NULL);
    mg_set_request_handler(ctx, "/api/service/counters", countersHandler, NULL);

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
    printf("GET  /api/services   POST /api/join\n");
    printf("GET  /api/status     POST /api/cancel\n");
    printf("GET  /api/queue      POST /api/call-next\n");
    printf("POST /api/serve      POST /api/skip\n");
    printf("POST /api/pause      POST /api/resume\n");
    printf("POST /api/service/counters\n");
    printf("==============================================\n");
    printf("\nPress ENTER to stop the server...\n");
    fflush(stdout);

    getchar();

    mg_stop(ctx);

    printf("\nQueueLess server stopped.\n");

    return 0;
}
