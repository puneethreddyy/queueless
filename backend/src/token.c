#include <stdio.h>
#include "token.h"

void generateToken(int number, char token[], size_t tokenSize)
{
    if (token == NULL || tokenSize == 0)
        return;

    snprintf(token, tokenSize, "QL%03d", number);
}
