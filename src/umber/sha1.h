#ifndef MUZAITEN_SHA1_H
#define MUZAITEN_SHA1_H

#include <stddef.h>
#include <stdint.h>

void mzt_sha1_hex(const uint8_t *data, size_t len, char out_hex[41]);

#endif
