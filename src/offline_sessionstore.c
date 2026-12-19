#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "bsess.h"
#include "bsess_platform.h"
#include "offline_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <lz4.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static unsigned char *read_stable(const char *path, size_t *length, struct stat *identity,
                                  bs_error *e)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        bs_offline_file_error(e, "Cannot open session snapshot");
        return NULL;
    }
    struct stat before, after, current;
    unsigned char *data = NULL;
    if (fstat(fd, &before))
        bs_offline_file_error(e, "Cannot stat session snapshot");
    else if (!S_ISREG(before.st_mode) || before.st_size < 0 || (uintmax_t)before.st_size > BS_LIMIT)
        bs_fail(e, BS_SOURCE, "Session snapshot is not a bounded regular file");
    else {
        size_t size = (size_t)before.st_size, done = 0;
        data = malloc(size + 1);
        if (!data)
            bs_fail(e, BS_IO, "Out of memory");
        while (data && done < size) {
            ssize_t n = read(fd, data + done, size - done);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                bs_fail(e, BS_BUSY, "Session snapshot changed while reading");
                free(data);
                data = NULL;
                break;
            }
            done += (size_t)n;
        }
        if (data && (fstat(fd, &after) || stat(path, &current) ||
                     !bs_offline_same_stat(&before, &after) ||
                     !bs_offline_same_stat(&before, &current))) {
            bs_fail(e, BS_BUSY, "Session snapshot changed while reading");
            free(data);
            data = NULL;
        }
        if (data) {
            *length = size;
            *identity = before;
            data[size] = 0;
        }
    }
    close(fd);
    return data;
}

/* Firefox session JSON can contain raw DEL/control bytes or \u0000 escapes
 * inside strings. Jansson rejects both, so normalize them inside strings while
 * preserving JSON structure and string boundaries. */
static int hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool hex4(const unsigned char *data, size_t offset, size_t size, unsigned *value)
{
    if (offset + 4 > size)
        return false;
    unsigned result = 0;
    for (size_t i = 0; i < 4; ++i) {
        int digit = hex_digit(data[offset + i]);
        if (digit < 0)
            return false;
        result = (result << 4) | (unsigned)digit;
    }
    *value = result;
    return true;
}

static bool sanitize_session_json(const unsigned char *input, size_t size, char **output,
                                  size_t *out_size, bs_error *e)
{
    *output = NULL;
    *out_size = size;
    size_t controls = 0, unsafe_escapes = 0;
    {
        bool in_string = false;
        for (size_t i = 0; i < size; ++i) {
            unsigned char c = input[i];
            if (!in_string) {
                if (c == '"')
                    in_string = true;
                continue;
            }
            if (c == '"') {
                in_string = false;
                continue;
            }
            if (c == '\\') {
                unsigned cp = 0;
                if (i + 1 < size && input[i + 1] == 'u' && hex4(input, i + 2, size, &cp)) {
                    if (cp == 0 || (cp >= 0xdc00 && cp <= 0xdfff)) {
                        ++unsafe_escapes;
                        i += 5;
                        continue;
                    }
                    if (cp >= 0xd800 && cp <= 0xdbff) {
                        unsigned low = 0;
                        bool paired = i + 12 <= size && input[i + 6] == '\\' &&
                                      input[i + 7] == 'u' &&
                                      hex4(input, i + 8, size, &low) && low >= 0xdc00 &&
                                      low <= 0xdfff;
                        if (!paired) {
                            ++unsafe_escapes;
                            i += 5;
                            continue;
                        }
                        i += 11;
                        continue;
                    }
                    i += 5;
                    continue;
                }
                if (i + 1 < size)
                    ++i;
                continue;
            }
            if (c < 0x20 || c == 0x7f)
                ++controls;
        }
    }
    if (!controls && !unsafe_escapes)
        return true;
    if (controls > (SIZE_MAX - size - 6) / 5) {
        bs_fail(e, BS_IO, "Firefox session JSON is too large to normalize");
        return false;
    }
    char *out = malloc(size + controls * 5 + 1);
    if (!out) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    static const char hex[] = "0123456789abcdef";
    size_t used = 0;
    bool in_string = false;
    for (size_t i = 0; i < size; ++i) {
        unsigned char c = input[i];
        if (!in_string) {
            if (c == '"')
                in_string = true;
            out[used++] = (char)c;
            continue;
        }
        if (c == '"') {
            in_string = false;
            out[used++] = (char)c;
            continue;
        }
        if (c == '\\') {
            unsigned cp = 0;
            if (i + 1 < size && input[i + 1] == 'u' && hex4(input, i + 2, size, &cp)) {
                if (cp == 0) {
                    memcpy(out + used, "\\ufffd", 6);
                    used += 6;
                    i += 5;
                    continue;
                }
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    unsigned low = 0;
                    bool paired = i + 12 <= size && input[i + 6] == '\\' &&
                                  input[i + 7] == 'u' &&
                                  hex4(input, i + 8, size, &low) && low >= 0xdc00 &&
                                  low <= 0xdfff;
                    if (!paired) {
                        memcpy(out + used, "\\ufffd", 6);
                        used += 6;
                        i += 5;
                        continue;
                    }
                    memcpy(out + used, input + i, 12);
                    used += 12;
                    i += 11;
                    continue;
                }
                if (cp >= 0xdc00 && cp <= 0xdfff) {
                    memcpy(out + used, "\\ufffd", 6);
                    used += 6;
                    i += 5;
                    continue;
                }
                memcpy(out + used, input + i, 6);
                used += 6;
                i += 5;
                continue;
            }
            if (i + 1 < size) {
                out[used++] = '\\';
                out[used++] = (char)input[++i];
                continue;
            }
            out[used++] = (char)c;
            continue;
        }
        if (c == 0) {
            memcpy(out + used, "\\ufffd", 6);
            used += 6;
        } else if (c < 0x20 || c == 0x7f) {
            out[used++] = '\\';
            out[used++] = 'u';
            out[used++] = '0';
            out[used++] = '0';
            out[used++] = hex[c >> 4];
            out[used++] = hex[c & 15];
        } else
            out[used++] = (char)c;
    }
    out[used] = 0;
    *output = out;
    *out_size = used;
    return true;
}

