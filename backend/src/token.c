
#include <stdio.h>
#include "token.h"

void generateToken(int number, char token[])
{
    sprintf(token, "QL%03d", number);
}
