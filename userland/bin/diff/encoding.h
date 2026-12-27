#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum { AUTO, UTF8, UTF16LE, UTF16BE, WINDOWS1250, ISO88592 } Encoding;

bool parse_encoding(const char *name, Encoding *encoding);
size_t encode_utf8(char *out, unsigned c);
unsigned unit16(const unsigned char *p, Encoding enc);
int decode_scalar(Encoding enc, const unsigned char *p, size_t len, unsigned *out);