static json_t *load_session(const char *path, bool compressed, char gen[32], bs_error *e)
{
    size_t size = 0;
    struct stat st;
    unsigned char *data = read_stable(path, &size, &st, e);
    if (!data)
        return NULL;
    bs_offline_generation(&st, data, size, gen);
    char *plain = (char *)data;
    size_t length = size;
    if (compressed) {
        if (size < 12 || memcmp(data, "mozLz40\0", 8)) {
            bs_fail(e, BS_SOURCE, "Invalid Mozilla LZ4 session header");
            free(data);
            return NULL;
        }
        uint32_t declared = (uint32_t)data[8] | (uint32_t)data[9] << 8 | (uint32_t)data[10] << 16 |
                            (uint32_t)data[11] << 24;
        if (!declared || declared > BS_LIMIT || size - 12 > INT_MAX) {
            bs_fail(e, BS_SOURCE, "Mozilla LZ4 session size exceeds the limit");
            free(data);
            return NULL;
        }
        plain = malloc((size_t)declared + 1);
        if (!plain) {
            free(data);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
        int decoded =
            LZ4_decompress_safe((char *)data + 12, plain, (int)(size - 12), (int)declared);
        free(data);
        if (decoded != (int)declared) {
            free(plain);
            bs_fail(e, BS_SOURCE, "Invalid or partial Mozilla LZ4 session block");
            return NULL;
        }
        length = declared;
        plain[length] = 0;
    }
    json_error_t je;
    size_t sanitized_size = length;
    char *sanitized = NULL;
    if (!sanitize_session_json((const unsigned char *)plain, length, &sanitized,
                               &sanitized_size, e)) {
        free(plain);
        return NULL;
    }
    json_t *root =
        json_loadb(sanitized ? sanitized : plain, sanitized_size, JSON_REJECT_DUPLICATES, &je);
    free(sanitized);
    free(plain);
    if (!root || !json_is_array(json_object_get(root, "windows"))) {
        json_decref(root);
        bs_fail(e, BS_SOURCE, "Invalid Firefox session JSON");
        return NULL;
    }
    return root;
}

/* One search order for saved tabs and saved cookies. The last error prefers a
 * malformed or unreadable snapshot over later missing fallback files. */
json_t *bs_offline_load_profile_snapshot(const char *profile, char gen[32], bs_error *last)
{
    static const char *files[] = {"sessionstore-backups/recovery.jsonlz4",
                                  "sessionstore.jsonlz4",
                                  "sessionstore-backups/recovery.baklz4",
                                  "sessionstore-backups/previous.jsonlz4",
                                  "sessionstore.js",
                                  NULL};
    json_t *root = NULL;
    *last = (bs_error){0};
    for (size_t i = 0; files[i]; ++i) {
        char *path = bs_offline_join_path(profile, files[i]);
        if (!path) {
            bs_fail(last, BS_IO, "Out of memory");
            return NULL;
        }
        bs_error attempt = {0};
        root = load_session(path, i != 4, gen, &attempt);
        free(path);
        if (root)
            break;
        if (!last->code || strstr(last->message, "No such file") || attempt.code == BS_PERMISSION ||
            attempt.code == BS_BUSY)
            *last = attempt;
    }
    return root;
}

json_t *bs_ff_tabs(const char *profile, bs_error *e)
{
    char gen[32];
    bs_error last = {0};
    json_t *root = bs_offline_load_profile_snapshot(profile, gen, &last);
    if (!root) {
        if (last.code && !strstr(last.message, "No such file"))
            *e = last;
        else
            bs_fail(e, BS_SOURCE,
                    "Selected Firefox profile has no saved session snapshot; run Firefox and "
                    "exit normally, check Restore previous session, and verify --profile against "
                    "the Root Directory in about:profiles");
        return NULL;
    }
    json_t *out = json_array(), *window;
    if (!out) {
        json_decref(root);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    size_t wi;
    json_array_foreach(json_object_get(root, "windows"), wi, window)
    {
        json_t *tabs = json_object_get(window, "tabs");
        if (!json_is_array(tabs)) {
            bs_fail(e, BS_SOURCE, "Firefox session window has no tabs array");
            goto fail;
        }
        size_t ti;
        json_t *tab;
        json_array_foreach(tabs, ti, tab)
        {
            json_t *entries = json_object_get(tab, "entries");
            if (!json_is_array(entries)) {
                bs_fail(e, BS_SOURCE, "Firefox session tab has no history array");
                goto fail;
            }
            size_t count = json_array_size(entries);
            if (!count)
                continue;
            json_t *index = json_object_get(tab, "index");
            json_int_t position = index ? json_integer_value(index) : (json_int_t)count;
            if ((index && !json_is_integer(index)) || position < 1 || (uintmax_t)position > count) {
                bs_fail(e, BS_SOURCE, "Firefox session history index is out of range");
                goto fail;
            }
            json_t *entry = json_array_get(entries, (size_t)position - 1);
            const char *url = json_string_value(json_object_get(entry, "url"));
            if (!url) {
                bs_fail(e, BS_SOURCE, "Firefox session entry has no URL");
                goto fail;
            }
            const char *title = json_string_value(json_object_get(entry, "title"));
            json_t *context = json_object_get(tab, "userContextId");
            char context_id[32] = "0", id[96];
            if (context) {
                if (!json_is_integer(context) || json_integer_value(context) < 0) {
                    bs_fail(e, BS_SOURCE, "Invalid Firefox container ID");
                    goto fail;
                }
                snprintf(context_id, sizeof(context_id), "%" JSON_INTEGER_FORMAT,
                         json_integer_value(context));
            }
            snprintf(id, sizeof(id), "%s:%zu:%zu", gen, wi + 1, ti + 1);
            json_t *record = json_pack("{s:s,s:s,s:s,s:s,s:s,s:b,s:b}", "id", id, "url", url,
                                       "title", title ? title : "", "context", context_id,
                                       "generation", gen, "stale", 1, "persisted_only", 1);
            if (!record || json_array_append_new(out, record)) {
                bs_fail(e, BS_IO, "Out of memory");
                goto fail;
            }
        }
    }
    json_decref(root);
    return out;
fail:
    json_decref(root);
    json_decref(out);
    return NULL;
}


static const char *domain_without_dot(const char *domain)
{
    return domain && *domain == '.' ? domain + 1 : domain;
}

static bool context_identity_equal(const char *a, const char *b)
{
    if (!a || !b)
        return !a && !b;
    if (bs_offline_numeric_context(a) && bs_offline_numeric_context(b))
        return strtoull(a, NULL, 10) == strtoull(b, NULL, 10);
    return !strcmp(a, b);
}

static bool json_identity_equal(const json_t *a, const json_t *b)
{
    if (!a || !b)
        return !a && !b;
    return json_equal(a, b) != 0;
}

/* Cookie identity for combining two persisted sources. Snapshot originAttributes
 * are canonicalized to the compact database suffix, so the spelling is compared
 * as well: distinct unknown isolation attributes must not collapse into one
 * candidate. */
static bool cookie_identity_equal(const json_t *a, const json_t *b)
{
    if (strcmp(bs_str(a, "name"), bs_str(b, "name")) ||
        strcasecmp(domain_without_dot(bs_str(a, "domain")),
                   domain_without_dot(bs_str(b, "domain"))) ||
        strcmp(bs_str(a, "path"), bs_str(b, "path")))
        return false;
    json_t *ah = json_object_get(a, "host_only"), *bh = json_object_get(b, "host_only");
    int a_state = json_is_true(ah) ? 1 : json_is_false(ah) ? 0 : -1;
    int b_state = json_is_true(bh) ? 1 : json_is_false(bh) ? 0 : -1;
    if (a_state != b_state)
        return false;
    if (!context_identity_equal(json_string_value(json_object_get(a, "context")),
                                json_string_value(json_object_get(b, "context"))))
        return false;
    if (strcmp(bs_str(a, "origin_attributes"), bs_str(b, "origin_attributes")))
        return false;
    return json_identity_equal(json_object_get(a, "partition"), json_object_get(b, "partition"));
}

static bool cookie_identity_present(json_t *cookies, const json_t *record)
{
    size_t i;
    json_t *existing;
    json_array_foreach(cookies, i, existing)
    {
        if (json_is_object(existing) && cookie_identity_equal(existing, record))
            return true;
    }
    return false;
}

static int attribute_key_rank(const char *key)
{
    static const char *const order[] = {"userContextId", "privateBrowsingId",
                                        "firstPartyDomain", "geckoViewSessionContextId",
                                        "partitionKey"};
    for (size_t i = 0; i < sizeof order / sizeof *order; ++i)
        if (!strcmp(key, order[i]))
            return (int)i;
    return (int)(sizeof order / sizeof *order);
}

static int attribute_key_compare(const void *left, const void *right)
{
    const char *a = *(const char *const *)left, *b = *(const char *const *)right;
    int ra = attribute_key_rank(a), rb = attribute_key_rank(b);
    if (ra != rb)
        return ra < rb ? -1 : 1;
    return strcmp(a, b);
}

static bool attribute_is_default(const char *key, json_t *value)
{
    if (!strcmp(key, "userContextId") || !strcmp(key, "privateBrowsingId"))
        return json_is_integer(value) && json_integer_value(value) == 0;
    if (!strcmp(key, "firstPartyDomain") || !strcmp(key, "geckoViewSessionContextId") ||
        !strcmp(key, "partitionKey"))
        return json_is_string(value) && !*json_string_value(value);
    return false;
}

static char *attribute_value_text(json_t *value)
{
    if (json_is_string(value))
        return strdup(json_string_value(value));
    if (json_is_integer(value)) {
        char text[32];
        snprintf(text, sizeof(text), "%" JSON_INTEGER_FORMAT, json_integer_value(value));
        return strdup(text);
    }
    return json_dumps(value, JSON_COMPACT | JSON_ENCODE_ANY | JSON_SORT_KEYS);
}

static bool attribute_unreserved(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '-' || c == '.' || c == '_' || c == '~';
}

static size_t attribute_encoded_size(const char *text)
{
    size_t size = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (attribute_unreserved(*p))
            ++size;
        else
            size += 3;
    }
    return size;
}

static char *attribute_encode(char *out, const char *text)
{
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (attribute_unreserved(*p))
            *out++ = (char)*p;
        else {
            *out++ = '%';
            *out++ = hex[*p >> 4];
            *out++ = hex[*p & 15];
        }
    }
    return out;
}

