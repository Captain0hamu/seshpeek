#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "bsess.h"
#include "bsess_platform.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <lz4.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* Offline readers never modify a profile or infer server authentication. */
static char *join_path(const char *a, const char *b)
{
    size_t n = strlen(a), m = strlen(b);
    if (n > SIZE_MAX - m - 2)
        return NULL;
    char *p = malloc(n + m + 2);
    if (p)
        snprintf(p, n + m + 2, "%s/%s", a, b);
    return p;
}

static void file_error(bs_error *e, const char *operation)
{
    int code = errno == EACCES || errno == EPERM ? BS_PERMISSION
               : errno == ENOENT                 ? BS_SOURCE
                                                 : BS_IO;
    bs_fail(e, code, "%s: %s", operation, strerror(errno));
}

static bool same_stat(const struct stat *a, const struct stat *b)
{
    return bs_stat_identity_equal(a, b);
}

static uint64_t hash_bytes(uint64_t h, const void *data, size_t size)
{
    const unsigned char *s = data;
    for (size_t i = 0; i < size; ++i)
        h = (h ^ s[i]) * UINT64_C(1099511628211);
    return h;
}

static void generation(const struct stat *st, const void *data, size_t len, char out[32])
{
    char identity[256];
    struct timespec modified = bs_stat_mtime(st), changed = bs_stat_ctime(st);
    int n =
        snprintf(identity, sizeof(identity), "%ju:%ju:%jd:%jd:%ld:%jd:%ld", (uintmax_t)st->st_dev,
                 (uintmax_t)st->st_ino, (intmax_t)st->st_size, (intmax_t)modified.tv_sec,
                 modified.tv_nsec, (intmax_t)changed.tv_sec, changed.tv_nsec);
    uint64_t h = hash_bytes(UINT64_C(14695981039346656037), identity, (size_t)n);
    h = hash_bytes(h, data, len);
    snprintf(out, 32, "%016" PRIx64, h);
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        ++s;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        --end;
    *end = 0;
    return s;
}

static bool add_profile(json_t *profiles, const char *root, const char *section, const char *name,
                        const char *path, bool relative, bool is_default, bs_error *e)
{
    if (!*section || !*path)
        return true;
    char *full = relative ? join_path(root, path) : strdup(path);
    if (!full) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    char *resolved = realpath(full, NULL);
    if (resolved) {
        free(full);
        full = resolved;
    }
    json_t *record =
        json_pack("{s:s,s:s,s:s,s:b,s:s,s:s}", "id", section, "name", *name ? name : section,
                  "path", full, "default", is_default, "browser", "firefox", "backend", "offline");
    free(full);
    if (!record || json_array_append_new(profiles, record)) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    return true;
}

static bool read_registry(json_t *all_profiles, const char *root, bs_error *e)
{
    char *path = join_path(root, "profiles.ini");
    if (!path) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    FILE *f = fopen(path, "r");
    free(path);
    if (!f) {
        if (errno == ENOENT || errno == ENOTDIR)
            return true;
        file_error(e, "Cannot read Firefox profile registry");
        return false;
    }
    json_t *profiles = json_array(), *installs = json_array();
    if (!profiles || !installs) {
        json_decref(profiles);
        json_decref(installs);
        fclose(f);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    char line[8192];
    size_t total = 0;
    char section[256] = "", name[1024] = "", value[4096] = "";
    bool relative = true, is_default = false, ok = true, active = false, install = false;
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        total += n;
        if (total > BS_LIMIT || (!strchr(line, '\n') && !feof(f))) {
            bs_fail(e, BS_SOURCE, "Invalid Firefox profile registry");
            ok = false;
            break;
        }
        char *s = trim(line);
        if (*s == '[') {
            if (active &&
                !add_profile(profiles, root, section, name, value, relative, is_default, e)) {
                ok = false;
                break;
            }
            char *end = strchr(s, ']');
            active = end && !strncmp(s + 1, "Profile", 7);
            install = end && !strncmp(s + 1, "Install", 7);
            section[0] = name[0] = value[0] = 0;
            relative = true;
            is_default = false;
            if (active) {
                *end = 0;
                if (strlen(s + 1) >= sizeof(section)) {
                    bs_fail(e, BS_SOURCE, "Profile ID is too long");
                    ok = false;
                    break;
                }
                strcpy(section, s + 1);
            }
            continue;
        }
        if ((!active && !install) || *s == ';' || *s == '#')
            continue;
        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq++ = 0;
        char *key = trim(s), *v = trim(eq);
        if (install) {
            if (!strcmp(key, "Default") && *v) {
                char *full = *v == '/' ? strdup(v) : join_path(root, v);
                if (!full) {
                    bs_fail(e, BS_IO, "Out of memory");
                    ok = false;
                    break;
                }
                char *resolved = realpath(full, NULL);
                free(full);
                if (resolved && json_array_append_new(installs, json_string(resolved))) {
                    bs_fail(e, BS_IO, "Out of memory");
                    ok = false;
                }
                free(resolved);
                if (!ok)
                    break;
            }
            continue;
        }
        char *dest = NULL;
        size_t max = 0;
        if (!strcmp(key, "Name")) {
            dest = name;
            max = sizeof(name);
        }
        if (!strcmp(key, "Path")) {
            dest = value;
            max = sizeof(value);
        }
        if (dest) {
            if (strlen(v) >= max) {
                bs_fail(e, BS_SOURCE, "Profile registry value is too long");
                ok = false;
                break;
            }
            strcpy(dest, v);
        }
        if (!strcmp(key, "IsRelative"))
            relative = strcmp(v, "0") != 0;
        if (!strcmp(key, "Default"))
            is_default = !strcmp(v, "1");
    }
    if (ferror(f)) {
        file_error(e, "Cannot read profile registry");
        ok = false;
    }
    if (ok && active)
        ok = add_profile(profiles, root, section, name, value, relative, is_default, e);
    fclose(f);
    /* Install defaults supersede legacy defaults only when they match this registry. */
    bool matched = false;
    size_t i, j;
    json_t *profile, *candidate;
    json_array_foreach(profiles, i, profile)
    {
        json_array_foreach(installs, j, candidate)
        {
            if (!strcmp(bs_str(profile, "path"), json_string_value(candidate)))
                matched = true;
        }
    }
    if (ok && matched) {
        json_array_foreach(profiles, i, profile)
        {
            bool selected = false;
            json_array_foreach(installs, j, candidate)
            {
                if (!strcmp(bs_str(profile, "path"), json_string_value(candidate)))
                    selected = true;
            }
            if (json_object_set_new(profile, "default", json_boolean(selected))) {
                bs_fail(e, BS_IO, "Out of memory");
                ok = false;
                break;
            }
        }
    }
    if (ok && json_array_extend(all_profiles, profiles)) {
        bs_fail(e, BS_IO, "Out of memory");
        ok = false;
    }
    json_decref(profiles);
    json_decref(installs);
    return ok;
}

