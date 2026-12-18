#ifndef BSESS_LEVELDB_H
#define BSESS_LEVELDB_H

#include "bsess.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Read-only LevelDB log/SSTable reader used by Chromium web-storage readers.
 * Parsers are pure in-memory functions so they can be fuzzed independently. */
typedef bool (*bs_leveldb_visit)(void *ctx, const unsigned char *key, size_t key_size,
                                 const unsigned char *value, size_t value_size, uint64_t sequence,
                                 bool deletion, bs_error *e);

uint32_t bs_leveldb_crc32c(const void *data, size_t size, uint32_t seed);
bool bs_snappy_decompress(const unsigned char *input, size_t input_size, unsigned char *output,
                          size_t output_capacity, size_t *output_size, bs_error *e);
bool bs_leveldb_parse_log(const unsigned char *data, size_t size, bs_leveldb_visit visit,
                          void *ctx, bs_error *e);
bool bs_leveldb_parse_sstable(const unsigned char *data, size_t size, bs_leveldb_visit visit,
                              void *ctx, bs_error *e);
/* Scan one LevelDB directory (.log, .ldb, .sst). Missing directory is BS_SOURCE. */
bool bs_leveldb_scan(const char *directory, bs_leveldb_visit visit, void *ctx, json_t **source,
                     bs_error *e);

#endif
