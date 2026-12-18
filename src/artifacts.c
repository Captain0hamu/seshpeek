#include "bsess.h"
#include "bsess_platform.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <openssl/evp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ARTIFACT_FILE_LIMIT (16u * 1024u * 1024u)
#define ARTIFACT_LINE_LIMIT 65536u
#define ARTIFACT_WALK_DEPTH 4
#define ARTIFACT_RECORD_LIMIT 100000

typedef struct {
    const char *pattern;
    const char *kind;
} token_pattern;

static const token_pattern patterns[] = {
    {"ghp_", "github-token"},       {"gho_", "github-token"},
    {"ghu_", "github-token"},       {"ghs_", "github-token"},
    {"github_pat_", "github-token"}, {"AKIA", "aws-access-key"},
    {"ASIA", "aws-access-key"},     {"glpat-", "gitlab-token"},
    {"xoxb-", "slack-token"},       {"xoxp-", "slack-token"},
    {"xoxa-", "slack-token"},       {"xoxr-", "slack-token"},
    {"sk_live_", "stripe-key"},     {"sk_test_", "stripe-key"},
    {"rk_live_", "stripe-key"},     {"AIza", "google-api-key"},
    {"eyJ", "jwt"},                 {"-----BEGIN", "private-key"},
};

#define PATTERN_COUNT (sizeof patterns / sizeof patterns[0])
#define AC_CHARS 128

typedef struct {
    int next[AC_CHARS];
    int fail;
    unsigned long long output_mask;
} ac_node;

typedef struct {
    ac_node *nodes;
    size_t count, capacity;
} ac_automaton;

static char *format_alloc(const char *format, ...)
{
    va_list ap, copy;
    va_start(ap, format);
    va_copy(copy, ap);
    int needed = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    char *result = NULL;
    if (needed >= 0) {
        size_t size = (size_t)needed + 1;
        result = malloc(size);
        if (result)
            vsnprintf(result, size, format, ap);
    }
    va_end(ap);
    return result;
}

static bool ac_init(ac_automaton *ac)
{
    ac->capacity = 256;
    ac->nodes = calloc(ac->capacity, sizeof *ac->nodes);
    if (!ac->nodes)
        return false;
    ac->count = 1;
    for (size_t i = 0; i < ac->capacity; ++i)
        for (int c = 0; c < AC_CHARS; ++c)
            ac->nodes[i].next[c] = -1;
    return true;
}

static void ac_free(ac_automaton *ac)
{
    free(ac->nodes);
    memset(ac, 0, sizeof *ac);
}

static int ac_new_node(ac_automaton *ac)
{
    if (ac->count == ac->capacity) {
        size_t next = ac->capacity * 2;
        ac_node *grown = realloc(ac->nodes, next * sizeof *grown);
        if (!grown)
            return -1;
        memset(grown + ac->capacity, 0, (next - ac->capacity) * sizeof *grown);
        for (size_t i = ac->capacity; i < next; ++i) {
            grown[i].fail = 0;
            grown[i].output_mask = 0;
            for (int c = 0; c < AC_CHARS; ++c)
                grown[i].next[c] = -1;
        }
        ac->nodes = grown;
        ac->capacity = next;
    }
    int index = (int)ac->count++;
    ac->nodes[index].fail = 0;
    ac->nodes[index].output_mask = 0;
    for (int c = 0; c < AC_CHARS; ++c)
        ac->nodes[index].next[c] = -1;
    return index;
}

