#include <lebirun/mem_map.h>
#include <lebirun/vfs.h>
#include "tls_int.h"

static int ca_byte(lebtls_ca_reader_t *reader) {
    uint64_t len;

    if (reader->pos == reader->len) {
        len = vfs_read(reader->node, reader->offset, LEBTLS_CA_CHUNK_SIZE, reader->buf);
        if (!len || len > LEBTLS_CA_CHUNK_SIZE)
            return -1;
        reader->offset += len;
        reader->pos = 0;
        reader->len = len;
    }
    return reader->buf[reader->pos++];
}

static int b64_value(int c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

int lebtls_ca_next(lebtls_ca_reader_t *reader, size_t *len_out) {
    static const char begin[] = "-----BEGIN CERTIFICATE-----";
    static const char end[] = "-----END CERTIFICATE-----";
    uint8_t *grown;
    uint32_t value;
    size_t match;
    size_t cap;
    size_t len;
    unsigned int bits;
    int c;
    int digit;
    int padded;

    match = 0;
    while ((c = ca_byte(reader)) >= 0) {
        if (c == begin[match]) {
            if (++match == sizeof(begin) - 1)
                break;
        } else {
            match = c == '-' ? (match < 5 ? match + 1 : 1) : 0;
        }
    }
    if (c < 0)
        return -1;
    len = 0;
    value = 0;
    bits = 0;
    padded = 0;
    while ((c = ca_byte(reader)) >= 0 && c != '-') {
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t')
            continue;
        if (c == '=') {
            padded = 1;
            continue;
        }
        digit = b64_value(c);
        if (digit < 0 || padded)
            return -1;
        value = (value << 6) | (uint32_t)digit;
        bits += 6;
        if (bits < 8)
            continue;
        bits -= 8;
        if (len == reader->der_cap) {
            if (reader->der_cap > SIZE_MAX / 2)
                return -1;
            cap = reader->der_cap ? reader->der_cap * 2 : 1024;
            grown = krealloc(reader->der, cap);
            if (!grown)
                return -1;
            reader->der = grown;
            reader->der_cap = cap;
        }
        reader->der[len++] = (uint8_t)(value >> bits);
    }
    if (c != '-' || !len)
        return -1;
    for (match = 1; match < sizeof(end) - 1; match++) {
        if (ca_byte(reader) != end[match])
            return -1;
    }
    *len_out = len;
    return 0;
}
