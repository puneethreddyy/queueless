#include <stdio.h>
#include "token.h"

void generateServiceToken(const char *prefix, int number,
                          char token[], size_t tokenSize)
{
    if (token == NULL || tokenSize == 0)
        return;

    const char *safePrefix = (prefix != NULL && prefix[0] != '\0') ? prefix : "QL";
    snprintf(token, tokenSize, "%s%03d", safePrefix, number);
}

void generateToken(int number, char token[], size_t tokenSize)
{
    generateServiceToken("QL", number, token, tokenSize);
}