static bool ac_build(ac_automaton *ac)
{
    if (!ac_init(ac))
        return false;
    for (size_t p = 0; p < PATTERN_COUNT; ++p) {
        int state = 0;
        const unsigned char *text = (const unsigned char *)patterns[p].pattern;
        for (size_t i = 0; text[i]; ++i) {
            unsigned c = text[i];
            if (c >= AC_CHARS) {
                ac_free(ac);
                return false;
            }
            if (ac->nodes[state].next[c] < 0) {
                int node = ac_new_node(ac);
                if (node < 0) {
                    ac_free(ac);
                    return false;
                }
                ac->nodes[state].next[c] = node;
            }
            state = ac->nodes[state].next[c];
        }
        ac->nodes[state].output_mask |= UINT64_C(1) << p;
    }
    int *queue = malloc(ac->count * sizeof *queue);
    if (!queue) {
        ac_free(ac);
        return false;
    }
    size_t head = 0, tail = 0;
    for (int c = 0; c < AC_CHARS; ++c) {
        int child = ac->nodes[0].next[c];
        if (child >= 0) {
            ac->nodes[child].fail = 0;
            queue[tail++] = child;
        } else
            ac->nodes[0].next[c] = 0;
    }
    while (head < tail) {
        int state = queue[head++];
        ac->nodes[state].output_mask |= ac->nodes[ac->nodes[state].fail].output_mask;
        for (int c = 0; c < AC_CHARS; ++c) {
            int child = ac->nodes[state].next[c];
            if (child >= 0) {
                ac->nodes[child].fail = ac->nodes[ac->nodes[state].fail].next[c];
                queue[tail++] = child;
            } else
                ac->nodes[state].next[c] = ac->nodes[ac->nodes[state].fail].next[c];
        }
    }
    free(queue);
    return true;
}

static double shannon_entropy(const char *text, size_t size)
{
    if (!size)
        return 0;
    size_t counts[256] = {0};
    for (size_t i = 0; i < size; ++i)
        counts[(unsigned char)text[i]]++;
    double entropy = 0;
    for (size_t i = 0; i < 256; ++i) {
        if (!counts[i])
            continue;
        double p = (double)counts[i] / (double)size;
        entropy -= p * log2(p);
    }
    return entropy;
}

static bool is_token_char(unsigned char c)
{
    return isalnum(c) || c == '_' || c == '-' || c == '.' || c == '=' || c == '+' || c == '/';
}

static bool name_is_secret(const char *name)
{
    static const char *words[] = {"password", "passwd", "pwd",       "secret", "token",
                                  "api_key",  "apikey", "access_key", "secret_key", "auth",
                                  "credential", "session", "cookie", "client_secret"};
    for (size_t i = 0; i < sizeof words / sizeof *words; ++i)
        if (strcasestr(name, words[i]))
            return true;
    return false;
}

static json_t *decode_jwt(const char *token, size_t size)
{
    const char *dot1 = memchr(token, '.', size);
    if (!dot1)
        return NULL;
    const char *second_start = dot1 + 1;
    const char *dot2 = memchr(second_start, '.', (size_t)(token + size - second_start));
    if (!dot2)
        return NULL;
    json_t *jwt = json_object();
    if (!jwt)
        return NULL;
    json_object_set_new(jwt, "signature_verified", json_false());
    json_object_set_new(jwt, "validation", json_string("decoded-unverified; signature not checked"));
    const char *segments[2] = {token, second_start};
    size_t segment_sizes[2] = {(size_t)(dot1 - token), (size_t)(dot2 - second_start)};
    const char *names[2] = {"header", "payload"};
    for (int part = 0; part < 2; ++part) {
        size_t length = segment_sizes[part];
        if (length % 4 == 1 || length > 4096) {
            json_object_set_new(jwt, names[part], json_null());
            continue;
        }
        size_t padded = length + ((4 - length % 4) % 4);
        char *input = malloc(padded + 1);
        if (!input)
            continue;
        for (size_t i = 0; i < length; ++i) {
            char c = segments[part][i];
            input[i] = c == '-' ? '+' : c == '_' ? '/' : c;
        }
        for (size_t i = length; i < padded; ++i)
            input[i] = '=';
        input[padded] = 0;
        unsigned char *decoded = malloc(padded / 4 * 3 + 1);
        if (!decoded) {
            free(input);
            continue;
        }
        int n = EVP_DecodeBlock(decoded, (const unsigned char *)input, (int)padded);
        free(input);
        if (n < 0) {
            free(decoded);
            json_object_set_new(jwt, names[part], json_null());
            continue;
        }
        size_t realsize = (size_t)n;
        if (length % 4 == 2)
            realsize -= 2;
        else if (length % 4 == 3)
            realsize -= 1;
        json_error_t je;
        json_t *object = json_loadb((const char *)decoded, realsize, 0, &je);
        free(decoded);
        if (json_is_object(object))
            json_object_set_new(jwt, names[part], object);
        else {
            json_decref(object);
            json_object_set_new(jwt, names[part], json_null());
        }
    }
    json_t *payload = json_object_get(jwt, "payload");
    if (json_is_object(payload)) {
        const char *fields[] = {"exp", "iat", "nbf", "sub", "scope", "iss", "aud"};
        json_t *claims = json_object();
        for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i) {
            json_t *value = json_object_get(payload, fields[i]);
            if (value)
                json_object_set(claims, fields[i], value);
        }
        json_t *exp = json_object_get(claims, "exp");
        if (json_is_number(exp)) {
            double expiry = json_number_value(exp);
            json_object_set_new(claims, "expired",
                                json_boolean(expiry <= (double)time(NULL)));
        }
        json_object_set_new(jwt, "claims", claims);
    }
    return jwt;
}

