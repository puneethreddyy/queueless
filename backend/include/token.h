#ifndef TOKEN_H
#define TOKEN_H

#include <stddef.h>

void generateToken(int number, char token[], size_t tokenSize);
void generateServiceToken(const char *prefix, int number,
                          char token[], size_t tokenSize);

#endif
