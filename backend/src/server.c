#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "civetweb.h"
#include "queue.h"

#define MAX_TOKEN_LEN 32
#define MAX_BODY_LEN  256

/* Send a JSON HTTP response with Content-Length and no-store caching */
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

/*
 * Strictly validate token format:
 *   - Must start with uppercase "QL"
 *   - Followed by at least 3 ASCII digits (e.g. QL001, QL042, QL1000)
 *   - No spaces, signs, or extra characters
 *   - Numeric value must be between 1 and INT_MAX
 */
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

/* Extract "token" string value from a small JSON object body */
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

/*
 * Read token from ?token=... query parameter.
 * For POST endpoints, falls back to reading {"token":"..."} from the body.
 * Return values:
 *   1 = found
 *   0 = missing or empty
 *  -1 = too long / malformed
 */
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

    /* Reject request bodies larger than MAX_BODY_LEN */
    char extraByte;
    if (totalRead == MAX_BODY_LEN && mg_read(conn, &extraByte, 1) > 0)
        return -1;

    body[totalRead] = '\0';

    int jsonRc = extractTokenFromJsonBody(body, tokenOut, tokenOutSize);
    if (jsonRc == -2)
        return -1;

    return jsonRc;
}

/* API 1: Generate a new queue token */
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
             "\"status\":\"waiting\",\"peopleAhead\":%d,\"estimatedWait\":%d}",
             created.token, created.number, peopleAhead, estimatedWait);

    return sendJson(conn, 200, "OK", response);
}

/* API 2: Check queue status */
static int statusHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);

    if (strcmp(request->request_method, "GET") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"GET method required\"}");
    }

    char token[MAX_TOKEN_LEN] = {0};
    int extractRc = extractTokenFromRequest(conn, request, 0,
                                            token, sizeof(token));

    if (extractRc == 0)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Token is required\"}");
    }

    if (extractRc < 0)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Invalid token format\"}");
    }

    int tokenNumber = 0;
    if (!parseTokenString(token, &tokenNumber))
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Invalid token format. Expected format: QL001\"}");
    }

    Student result;
    int peopleAhead = 0;
    int status = getQueueStatus(tokenNumber, &result, &peopleAhead);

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
                 "\"status\":\"served\",\"peopleAhead\":0,\"estimatedWait\":0}",
                 result.token, result.number);
        return sendJson(conn, 200, "OK", response);
    }

    if (status == QUEUE_ALREADY_CANCELLED)
    {
        snprintf(response, sizeof(response),
                 "{\"success\":true,\"token\":\"%s\",\"number\":%d,"
                 "\"status\":\"cancelled\",\"peopleAhead\":0,\"estimatedWait\":0}",
                 result.token, result.number);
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
             "\"status\":\"waiting\",\"peopleAhead\":%d,\"estimatedWait\":%d}",
             result.token, result.number, peopleAhead, estimatedWait);

    return sendJson(conn, 200, "OK", response);
}

/* API 3: Cancel a waiting queue token */
static int cancelHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);

    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

    char token[MAX_TOKEN_LEN] = {0};
    int extractRc = extractTokenFromRequest(conn, request, 1,
                                            token, sizeof(token));

    if (extractRc == 0)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Token is required\"}");
    }

    if (extractRc < 0)
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Invalid token format\"}");
    }

    int tokenNumber = 0;
    if (!parseTokenString(token, &tokenNumber))
    {
        return sendJson(conn, 400, "Bad Request",
                        "{\"success\":false,\"error\":\"Invalid token format. Expected format: QL001\"}");
    }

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

    return sendJson(conn, 200, "OK", response);
}

/* API 4: Call the next waiting token and mark it as served */
static int callNextHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

    const struct mg_request_info *request = mg_get_request_info(conn);

    if (strcmp(request->request_method, "POST") != 0)
    {
        return sendJson(conn, 405, "Method Not Allowed",
                        "{\"success\":false,\"error\":\"POST method required\"}");
    }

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

    return sendJson(conn, 200, "OK", response);
}

int main(void)
{
    if (!initializeQueue())
    {
        printf("QueueLess database initialization failed!\n");
        return 1;
    }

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

    /* Register API endpoints */
    mg_set_request_handler(ctx, "/api/join", joinHandler, NULL);
    mg_set_request_handler(ctx, "/api/status", statusHandler, NULL);
    mg_set_request_handler(ctx, "/api/cancel", cancelHandler, NULL);
    mg_set_request_handler(ctx, "/api/call-next", callNextHandler, NULL);

    printf("\n====================================\n");
    printf("       QUEUELESS WEB SERVER\n");
    printf("====================================\n");
    printf("Server Status : RUNNING\n");
    printf("Website       : http://localhost:%s\n", port);
    printf("Join API      : POST /api/join\n");
    printf("Status API    : GET  /api/status?token=QL001\n");
    printf("Cancel API    : POST /api/cancel?token=QL001\n");
    printf("Call Next API : POST /api/call-next\n");
    printf("====================================\n");
    printf("\nPress ENTER to stop the server...\n");
    fflush(stdout);

    getchar();

    mg_stop(ctx);

    printf("\nQueueLess server stopped.\n");

    return 0;
}