json_t *bs_ff_profiles(bs_error *e)
{
    json_t *roots = bs_firefox_registry_roots(e);
    if (!roots)
        return NULL;
    json_t *out = json_array();
    if (!out) {
        json_decref(roots);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    size_t index;
    json_t *root;
    json_array_foreach(roots, index, root)
    {
        if (!read_registry(out, json_string_value(root), e)) {
            json_decref(roots);
            json_decref(out);
            return NULL;
        }
    }
    json_decref(roots);
    /* A registry may be reachable through two aliases. Do not create ambiguity. */
    for (size_t i = 0; i < json_array_size(out); ++i) {
        for (size_t j = i + 1; j < json_array_size(out);) {
            json_t *a = json_array_get(out, i), *b = json_array_get(out, j);
            if (!strcmp(bs_str(a, "path"), bs_str(b, "path")) &&
                !strcmp(bs_str(a, "id"), bs_str(b, "id")) &&
                !strcmp(bs_str(a, "name"), bs_str(b, "name"))) {
                if (json_is_true(json_object_get(b, "default")))
                    json_object_set_new(a, "default", json_true());
                json_array_remove(out, j);
            } else
                ++j;
        }
    }
    return out;
}

static bool profile_matches(json_t *item, const char *selection, bool defaults_only)
{
    if (defaults_only && !json_is_true(json_object_get(item, "default")))
        return false;
    return !selection || !*selection || !strcmp(selection, bs_str(item, "id")) ||
           !strcmp(selection, bs_str(item, "name")) || !strcmp(selection, bs_str(item, "path"));
}

/* Count paths only among qualifying aliases. The returned record is borrowed
 * from profiles; discovery, directory checks and owned paths stay in callers. */
static size_t distinct_profiles(json_t *profiles, const char *selection, bool defaults_only,
                                json_t **match)
{
    size_t found = 0, i;
    json_t *item;
    *match = NULL;
    json_array_foreach(profiles, i, item)
    {
        if (!profile_matches(item, selection, defaults_only))
            continue;
        bool seen = false;
        for (size_t j = 0; j < i; ++j) {
            json_t *prior = json_array_get(profiles, j);
            if (profile_matches(prior, selection, defaults_only) &&
                !strcmp(bs_str(prior, "path"), bs_str(item, "path"))) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            *match = item;
            ++found;
        }
    }
    return found;
}

char *bs_ff_profile(const char *selection, bs_error *e)
{
    struct stat st;
    if (selection && *selection) {
        int status = stat(selection, &st);
        if (!status && S_ISDIR(st.st_mode)) {
            char *p = realpath(selection, NULL);
            if (!p)
                file_error(e, "Cannot resolve profile directory");
            return p;
        }
        if (strchr(selection, '/')) {
            if (!status)
                errno = ENOTDIR;
            file_error(e, "Cannot access profile directory");
            return NULL;
        }
    }
    json_t *profiles = bs_ff_profiles(e);
    if (!profiles)
        return NULL;
    json_t *match = NULL;
    size_t found = distinct_profiles(profiles, selection, false, &match);
    char *result = NULL;
    if (found == 1) {
        const char *path = bs_str(match, "path");
        if (stat(path, &st))
            file_error(e, "Cannot access profile directory");
        else if (!S_ISDIR(st.st_mode))
            bs_fail(e, BS_SOURCE, "Selected profile is not a directory");
        else {
            result = strdup(path);
            if (!result)
                bs_fail(e, BS_IO, "Out of memory");
        }
    } else if (found > 1) {
        bs_fail(e, BS_USAGE,
                "Firefox profile selection is ambiguous; run profiles, then use --profile ID or "
                "session --pick");
    } else
        bs_fail(e, BS_SOURCE,
                "No matching Firefox profile; use --profile with the Root Directory from "
                "Firefox about:profiles");
    json_decref(profiles);
    return result;
}

char *bs_ff_default_profile(bs_error *e)
{
    json_t *profiles = bs_ff_profiles(e), *match = NULL;
    if (!profiles)
        return NULL;
    size_t defaults = distinct_profiles(profiles, NULL, true, &match);
    char *result;
    if (defaults > 1) {
        bs_fail(e, BS_USAGE,
                "Multiple default profiles; run profiles and use --profile ID or session --pick");
        result = NULL;
    } else
        result = bs_ff_profile(defaults == 1 ? bs_str(match, "path") : NULL, e);
    json_decref(profiles);
    return result;
}

static unsigned char *read_stable(const char *path, size_t *length, struct stat *identity,
                                  bs_error *e)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        file_error(e, "Cannot open session snapshot");
        return NULL;
    }
    struct stat before, after, current;
    unsigned char *data = NULL;
    if (fstat(fd, &before))
        file_error(e, "Cannot stat session snapshot");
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
        if (data && (fstat(fd, &after) || stat(path, &current) || !same_stat(&before, &after) ||
                     !same_stat(&before, &current))) {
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
    generation(&st, data, size, gen);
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
static json_t *load_profile_snapshot(const char *profile, char gen[32], bs_error *last)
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
        char *path = join_path(profile, files[i]);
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
    json_t *root = load_profile_snapshot(profile, gen, &last);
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

static void sql_error(bs_error *e, int rc)
{
    int basic = rc & 0xff;
    int code = basic == SQLITE_BUSY || basic == SQLITE_LOCKED ? BS_BUSY
               : basic == SQLITE_PERM || basic == SQLITE_AUTH || basic == SQLITE_READONLY
                   ? BS_PERMISSION
               : basic == SQLITE_CORRUPT || basic == SQLITE_NOTADB ? BS_SOURCE
                                                                   : BS_IO;
    /* SQLite messages can contain user data; report only the numeric status. */
    bs_fail(e, code, "Cookie database read failed (SQLite status %d)", rc);
}

static sqlite3 *open_readonly(const char *path, bs_error *e)
{
    size_t n = strlen(path);
    if (n > (SIZE_MAX - 20) / 3) {
        bs_fail(e, BS_IO, "Path too long");
        return NULL;
    }
    char *uri = malloc(n * 3 + 20);
    if (!uri) {
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    char *p = uri;
    memcpy(p, "file:", 5);
    p += 5;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)path[i];
        if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.')
            *p++ = (char)c;
        else {
            snprintf(p, 4, "%%%02X", c);
            p += 3;
        }
    }
    strcpy(p, "?mode=ro");
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOMUTEX,
                             NULL);
    free(uri);
    if (rc != SQLITE_OK) {
        sql_error(e, rc);
        sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 80);
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, (int)BS_LIMIT);
    sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 65536);
    return db;
}