typedef struct {
    const bs_options *options;
    const char *artifact_type;
    const char *root_label;
    json_t *records;
    size_t bytes;
    size_t files_scanned;
    size_t symlinks_skipped;
    size_t depth_skipped;
    size_t oversized_skipped;
    bool truncated;
    double min_score;
} artifact_context;

static size_t compute_score(const char *token, size_t token_size, const char *kind,
                            const char *name, double *entropy_out, unsigned *format_score_out,
                            unsigned *entropy_score_out, unsigned *name_score_out)
{
    double entropy = shannon_entropy(token, token_size);
    unsigned format_score = 0;
    if (kind && *kind) {
        if (!strcmp(kind, "private-key"))
            format_score = 70;
        else if (!strcmp(kind, "jwt"))
            format_score = 55;
        else if (!strcmp(kind, "linux-private-key") || !strcmp(kind, "wk-private-key"))
            format_score = 45;
        else
            format_score = 50;
    }
    unsigned entropy_score = (unsigned)(unsigned)(fmin(fmax(entropy / 6.0, 0.0), 1.0) * 30.0 + 0.5);
    unsigned name_score = name && *name && name_is_secret(name) ? 25 : 0;
    if (token_size < 8 && strcmp(kind ? kind : "", "jwt") && strcmp(kind ? kind : "", "private-key"))
        format_score = format_score > 20 ? format_score - 30 : 0;
    unsigned score = format_score + entropy_score + name_score;
    if (score > 100)
        score = 100;
    if (entropy_out)
        *entropy_out = entropy;
    if (format_score_out)
        *format_score_out = format_score;
    if (entropy_score_out)
        *entropy_score_out = entropy_score;
    if (name_score_out)
        *name_score_out = name_score;
    return score;
}

static bool add_artifact_record(artifact_context *context, const char *path, size_t line,
                                const char *kind, const char *name, const char *value,
                                size_t value_size, json_t *jwt)
{
    double entropy = 0;
    unsigned format_score = 0, entropy_score = 0, name_score = 0;
    size_t final_score = compute_score(value, value_size, kind, name, &entropy, &format_score,
                                       &entropy_score, &name_score);
    if ((double)final_score < context->min_score) {
        json_decref(jwt);
        return true;
    }
    json_t *record = json_pack(
        "{s:s,s:s,s:s,s:s,s:s,s:s,s:i,s:s}", "kind", "artifact-candidate", "artifact_type",
        context->artifact_type, "path", path, "source", context->root_label, "format",
        kind ? kind : "generic-secret", "validation",
        "candidate-unverified; server acceptance not tested", "line", (int)line, "name",
        name ? name : "");
    if (!record) {
        json_decref(jwt);
        return false;
    }
    json_t *value_json = NULL;
    if (strcmp(kind ? kind : "", "private-key") &&
        strcmp(kind ? kind : "", "encrypted-private-key")) {
        bool valid = true;
        for (size_t i = 0; i < value_size; ++i)
            if (!(unsigned char)value[i] || (unsigned char)value[i] < 0x20) {
                valid = false;
                break;
            }
        value_json = valid ? json_stringn(value, value_size) : NULL;
    }
    json_object_set_new(record, "value", value_json ? value_json : json_null());
    json_object_set_new(record, "score", json_integer((json_int_t)final_score));
    json_object_set_new(record, "entropy", json_real(entropy));
    json_object_set_new(record, "score_components",
                        json_pack("{s:i,s:i,s:i}", "format", (int)format_score, "entropy",
                                  (int)entropy_score, "name_dictionary", (int)name_score));
    if (jwt)
        json_object_set_new(record, "jwt", jwt);
    char *encoded = json_dumps(record, JSON_COMPACT);
    if (!encoded) {
        json_decref(record);
        return false;
    }
    size_t bytes = strlen(encoded);
    free(encoded);
    if (json_array_size(context->records) >= ARTIFACT_RECORD_LIMIT ||
        bytes > BS_LIMIT - context->bytes) {
        context->truncated = true;
        json_decref(record);
        return true;
    }
    context->bytes += bytes;
    if (json_array_append_new(context->records, record)) {
        json_decref(record);
        return false;
    }
    return true;
}

