#include "bsess_leveldb.h"
#include "bsess_platform.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LEVELDB_BLOCK 32768u
#define LEVELDB_LIMIT (32u * 1024u * 1024u)

uint32_t bs_leveldb_crc32c(const void *data, size_t size, uint32_t seed)
{
    const unsigned char *p = data;
    uint32_t crc = ~seed;
    for (size_t i = 0; i < size; ++i) {
        crc ^= p[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (UINT32_C(0x82f63b78) & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static uint32_t decode_fixed32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t decode_fixed64(const unsigned char *p)
{
    return (uint64_t)decode_fixed32(p) | (uint64_t)decode_fixed32(p + 4) << 32;
}

static bool read_varint64(const unsigned char *data, size_t size, size_t *position,
                          uint64_t *value)
{
    uint64_t result = 0;
    unsigned shift = 0;
    for (unsigned i = 0; i < 10; ++i) {
        if (*position >= size)
            return false;
        unsigned char byte = data[(*position)++];
        if (i == 9 && byte > 1)
            return false;
        result |= (uint64_t)(byte & 0x7fu) << shift;
        if (!(byte & 0x80u)) {
            *value = result;
            return true;
        }
        shift += 7;
    }
    return false;
}

static bool read_varint32(const unsigned char *data, size_t size, size_t *position,
                          uint32_t *value)
{
    uint64_t result;
    size_t start = *position;
    if (!read_varint64(data, size, position, &result))
        return false;
    if (result > UINT32_MAX || *position - start > 5)
        return false;
    *value = (uint32_t)result;
    return true;
}

bool bs_snappy_decompress(const unsigned char *input, size_t input_size, unsigned char *output,
                          size_t output_capacity, size_t *output_size, bs_error *e)
{
    size_t position = 0;
    uint32_t expected = 0;
    if (!read_varint32(input, input_size, &position, &expected) || expected > output_capacity) {
        bs_fail(e, BS_SOURCE, "Invalid or oversized Snappy block header");
        return false;
    }
    size_t out = 0;
    while (position < input_size) {
        unsigned char tag = input[position++];
        unsigned kind = tag & 3u;
        if (kind == 0) {
            size_t length = (size_t)(tag >> 2);
            if (length < 60)
                length += 1;
            else {
                size_t bytes = length - 59;
                if (position + bytes > input_size) {
                    bs_fail(e, BS_SOURCE, "Truncated Snappy literal length");
                    return false;
                }
                uint32_t value = 0;
                for (size_t i = 0; i < bytes; ++i)
                    value |= (uint32_t)input[position++] << (i * 8);
                length = (size_t)value + 1;
            }
            if (length > input_size - position || length > expected - out) {
                bs_fail(e, BS_SOURCE, "Snappy literal exceeds block bounds");
                return false;
            }
            memcpy(output + out, input + position, length);
            position += length;
            out += length;
        } else {
            size_t length;
            uint32_t offset;
            if (kind == 1) {
                if (position + 1 > input_size) {
                    bs_fail(e, BS_SOURCE, "Truncated Snappy copy");
                    return false;
                }
                length = (size_t)((tag >> 2) & 7u) + 4;
                offset = (uint32_t)((tag & 0xe0u) << 3) | input[position++];
            } else if (kind == 2) {
                if (position + 2 > input_size) {
                    bs_fail(e, BS_SOURCE, "Truncated Snappy copy");
                    return false;
                }
                length = (size_t)(tag >> 2) + 1;
                offset = (uint32_t)input[position] | (uint32_t)input[position + 1] << 8;
                position += 2;
            } else {
                if (position + 4 > input_size) {
                    bs_fail(e, BS_SOURCE, "Truncated Snappy copy");
                    return false;
                }
                length = (size_t)(tag >> 2) + 1;
                offset = decode_fixed32(input + position);
                position += 4;
            }
            if (!offset || (size_t)offset > out || length > expected - out) {
                bs_fail(e, BS_SOURCE, "Invalid Snappy copy offset or length");
                return false;
            }
            for (size_t i = 0; i < length; ++i) {
                output[out] = output[out - offset];
                ++out;
            }
        }
    }
    if (out != expected) {
        bs_fail(e, BS_SOURCE, "Snappy block length does not match header");
        return false;
    }
    *output_size = out;
    return true;
}

typedef struct {
    unsigned char *data;
    size_t size;
    bool active;
} log_assembly;

static bool parse_write_batch(const unsigned char *data, size_t size, uint64_t base_sequence,
                              bs_leveldb_visit visit, void *ctx, bs_error *e)
{
    if (size < 12) {
        bs_fail(e, BS_SOURCE, "Truncated LevelDB write batch");
        return false;
    }
    uint64_t sequence = decode_fixed64(data);
    uint32_t count = decode_fixed32(data + 8);
    if (sequence != base_sequence && base_sequence != UINT64_MAX)
        sequence = base_sequence;
    size_t position = 12;
    for (uint32_t record = 0; record < count; ++record) {
        if (position >= size) {
            bs_fail(e, BS_SOURCE, "Truncated LevelDB write batch record");
            return false;
        }
        unsigned char type = data[position++];
        uint32_t key_size = 0, value_size = 0;
        if ((type != 0 && type != 1) || !read_varint32(data, size, &position, &key_size) ||
            key_size > size - position) {
            bs_fail(e, BS_SOURCE, "Invalid LevelDB write batch record");
            return false;
        }
        const unsigned char *key = data + position;
        position += key_size;
        const unsigned char *value = NULL;
        if (type == 1) {
            if (!read_varint32(data, size, &position, &value_size) ||
                value_size > size - position) {
                bs_fail(e, BS_SOURCE, "Invalid LevelDB write batch value");
                return false;
            }
            value = data + position;
            position += value_size;
        }
        if (visit && !visit(ctx, key, key_size, value, value_size, sequence + record, type == 0,
                            e))
            return false;
    }
    if (position != size) {
        bs_fail(e, BS_SOURCE, "LevelDB write batch has trailing data");
        return false;
    }
    return true;
}

bool bs_leveldb_parse_log(const unsigned char *data, size_t size, bs_leveldb_visit visit,
                          void *ctx, bs_error *e)
{
    log_assembly assembly = {0};
    size_t offset = 0;
    while (offset < size) {
        size_t left_in_block = LEVELDB_BLOCK - (offset % LEVELDB_BLOCK);
        if (left_in_block < 7) {
            unsigned char padding[6];
            size_t check = left_in_block;
            if (offset + check > size)
                check = size - offset;
            memset(padding, 0, sizeof padding);
            if (memcmp(data + offset, padding, check)) {
                bs_fail(e, BS_SOURCE, "Non-zero LevelDB log block trailer");
                goto fail;
            }
            offset += check;
            continue;
        }
        if (size - offset < 7) {
            bs_fail(e, BS_SOURCE, "Truncated LevelDB log record header");
            goto fail;
        }
        const unsigned char *header = data + offset;
        uint32_t checksum = decode_fixed32(header);
        uint16_t length = (uint16_t)(header[4] | (uint16_t)header[5] << 8);
        unsigned type = header[6];
        if (type == 0 && length == 0 && checksum == 0) {
            /* Zero-filled trailer/block; every skipped byte must be zero. */
            size_t check = left_in_block;
            if (offset + check > size)
                check = size - offset;
            for (size_t z = 0; z < check; ++z) {
                if (data[offset + z]) {
                    bs_fail(e, BS_SOURCE, "Invalid LevelDB zero log record");
                    goto fail;
                }
            }
            offset += check;
            continue;
        }
        size_t available = left_in_block - 7;
        if (length > available || offset + 7 + length > size || type < 1 || type > 4) {
            bs_fail(e, BS_SOURCE, "Invalid LevelDB log record header");
            goto fail;
        }
        {
            uint32_t expected = checksum;
            uint32_t actual = bs_leveldb_crc32c(header + 6, (size_t)length + 1, 0);
            uint32_t masked = ((actual >> 15) | (actual << 17)) + 0xa282ead8u;
            if (masked != expected) {
                bs_fail(e, BS_SOURCE, "LevelDB log record checksum mismatch");
                goto fail;
            }
        }
        const unsigned char *payload = header + 7;
        offset += 7 + length;
        if (type == 1) {
            if (assembly.active) {
                bs_fail(e, BS_SOURCE, "Invalid LevelDB log fragment sequence");
                goto fail;
            }
            if (!parse_write_batch(payload, length, UINT64_MAX, visit, ctx, e))
                goto fail;
        } else if (type == 2) {
            if (assembly.active) {
                bs_fail(e, BS_SOURCE, "Invalid LevelDB log fragment sequence");
                goto fail;
            }
            assembly.data = malloc(length + 1);
            if (!assembly.data) {
                bs_fail(e, BS_IO, "Out of memory");
                goto fail;
            }
            memcpy(assembly.data, payload, length);
            assembly.size = length;
            assembly.active = true;
        } else {
            if (!assembly.active ||
                ((type == 3 || type == 4) && assembly.size + length > LEVELDB_LIMIT)) {
                bs_fail(e, BS_SOURCE, "Invalid LevelDB log fragment sequence");
                goto fail;
            }
            unsigned char *next = realloc(assembly.data, assembly.size + length + 1);
            if (!next) {
                bs_fail(e, BS_IO, "Out of memory");
                goto fail;
            }
            assembly.data = next;
            memcpy(next + assembly.size, payload, length);
            assembly.size += length;
            if (type == 4) {
                bool ok = parse_write_batch(assembly.data, assembly.size, UINT64_MAX, visit, ctx,
                                            e);
                free(assembly.data);
                memset(&assembly, 0, sizeof assembly);
                if (!ok)
                    goto fail;
            }
        }
    }
    if (assembly.active) {
        bs_fail(e, BS_SOURCE, "Unterminated LevelDB log fragment");
        goto fail;
    }
    return true;
fail:
    free(assembly.data);
    return false;
}

typedef struct {
    const unsigned char *data;
    size_t size;
} block_view;

static bool block_trailer(const unsigned char *data, size_t size, bs_error *e)
{
    if (size < 5) {
        bs_fail(e, BS_SOURCE, "Truncated LevelDB block");
        return false;
    }
    uint32_t stored = decode_fixed32(data + size - 4);
    uint32_t actual = bs_leveldb_crc32c(data, size - 4, 0);
    if (((actual >> 15) | (actual << 17)) + 0xa282ead8u != stored) {
        bs_fail(e, BS_SOURCE, "LevelDB block checksum mismatch");
        return false;
    }
    return true;
}

static bool block_entries_end(const unsigned char *data, size_t size_without_trailer,
                              size_t *end, bs_error *e)
{
    if (size_without_trailer < 4) {
        bs_fail(e, BS_SOURCE, "Truncated LevelDB block restart array");
        return false;
    }
    uint32_t restarts = decode_fixed32(data + size_without_trailer - 4);
    if (restarts > (size_without_trailer - 4) / 4) {
        bs_fail(e, BS_SOURCE, "Invalid LevelDB block restart count");
        return false;
    }
    size_t restart_array = ((size_t)restarts + 1u) * 4u;
    if (restart_array > size_without_trailer) {
        bs_fail(e, BS_SOURCE, "Invalid LevelDB block restart array");
        return false;
    }
    *end = size_without_trailer - restart_array;
    return true;
}

static bool decode_block(const unsigned char *raw, size_t raw_size, unsigned char **out,
                         size_t *out_size, bs_error *e)
{
    if (!block_trailer(raw, raw_size, e))
        return false;
    size_t size = raw_size - 5;
    unsigned compression = raw[size];
    if (compression == 0) {
        unsigned char *copy = malloc(size + 1);
        if (!copy) {
            bs_fail(e, BS_IO, "Out of memory");
            return false;
        }
        memcpy(copy, raw, size);
        copy[size] = 0;
        *out = copy;
        *out_size = size;
        return true;
    }
    if (compression != 1) {
        bs_fail(e, BS_SOURCE, "Unsupported LevelDB block compression");
        return false;
    }
    size_t p = 0;
    uint32_t declared = 0;
    if (!read_varint32(raw, size, &p, &declared) || declared > LEVELDB_LIMIT) {
        bs_fail(e, BS_SOURCE, "Invalid Snappy block length");
        return false;
    }
    unsigned char *copy = malloc((size_t)declared + 1);
    if (!copy) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    size_t produced = 0;
    if (!bs_snappy_decompress(raw, size, copy, declared, &produced, e)) {
        free(copy);
        return false;
    }
    copy[produced] = 0;
    *out = copy;
    *out_size = produced;
    return true;
}

typedef bool (*block_entry_fn)(void *ctx, const unsigned char *key, size_t key_size,
                               const unsigned char *value, size_t value_size, bs_error *e);

static bool walk_block(const unsigned char *data, size_t size, block_entry_fn fn, void *ctx,
                       bs_error *e)
{
    size_t end;
    if (!block_entries_end(data, size, &end, e))
        return false;
    size_t position = 0;
    unsigned char *key = NULL;
    size_t key_size = 0;
    while (position < end) {
        uint32_t shared = 0, non_shared = 0, value_size = 0;
        if (!read_varint32(data, end, &position, &shared) ||
            !read_varint32(data, end, &position, &non_shared) ||
            !read_varint32(data, end, &position, &value_size) || shared > key_size ||
            non_shared > end - position || value_size > end - position - non_shared) {
            free(key);
            bs_fail(e, BS_SOURCE, "Invalid LevelDB block entry");
            return false;
        }
        if (shared + non_shared > LEVELDB_LIMIT) {
            free(key);
            bs_fail(e, BS_SOURCE, "Oversized LevelDB block key");
            return false;
        }
        unsigned char *next = realloc(key, shared + non_shared + 1);
        if (!next) {
            free(key);
            bs_fail(e, BS_IO, "Out of memory");
            return false;
        }
        key = next;
        if (non_shared)
            memcpy(key + shared, data + position, non_shared);
        position += non_shared;
        key[shared + non_shared] = 0;
        key_size = shared + non_shared;
        const unsigned char *value = data + position;
        position += value_size;
        if (!fn(ctx, key, key_size, value, value_size, e)) {
            free(key);
            return false;
        }
    }
    free(key);
    if (position != end) {
        bs_fail(e, BS_SOURCE, "LevelDB block entry overrun");
        return false;
    }
    return true;
}

typedef struct {
    bs_leveldb_visit visit;
    void *ctx;
} sstable_visit_context;

static bool sstable_entry(void *opaque, const unsigned char *key, size_t key_size,
                          const unsigned char *value, size_t value_size, bs_error *e)
{
    sstable_visit_context *context = opaque;
    if (key_size < 8) {
        bs_fail(e, BS_SOURCE, "Invalid LevelDB internal key");
        return false;
    }
    uint64_t trailer = decode_fixed64(key + key_size - 8);
    uint64_t sequence = trailer >> 8;
    unsigned type = (unsigned)(trailer & 0xffu);
    if (type != 0 && type != 1) {
        bs_fail(e, BS_SOURCE, "Unsupported LevelDB value type");
        return false;
    }
    if (!context->visit)
        return true;
    return context->visit(context->ctx, key, key_size - 8, value, value_size, sequence, type == 0,
                          e);
}

typedef struct {
    uint64_t offset, size;
} block_handle;

static bool parse_handle(const unsigned char *data, size_t size, size_t *position,
                         block_handle *handle, bs_error *e)
{
    if (!read_varint64(data, size, position, &handle->offset) ||
        !read_varint64(data, size, position, &handle->size) || handle->size > LEVELDB_LIMIT) {
        bs_fail(e, BS_SOURCE, "Invalid LevelDB block handle");
        return false;
    }
    return true;
}

typedef struct {
    block_handle *handles;
    size_t count, capacity;
} handle_list;

static bool collect_index_entry(void *opaque, const unsigned char *key, size_t key_size,
                                const unsigned char *value, size_t value_size, bs_error *e)
{
    (void)key;
    (void)key_size;
    handle_list *list = opaque;
    block_handle handle;
    size_t position = 0;
    if (!parse_handle(value, value_size, &position, &handle, e))
        return false;
    if (list->count == list->capacity) {
        size_t next = list->capacity ? list->capacity * 2 : 16;
        if (next > 100000) {
            bs_fail(e, BS_SOURCE, "Too many LevelDB data blocks");
            return false;
        }
        block_handle *grown = realloc(list->handles, next * sizeof *grown);
        if (!grown) {
            bs_fail(e, BS_IO, "Out of memory");
            return false;
        }
        list->handles = grown;
        list->capacity = next;
    }
    list->handles[list->count++] = handle;
    return true;
}

bool bs_leveldb_parse_sstable(const unsigned char *data, size_t size, bs_leveldb_visit visit,
                              void *ctx, bs_error *e)
{
    const size_t footer_size = 48;
    const uint64_t magic = UINT64_C(0xdb4775248b80fb57);
    if (size < footer_size || decode_fixed64(data + size - 8) != magic) {
        bs_fail(e, BS_SOURCE, "Invalid LevelDB SSTable footer");
        return false;
    }
    const unsigned char *footer = data + size - footer_size;
    size_t position = 0;
    block_handle metaindex, index;
    if (!parse_handle(footer, footer_size - 8, &position, &metaindex, e) ||
        !parse_handle(footer, footer_size - 8, &position, &index, e)) {
        return false;
    }
    (void)metaindex;
    if (index.offset > size || index.size > size - index.offset) {
        bs_fail(e, BS_SOURCE, "LevelDB index block out of bounds");
        return false;
    }
    unsigned char *block = NULL;
    size_t block_size = 0;
    handle_list handles = {0};
    if (!decode_block(data + index.offset, (size_t)index.size, &block, &block_size, e))
        return false;
    bool ok = walk_block(block, block_size, collect_index_entry, &handles, e);
    free(block);
    if (!ok) {
        free(handles.handles);
        return false;
    }
    sstable_visit_context context = {.visit = visit, .ctx = ctx};
    for (size_t i = 0; i < handles.count; ++i) {
        block_handle h = handles.handles[i];
        if (h.offset > size || h.size > size - h.offset) {
            bs_fail(e, BS_SOURCE, "LevelDB data block out of bounds");
            ok = false;
            break;
        }
        block = NULL;
        block_size = 0;
        if (!decode_block(data + h.offset, (size_t)h.size, &block, &block_size, e)) {
            ok = false;
            break;
        }
        ok = walk_block(block, block_size, sstable_entry, &context, e);
        free(block);
        if (!ok)
            break;
    }
    free(handles.handles);
    return ok;
}

typedef struct {
    unsigned char *key;
    size_t key_size;
    unsigned char *value;
    size_t value_size;
    uint64_t sequence;
    bool deletion;
} entry;

typedef struct {
    entry *items;
    size_t count, capacity, bytes;
} entry_set;

static unsigned char *duplicate_bytes(const unsigned char *data, size_t size)
{
    unsigned char *copy = malloc(size ? size : 1);
    if (copy && size)
        memcpy(copy, data, size);
    return copy;
}

static bool collect_entry(void *opaque, const unsigned char *key, size_t key_size,
                          const unsigned char *value, size_t value_size, uint64_t sequence,
                          bool deletion, bs_error *e)
{
    entry_set *set = opaque;
    for (size_t i = 0; i < set->count; ++i) {
        entry *existing = &set->items[i];
        if (existing->key_size == key_size && !memcmp(existing->key, key, key_size)) {
            if (sequence < existing->sequence)
                return true;
            if (set->bytes >= existing->key_size + existing->value_size)
                set->bytes -= existing->key_size + existing->value_size;
            else
                set->bytes = 0;
            unsigned char *value_copy = value_size ? duplicate_bytes(value, value_size) : NULL;
            if (value_size && !value_copy) {
                bs_fail(e, BS_IO, "Out of memory");
                return false;
            }
            free(existing->value);
            existing->value = value_copy;
            existing->value_size = value_size;
            existing->sequence = sequence;
            existing->deletion = deletion;
            set->bytes += key_size + value_size;
            return true;
        }
    }
    if (set->count >= 200000 || key_size > LEVELDB_LIMIT || value_size > LEVELDB_LIMIT ||
        key_size + value_size > LEVELDB_LIMIT - set->bytes) {
        bs_fail(e, BS_SOURCE, "LevelDB directory exceeds entry or size limits");
        return false;
    }
    if (set->count == set->capacity) {
        size_t next = set->capacity ? set->capacity * 2 : 64;
        entry *grown = realloc(set->items, next * sizeof *grown);
        if (!grown) {
            bs_fail(e, BS_IO, "Out of memory");
            return false;
        }
        set->items = grown;
        set->capacity = next;
    }
    unsigned char *key_copy = duplicate_bytes(key, key_size);
    unsigned char *value_copy = value_size ? duplicate_bytes(value, value_size) : NULL;
    if (!key_copy || (value_size && !value_copy)) {
        free(key_copy);
        free(value_copy);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    set->items[set->count++] = (entry){.key = key_copy,
                                       .key_size = key_size,
                                       .value = value_copy,
                                       .value_size = value_size,
                                       .sequence = sequence,
                                       .deletion = deletion};
    set->bytes += key_size + value_size;
    return true;
}

static int entry_compare(const void *a, const void *b)
{
    const entry *left = a, *right = b;
    size_t n = left->key_size < right->key_size ? left->key_size : right->key_size;
    int c = memcmp(left->key, right->key, n);
    if (c)
        return c;
    return left->key_size < right->key_size ? -1 : left->key_size > right->key_size ? 1 : 0;
}

static bool read_file(const char *path, size_t maximum, unsigned char **data, size_t *size,
                      bs_error *e)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        bs_fail(e, errno == EACCES || errno == EPERM ? BS_PERMISSION : BS_SOURCE,
                "Cannot open LevelDB file");
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > maximum) {
        close(fd);
        bs_fail(e, BS_SOURCE, "LevelDB file is not a bounded regular file");
        return false;
    }
    size_t length = (size_t)st.st_size;
    unsigned char *buffer = malloc(length + 1);
    if (!buffer) {
        close(fd);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    size_t used = 0;
    while (used < length) {
        ssize_t n = read(fd, buffer + used, length - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            free(buffer);
            bs_fail(e, BS_BUSY, "LevelDB file changed while reading");
            return false;
        }
        used += (size_t)n;
    }
    close(fd);
    buffer[length] = 0;
    *data = buffer;
    *size = length;
    return true;
}

static int name_compare(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

bool bs_leveldb_scan(const char *directory, bs_leveldb_visit visit, void *ctx, json_t **source,
                     bs_error *e)
{
    if (source)
        *source = NULL;
    int directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory_fd < 0) {
        bs_fail(e, errno == EACCES || errno == EPERM ? BS_PERMISSION : BS_SOURCE,
                "Cannot open LevelDB directory");
        return false;
    }
    DIR *dir = fdopendir(directory_fd);
    if (!dir) {
        close(directory_fd);
        bs_fail(e, BS_IO, "Cannot enumerate LevelDB directory");
        return false;
    }
    char **names = NULL;
    size_t count = 0, capacity = 0;
    struct dirent *ent;
    bool ok = true;
    while ((ent = readdir(dir))) {
        size_t n = strlen(ent->d_name);
        bool log = n > 4 && !strcmp(ent->d_name + n - 4, ".log");
        bool table = (n > 4 && !strcmp(ent->d_name + n - 4, ".ldb")) ||
                     (n > 4 && !strcmp(ent->d_name + n - 4, ".sst"));
        if (!log && !table)
            continue;
        if (count == capacity) {
            size_t next = capacity ? capacity * 2 : 16;
            char **grown = realloc(names, next * sizeof *grown);
            if (!grown) {
                ok = false;
                break;
            }
            names = grown;
            capacity = next;
        }
        names[count] = strdup(ent->d_name);
        if (!names[count]) {
            ok = false;
            break;
        }
        ++count;
    }
    closedir(dir);
    if (!ok) {
        for (size_t i = 0; i < count; ++i)
            free(names[i]);
        free(names);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    qsort(names, count, sizeof *names, name_compare);
    entry_set set = {0};
    json_t *files = json_array();
    size_t total_bytes = 0;
    /* Read tables first, then logs, then apply sequence ordering during dedupe. */
    for (int pass = 0; pass < 2 && ok; ++pass) {
        for (size_t i = 0; i < count && ok; ++i) {
            size_t n = strlen(names[i]);
            bool log = !strcmp(names[i] + n - 4, ".log");
            if ((pass == 0) == log)
                continue;
            char *path = NULL;
            if (asprintf(&path, "%s/%s", directory, names[i]) < 0) {
                ok = false;
                break;
            }
            unsigned char *data = NULL;
            size_t size = 0;
            ok = read_file(path, LEVELDB_LIMIT, &data, &size, e);
            free(path);
            if (!ok)
                break;
            if (size > LEVELDB_LIMIT - total_bytes) {
                free(data);
                bs_fail(e, BS_SOURCE, "LevelDB directory exceeds the total size limit");
                ok = false;
                break;
            }
            total_bytes += size;
            if (log)
                ok = bs_leveldb_parse_log(data, size, collect_entry, &set, e);
            else
                ok = bs_leveldb_parse_sstable(data, size, collect_entry, &set, e);
            free(data);
            if (ok)
                json_array_append_new(files, json_string(names[i]));
        }
    }
    for (size_t i = 0; i < count; ++i)
        free(names[i]);
    free(names);
    if (!ok) {
        for (size_t i = 0; i < set.count; ++i) {
            free(set.items[i].key);
            free(set.items[i].value);
        }
        free(set.items);
        json_decref(files);
        return false;
    }
    qsort(set.items, set.count, sizeof *set.items, entry_compare);
    if (source) {
        *source = json_pack("{s:s,s:s,s:O,s:i,s:i}", "format", "leveldb", "directory", directory,
                            "files", files, "entries", (int)set.count,
                            "bytes", (int)total_bytes);
    }
    json_decref(files);
    for (size_t i = 0; i < set.count; ++i) {
        entry *item = &set.items[i];
        if (!item->deletion && visit &&
            !visit(ctx, item->key, item->key_size, item->value, item->value_size, item->sequence,
                   false, e)) {
            ok = false;
            break;
        }
    }
    for (size_t i = 0; i < set.count; ++i) {
        free(set.items[i].key);
        free(set.items[i].value);
    }
    free(set.items);
    if (!ok && source && *source) {
        json_decref(*source);
        *source = NULL;
    }
    return ok;
}
