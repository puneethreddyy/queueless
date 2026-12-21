
#include <stdio.h>
#include <string.h>
#include "civetweb.h"

int main(void)
{
    /* Server configuration */
    const char *options[] = {
        "listening_ports", "8080",
        "document_root", "frontend",
        "index_files", "index.html",
        "enable_directory_listing", "no",
        NULL
    };

    /* Initialize callbacks */
    struct mg_callbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));

    /* Start the web server */
    struct mg_context *ctx =
        mg_start(&callbacks, NULL, options);

    if (ctx == NULL)
    {
        printf("\nFailed to start QueueLess server!\n");
        printf("Check whether port 8080 is already in use.\n");
        return 1;
    }

    /* Display server information */
    printf("\n");
    printf("====================================\n");
    printf("       QUEUELESS WEB SERVER\n");
    printf("====================================\n");
    printf("Server Status : RUNNING\n");
    printf("Port          : 8080\n");
    printf("Website       : http://localhost:8080\n");
    printf("Frontend      : frontend/\n");
    printf("====================================\n");

    printf("\nOpen the website in Google Chrome.\n");
    printf("Press ENTER to stop the server...\n");

    getchar();

    /* Stop the server */
    mg_stop(ctx);

    printf("\nQueueLess server stopped successfully.\n");

    return 0;
}