typedef struct {
    char *value;
    size_t size;
} seen_value;

typedef struct {
    seen_value *items;
    size_t count, capacity;
} seen_set;

static bool seen_add(seen_set *set, const char *value, size_t size)
{
    for (size_t i = 0; i < set->count; ++i)
        if (set->items[i].size == size && !memcmp(set->items[i].value, value, size))
            return false;
    if (set->count == set->capacity) {
        size_t next = set->capacity ? set->capacity * 2 : 16;
        seen_value *grown = realloc(set->items, next * sizeof *grown);
        if (!grown)
            return true;
        set->items = grown;
        set->capacity = next;
    }
    char *copy = malloc(size + 1);
    if (!copy)
        return true;
    memcpy(copy, value, size);
    copy[size] = 0;
    set->items[set->count++] = (seen_value){copy, size};
    if (set->count > 4096) {
        free(set->items[0].value);
        memmove(&set->items[0], &set->items[1], (set->count - 1) * sizeof *set->items);
        --set->count;
    }
    return true;
}

static void seen_free(seen_set *set)
{
    for (size_t i = 0; i < set->count; ++i)
        free(set->items[i].value);
    free(set->items);
}

static bool process_line(artifact_context *context, ac_automaton *ac, seen_set *seen,
                         const char *path, size_t line_number, const char *line, size_t length)
{
    if (length > ARTIFACT_LINE_LIMIT)
        length = ARTIFACT_LINE_LIMIT;
    int state = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)line[i];
        if (c >= AC_CHARS)
            c = 0;
        state = ac->nodes[state].next[c];
        unsigned long long mask = ac->nodes[state].output_mask;
        if (!mask)
            continue;
        for (size_t p = 0; p < PATTERN_COUNT; ++p) {
            if (!(mask & (UINT64_C(1) << p)))
                continue;
            size_t pattern_size = strlen(patterns[p].pattern);
            if (i + 1 < pattern_size)
                continue;
            size_t start = i + 1 - pattern_size;
            if (!strcmp(patterns[p].pattern, "-----BEGIN")) {
                if (!strstr(line + start, "PRIVATE KEY-----"))
                    continue;
                bool encrypted = strstr(line, "ENCRYPTED") != NULL;
                if (!add_artifact_record(context, path, line_number,
                                         encrypted ? "encrypted-private-key" : "private-key",
                                         "PRIVATE_KEY", line + start,
                                         strnlen(line + start, length - start), NULL))
                    return false;
                continue;
            }
            size_t end = i + 1;
            while (end < length && is_token_char((unsigned char)line[end]) && end - start < 512)
                ++end;
            if (end - start < pattern_size + 4)
                continue;
            const char *kind = patterns[p].kind;
            json_t *jwt = NULL;
            if (!strcmp(kind, "jwt")) {
                jwt = decode_jwt(line + start, end - start);
                if (!jwt)
                    continue;
            }
            if (seen && !seen_add(seen, line + start, end - start)) {
                json_decref(jwt);
                continue;
            }
            if (!add_artifact_record(context, path, line_number, kind, NULL, line + start,
                                     end - start, jwt))
                return false;
            /* A token can contain several pattern substrings; process one token once. */
            size_t skip = end - 1;
            i = skip;
            state = 0;
        }
    }
    /* Assignment-style names: KEY=value, KEY: value, and "password value". */
    size_t position = 0;
    while (position < length) {
        while (position < length &&
               !(isalnum((unsigned char)line[position]) || line[position] == '_' ||
                 line[position] == '-'))
            ++position;
        size_t start = position;
        while (position < length &&
               (isalnum((unsigned char)line[position]) || line[position] == '_' ||
                line[position] == '-'))
            ++position;
        if (position == start || position - start >= 128)
            continue;
        char candidate[128];
        memcpy(candidate, line + start, position - start);
        candidate[position - start] = 0;
        if (!name_is_secret(candidate))
            continue;
        size_t cursor = position;
        while (cursor < length && (line[cursor] == ' ' || line[cursor] == '\t'))
            ++cursor;
        if (cursor < length && line[cursor] == '"' && cursor + 1 < length &&
            line[cursor + 1] == ':')
            ++cursor;
        if (cursor < length && (line[cursor] == '=' || line[cursor] == ':'))
            ++cursor;
        else if (cursor == position)
            continue;
        while (cursor < length && (line[cursor] == ' ' || line[cursor] == '\t'))
            ++cursor;
        if (cursor >= length)
            continue;
        const char *value = line + cursor;
        size_t value_size = 0;
        if (*value == '"' || *value == '\'') {
            char quote = *value++;
            while (value + value_size < line + length && value[value_size] != quote &&
                   value[value_size] != '\n')
                ++value_size;
        } else {
            while (value + value_size < line + length &&
                   !isspace((unsigned char)value[value_size]) &&
                   value[value_size] != ',' && value[value_size] != ';' &&
                   value[value_size] != '}')
                ++value_size;
        }
        if (value_size >= 8 && value_size <= 4096 && seen &&
            seen_add(seen, value, value_size)) {
            json_t *jwt = NULL;
            const char *kind = NULL;
            if (value_size > 3 && !memcmp(value, "eyJ", 3)) {
                jwt = decode_jwt(value, value_size);
                kind = jwt ? "jwt" : NULL;
            }
            if (!add_artifact_record(context, path, line_number, kind, candidate, value,
                                     value_size, jwt))
                return false;
        }
    }
    return true;
}

