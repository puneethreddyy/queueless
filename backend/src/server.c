
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "civetweb.h"
#include "queue.h"

static int joinHandler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;

const struct mg_request_info *request = mg_get_request_info(conn);
    if (strcmp(request->request_method, "POST") != 0)
    {
        mg_printf(conn,
                  "HTTP/1.1 405 Method Not Allowed\r\n"
                  "Content-Type: application/json\r\n"
                  "Connection: close\r\n\r\n"
                  "{\"error\":\"POST method required\"}");
        return 1;
    }

    Student created;

    if (!createQueueToken(&created))
    {
        mg_printf(conn,
                  "HTTP/1.1 500 Internal Server Error\r\n"
                  "Content-Type: application/json\r\n"
                  "Connection: close\r\n\r\n"
                  "{\"error\":\"Could not create token\"}");
        return 1;
    }

    mg_printf(conn,
              "HTTP/1.1 200 OK\r\n"
              "Content-Type: application/json\r\n"
              "Connection: close\r\n\r\n"
              "{\"success\":true,\"token\":\"%s\",\"number\":%d}",
              created.token,
              created.number);

    return 1;
}

int main(void)
{
    if (!initializeQueue())
    {
        printf("QueueLess database initialization failed!\n");
        return 1;
    }

    const char *options[] = {
        "listening_ports", "8080",
        "document_root", "frontend",
        "index_files", "index.html",
        "enable_directory_listing", "no",
        NULL
    };

    struct mg_callbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));

    struct mg_context *ctx =
        mg_start(&callbacks, NULL, options);

    if (ctx == NULL)
    {
        printf("Failed to start QueueLess server!\n");
        return 1;
    }

    mg_set_request_handler(ctx, "/api/join", joinHandler, NULL);

    printf("\n====================================\n");
    printf("       QUEUELESS WEB SERVER\n");
    printf("====================================\n");
    printf("Server Status : RUNNING\n");
    printf("Website       : http://localhost:8080\n");
    printf("API           : /api/join\n");
    printf("====================================\n");

    printf("\nPress ENTER to stop the server...\n");

    getchar();

    mg_stop(ctx);

    printf("\nQueueLess server stopped.\n");

    return 0;
}
