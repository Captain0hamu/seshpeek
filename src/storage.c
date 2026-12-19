#include "bsess.h"
#include "bsess_leveldb.h"
#include "bsess_platform.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <lz4.h>
#include <openssl/evp.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    const char *browser, *profile, *wanted_origin;
    json_t *records;
    size_t bytes;
    long timeout_ms;
    bool truncated;
} storage_context;

static bool valid_utf8(const unsigned char *data, size_t size)
{
    size_t i = 0;
    while (i < size) {
        unsigned char c = data[i];
        size_t extra;
        uint32_t value;
        if (c < 0x80) {
            if (!c)
                return false;
            ++i;
            continue;
        }
        if ((c & 0xe0) == 0xc0) {
            extra = 1;
            value = c & 0x1f;
            if (value < 2)
                return false;
        } else if ((c & 0xf0) == 0xe0) {
            extra = 2;
            value = c & 0x0f;
        } else if ((c & 0xf8) == 0xf0) {
            extra = 3;
            value = c & 0x07;
            if (value > 4)
                return false;
        } else
            return false;
        if (i + extra >= size)
            return false;
        for (size_t j = 1; j <= extra; ++j) {
            unsigned char next = data[i + j];
            if ((next & 0xc0) != 0x80)
                return false;
            value = (value << 6) | (next & 0x3f);
        }
        if ((extra == 2 && value < 0x800) || (extra == 3 && value < 0x10000) ||
            value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            return false;
        i += extra + 1;
    }
    return true;
}

static json_t *text_or_base64(const unsigned char *data, size_t size, const char **encoding)
{
    if (valid_utf8(data, size)) {
        json_t *text = json_stringn((const char *)data, size);
        if (text) {
            *encoding = "utf-8";
            return text;
        }
    }
    size_t encoded = 4 * ((size + 2) / 3) + 1;
    unsigned char *buffer = malloc(encoded);
    if (!buffer)
        return NULL;
    int length = EVP_EncodeBlock(buffer, data, (int)size);
    if (length < 0) {
        free(buffer);
        return NULL;
    }
    json_t *text = json_stringn((const char *)buffer, (size_t)length);
    free(buffer);
    if (text)
        *encoding = "base64";
    return text;
}

static unsigned char *decode_utf16le(const unsigned char *data, size_t size, size_t *output_size,
                                     bool *ok)
{
    *ok = false;
    if (size % 2)
        return NULL;
    size_t pairs = size / 2;
    size_t capacity = pairs * 3 + 1;
    unsigned char *out = malloc(capacity);
    if (!out)
        return NULL;
    size_t used = 0;
    for (size_t i = 0; i < pairs; ++i) {
        uint32_t cp = (uint32_t)data[i * 2] | (uint32_t)data[i * 2 + 1] << 8;
        if (cp >= 0xd800 && cp <= 0xdbff) {
            if (i + 1 >= pairs) {
                free(out);
                return NULL;
            }
            uint32_t low = (uint32_t)data[(i + 1) * 2] | (uint32_t)data[(i + 1) * 2 + 1] << 8;
            if (low < 0xdc00 || low > 0xdfff) {
                free(out);
                return NULL;
            }
            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
            ++i;
        } else if (cp >= 0xdc00 && cp <= 0xdfff) {
            free(out);
            return NULL;
        } else if (cp == 0) {
            free(out);
            return NULL;
        }
        if (cp < 0x80)
            out[used++] = (unsigned char)cp;
        else if (cp < 0x800) {
            out[used++] = (unsigned char)(0xc0 | (cp >> 6));
            out[used++] = (unsigned char)(0x80 | (cp & 0x3f));
        } else if (cp < 0x10000) {
            out[used++] = (unsigned char)(0xe0 | (cp >> 12));
            out[used++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
            out[used++] = (unsigned char)(0x80 | (cp & 0x3f));
        } else {
            out[used++] = (unsigned char)(0xf0 | (cp >> 18));
            out[used++] = (unsigned char)(0x80 | ((cp >> 12) & 0x3f));
            out[used++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
            out[used++] = (unsigned char)(0x80 | (cp & 0x3f));
        }
    }
    out[used] = 0;
    *output_size = used;
    *ok = true;
    return out;
}

static unsigned char *latin1_to_utf8(const unsigned char *data, size_t size, size_t *output_size)
{
    unsigned char *out = malloc(size * 2 + 1);
    if (!out)
        return NULL;
    size_t used = 0;
    for (size_t i = 0; i < size; ++i) {
        unsigned char c = data[i];
        if (c < 0x80)
            out[used++] = c;
        else {
            out[used++] = (unsigned char)(0xc0 | (c >> 6));
            out[used++] = (unsigned char)(0x80 | (c & 0x3f));
        }
    }
    out[used] = 0;
    *output_size = used;
    return out;
}

/* Chromium CachedStorageArea localStorage strings: StorageFormat enum
 * UTF16 = 0, Latin1 = 1 (serialized on disk, do not reorder). */
static unsigned char *decode_chrome_storage_string(const unsigned char *data, size_t size,
                                                   size_t *output_size, bool *decoded_format)
{
    *decoded_format = false;
    if (!size) {
        unsigned char *empty = calloc(1, 1);
        if (empty)
            *output_size = 0;
        return empty;
    }
    if (data[0] == 0) {
        bool ok = false;
        size_t converted = 0;
        unsigned char *utf8 = decode_utf16le(data + 1, size - 1, &converted, &ok);
        if (!ok) {
            free(utf8);
            return NULL;
        }
        *output_size = converted;
        *decoded_format = true;
        return utf8;
    }
    if (data[0] == 1) {
        unsigned char *utf8 = latin1_to_utf8(data + 1, size - 1, output_size);
        if (utf8)
            *decoded_format = true;
        return utf8;
    }
    unsigned char *raw = malloc(size + 1);
    if (!raw)
        return NULL;
    memcpy(raw, data, size);
    raw[size] = 0;
    *output_size = size;
    return raw;
}

/* Convert an ASCII/UTF-8 origin directory token such as
 * https+++example.test or https_example.test_0.indexeddb.leveldb. */
static char *origin_from_leaf(const char *leaf, bool firefox)
{
    if (!leaf || !*leaf)
        return NULL;
    const char *scheme_end = NULL;
    if (!strncmp(leaf, "https", 5) && (leaf[5] == '+' || leaf[5] == '_' || !leaf[5]))
        scheme_end = leaf + 5;
    else if (!strncmp(leaf, "http", 4) && (leaf[4] == '+' || leaf[4] == '_' || !leaf[4]))
        scheme_end = leaf + 4;
    else if (!strncmp(leaf, "moz-extension", 13) &&
             (leaf[13] == '+' || leaf[13] == '_'))
        scheme_end = leaf + 13;
    else if (!strncmp(leaf, "chrome-extension", 16) &&
             (leaf[16] == '+' || leaf[16] == '_'))
        scheme_end = leaf + 16;
    if (!scheme_end)
        return NULL;
    const char *rest = scheme_end;
    while (*rest == '+' || *rest == '_')
        ++rest;
    char scheme[32];
    size_t scheme_len = (size_t)(scheme_end - leaf);
    if (scheme_len >= sizeof scheme)
        return NULL;
    memcpy(scheme, leaf, scheme_len);
    scheme[scheme_len] = 0;
    char *host = strdup(rest);
    if (!host)
        return NULL;
    if (firefox) {
        /* Firefox encodes ':' as '+' in origin directory names. Strip
         * origin-attribute suffixes and restore the port separator. */
        char *suffix = strchr(host, '^');
        if (suffix)
            *suffix = 0;
        for (char *p = host; *p; ++p)
            if (*p == '+')
                *p = ':';
    } else {
        char *suffix = strstr(host, ".indexeddb");
        if (!suffix)
            suffix = strstr(host, ".localstorage");
        if (!suffix) {
            free(host);
            return NULL;
        }
        *suffix = 0;
        /* Chromium IndexedDB/localStorage directory names append _<port>. */
        char *port = strrchr(host, '_');
        if (port && port[1] && strspn(port + 1, "0123456789") == strlen(port + 1)) {
            bool zero_port = !strcmp(port + 1, "0");
            if (zero_port)
                *port = 0;
            else
                *port = ':';
        }
    }
    char *origin = NULL;
    if (asprintf(&origin, "%s://%s", scheme, host) < 0)
        origin = NULL;
    free(host);
    return origin;
}

static char *wanted_origin_from_url(const char *url, const char *scheme, const char *host)
{
    /* bs_url_parse exposes scheme/host/path; preserve an explicit port from
     * the original URL because browser storage origins include the port. */
    const char *marker = strstr(url, "://");
    const char *authority = marker ? marker + 3 : NULL;
    const char *end = authority;
    if (authority) {
        const char *slash = strchr(authority, '/');
        const char *query = strchr(authority, '?');
        const char *fragment = strchr(authority, '#');
        end = authority + strlen(authority);
        if (slash && slash < end)
            end = slash;
        if (query && query < end)
            end = query;
        if (fragment && fragment < end)
            end = fragment;
        const char *port = NULL;
        if (*authority == '[') {
            const char *bracket = memchr(authority, ']', (size_t)(end - authority));
            if (bracket && bracket + 1 < end && bracket[1] == ':')
                port = bracket + 2;
        } else {
            const char *colon = memchr(authority, ':', (size_t)(end - authority));
            if (colon)
                port = colon + 1;
        }
        if (port && port < end && strspn(port, "0123456789") == (size_t)(end - port)) {
            unsigned long long number = strtoull(port, NULL, 10);
            bool default_port = !number || (!strcmp(scheme, "http") && number == 80) ||
                                (!strcmp(scheme, "https") && number == 443);
            if (!default_port) {
                char *origin = NULL;
                if (asprintf(&origin, "%s://%s:%llu", scheme, host, number) < 0)
                    origin = NULL;
                return origin;
            }
        }
    }
    char *origin = NULL;
    if (asprintf(&origin, "%s://%s", scheme, host) < 0)
        origin = NULL;
    return origin;
}

static bool origin_matches(const storage_context *context, const char *origin)
{
    if (!context->wanted_origin || !*context->wanted_origin)
        return true;
    return origin && !strcmp(origin, context->wanted_origin);
}

static bool safe_relative_path(const char *base, const char *relative)
{
    char path[4096];
    size_t used = strlen(base);
    if (!used || used >= sizeof path)
        return false;
    memcpy(path, base, used + 1);
    const char *part = relative;
    while (*part) {
        while (*part == '/')
            ++part;
        if (!*part)
            break;
        const char *slash = strchr(part, '/');
        size_t length = slash ? (size_t)(slash - part) : strlen(part);
        if (!length || used + 1 + length >= sizeof path)
            return false;
        path[used++] = '/';
        memcpy(path + used, part, length);
        used += length;
        path[used] = 0;
        struct stat st;
        if (lstat(path, &st))
            return errno == ENOENT || errno == ENOTDIR;
        if (S_ISLNK(st.st_mode))
            return false;
        part = slash ? slash + 1 : part + length;
    }
    return true;
}

static bool add_record(storage_context *context, const char *origin, const char *area,
                       const char *origin_encoding, const json_t *key, json_t *value,
                       const char *value_encoding, const char *source, const char *extra_key,
                       const char *extra_value, const char *limitation, bs_error *e)
{
    if (!origin_matches(context, origin))
        return true;
    if (json_array_size(context->records) >= 100000) {
        context->truncated = true;
        return true;
    }
    json_t *record = json_pack("{s:s,s:s,s:s,s:s,s:s,s:O,s:O,s:s,s:s}", "browser",
                               context->browser, "backend", "offline", "profile",
                               context->profile, "origin", origin ? origin : "", "area", area,
                               "key", key, "value", value, "key_encoding",
                               origin_encoding ? origin_encoding : "utf-8", "value_encoding",
                               value_encoding ? value_encoding : "utf-8");
    if (!record) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    if (source)
        json_object_set_new(record, "source", json_string(source));
    if (extra_key && extra_value)
        json_object_set_new(record, extra_key, json_string(extra_value));
    if (limitation)
        json_object_set_new(record, "limitation", json_string(limitation));
    size_t dumped = 0;
    char *encoded = json_dumps(record, JSON_COMPACT);
    if (!encoded) {
        json_decref(record);
        bs_fail(e, BS_IO, "Cannot encode storage record");
        return false;
    }
    dumped = strlen(encoded);
    free(encoded);
    if (dumped > BS_LIMIT - context->bytes) {
        context->truncated = true;
        json_decref(record);
        return true;
    }
    context->bytes += dumped;
    if (json_array_append_new(context->records, record)) {
        bs_fail(e, BS_IO, "Cannot retain storage record");
        return false;
    }
    return true;
}

static char *decode_key_utf8(const unsigned char *key, size_t size, const char **encoding)
{
    if (valid_utf8(key, size)) {
        char *out = malloc(size + 1);
        if (!out)
            return NULL;
        if (size)
            memcpy(out, key, size);
        out[size] = 0;
        *encoding = "utf-8";
        return out;
    }
    unsigned char *encoded = malloc(4 * ((size + 2) / 3) + 1);
    if (!encoded)
        return NULL;
    int length = EVP_EncodeBlock(encoded, key, (int)size);
    if (length < 0) {
        free(encoded);
        return NULL;
    }
    encoded[length] = 0;
    *encoding = "base64";
    return (char *)encoded;
}

typedef struct {
    storage_context *context;
    const char *origin;
    const char *area;
    const char *source_name;
    bool extension;
    const char *extension_id;
} leveldb_visit_context;

static bool visit_chrome_localstorage(void *opaque, const unsigned char *key, size_t key_size,
                                      const unsigned char *value, size_t value_size,
                                      uint64_t sequence, bool deletion, bs_error *e)
{
    (void)sequence;
    (void)deletion;
    leveldb_visit_context *visit = opaque;
    if (visit->extension) {
        const char *key_encoding = NULL;
        char *decoded_key = decode_key_utf8(key, key_size, &key_encoding);
        if (!decoded_key)
            return true;
        json_t *key_json = json_string(decoded_key);
        free(decoded_key);
        const char *value_encoding = NULL;
        bool formatted = false;
        size_t decoded_size = 0;
        unsigned char *decoded = decode_chrome_storage_string(value, value_size, &decoded_size,
                                                              &formatted);
        const unsigned char *payload = value;
        size_t payload_size = value_size;
        if (formatted && decoded) {
            payload = decoded;
            payload_size = decoded_size;
        }
        json_t *text = text_or_base64(payload, payload_size, &value_encoding);
        free(decoded);
        bool good = add_record(visit->context, visit->origin, visit->area, key_encoding, key_json,
                               text ? text : json_null(),
                               value_encoding ? value_encoding : "base64", visit->source_name,
                               "extension_id", visit->extension_id, NULL, e);
        json_decref(key_json);
        if (text)
            json_decref(text);
        return good;
    }
    if (!key_size || key[0] != '_')
        return true; /* META:/version keys are not user values. */
    const unsigned char *nul = memchr(key + 1, 0, key_size - 1);
    if (!nul)
        return true;
    size_t origin_size = (size_t)(nul - (key + 1));
    if (!origin_size || origin_size > 4096) {
        bs_fail(e, BS_SOURCE, "Chrome localStorage key has an invalid origin");
        return false;
    }
    char *origin = strndup((const char *)(key + 1), origin_size);
    if (!origin) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    if (!origin_matches(visit->context, origin)) {
        free(origin);
        return true;
    }
    const unsigned char *entry_key = nul + 1;
    size_t entry_key_size = key_size - (size_t)(entry_key - key);
    if (entry_key_size >= 5 && !memcmp(entry_key, "META:", 5)) {
        free(origin);
        return true;
    }
    size_t decoded_key_size = 0;
    bool key_formatted = false;
    unsigned char *decoded_key_bytes = decode_chrome_storage_string(
        entry_key, entry_key_size, &decoded_key_size, &key_formatted);
    if (!decoded_key_bytes) {
        decoded_key_bytes = malloc(entry_key_size + 1);
        if (!decoded_key_bytes) {
            free(origin);
            return true;
        }
        memcpy(decoded_key_bytes, entry_key, entry_key_size);
        decoded_key_bytes[entry_key_size] = 0;
        decoded_key_size = entry_key_size;
        key_formatted = false;
    }
    const char *key_encoding = NULL;
    json_t *key_json = text_or_base64(decoded_key_bytes, decoded_key_size, &key_encoding);
    free(decoded_key_bytes);
    if (!key_json) {
        free(origin);
        return true;
    }
    size_t decoded_value_size = 0;
    bool value_formatted = false;
    unsigned char *decoded_value = decode_chrome_storage_string(
        value, value_size, &decoded_value_size, &value_formatted);
    const unsigned char *value_bytes = value;
    size_t value_bytes_size = value_size;
    if (value_formatted && decoded_value) {
        value_bytes = decoded_value;
        value_bytes_size = decoded_value_size;
    }
    const char *value_encoding = NULL;
    json_t *value_json = text_or_base64(value_bytes, value_bytes_size, &value_encoding);
    free(decoded_value);
    bool good = add_record(visit->context, origin, "localStorage", key_encoding, key_json,
                           value_json ? value_json : json_null(),
                           value_encoding ? value_encoding : "base64", visit->source_name, NULL,
                           NULL,
                           "Decoded from Chromium LevelDB localStorage records using "
                           "CachedStorageArea StorageFormat (UTF16=0, Latin1=1).",
                           e);
    json_decref(key_json);
    if (value_json)
        json_decref(value_json);
    free(origin);
    return good;
}

static bool visit_generic_leveldb(void *opaque, const unsigned char *key, size_t key_size,
                                  const unsigned char *value, size_t value_size, uint64_t sequence,
                                  bool deletion, bs_error *e)
{
    (void)sequence;
    (void)deletion;
    leveldb_visit_context *visit = opaque;
    const char *key_encoding = NULL;
    if (visit->extension)
        return visit_chrome_localstorage(opaque, key, key_size, value, value_size, sequence,
                                          deletion, e);
    char *decoded_key = decode_key_utf8(key, key_size, &key_encoding);
    if (!decoded_key)
        return true;
    json_t *key_json = json_string(decoded_key);
    free(decoded_key);
    const char *value_encoding = NULL;
    json_t *value_json = text_or_base64(value, value_size, &value_encoding);
    bool good = add_record(visit->context, visit->origin, visit->area, key_encoding, key_json,
                           value_json ? value_json : json_null(),
                           value_encoding ? value_encoding : "base64", visit->source_name, NULL,
                           NULL,
                           "IndexedDB LevelDB keys/values are raw encoded records; binary values "
                           "are base64 and structured values are not decoded into objects.",
                           e);
    json_decref(key_json);
    if (value_json)
        json_decref(value_json);
    return good;
}

static bool scan_chrome_dir_leveldb(storage_context *context, const char *directory,
                                    const char *origin, const char *area, bool extension,
                                    const char *extension_id, const char *source_name,
                                    bs_error *e)
{
    struct stat st;
    if (lstat(directory, &st) || !S_ISDIR(st.st_mode))
        return true;
    leveldb_visit_context visit = {.context = context,
                                   .origin = origin,
                                   .area = area,
                                   .source_name = source_name,
                                   .extension = extension,
                                   .extension_id = extension_id};
    bs_error probe = {0};
    json_t *source = NULL;
    bool local_storage = extension || !strcmp(area, "localStorage");
    bool ok = bs_leveldb_scan(directory,
                              local_storage ? visit_chrome_localstorage : visit_generic_leveldb,
                              &visit, &source, &probe);
    json_decref(source);
    if (!ok) {
        *e = probe;
        return false;
    }
    return true;
}

static bool scan_chrome_storage(storage_context *context, const char *profile, bs_error *e)
{
    char *roots[2] = {strdup(profile), NULL};
    char *def = NULL;
    if (asprintf(&def, "%s/Default", profile) >= 0) {
        struct stat st;
        if (!lstat(def, &st) && S_ISDIR(st.st_mode))
            roots[1] = def;
        else
            free(def);
    }
    bool ok = true;
    for (size_t r = 0; r < 2 && ok; ++r) {
        const char *root = roots[r];
        if (!root)
            continue;
        char *local = NULL, *ext = NULL, *sync = NULL, *idb = NULL;
        if (asprintf(&local, "%s/Local Storage/leveldb", root) < 0 ||
            asprintf(&ext, "%s/Local Extension Settings", root) < 0 ||
            asprintf(&sync, "%s/Sync Extension Settings", root) < 0 ||
            asprintf(&idb, "%s/IndexedDB", root) < 0) {
            bs_fail(e, BS_IO, "Out of memory");
            ok = false;
        }
        if (ok && local && safe_relative_path(root, "Local Storage/leveldb"))
            ok = scan_chrome_dir_leveldb(context, local, NULL, "localStorage", false, NULL,
                                         "Local Storage/leveldb", e);
        if (ok && ext && safe_relative_path(root, "Local Extension Settings")) {
            DIR *dir = opendir(ext);
            if (dir) {
                struct dirent *ent;
                while (ok && (ent = readdir(dir))) {
                    if (ent->d_name[0] == '.')
                        continue;
                    char *path = NULL;
                    if (asprintf(&path, "%s/%s", ext, ent->d_name) < 0) {
                        ok = false;
                        break;
                    }
                    char *origin = NULL;
                    if (asprintf(&origin, "chrome-extension://%s", ent->d_name) < 0)
                        origin = NULL;
                    char *rel = NULL;
                    if (asprintf(&rel, "Local Extension Settings/%s", ent->d_name) < 0)
                        rel = NULL;
                    ok = origin && rel && safe_relative_path(root, rel) &&
                         scan_chrome_dir_leveldb(context, path, origin,
                                                 "extension-storage", true, ent->d_name,
                                                 "Local Extension Settings", e);
                    free(rel);
                    free(origin);
                    free(path);
                }
                closedir(dir);
            }
        }
        if (ok && sync && safe_relative_path(root, "Sync Extension Settings")) {
            DIR *dir = opendir(sync);
            if (dir) {
                struct dirent *ent;
                while (ok && (ent = readdir(dir))) {
                    if (ent->d_name[0] == '.')
                        continue;
                    char *path = NULL, *origin = NULL;
                    char *rel = NULL;
                    if (asprintf(&path, "%s/%s", sync, ent->d_name) < 0 ||
                        asprintf(&origin, "chrome-extension://%s", ent->d_name) < 0 ||
                        asprintf(&rel, "Sync Extension Settings/%s", ent->d_name) < 0)
                        ok = false;
                    else if (safe_relative_path(root, rel))
                        ok = scan_chrome_dir_leveldb(context, path, origin,
                                                     "extension-sync-storage", true, ent->d_name,
                                                     "Sync Extension Settings", e);
                    free(rel);
                    free(path);
                    free(origin);
                }
                closedir(dir);
            }
        }
        if (ok && idb && safe_relative_path(root, "IndexedDB")) {
            DIR *dir = opendir(idb);
            if (dir) {
                struct dirent *ent;
                while (ok && (ent = readdir(dir))) {
                    if (ent->d_name[0] == '.')
                        continue;
                    size_t n = strlen(ent->d_name);
                    if (n < 8 || strcmp(ent->d_name + n - 8, ".leveldb"))
                        continue;
                    char *path = NULL;
                    if (asprintf(&path, "%s/%s", idb, ent->d_name) < 0) {
                        ok = false;
                        break;
                    }
                    char *origin = origin_from_leaf(ent->d_name, false);
                    char *rel = NULL;
                    if (asprintf(&rel, "IndexedDB/%s", ent->d_name) < 0)
                        rel = NULL;
                    ok = rel && safe_relative_path(root, rel) &&
                         scan_chrome_dir_leveldb(context, path, origin ? origin : ent->d_name,
                                                 "indexeddb", false, NULL,
                                                 "IndexedDB/<origin>.leveldb", e);
                    free(rel);
                    free(origin);
                    free(path);
                }
                closedir(dir);
            }
        }
        free(local);
        free(ext);
        free(sync);
        free(idb);
    }
    free(roots[0]);
    free(roots[1]);
    return ok;
}

typedef struct {
    storage_context *context;
    const char *origin;
    const char *area;
    const char *source_name;
} sqlite_visit_context;

static json_t *firefox_localstorage_sqlite(sqlite3 *db, void *opaque, bs_error *e)
{
    sqlite_visit_context *visit = opaque;
    if (!origin_matches(visit->context, visit->origin))
        return json_array();
    json_t *rows = json_array();
    sqlite3_stmt *stmt = NULL;
    bool truncated_break = false;
    size_t local_bytes = 0;
    int rc = sqlite3_prepare_v2(db, "SELECT key,value,utf16,compressed FROM data", -1, &stmt,
                                NULL);
    if (rc != SQLITE_OK) {
        /* Older schemas may lack compressed/utf16 flags. */
        sqlite3_finalize(stmt);
        stmt = NULL;
        rc = sqlite3_prepare_v2(db, "SELECT key,value,0,0 FROM data", -1, &stmt, NULL);
    }
    if (rc != SQLITE_OK) {
        bs_fail(e, BS_SOURCE, "Firefox localStorage database has no data table");
        return NULL;
    }
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const unsigned char *key = sqlite3_column_blob(stmt, 0);
        int key_size = sqlite3_column_bytes(stmt, 0);
        const unsigned char *value = sqlite3_column_blob(stmt, 1);
        int value_size = sqlite3_column_bytes(stmt, 1);
        int utf16 = sqlite3_column_int(stmt, 2);
        int compressed = sqlite3_column_int(stmt, 3);
        if (key_size < 0 || value_size < 0 || (uintmax_t)key_size > BS_LIMIT ||
            (uintmax_t)value_size > BS_LIMIT) {
            sqlite3_finalize(stmt);
            json_decref(rows);
            bs_fail(e, BS_SOURCE, "Firefox localStorage record exceeds limits");
            return NULL;
        }
        size_t row_bytes = (size_t)key_size + (size_t)value_size + 128;
        if (json_array_size(rows) >= 100000 || row_bytes > BS_LIMIT - visit->context->bytes ||
            row_bytes > BS_LIMIT - visit->context->bytes - local_bytes) {
            visit->context->truncated = true;
            truncated_break = true;
            break;
        }
        local_bytes += row_bytes;
        const char *encoding = "utf-8";
        char *decoded_key = decode_key_utf8(key ? key : (const unsigned char *)"", (size_t)key_size,
                                           &encoding);
        if (!decoded_key)
            continue;
        json_t *key_json = json_string(decoded_key);
        free(decoded_key);
        const unsigned char *payload = value ? value : (const unsigned char *)"";
        size_t payload_size = (size_t)value_size;
        unsigned char *allocated = NULL;
        if (compressed && payload_size >= 12 && !memcmp(payload, "mozLz40\0", 8)) {
            uint32_t declared = (uint32_t)payload[8] | (uint32_t)payload[9] << 8 |
                                (uint32_t)payload[10] << 16 | (uint32_t)payload[11] << 24;
            if (declared && declared <= BS_LIMIT && payload_size - 12 <= (size_t)INT_MAX) {
                allocated = malloc((size_t)declared + 1);
                if (allocated) {
                    int decoded = LZ4_decompress_safe((const char *)payload + 12,
                                                      (char *)allocated, (int)(payload_size - 12),
                                                      (int)declared);
                    if (decoded == (int)declared) {
                        payload = allocated;
                        payload_size = declared;
                        allocated[payload_size] = 0;
                    } else {
                        free(allocated);
                        allocated = NULL;
                    }
                }
            }
        }
        const char *value_encoding = NULL;
        json_t *value_json = NULL;
        if (utf16) {
            size_t converted = 0;
            bool ok = false;
            unsigned char *utf8 = decode_utf16le(payload, payload_size, &converted, &ok);
            if (ok) {
                value_json = text_or_base64(utf8, converted, &value_encoding);
                free(utf8);
            }
        }
        if (!value_json)
            value_json = text_or_base64(payload, payload_size, &value_encoding);
        json_t *record = json_pack("{s:s,s:s,s:s,s:s,s:s,s:O,s:O,s:s,s:s}", "browser",
                                   visit->context->browser, "backend", "offline", "profile",
                                   visit->context->profile, "origin", visit->origin, "area",
                                   visit->area, "key", key_json, "value",
                                   value_json ? value_json : json_null(), "source",
                                   visit->source_name, "value_encoding",
                                   value_encoding ? value_encoding : "base64");
        if (!record) {
            json_decref(key_json);
            json_decref(value_json);
            free(allocated);
            sqlite3_finalize(stmt);
            json_decref(rows);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
        if (utf16)
            json_object_set_new(record, "value_encoding_detail", json_string("utf-16le"));
        if (compressed)
            json_object_set_new(record, "compressed", json_boolean(1));
        json_array_append_new(rows, record);
        json_decref(key_json);
        json_decref(value_json);
        free(allocated);
    }
    sqlite3_finalize(stmt);
    if (truncated_break)
        rc = SQLITE_DONE;
    if (rc != SQLITE_DONE) {
        json_decref(rows);
        bs_fail(e, BS_SOURCE, "Firefox localStorage SQLite query failed");
        return NULL;
    }
    return rows;
}

static json_t *firefox_indexeddb_sqlite(sqlite3 *db, void *opaque, bs_error *e)
{
    sqlite_visit_context *visit = opaque;
    if (!origin_matches(visit->context, visit->origin))
        return json_array();
    json_t *rows = json_array();
    sqlite3_stmt *stmt = NULL;
    bool has_object_data = false;
    if (sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table'", -1, &stmt,
                           NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(stmt, 0);
            if (name && !strcmp(name, "object_data"))
                has_object_data = true;
        }
    }
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (!has_object_data)
        return rows;
    if (sqlite3_prepare_v2(db, "SELECT key,data FROM object_data", -1, &stmt, NULL) !=
        SQLITE_OK) {
        json_decref(rows);
        bs_fail(e, BS_SOURCE, "Firefox IndexedDB object_data schema is unsupported");
        return NULL;
    }
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const unsigned char *key = sqlite3_column_blob(stmt, 0);
        int key_size = sqlite3_column_bytes(stmt, 0);
        const unsigned char *value = sqlite3_column_blob(stmt, 1);
        int value_size = sqlite3_column_bytes(stmt, 1);
        if (key_size < 0 || value_size < 0 || (uintmax_t)key_size > BS_LIMIT ||
            (uintmax_t)value_size > BS_LIMIT)
            continue;
        const char *key_encoding = NULL;
        char *decoded_key = decode_key_utf8(key ? key : (const unsigned char *)"",
                                           (size_t)key_size, &key_encoding);
        if (!decoded_key)
            continue;
        json_t *key_json = json_string(decoded_key);
        free(decoded_key);
        const char *value_encoding = NULL;
        json_t *value_json = text_or_base64(value ? value : (const unsigned char *)"",
                                            (size_t)value_size, &value_encoding);
        json_t *record = json_pack(
            "{s:s,s:s,s:s,s:s,s:s,s:O,s:O,s:s,s:s}", "browser", visit->context->browser,
            "backend", "offline", "profile", visit->context->profile, "origin", visit->origin,
            "area", visit->area, "key", key_json, "value",
            value_json ? value_json : json_null(), "source", visit->source_name,
            "value_encoding", value_encoding ? value_encoding : "base64");
        if (!record) {
            json_decref(key_json);
            json_decref(value_json);
            sqlite3_finalize(stmt);
            json_decref(rows);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
        json_object_set_new(
            record, "limitation",
            json_string("Raw Firefox IndexedDB object_data key/data; structured values are not "
                        "decoded into objects."));
        json_array_append_new(rows, record);
        json_decref(key_json);
        json_decref(value_json);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        json_decref(rows);
        bs_fail(e, BS_SOURCE, "Firefox IndexedDB SQLite query failed");
        return NULL;
    }
    return rows;
}

static bool scan_firefox_sqlite(storage_context *context, const char *path, const char *origin,
                                const char *area, const char *source_name, bool localstorage,
                                bs_error *e)
{
    struct stat st;
    if (lstat(path, &st) || !S_ISREG(st.st_mode))
        return true;
    sqlite_visit_context visit = {.context = context,
                                  .origin = origin,
                                  .area = area,
                                  .source_name = source_name};
    json_t *rows = bs_private_db_read(
        path, localstorage ? firefox_localstorage_sqlite : firefox_indexeddb_sqlite, &visit,
        context->timeout_ms > 0 ? context->timeout_ms : 10000, NULL, e);
    if (!rows)
        return false;
    size_t i;
    json_t *record;
    json_array_foreach(rows, i, record)
    {
        if (json_array_size(context->records) >= 100000) {
            context->truncated = true;
            break;
        }
        char *encoded = json_dumps(record, JSON_COMPACT);
        if (!encoded) {
            json_decref(rows);
            bs_fail(e, BS_IO, "Cannot encode storage record");
            return false;
        }
        size_t dumped = strlen(encoded);
        free(encoded);
        if (dumped > BS_LIMIT - context->bytes) {
            context->truncated = true;
            continue;
        }
        context->bytes += dumped;
        if (json_array_append(context->records, record)) {
            json_decref(rows);
            bs_fail(e, BS_IO, "Cannot retain storage record");
            return false;
        }
    }
    json_decref(rows);
    return true;
}

static bool scan_firefox_storage(storage_context *context, const char *profile, bs_error *e)
{
    char *root = NULL;
    if (asprintf(&root, "%s/storage/default", profile) < 0) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    if (!safe_relative_path(profile, "storage/default")) {
        free(root);
        return true;
    }
    DIR *dir = opendir(root);
    if (!dir) {
        free(root);
        if (errno == ENOENT || errno == ENOTDIR)
            return true;
        bs_fail(e, BS_SOURCE, "Cannot enumerate Firefox storage directory");
        return false;
    }
    bool ok = true;
    struct dirent *ent;
    while (ok && (ent = readdir(dir))) {
        if (ent->d_name[0] == '.')
            continue;
        char *origin = origin_from_leaf(ent->d_name, true);
        char *base = NULL;
        if (!origin) {
            free(origin);
            continue;
        }
        if (asprintf(&base, "%s/%s", root, ent->d_name) < 0) {
            free(origin);
            ok = false;
            continue;
        }
        char *rel_origin = NULL, *rel_idb = NULL;
        if (asprintf(&rel_origin, "storage/default/%s", ent->d_name) < 0)
            rel_origin = NULL;
        bool origin_safe = rel_origin && safe_relative_path(profile, rel_origin);
        if (asprintf(&rel_idb, "storage/default/%s/idb", ent->d_name) < 0)
            rel_idb = NULL;
        bool idb_safe = rel_idb && safe_relative_path(profile, rel_idb);
        free(rel_origin);
        free(rel_idb);
        if (!origin_safe) {
            free(base);
            free(origin);
            continue;
        }
        char *ls = NULL, *idb = NULL;
        if (asprintf(&ls, "%s/ls/data.sqlite", base) < 0 ||
            asprintf(&idb, "%s/idb", base) < 0) {
            ok = false;
        }
        if (ok && ls)
            ok = scan_firefox_sqlite(context, ls, origin, "localStorage",
                                     "storage/default/<origin>/ls/data.sqlite", true, e);
        if (ok && idb && idb_safe) {
            DIR *idbs = opendir(idb);
            if (idbs) {
                struct dirent *file;
                while (ok && (file = readdir(idbs))) {
                    size_t n = strlen(file->d_name);
                    if (n < 8 || strcmp(file->d_name + n - 7, ".sqlite"))
                        continue;
                    char *path = NULL;
                    if (asprintf(&path, "%s/%s", idb, file->d_name) < 0) {
                        ok = false;
                        break;
                    }
                    const char *area =
                        !strncmp(origin, "moz-extension://", 16) ? "extension-storage" : "indexeddb";
                    ok = scan_firefox_sqlite(context, path, origin, area,
                                             "storage/default/<origin>/idb/*.sqlite", false, e);
                    free(path);
                }
                closedir(idbs);
            }
        }
        free(ls);
        free(idb);
        free(base);
        free(origin);
    }
    closedir(dir);
    /* Legacy Firefox layout: indexedDB/<origin>/ *.sqlite (read-only fallback). */
    char *legacy = NULL;
    if (ok && asprintf(&legacy, "%s/indexedDB", profile) >= 0) {
        DIR *old = opendir(legacy);
        if (old) {
            struct dirent *origin_ent;
            while (ok && (origin_ent = readdir(old))) {
                if (origin_ent->d_name[0] == '.')
                    continue;
                char *path = NULL;
                struct stat st;
                if (asprintf(&path, "%s/%s", legacy, origin_ent->d_name) < 0) {
                    ok = false;
                    break;
                }
                if (stat(path, &st) || !S_ISDIR(st.st_mode)) {
                    free(path);
                    continue;
                }
                DIR *files = opendir(path);
                if (files) {
                    struct dirent *file;
                    while (ok && (file = readdir(files))) {
                        size_t n = strlen(file->d_name);
                        if (n < 8 || strcmp(file->d_name + n - 7, ".sqlite"))
                            continue;
                        char *db = NULL;
                        if (asprintf(&db, "%s/%s", path, file->d_name) < 0) {
                            ok = false;
                            break;
                        }
                        char *legacy_origin = origin_from_leaf(origin_ent->d_name, true);
                        ok = scan_firefox_sqlite(context, db,
                                                 legacy_origin ? legacy_origin : origin_ent->d_name,
                                                 "indexeddb", "indexedDB/<origin>/*.sqlite",
                                                 false, e);
                        free(legacy_origin);
                        free(db);
                    }
                    closedir(files);
                }
                free(path);
            }
            closedir(old);
        }
        free(legacy);
    }
    free(root);
    return ok;
}

json_t *bs_storage_extract(const char *browser, const char *profile, const bs_options *o,
                           const char *url, json_t **source, bs_error *e)
{
    if (source)
        *source = NULL;
    if (!browser || !profile) {
        bs_fail(e, BS_USAGE, "Storage extraction requires browser and profile");
        return NULL;
    }
    char *wanted_origin = NULL;
    if (url && *url) {
        bs_url parsed = {0};
        if (!bs_url_parse(url, &parsed, e))
            return NULL;
        wanted_origin = wanted_origin_from_url(url, parsed.scheme, parsed.host);
        bs_url_free(&parsed);
        if (!wanted_origin) {
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
    }
    storage_context context = {.browser = browser,
                               .profile = profile,
                               .wanted_origin = wanted_origin,
                               .records = json_array(),
                               .bytes = 0,
                               .timeout_ms = o && o->timeout_ms > 0 ? o->timeout_ms : 10000,
                               .truncated = false};
    if (!context.records) {
        free(wanted_origin);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    bool ok = !strcmp(browser, "firefox") ? scan_firefox_storage(&context, profile, e)
                                          : scan_chrome_storage(&context, profile, e);
    free(wanted_origin);
    if (!ok) {
        json_decref(context.records);
        return NULL;
    }
    if (source) {
        *source = json_pack(
            "{s:s,s:s,s:s,s:s,s:b,s:b,s:s}", "browser", browser, "backend", "offline", "profile",
            profile, "storage", "localStorage/IndexedDB/extension-storage", "persisted_only", 1,
            "truncated", context.truncated,
            "limitations",
            "Only persisted browser storage is read; structured IndexedDB values remain raw "
            "encoded records and live page state may be missing.");
        if (!*source) {
            json_decref(context.records);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
    }
    return context.records;
}