typedef struct {
    char *buffer;
    size_t size, capacity;
} line_buffer;

static bool line_append(line_buffer *buffer, const char *data, size_t size)
{
    if (size > ARTIFACT_LINE_LIMIT - buffer->size)
        return false;
    if (buffer->size + size + 1 > buffer->capacity) {
        size_t next = buffer->capacity ? buffer->capacity * 2 : 4096;
        while (next < buffer->size + size + 1)
            next *= 2;
        if (next > ARTIFACT_LINE_LIMIT + 1)
            next = ARTIFACT_LINE_LIMIT + 1;
        char *grown = realloc(buffer->buffer, next);
        if (!grown)
            return false;
        buffer->buffer = grown;
        buffer->capacity = next;
    }
    memcpy(buffer->buffer + buffer->size, data, size);
    buffer->size += size;
    buffer->buffer[buffer->size] = 0;
    return true;
}

static bool scan_fd(artifact_context *context, int fd, const char *path,
                    ac_automaton *ac, bool line_mode)
{
    (void)line_mode;
    line_buffer line = {0};
    seen_set seen = {0};
    char chunk[8192];
    size_t line_number = 0;
    bool ok = true;
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fd, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            ok = false;
            break;
        }
        if (n == 0)
            break;
        total += (size_t)n;
        if (total > ARTIFACT_FILE_LIMIT) {
            context->oversized_skipped++;
            ok = false;
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (chunk[i] == '\n') {
                ++line_number;
                if (line.size &&
                    !process_line(context, ac, &seen, path, line_number, line.buffer,
                                  line.size)) {
                    ok = false;
                    break;
                }
                line.size = 0;
                if (line.buffer)
                    line.buffer[0] = 0;
            } else if (!line_append(&line, &chunk[i], 1)) {
                if (line.size == 0) {
                    ok = false;
                    break;
                }
                ++line_number;
                if (!process_line(context, ac, &seen, path, line_number, line.buffer,
                                  line.size)) {
                    ok = false;
                    break;
                }
                line.size = 0;
                if (line.buffer)
                    line.buffer[0] = 0;
                if (!line_append(&line, &chunk[i], 1)) {
                    ok = false;
                    break;
                }
            }
        }
        if (!ok)
            break;
    }
    if (ok && line.size) {
        ++line_number;
        ok = process_line(context, ac, &seen, path, line_number, line.buffer, line.size);
    }
    if (ok)
        context->files_scanned++;
    seen_free(&seen);
    free(line.buffer);
    return ok;
}