typedef struct {
    struct stat db, wal, journal;
    bool has_wal, has_journal;
} db_identity;

static bool optional_stat(const char *path, struct stat *st, bool *exists, bs_error *e)
{
    if (!lstat(path, st)) {
        *exists = true;
        if (!S_ISREG(st->st_mode)) {
            bs_fail(e, BS_SOURCE, "Database sidecar is not a regular file");
            return false;
        }
        return true;
    }
    if (errno == ENOENT) {
        *exists = false;
        memset(st, 0, sizeof(*st));
        return true;
    }
    file_error(e, "Cannot inspect Cookie database sidecar");
    return false;
}

static bool inspect_db(const char *db, db_identity *id, bs_error *e)
{
    bool exists;
    if (!optional_stat(db, &id->db, &exists, e))
        return false;
    if (!exists) {
        bs_fail(e, BS_SOURCE, "Selected Cookie database is missing");
        return false;
    }
    char *wal = malloc(strlen(db) + 9), *journal = malloc(strlen(db) + 9);
    if (!wal || !journal) {
        free(wal);
        free(journal);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    sprintf(wal, "%s-wal", db);
    sprintf(journal, "%s-journal", db);
    bool ok = optional_stat(wal, &id->wal, &id->has_wal, e) &&
              optional_stat(journal, &id->journal, &id->has_journal, e);
    free(wal);
    free(journal);
    if (ok && id->has_journal && id->journal.st_size) {
        bs_fail(e, BS_BUSY, "Nonempty rollback journal: refusing an unsafe offline read");
        return false;
    }
    return ok;
}

static bool same_identity(const db_identity *a, const db_identity *b)
{
    return same_stat(&a->db, &b->db) && a->has_wal == b->has_wal &&
           (!a->has_wal || same_stat(&a->wal, &b->wal)) && a->has_journal == b->has_journal &&
           (!a->has_journal || same_stat(&a->journal, &b->journal));
}

static bool wal_requires_copy(const char *path, const db_identity *id, bool *needed, bs_error *e)
{
    *needed = false;
    if (!id->has_wal || !id->wal.st_size)
        return true;
    char *shm = malloc(strlen(path) + 5);
    if (!shm) {
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    sprintf(shm, "%s-shm", path);
    struct stat shared;
    bool ok = true;
    if (lstat(shm, &shared)) {
        if (errno == ENOENT)
            *needed = true;
        else {
            file_error(e, "Cannot inspect WAL shared memory");
            ok = false;
        }
    } else if (!S_ISREG(shared.st_mode)) {
        bs_fail(e, BS_SOURCE, "WAL shared memory is not a regular file");
        ok = false;
    }
    free(shm);
    return ok;
}

static volatile sig_atomic_t cancelled;
static void cancel_copy(int sig)
{
    cancelled = sig;
}

typedef struct {
    double deadline;
} db_read_control;

static int db_read_stopped(void *opaque)
{
    const db_read_control *control = opaque;
    return cancelled || (control && bs_now() >= control->deadline);
}

typedef struct {
    struct sigaction old[4];
    bool installed[4];
} signal_scope;
static const int copy_signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};

static void begin_signals(signal_scope *scope)
{
    memset(scope, 0, sizeof(*scope));
    cancelled = 0;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = cancel_copy;
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < 4; ++i)
        scope->installed[i] = sigaction(copy_signals[i], &action, &scope->old[i]) == 0;
}

static void end_signals(signal_scope *scope)
{
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    for (size_t i = 0; i < 4; ++i)
        sigaddset(&blocked, copy_signals[i]);
    bool masked = sigprocmask(SIG_BLOCK, &blocked, &previous) == 0;
    int sig = cancelled;
    for (size_t i = 0; i < 4; ++i)
        if (scope->installed[i])
            sigaction(copy_signals[i], &scope->old[i], NULL);
    cancelled = 0;
    if (sig)
        raise(sig);
    if (masked)
        sigprocmask(SIG_SETMASK, &previous, NULL);
}