/* Sessionstore stores originAttributes as an object. Re-encode it in the
 * database suffix syntax so the lossless decoder stays the only
 * interpretation of context and partition scope. */
static json_t *origin_attributes_text(json_t *attributes)
{
    if (json_is_string(attributes))
        return json_incref(attributes);
    if (!json_is_object(attributes))
        return json_null();
    size_t count = json_object_size(attributes);
    const char **keys = calloc(count ? count : 1, sizeof(*keys));
    char **texts = calloc(count ? count : 1, sizeof(*texts));
    if (!keys || !texts) {
        free(keys);
        free(texts);
        return NULL;
    }
    size_t used = 0;
    const char *key;
    json_t *value;
    json_object_foreach(attributes, key, value)
    {
        if (!attribute_is_default(key, value))
            keys[used++] = key;
    }
    qsort(keys, used, sizeof(*keys), attribute_key_compare);
    size_t size = used ? (size_t)1 : (size_t)2; /* NUL; '^' is counted with the entries */
    bool ok = true;
    for (size_t i = 0; i < used; ++i) {
        texts[i] = attribute_value_text(json_object_get(attributes, keys[i]));
        if (!texts[i]) {
            ok = false;
            break;
        }
        size += attribute_encoded_size(keys[i]) + 1 + attribute_encoded_size(texts[i]) + 1;
    }
    json_t *out = NULL;
    if (ok) {
        char *text = malloc(size);
        if (!text)
            ok = false;
        else {
            char *p = text;
            if (used)
                *p++ = '^';
            for (size_t i = 0; i < used; ++i) {
                p = attribute_encode(p, keys[i]);
                *p++ = '=';
                p = attribute_encode(p, texts[i]);
                *p++ = '&';
            }
            if (used)
                --p;
            *p = 0;
            out = json_string(text);
            free(text);
        }
    }
    for (size_t i = 0; i < used; ++i)
        free(texts[i]);
    free(texts);
    free(keys);
    return out;
}