static int open_regular_path(const char *path, struct stat *st)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return -1;
    if (fstat(fd, st) || !S_ISREG(st->st_mode) || st->st_size < 0 ||
        (uintmax_t)st->st_size > ARTIFACT_FILE_LIMIT) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool safe_relative_path(const char *base, const char *relative)
{
    char path[4096];
    size_t used = strlen(base);
    if (used == 0 || used >= sizeof path)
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
        if (length == 0 || used + 1 + length >= sizeof path)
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

static void scan_known_file(artifact_context *context, ac_automaton *ac, const char *path,
                            const char *artifact_type, bool line_mode)
{
    struct stat st;
    if (lstat(path, &st))
        return;
    if (S_ISLNK(st.st_mode)) {
        context->symlinks_skipped++;
        return;
    }
    if (!S_ISREG(st.st_mode)) {
        return;
    }
    int fd = open_regular_path(path, &st);
    if (fd < 0) {
        if (errno != ENOENT)
            context->symlinks_skipped += errno == ELOOP ? 1 : 0;
        return;
    }
    const char *previous = context->artifact_type;
    context->artifact_type = artifact_type;
    struct stat before;
    bool have_before = !fstat(fd, &before);
    if (!scan_fd(context, fd, path, ac, line_mode))
        context->truncated = true;
    struct stat after;
    if (have_before && (!fstat(fd, &after) &&
                        (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
                         before.st_size != after.st_size ||
                         before.st_mtime != after.st_mtime))) {
        context->truncated = true;
    }
    close(fd);
    context->artifact_type = previous;
}

static bool scan_openat_file(artifact_context *context, ac_automaton *ac, int dirfd,
                             const char *name, const char *path, const char *artifact_type,
                             bool line_mode)
{
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ELOOP)
            context->symlinks_skipped++;
        return true;
    }
    struct stat before, after;
    bool have_stat = !fstat(fd, &before);
    if (!have_stat || !S_ISREG(before.st_mode) || before.st_size < 0 ||
        (uintmax_t)before.st_size > ARTIFACT_FILE_LIMIT) {
        if (have_stat && S_ISREG(before.st_mode) &&
            (uintmax_t)before.st_size > ARTIFACT_FILE_LIMIT)
            context->oversized_skipped++;
        close(fd);
        return true;
    }
    const char *previous = context->artifact_type;
    context->artifact_type = artifact_type;
    if (!fstat(fd, &after) && before.st_dev == after.st_dev && before.st_ino == after.st_ino) {
        if (!scan_fd(context, fd, path, ac, line_mode))
            context->truncated = true;
    } else
        context->truncated = true;
    close(fd);
    context->artifact_type = previous;
    return true;
}

static bool walk_directory(artifact_context *context, ac_automaton *ac, int dirfd,
                           const char *display_path, const char *artifact_type, int depth,
                           bool line_mode)
{
    if (depth > ARTIFACT_WALK_DEPTH) {
        context->depth_skipped++;
        return true;
    }
    int duplicate = dup(dirfd);
    if (duplicate < 0)
        return false;
    DIR *dir = fdopendir(duplicate);
    if (!dir) {
        close(duplicate);
        return false;
    }
    struct dirent *ent;
    size_t count = 0;
    while ((ent = readdir(dir))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        if (++count > 10000) {
            context->truncated = true;
            break;
        }
        struct stat st;
        if (fstatat(dirfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno == ELOOP)
                context->symlinks_skipped++;
            continue;
        }
        char *path = NULL;
        if (asprintf(&path, "%s/%s", display_path, ent->d_name) < 0)
            continue;
        if (S_ISLNK(st.st_mode)) {
            context->symlinks_skipped++;
            free(path);
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth >= ARTIFACT_WALK_DEPTH) {
                context->depth_skipped++;
                free(path);
                continue;
            }
            int child = openat(dirfd, ent->d_name,
                               O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (child >= 0) {
                walk_directory(context, ac, child, path, artifact_type, depth + 1, line_mode);
                close(child);
            } else if (errno == ELOOP)
                context->symlinks_skipped++;
        } else if (S_ISREG(st.st_mode)) {
            scan_openat_file(context, ac, dirfd, ent->d_name, path, artifact_type, line_mode);
        }
        free(path);
    }
    closedir(dir);
    return true;
}

