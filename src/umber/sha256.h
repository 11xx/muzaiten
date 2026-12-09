#ifndef MUZAITEN_SHA256_H
#define MUZAITEN_SHA256_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Computes lowercase 64-char hex SHA-256 digest of data[0..len). */
void mzt_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

/* Computes lowercase 64-char hex SHA-256 digest of a file on disk. */
bool mzt_sha256_file_hex(const char *path, char out_hex[65]);

#endif