static json_t *session_flag(json_t *entry, const char *const keys[])
{
    for (size_t i = 0; keys[i]; ++i) {
        json_t *value = json_object_get(entry, keys[i]);
        if (json_is_boolean(value))
            return json_boolean(json_is_true(value));
    }
    return json_null();
}

static json_t *session_same_site(json_t *entry)
{
    json_t *value = json_object_get(entry, "sameSite");
    if (json_is_string(value)) {
        const char *text = json_string_value(value);
        if (!strcasecmp(text, "none"))
            return json_string("none");
        if (!strcasecmp(text, "lax"))
            return json_string("lax");
        if (!strcasecmp(text, "strict"))
            return json_string("strict");
        return json_null();
    }
    if (!json_is_integer(value))
        return json_null();
    switch (json_integer_value(value)) {
    case 0:
        return json_string("none");
    case 1:
        return json_string("lax");
    case 2:
        return json_string("strict");
    default:
        return json_null();
    }
}

static json_t *session_time(json_t *entry, const char *key)
{
    json_t *value = json_object_get(entry, key);
    return json_is_integer(value) ? json_real((double)json_integer_value(value) / 1000000.0)
                                  : json_null();
}

static bool record_field(json_t *record, const char *key, json_t *value)
{
    return json_object_set_new(record, key, value) == 0;
}