static void scan_known_directory(artifact_context *context, ac_automaton *ac, const char *path,
                                 const char *artifact_type, bool line_mode)
{
    struct stat st;
    if (lstat(path, &st))
        return;
    if (S_ISLNK(st.st_mode)) {
        context->symlinks_skipped++;
        return;
    }
    if (!S_ISDIR(st.st_mode))
        return;
    int dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dirfd < 0) {
        if (errno == ELOOP)
            context->symlinks_skipped++;
        return;
    }
    walk_directory(context, ac, dirfd, path, artifact_type, 0, line_mode);
    close(dirfd);
}

static bool add_ssh_key_record(artifact_context *context, int dirfd, const char *name,
                               const char *path)
{
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return true;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > ARTIFACT_FILE_LIMIT) {
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) &&
            (uintmax_t)st.st_size > ARTIFACT_FILE_LIMIT)
            context->oversized_skipped++;
        close(fd);
        return true;
    }
    char buffer[4096];
    ssize_t n = read(fd, buffer, sizeof buffer - 1);
    close(fd);
    if (n <= 0)
        return true;
    buffer[n] = 0;
    bool private = strstr(buffer, "PRIVATE KEY-----") != NULL;
    bool encrypted = strstr(buffer, "ENCRYPTED") != NULL;
    context->files_scanned++;
    if (!private)
        return true;
    json_t *record = json_pack(
        "{s:s,s:s,s:s,s:s,s:s,s:s,s:i,s:s,s:b,s:b}", "kind", "artifact-candidate",
        "artifact_type", "ssh-private-key", "path", path, "source", "~/.ssh", "format",
        "openssh-private-key", "validation", "candidate-unverified; key not tested", "line", 1,
        "value", "", "encrypted", encrypted, "plaintext_key_probable", !encrypted);
    if (!record)
        return false;
    json_object_set_new(record, "value", json_null());
    json_object_set_new(record, "score", json_integer(encrypted ? 35 : 85));
    json_object_set_new(record, "entropy", json_real(0));
    json_object_set_new(record, "score_components",
                        json_pack("{s:i,s:i,s:i}", "format", (int)(encrypted ? 35 : 70),
                                  "entropy", (int)0, "name_dictionary", (int)15));
    if (json_array_size(context->records) >= ARTIFACT_RECORD_LIMIT) {
        context->truncated = true;
        json_decref(record);
        return true;
    }
    if (json_array_append_new(context->records, record)) {
        json_decref(record);
        return false;
    }
    return true;
}

static void scan_ssh_directory(artifact_context *context, ac_automaton *ac, const char *root)
{
    struct stat st;
    if (lstat(root, &st))
        return;
    if (S_ISLNK(st.st_mode)) {
        context->symlinks_skipped++;
        return;
    }
    if (!S_ISDIR(st.st_mode))
        return;
    int dirfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dirfd < 0)
        return;
    DIR *dir = fdopendir(dirfd);
    if (!dir) {
        close(dirfd);
        return;
    }
    struct dirent *ent;
    size_t count = 0;
    while ((ent = readdir(dir))) {
        if (ent->d_name[0] == '.')
            continue;
        if (++count > 1000)
            break;
        struct stat entry;
        if (fstatat(dirfd, ent->d_name, &entry, AT_SYMLINK_NOFOLLOW))
            continue;
        char *path = NULL;
        if (asprintf(&path, "%s/%s", root, ent->d_name) < 0)
            continue;
        if (S_ISLNK(entry.st_mode)) {
            context->symlinks_skipped++;
        } else if (S_ISREG(entry.st_mode)) {
            if (!strncmp(ent->d_name, "id_", 3) || strstr(ent->d_name, "_key")) {
                if (!add_ssh_key_record(context, dirfd, ent->d_name, path))
                    context->truncated = true;
            }
        } else if (S_ISDIR(entry.st_mode) && !strcmp(ent->d_name, "sessions")) {
            /* session tokens are not read; report directory presence only */
        }
        free(path);
    }
    closedir(dir);
    (void)ac;
}