static bool copy_file(const char *from, const char *to, const struct stat *expected,
                      unsigned long long *copied_bytes, db_read_control *control, bs_error *e)
{
    int in = open(from, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK), out = -1;
    bool ok = false;
    struct stat before, after;
    if (in < 0) {
        file_error(e, "Cannot open database snapshot source");
        goto done;
    }
    if (fstat(in, &before) || !same_stat(expected, &before)) {
        bs_fail(e, BS_BUSY, "Cookie database changed before copying");
        goto done;
    }
    if (before.st_size < 0 || (uintmax_t)before.st_size > BS_LIMIT) {
        bs_fail(e, BS_SOURCE, "Cookie database snapshot exceeds the size limit");
        goto done;
    }
    out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (out < 0) {
        file_error(e, "Cannot create private database snapshot");
        goto done;
    }
    char buffer[65536];
    off_t copied = 0;
    while (copied < before.st_size && !db_read_stopped(control)) {
        off_t remaining = before.st_size - copied;
        size_t count = remaining < (off_t)sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        ssize_t n = read(in, buffer, count);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            bs_fail(e, BS_BUSY, "Cookie database changed while copying");
            goto done;
        }
        size_t written = 0;
        while (written < (size_t)n && !db_read_stopped(control)) {
            ssize_t m = write(out, buffer + written, (size_t)n - written);
            if (m < 0 && errno == EINTR)
                continue;
            if (m <= 0) {
                file_error(e, "Cannot write private database snapshot");
                goto done;
            }
            written += (size_t)m;
            *copied_bytes += (unsigned long long)m;
        }
        copied += n;
    }
    if (db_read_stopped(control)) {
        bs_fail(e, BS_BUSY, "Offline database read cancelled or timed out");
        goto done;
    }
    if (fstat(in, &after) || !same_stat(&before, &after)) {
        bs_fail(e, BS_BUSY, "Cookie database changed while copying");
        goto done;
    }
    ok = true;
done:
    if (in >= 0)
        close(in);
    if (out >= 0 && close(out) && ok) {
        file_error(e, "Cannot finish private database snapshot");
        ok = false;
    }
    if (!ok)
        unlink(to);
    return ok;
}

static void remove_copy(const char *directory)
{
    static const char *names[] = {"cookies.sqlite", "cookies.sqlite-wal", "cookies.sqlite-shm",
                                  "cookies.sqlite-journal", NULL};
    if (!directory)
        return;
    for (size_t i = 0; names[i]; ++i) {
        char *path = join_path(directory, names[i]);
        if (path) {
            unlink(path);
            free(path);
        }
    }
    rmdir(directory);
}

static sqlite3 *private_snapshot(const char *original, char **directory, db_identity *identity,
                                 unsigned long long *copied_bytes, db_read_control *control,
                                 bs_error *e)
{
    char *root = bs_runtime_root(e);
    if (!root)
        return NULL;
    char *pattern = join_path(root, "offline-XXXXXX");
    free(root);
    if (!pattern) {
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    if (!mkdtemp(pattern)) {
        file_error(e, "Cannot create private snapshot directory");
        free(pattern);
        return NULL;
    }
    *directory = pattern;
    if (chmod(pattern, 0700)) {
        file_error(e, "Cannot protect private snapshot");
        return NULL;
    }
    char *dbpath = join_path(pattern, "cookies.sqlite");
    char *walpath = join_path(pattern, "cookies.sqlite-wal");
    char *original_wal = malloc(strlen(original) + 5);
    sqlite3 *db = NULL;
    if (!dbpath || !walpath || !original_wal) {
        bs_fail(e, BS_IO, "Out of memory");
        goto done;
    }
    sprintf(original_wal, "%s-wal", original);
    for (int attempt = 0; attempt < 3 && !db_read_stopped(control); ++attempt) {
        db_identity before, after;
        unlink(dbpath);
        unlink(walpath);
        if (!inspect_db(original, &before, e))
            break;
        bool copied = copy_file(original, dbpath, &before.db, copied_bytes, control, e) &&
                      (!before.has_wal || !before.wal.st_size ||
                       copy_file(original_wal, walpath, &before.wal, copied_bytes, control, e));
        if (!copied) {
            if (e->code == BS_BUSY)
                continue;
            break;
        }
        if (!inspect_db(original, &after, e))
            break;
        if (!same_identity(&before, &after)) {
            bs_fail(e, BS_BUSY, "Cookie database and WAL changed while copying");
            continue;
        }
        db = open_readonly(dbpath, e);
        if (!db)
            break;
        sqlite3_progress_handler(db, 1000, db_read_stopped, control);
        sqlite3_stmt *check = NULL;
        int rc = sqlite3_prepare_v2(db, "PRAGMA quick_check", -1, &check, NULL);
        if (rc == SQLITE_OK)
            rc = sqlite3_step(check);
        bool valid = rc == SQLITE_ROW && sqlite3_column_type(check, 0) == SQLITE_TEXT &&
                     !strcmp((const char *)sqlite3_column_text(check, 0), "ok");
        if (valid)
            valid = sqlite3_step(check) == SQLITE_DONE;
        sqlite3_finalize(check);
        if (!valid) {
            sqlite3_close(db);
            db = NULL;
            bs_fail(e, db_read_stopped(control) ? BS_BUSY : BS_SOURCE,
                    "Private Cookie database quick_check failed or was interrupted");
            break;
        }
        *identity = before;
        break;
    }
done:
    if (db_read_stopped(control)) {
        sqlite3_close(db);
        db = NULL;
        bs_fail(e, BS_BUSY, "Offline database read cancelled or timed out");
    }
    free(dbpath);
    free(walpath);
    free(original_wal);
    return db;
}

enum column_id {
    C_NAME,
    C_VALUE,
    C_HOST,
    C_PATH,
    C_EXPIRY,
    C_SECURE,
    C_HTTP,
    C_SAME,
    C_SESSION,
    C_ORIGIN,
    C_PARTITION,
    C_CREATION,
    C_LAST_ACCESSED,
    C_COUNT
};
static const char *column_names[C_COUNT] = {
    "name",        "value",      "host",     "path",           "expiry",
    "isSecure",    "isHttpOnly", "sameSite", "isSession",      "originAttributes",
    "partitionKey", "creationTime", "lastAccessed"};

static bool schema(sqlite3 *db, bool fields[C_COUNT], bs_error *e)
{
    memset(fields, 0, C_COUNT * sizeof(*fields));
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "PRAGMA table_info(moz_cookies)", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sql_error(e, rc);
        return false;
    }
    bool found_table = false;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        found_table = true;
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        if (!name)
            continue;
        for (int i = 0; i < C_COUNT; ++i)
            if (!strcmp(name, column_names[i]))
                fields[i] = true;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        sql_error(e, rc);
        return false;
    }
    if (!found_table) {
        bs_fail(e, BS_SOURCE, "Firefox Cookie database has no moz_cookies table");
        return false;
    }
    for (int i = C_NAME; i <= C_PATH; ++i) {
        if (!fields[i]) {
            bs_fail(e, BS_UNSUPPORTED, "Firefox Cookie schema lacks required column '%s'",
                    column_names[i]);
            return false;
        }
    }
    return true;
}