/* Normalize one saved sessionstore cookie. SessionCookies stores only session
 * cookies; name and path may be omitted. A record with invalid required fields
 * is skipped; NULL with e->code set means an allocation or encoding failure. */
static json_t *session_cookie_record(json_t *entry, bs_error *e)
{
    json_t *name = json_object_get(entry, "name");
    json_t *value = json_object_get(entry, "value");
    json_t *host = json_object_get(entry, "host");
    json_t *path = json_object_get(entry, "path");
    if (!json_is_string(value) || !json_is_string(host) || (name && !json_is_string(name)) ||
        (path && !json_is_string(path)))
        return NULL;
    json_t *record = json_object();
    if (!record) {
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    bool session = !json_is_false(json_object_get(entry, "isSession"));
    json_t *origin = origin_attributes_text(json_object_get(entry, "originAttributes"));
    bool failed = !origin;
    if (!failed) {
        json_t *expires = json_null();
        if (!session) {
            json_t *expiry = json_object_get(entry, "expiry");
            expires = json_is_integer(expiry)  ? json_integer(json_integer_value(expiry))
                      : json_is_number(expiry) ? json_real(json_number_value(expiry))
                                               : json_null();
        }
        failed = !record_field(record, "name",
                               json_string(json_is_string(name) ? json_string_value(name) : "")) ||
                 failed;
        failed = !record_field(record, "value", json_incref(value)) || failed;
        failed = !record_field(record, "domain", json_incref(host)) || failed;
        failed = !record_field(record, "path",
                               json_string(json_is_string(path) ? json_string_value(path) : "")) ||
                 failed;
        failed = !record_field(record, "expires", expires) || failed;
        failed =
            !record_field(record, "secure",
                          session_flag(entry, (const char *const[]){"secure", "isSecure", NULL})) ||
            failed;
        failed = !record_field(record, "http_only",
                               session_flag(entry, (const char *const[]){"httponly", "isHttpOnly",
                                                                         "httpOnly", NULL})) ||
                 failed;
        failed = !record_field(record, "same_site", session_same_site(entry)) || failed;
        failed = !record_field(record, "session_only", json_boolean(session)) || failed;
        failed = !record_field(record, "origin_attributes", origin) || failed;
        failed =
            !record_field(record, "creation_utc", session_time(entry, "creationTime")) || failed;
        failed =
            !record_field(record, "last_accessed", session_time(entry, "lastAccessed")) || failed;
    }
    if (!failed) {
        const char *domain = json_string_value(host);
        failed = !record_field(record, "host_only", json_boolean(domain[0] != '.')) || failed;
        failed = !record_field(record, "host_only_basis",
                               json_string("Firefox leading-dot storage convention")) ||
                 failed;
        json_t *context, *partition;
        bs_offline_origin_metadata(json_string_value(json_object_get(record, "origin_attributes")),
                                    &context, &partition);
        failed = !record_field(record, "context", context) || failed;
        failed = !record_field(record, "partition", partition) || failed;
        failed = !record_field(record, "applicability", json_string("unknown")) || failed;
    }
    if (failed) {
        json_decref(record);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    return record;
}

/* Saved restart cookies complement moz_cookies. Database rows win an identity
 * match, and snapshot-only rows keep their own scope. A missing or unreadable
 * snapshot never blocks the database result. */
bool bs_offline_merge_session_cookies(json_t *cookies, const char *profile, const bs_options *o,
                                  const char *url, char gen[32], size_t *added, size_t *duplicates,
                                  size_t *skipped, bs_error *e)
{
    *added = *duplicates = *skipped = 0;
    gen[0] = 0;
    bs_error snapshot_error = {0};
    json_t *root = bs_offline_load_profile_snapshot(profile, gen, &snapshot_error);
    if (!root) {
        gen[0] = 0; /* a failed parse may have written a candidate generation */
        return true;
    }
    json_t *saved = json_object_get(root, "cookies");
    if (!json_is_array(saved)) {
        gen[0] = 0; /* the snapshot was read, but it carries no saved cookies */
        json_decref(root);
        return true;
    }
    bs_url parts = {0};
    if (!bs_url_parse(url, &parts, e)) {
        json_decref(root);
        return false;
    }
    const char *wanted = o->context ? o->context : "0";
    bool ok = true;
    if (!bs_offline_numeric_context(wanted)) {
        bs_fail(e, BS_USAGE, "Firefox offline context must be a numeric container ID");
        ok = false;
    }
    size_t index;
    json_t *entry;
    json_array_foreach(saved, index, entry)
    {
        if (!ok)
            break;
        if (!json_is_object(entry)) {
            ++*skipped;
            continue;
        }
        bs_error record_error = {0};
        json_t *record = session_cookie_record(entry, &record_error);
        if (!record) {
            if (record_error.code) {
                *e = record_error;
                ok = false;
            } else
                ++*skipped;
            continue;
        }
        bs_cookie_metadata view = bs_cookie_decode(record);
        const char *context = view.context;
        bool selected = !context || strtoull(context, NULL, 10) == strtoull(wanted, NULL, 10);
        bs_cookie_query query = {&parts, NULL, NULL, o->include_expired};
        if (!selected || !bs_cookie_applies(&view, &query, (double)time(NULL))) {
            json_decref(record);
            continue;
        }
        if (cookie_identity_present(cookies, record)) {
            ++*duplicates;
            json_decref(record);
            continue;
        }
        if (json_array_append_new(cookies, record)) {
            bs_fail(e, BS_IO, "Out of memory");
            ok = false;
            break;
        }
        ++*added;
    }
    bs_url_free(&parts);
    json_decref(root);
    return ok;
}