json_t *bs_artifacts_scan(const bs_options *o, json_t **source, bs_error *e)
{
    if (source)
        *source = NULL;
    const char *home = getenv("HOME");
    if (!home || !*home) {
        bs_fail(e, BS_SOURCE, "HOME is not set; cannot locate user artifacts");
        return NULL;
    }
    ac_automaton ac;
    if (!ac_build(&ac)) {
        bs_fail(e, BS_IO, "Cannot allocate token pattern matcher");
        return NULL;
    }
    artifact_context context = {
        .options = o,
        .artifact_type = "artifact",
        .root_label = "filesystem",
        .records = json_array(),
        .min_score = o->min_score_set ? o->min_score : 30.0,
    };
    if (!context.records) {
        ac_free(&ac);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    char *paths[24] = {0};
    const char *names[] = {
        "aws-credentials", "gh-hosts", "docker-config", "kube-config", "netrc",
        "git-credentials", "npmrc", "gcloud", "ssh", "bash-history", "zsh-history",
        "python-history", "node-history", "env-cwd", "env-home", "env-local"
    };
    char *cwd = getcwd(NULL, 0);
    paths[0] = format_alloc("%s/.aws/credentials", home);
    paths[1] = format_alloc("%s/.config/gh/hosts.yml", home);
    paths[2] = format_alloc("%s/.docker/config.json", home);
    paths[3] = format_alloc("%s/.kube/config", home);
    paths[4] = format_alloc("%s/.netrc", home);
    paths[5] = format_alloc("%s/.git-credentials", home);
    paths[6] = format_alloc("%s/.npmrc", home);
    paths[7] = format_alloc("%s/.config/gcloud", home);
    paths[8] = format_alloc("%s/.ssh", home);
    paths[9] = format_alloc("%s/.bash_history", home);
    paths[10] = format_alloc("%s/.zsh_history", home);
    paths[11] = format_alloc("%s/.python_history", home);
    paths[12] = format_alloc("%s/.node_repl_history", home);
    if (cwd)
        paths[13] = format_alloc("%s/.env", cwd);
    paths[14] = format_alloc("%s/.env", home);
    if (cwd)
        paths[15] = format_alloc("%s/.env.local", cwd);
    for (size_t i = 0; i < 16 && paths[i]; ++i) {
        const char *type = names[i];
        const char *base = (i == 13 || i == 15) ? cwd : home;
        if (base && !safe_relative_path(base, paths[i] + strlen(base))) {
            context.symlinks_skipped++;
            free(paths[i]);
            continue;
        }
        if (!strcmp(type, "gcloud"))
            scan_known_directory(&context, &ac, paths[i], type, false);
        else if (!strcmp(type, "ssh"))
            scan_ssh_directory(&context, &ac, paths[i]);
        else
            scan_known_file(&context, &ac, paths[i], type,
                            !strcmp(type, "docker-config") || !strcmp(type, "kube-config")
                                ? false
                                : true);
        free(paths[i]);
    }
    free(cwd);
    ac_free(&ac);
    if (source) {
        *source = json_pack(
            "{s:s,s:s,s:i,s:i,s:i,s:i,s:b,s:s}", "backend", "offline", "scope",
            "known user artifact paths and .env/history token scan", "files_scanned",
            (int)context.files_scanned, "symlinks_skipped", (int)context.symlinks_skipped,
            "depth_skipped", (int)context.depth_skipped, "oversized_skipped",
            (int)context.oversized_skipped, "truncated", context.truncated, "min_score",
            "Composite score: format + Shannon entropy + secret-name dictionary");
        if (!*source) {
            json_decref(context.records);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
        json_object_set_new(*source, "minimum_score", json_real(context.min_score));
        json_object_set_new(*source, "effective_min_score", json_real(context.min_score));
    }
    return context.records;
}