static json_t *column_string(sqlite3_stmt *stmt, int i)
{
    if (sqlite3_column_type(stmt, i) == SQLITE_NULL)
        return json_null();
    const char *s = (const char *)sqlite3_column_text(stmt, i);
    int n = sqlite3_column_bytes(stmt, i);
    if (!s || memchr(s, 0, (size_t)n))
        return NULL;
    return json_stringn(s, (size_t)n);
}

static json_t *column_bool(sqlite3_stmt *stmt, int i)
{
    if (sqlite3_column_type(stmt, i) == SQLITE_NULL)
        return json_null();
    if (sqlite3_column_type(stmt, i) != SQLITE_INTEGER)
        return json_null();
    sqlite3_int64 v = sqlite3_column_int64(stmt, i);
    return v == 0 ? json_false() : v == 1 ? json_true() : json_null();
}

/* Percent-decoding preserves the original originAttributes alongside results. */
static char *decode_attribute(const char *s, size_t n)
{
    char *out = malloc(n + 1);
    if (!out)
        return NULL;
    size_t j = 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c == '%') {
            if (i + 2 >= n || !isxdigit((unsigned char)s[i + 1]) ||
                !isxdigit((unsigned char)s[i + 2])) {
                free(out);
                return NULL;
            }
            char hex[3] = {s[i + 1], s[i + 2], 0};
            c = (unsigned char)strtoul(hex, NULL, 16);
            i += 2;
            if (!c) {
                free(out);
                return NULL;
            }
        }
        out[j++] = (char)c;
    }
    out[j] = 0;
    return out;
}

static bool numeric_context(const char *s)
{
    if (!s || !*s)
        return false;
    uint64_t number = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (!isdigit(*p) || number > (UINT32_MAX - (unsigned)(*p - '0')) / 10)
            return false;
        number = number * 10 + (unsigned)(*p - '0');
    }
    return true;
}

static void origin_metadata(const char *origin, json_t **context, json_t **partition)
{
    *context = json_null();
    *partition = json_null();
    if (!origin)
        return;
    if (!*origin) {
        *context = json_string("0");
        *partition = json_string("");
        return;
    }
    if (*origin != '^')
        return;
    char *copy = strdup(origin + 1);
    if (!copy)
        return;
    bool valid = true, context_valid = true, seen_context = false, seen_partition = false;
    json_t *c = json_string("0"), *p = json_string("");
    char *save = NULL;
    for (char *field = strtok_r(copy, "&", &save); field; field = strtok_r(NULL, "&", &save)) {
        char *eq = strchr(field, '=');
        if (!eq) {
            valid = context_valid = false;
            break;
        }
        *eq++ = 0;
        char *value = decode_attribute(eq, strlen(eq));
        if (!value) {
            valid = false;
            if (!strcmp(field, "userContextId"))
                context_valid = false;
            continue;
        }
        if (!strcmp(field, "userContextId")) {
            if (seen_context || !numeric_context(value))
                context_valid = false;
            seen_context = true;
            json_decref(c);
            c = context_valid ? json_string(value) : json_null();
        } else if (!strcmp(field, "partitionKey")) {
            if (seen_partition)
                valid = false;
            seen_partition = true;
            json_decref(p);
            p = json_string(value);
        } else if (!strcmp(field, "firstPartyDomain") && *value) {
            /* Legacy first-party isolation is not a modern partition key. */
            valid = false;
        } else if ((!strcmp(field, "privateBrowsingId") && strcmp(value, "0")) ||
                   (!strcmp(field, "geckoViewSessionContextId") && *value)) {
            valid = false;
        } else if (strcmp(field, "privateBrowsingId") && strcmp(field, "firstPartyDomain") &&
                   strcmp(field, "geckoViewSessionContextId")) {
            /* Future isolation attributes must not become an unpartitioned guess. */
            valid = false;
        }
        free(value);
    }
    free(copy);
    if (context_valid)
        *context = c;
    else
        json_decref(c);
    if (valid)
        *partition = p;
    else
        json_decref(p);
}

