#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum { AUTO, RAW, UTF8, UTF16LE, UTF16BE, WINDOWS1250, ISO88592 } Encoding;

struct decoder {
    Encoding encoding;
    size_t offset, pos, end;
    unsigned char data[4096];
    const char *error;
};

bool parse_encoding(const char *name, Encoding *encoding);
size_t encode_utf8(char *out, unsigned c);
int decode_scalar(struct decoder *d, unsigned *scalar);
const char *safe_name(const char *path);