static json_t *cookie_record(sqlite3_stmt *stmt, bs_error *e)
{
    static const char *keys[C_COUNT] = {
        "name",     "value",     "domain",    "path",           "expires",
        "secure",   "http_only", "same_site", "session_only",   "origin_attributes",
        "partition", "creation_utc", "last_accessed"};
    json_t *cookie = json_object();
    if (!cookie) {
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    for (int i = 0; i < C_COUNT; ++i) {
        json_t *v;
        if (i == C_SECURE || i == C_HTTP || i == C_SESSION)
            v = column_bool(stmt, i);
        else if (i == C_EXPIRY)
            v = sqlite3_column_type(stmt, i) == SQLITE_INTEGER
                    ? json_integer(sqlite3_column_int64(stmt, i))
                    : json_null();
        else if (i == C_CREATION || i == C_LAST_ACCESSED)
            v = sqlite3_column_type(stmt, i) == SQLITE_INTEGER
                    ? json_real((double)sqlite3_column_int64(stmt, i) / 1000000.0)
                    : json_null();
        else if (i == C_SAME) {
            if (sqlite3_column_type(stmt, i) != SQLITE_INTEGER)
                v = json_null();
            else
                switch (sqlite3_column_int(stmt, i)) {
                case 0:
                    v = json_string("none");
                    break;
                case 1:
                    v = json_string("lax");
                    break;
                case 2:
                    v = json_string("strict");
                    break;
                default:
                    v = json_null();
                    break;
                }
        } else
            v = column_string(stmt, i);
        if (!v || json_object_set_new(cookie, keys[i], v)) {
            json_decref(cookie);
            bs_fail(e, BS_SOURCE, "Cookie database contains invalid text");
            return NULL;
        }
    }
    for (int i = C_NAME; i <= C_PATH; ++i)
        if (!json_is_string(json_object_get(cookie, keys[i]))) {
            json_decref(cookie);
            bs_fail(e, BS_SOURCE, "Cookie has a null required field");
            return NULL;
        }
    if (json_is_true(json_object_get(cookie, "session_only")))
        json_object_set_new(cookie, "expires", json_null());
    const char *host = json_string_value(json_object_get(cookie, "domain"));
    json_object_set_new(cookie, "host_only", json_boolean(host[0] != '.'));
    json_object_set_new(cookie, "host_only_basis",
                        json_string("Firefox leading-dot storage convention"));
    json_t *context, *partition;
    origin_metadata(json_string_value(json_object_get(cookie, "origin_attributes")), &context,
                    &partition);
    json_object_set_new(cookie, "context", context);
    if (sqlite3_column_type(stmt, C_PARTITION) == SQLITE_NULL)
        json_object_set_new(cookie, "partition", partition);
    else
        json_decref(partition);
    json_object_set_new(cookie, "applicability", json_string("unknown"));
    return cookie;
}

static json_t *query_cookies(sqlite3 *db, const bs_options *o, const char *url, int *version,
                             bs_error *e)
{
    bs_url parts = {0};
    if (!bs_url_parse(url, &parts, e))
        return NULL;
    const char *wanted = o->context ? o->context : "0";
    if (!numeric_context(wanted)) {
        bs_url_free(&parts);
        bs_fail(e, BS_USAGE, "Firefox offline context must be a numeric container ID");
        return NULL;
    }
    int rc = sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        bs_url_free(&parts);
        sql_error(e, rc);
        return NULL;
    }
    bool fields[C_COUNT];
    json_t *out = NULL;
    sqlite3_stmt *stmt = NULL;
    if (!schema(db, fields, e))
        goto done;
    rc = sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &stmt, NULL);
    if (rc == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
        *version = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    stmt = NULL;
    /* At most two exact candidates per suffix; all user inputs are bound. */
    const char *suffix = parts.host;
    size_t candidates = 0;
    do {
        candidates += 2;
        const char *dot = strchr(suffix, '.');
        suffix = dot ? dot + 1 : NULL;
    } while (suffix && *suffix);
    if (candidates > 512) {
        bs_fail(e, BS_USAGE, "URL host has too many labels");
        goto done;
    }
    char sql[16384] = "SELECT ";
    size_t used = strlen(sql);
    for (int i = 0; i < C_COUNT; ++i)
        used += (size_t)snprintf(sql + used, sizeof(sql) - used, "%s%s", i ? "," : "",
                                 fields[i] ? column_names[i] : "NULL");
    used += (size_t)snprintf(sql + used, sizeof(sql) - used,
                             " FROM moz_cookies WHERE host COLLATE NOCASE IN (");
    for (size_t i = 0; i < candidates; ++i)
        used += (size_t)snprintf(sql + used, sizeof(sql) - used, "%s?", i ? "," : "");
    used += (size_t)snprintf(sql + used, sizeof(sql) - used, ") AND substr(?,1,length(path))=path");
    if (fields[C_ORIGIN]) {
        /* Firefox writes numeric userContextId attributes. Retain encoded or
         * unknown attributes for the lossless C decoder instead of guessing. */
        used +=
            (size_t)snprintf(sql + used, sizeof(sql) - used,
                             " AND (originAttributes IS NULL OR "
                             "instr('&'||substr(originAttributes,2),'&userContextId=')=0 OR "
                             "CAST(substr('&'||substr(originAttributes,2),"
                             "instr('&'||substr(originAttributes,2),'&userContextId=')+15)"
                             " AS INTEGER)=CAST(? AS INTEGER) OR instr(originAttributes,'%%')>0)");
    }
    snprintf(sql + used, sizeof(sql) - used, " ORDER BY host,path,name");
    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sql_error(e, rc);
        goto done;
    }
    suffix = parts.host;
    int parameter = 1;
    do {
        rc = sqlite3_bind_text(stmt, parameter++, suffix, -1, SQLITE_TRANSIENT);
        char *dotted = malloc(strlen(suffix) + 2);
        if (!dotted) {
            bs_fail(e, BS_IO, "Out of memory");
            goto done;
        }
        sprintf(dotted, ".%s", suffix);
        if (rc == SQLITE_OK)
            rc = sqlite3_bind_text(stmt, parameter++, dotted, -1, SQLITE_TRANSIENT);
        free(dotted);
        if (rc != SQLITE_OK) {
            sql_error(e, rc);
            goto done;
        }
        const char *dot = strchr(suffix, '.');
        suffix = dot ? dot + 1 : NULL;
    } while (suffix && *suffix);
    rc = sqlite3_bind_text(stmt, parameter++, parts.path, -1, SQLITE_TRANSIENT);
    if (rc != SQLITE_OK) {
        sql_error(e, rc);
        goto done;
    }
    if (fields[C_ORIGIN]) {
        rc = sqlite3_bind_text(stmt, parameter, wanted, -1, SQLITE_TRANSIENT);
        if (rc != SQLITE_OK) {
            sql_error(e, rc);
            goto done;
        }
    }
    out = json_array();
    if (!out) {
        bs_fail(e, BS_IO, "Out of memory");
        goto done;
    }
    size_t bytes = 0;
    while (!cancelled && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        for (int i = 0; i < C_COUNT; ++i) {
            int n = sqlite3_column_bytes(stmt, i);
            if ((size_t)n > BS_LIMIT - bytes) {
                bs_fail(e, BS_SOURCE, "Scoped Cookie result exceeds the size limit");
                json_decref(out);
                out = NULL;
                goto done;
            }
            bytes += (size_t)n;
        }
        json_t *cookie = cookie_record(stmt, e);
        if (!cookie) {
            json_decref(out);
            out = NULL;
            goto done;
        }
        bs_cookie_metadata view = bs_cookie_decode(cookie);
        const char *context = view.context;
        bool selected = !context || strtoull(context, NULL, 10) == strtoull(wanted, NULL, 10);
        /* Unknown optional metadata remains unknown, never a fabricated false. */
        /* Container comparison above is numeric, not an accidental string alias. */
        bs_cookie_query query = {&parts, NULL, NULL, o->include_expired};
        if (selected && bs_cookie_applies(&view, &query, (double)time(NULL))) {
            if (json_array_append_new(out, cookie)) {
                bs_fail(e, BS_IO, "Out of memory");
                json_decref(out);
                out = NULL;
                goto done;
            }
        } else
            json_decref(cookie);
    }
    if (cancelled || rc != SQLITE_DONE) {
        if (cancelled)
            bs_fail(e, BS_BUSY, "Offline database read cancelled");
        else
            sql_error(e, rc);
        json_decref(out);
        out = NULL;
    }
done:
    sqlite3_finalize(stmt);
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    bs_url_free(&parts);
    return out;
}

static const char *domain_without_dot(const char *domain)
{
    return domain && *domain == '.' ? domain + 1 : domain;
}

static bool context_identity_equal(const char *a, const char *b)
{
    if (!a || !b)
        return !a && !b;
    if (numeric_context(a) && numeric_context(b))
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
        origin_metadata(json_string_value(json_object_get(record, "origin_attributes")), &context,
                        &partition);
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
static bool merge_session_cookies(json_t *cookies, const char *profile, const bs_options *o,
                                  const char *url, char gen[32], size_t *added, size_t *duplicates,
                                  size_t *skipped, bs_error *e)
{
    *added = *duplicates = *skipped = 0;
    gen[0] = 0;
    bs_error snapshot_error = {0};
    json_t *root = load_profile_snapshot(profile, gen, &snapshot_error);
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
    if (!numeric_context(wanted)) {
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

static json_t *recorded_browser_version(const char *profile)
{
    char *path = join_path(profile, "compatibility.ini");
    if (!path)
        return json_null();
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    free(path);
    if (fd < 0)
        return json_null();
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > 65536) {
        close(fd);
        return json_null();
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return json_null();
    }
    char line[2048];
    size_t total = 0;
    json_t *version = json_null();
    while (fgets(line, sizeof(line), f) && (total += strlen(line)) < 65536) {
        bool complete_line = strchr(line, '\n') != NULL || feof(f);
        char *entry = trim(line);
        if (!strncmp(entry, "LastVersion=", 12) && complete_line) {
            const char *value = entry + 12;
            version = *value ? json_string(value) : json_null();
            break;
        }
    }
    fclose(f);
    return version ? version : json_null();
}

json_t *bs_ff_cookies(const char *profile, const bs_options *o, const char *url, json_t **source,
                      bs_error *e)
{
    if (source)
        *source = NULL;
    if (!profile || !o || !url) {
        bs_fail(e, BS_USAGE, "Firefox extraction requires profile and URL");
        return NULL;
    }
    double start = bs_now(), copy_ms = 0, query_ms = 0;
    unsigned long long copied_bytes = 0;
    char *path = join_path(profile, "cookies.sqlite"), *directory = NULL;
    if (!path) {
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    db_identity id;
    if (!inspect_db(path, &id, e)) {
        free(path);
        return NULL;
    }
    /* Opening a WAL without its shared-memory file may create that file even
     * through a read-only SQLite connection. Do that only in our private copy. */
    bool needs_copy;
    if (!wal_requires_copy(path, &id, &needs_copy, e)) {
        free(path);
        return NULL;
    }
    sqlite3 *db = needs_copy ? NULL : open_readonly(path, e);
    json_t *out = NULL;
    int version = 0;
    bool copied = false;
    double query_start = bs_now();
    if (db)
        out = query_cookies(db, o, url, &version, e);
    query_ms += (bs_now() - query_start) * 1000.0;
    if (db) {
        sqlite3_close(db);
        db = NULL;
    }
    if (out) {
        db_identity after;
        bool inspected = inspect_db(path, &after, e);
        if (!inspected || !same_identity(&id, &after)) {
            json_decref(out);
            out = NULL;
            if (inspected)
                bs_fail(e, BS_BUSY, "Cookie database changed during direct reading");
        }
    }
    signal_scope scope;
    bool handling_signals = false;
    if (!out && (needs_copy || e->code == BS_BUSY)) {
        copied = true;
        begin_signals(&scope);
        handling_signals = true;
        double copy_start = bs_now();
        db = private_snapshot(path, &directory, &id, &copied_bytes, NULL, e);
        copy_ms = (bs_now() - copy_start) * 1000.0;
        if (db) {
            query_start = bs_now();
            out = query_cookies(db, o, url, &version, e);
            query_ms += (bs_now() - query_start) * 1000.0;
            sqlite3_close(db);
        }
    }
    remove_copy(directory);
    free(directory);
    free(path);
    if (handling_signals)
        end_signals(&scope);
    if (!out)
        return NULL;
    char session_generation[32];
    size_t session_added = 0, session_duplicates = 0, session_skipped = 0;
    if (!merge_session_cookies(out, profile, o, url, session_generation, &session_added,
                               &session_duplicates, &session_skipped, e)) {
        json_decref(out);
        return NULL;
    }
    char gen[32], walgen[32] = "";
    generation(&id.db, NULL, 0, gen);
    if (id.has_wal)
        generation(&id.wal, NULL, 0, walgen);
    char combined[80];
    snprintf(combined, sizeof(combined), "%s%s%s", gen, *walgen ? "-" : "", walgen);
    if (source) {
        *source = json_pack(
            "{s:s,s:s,s:s,s:i,s:s,s:s,s:b,s:b,s:s,s:s,s:{s:f,s:f,s:f}}", "browser", "firefox",
            "backend", "offline", "version", sqlite3_libversion(), "schema_version", version,
            "generation", combined, "source", "moz_cookies", "stale", 1, "persisted_only", 1,
            "access_path", copied ? "private-copy" : "direct", "limitations",
            "Memory-only cookies and current browser state are not available; "
            "SameSite and partition applicability are not authenticated server validation. "
            "Stable file metadata and quick_check do not prove an atomic or latest snapshot.",
            "timing_ms", "copy", copy_ms, "query", query_ms, "total", (bs_now() - start) * 1000.0);
        if (!*source) {
            json_decref(out);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
        json_object_set_new(*source, "copied_bytes", json_integer((json_int_t)copied_bytes));
        json_object_set_new(*source, "database_bytes", json_integer((json_int_t)id.db.st_size));
        json_object_set_new(*source, "sqlite_version", json_string(sqlite3_libversion()));
        json_object_set_new(*source, "browser_version", recorded_browser_version(profile));
        json_object_set_new(
            *source, "browser_version_basis",
            json_string("Profile compatibility.ini LastVersion; not a running-browser handshake"));
        if (*session_generation) {
            json_object_set_new(*source, "sessionstore_generation",
                                json_string(session_generation));
            json_object_set_new(*source, "sessionstore_added_count",
                                json_integer((json_int_t)session_added));
            json_object_set_new(*source, "sessionstore_duplicate_count",
                                json_integer((json_int_t)session_duplicates));
            json_object_set_new(*source, "sessionstore_skipped_count",
                                json_integer((json_int_t)session_skipped));
            json_object_set_new(
                *source, "sessionstore_limitations",
                json_string("Sessionstore records are saved restart data, not memory-only "
                            "cookies; they may be stale, and the canonical origin-attribute "
                            "string preserves scope without authenticating it."));
            if (session_added)
                json_object_set_new(*source, "source", json_string("moz_cookies+sessionstore"));
        }
    }
    e->code = 0;
    e->message[0] = 0;
    return out;
}

json_t *bs_private_db_read(const char *path, bs_db_reader reader, void *context, long timeout_ms,
                           json_t **source, bs_error *e)
{
    if (source)
        *source = NULL;
    db_identity id;
    if (!inspect_db(path, &id, e))
        return NULL;
    signal_scope scope;
    begin_signals(&scope);
    char *directory = NULL;
    unsigned long long copied_bytes = 0;
    double start = bs_now();
    db_read_control control = {.deadline =
                                   start + (double)(timeout_ms > 0 ? timeout_ms : 10000) / 1000};
    sqlite3 *db = private_snapshot(path, &directory, &id, &copied_bytes, &control, e);
    json_t *result = NULL;
    if (db) {
        e->code = 0;
        e->message[0] = 0;
        result = reader(db, context, e);
        sqlite3_close(db);
    }
    remove_copy(directory);
    free(directory);
    if (db_read_stopped(&control)) {
        json_decref(result);
        result = NULL;
        bs_fail(e, BS_BUSY, "Offline database read cancelled or timed out");
    }
    end_signals(&scope);
    if (result && source) {
        char generation_id[32], wal_id[32] = "";
        generation(&id.db, NULL, 0, generation_id);
        if (id.has_wal)
            generation(&id.wal, NULL, 0, wal_id);
        *source = json_pack("{s:s,s:I,s:I,s:s,s:s,s:f,s:b}", "access_path", "private-copy",
                            "copied_bytes", (json_int_t)copied_bytes, "database_bytes",
                            (json_int_t)id.db.st_size, "generation", generation_id,
                            "wal_generation", wal_id, "snapshot_and_query_ms",
                            (bs_now() - start) * 1000, "atomic_snapshot_proven", 0);
        if (!*source) {
            json_decref(result);
            result = NULL;
            bs_fail(e, BS_IO, "Cannot allocate snapshot metadata");
        }
    }
    return result;
}

json_t *bs_ff_doctor(const char *profile, bs_error *e)
{
    json_t *out = json_pack("{s:s,s:s,s:b,s:b,s:b,s:s,s:s}", "browser", "firefox", "backend",
                            "offline", "live", 0, "persisted_only", 1, "tab_control", 0,
                            "sqlite_version", sqlite3_libversion(), "limitations",
                            "Saved state only; memory-only cookies, live tab control and "
                            "authenticated server validation are unavailable");
    if (!out) {
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    if (!profile) {
        json_t *profiles = bs_ff_profiles(e);
        if (!profiles) {
            json_decref(out);
            return NULL;
        }
        json_object_set_new(out, "profiles", profiles);
        return out;
    }
    json_object_set_new(out, "profile", json_string(profile));
    bs_error diagnostic = {0};
    char *path = join_path(profile, "cookies.sqlite");
    db_identity id;
    bool inspected = path && inspect_db(path, &id, &diagnostic);
    json_t *database = json_object();
    json_object_set_new(database, "available", json_boolean(inspected));
    if (inspected) {
        json_object_set_new(database, "wal_present", json_boolean(id.has_wal));
        bool needs_copy = false;
        bool wal_ok = wal_requires_copy(path, &id, &needs_copy, &diagnostic);
        sqlite3 *db = wal_ok && !needs_copy ? open_readonly(path, &diagnostic) : NULL;
        json_object_set_new(database, "schema_supported", json_null());
        if (needs_copy)
            json_object_set_new(database, "access_path", json_string("private-copy-required"));
        bool fields[C_COUNT];
        if (db) {
            int rc = sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
            bool supported = rc == SQLITE_OK && schema(db, fields, &diagnostic);
            if (rc != SQLITE_OK)
                sql_error(&diagnostic, rc);
            json_object_set_new(database, "schema_supported",
                                supported                           ? json_true()
                                : diagnostic.code == BS_UNSUPPORTED ? json_false()
                                                                    : json_null());
            if (supported) {
                json_t *columns = json_array();
                for (int i = 0; i < C_COUNT; ++i)
                    if (fields[i])
                        json_array_append_new(columns, json_string(column_names[i]));
                json_object_set_new(database, "columns", columns);
            }
            sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
            sqlite3_close(db);
        }
    }
    if (diagnostic.code) {
        json_object_set_new(database, "error_code", json_integer(diagnostic.code));
        json_object_set_new(database, "diagnostic", json_string(diagnostic.message));
    }
    json_object_set_new(out, "cookies", database);
    free(path);
    bs_error session_error = {0};
    json_t *tabs = bs_ff_tabs(profile, &session_error);
    json_object_set_new(out, "session_available", json_boolean(tabs != NULL));
    if (tabs) {
        json_object_set_new(out, "saved_tab_count",
                            json_integer((json_int_t)json_array_size(tabs)));
        json_decref(tabs);
    } else {
        json_object_set_new(out, "session_error_code", json_integer(session_error.code));
        json_object_set_new(out, "session_diagnostic", json_string(session_error.message));
    }
    return out;
}
