#include "bsess.h"
#include "bsess_platform.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SNSS_LIMIT BS_LIMIT

typedef struct {
    int32_t window;
    char *url;
    char *title;
} snss_tab;

typedef struct {
    snss_tab *tabs;
    size_t count, capacity;
    bool closed;
} snss_state;

static void snss_free(snss_state *state)
{
    for (size_t i = 0; i < state->count; ++i) {
        free(state->tabs[i].url);
        free(state->tabs[i].title);
    }
    free(state->tabs);
    memset(state, 0, sizeof *state);
}

static snss_tab *snss_find(snss_state *state, int32_t tab_id)
{
    for (size_t i = 0; i < state->count; ++i) {
        if (state->tabs[i].window == tab_id)
            return &state->tabs[i];
    }
    return NULL;
}

static bool snss_set_string(char **field, const unsigned char *data, size_t size)
{
    char *copy = malloc(size + 1);
    if (!copy)
        return false;
    if (size)
        memcpy(copy, data, size);
    copy[size] = 0;
    free(*field);
    *field = copy;
    return true;
}

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool pickle_int(const unsigned char *data, size_t size, size_t *pos, int32_t *value)
{
    if (*pos + 4 > size)
        return false;
    *value = (int32_t)le32(data + *pos);
    *pos += 4;
    return true;
}

static bool pickle_string(const unsigned char *data, size_t size, size_t *pos,
                          const unsigned char **out, size_t *out_size)
{
    int32_t length = 0;
    if (!pickle_int(data, size, pos, &length) || length < 0 ||
        (size_t)length > size - *pos)
        return false;
    *out = data + *pos;
    *out_size = (size_t)length;
    *pos += (size_t)length;
    size_t padding = (4 - ((size_t)length % 4)) % 4;
    if (padding > size - *pos)
        return false;
    *pos += padding;
    return true;
}

static bool pickle_string16(const unsigned char *data, size_t size, size_t *pos,
                            const unsigned char **out, size_t *out_size)
{
    int32_t characters = 0;
    if (!pickle_int(data, size, pos, &characters) || characters < 0 ||
        (size_t)characters > (size - *pos) / 2)
        return false;
    size_t bytes = (size_t)characters * 2;
    *out = data + *pos;
    *out_size = bytes;
    *pos += bytes;
    size_t padding = (4 - (bytes % 4)) % 4;
    if (padding > size - *pos)
        return false;
    *pos += padding;
    return true;
}

static bool snss_utf16le_to_utf8(const unsigned char *data, size_t size, char **out)
{
    size_t pairs = size / 2;
    char *buffer = malloc(pairs * 3 + 1);
    if (!buffer)
        return false;
    size_t used = 0;
    for (size_t i = 0; i < pairs; ++i) {
        uint32_t cp = (uint32_t)data[i * 2] | (uint32_t)data[i * 2 + 1] << 8;
        if (cp >= 0xd800 && cp <= 0xdbff) {
            if (i + 1 < pairs) {
                uint32_t low = (uint32_t)data[(i + 1) * 2] | (uint32_t)data[(i + 1) * 2 + 1] << 8;
                if (low >= 0xdc00 && low <= 0xdfff) {
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                    ++i;
                } else
                    cp = 0xfffd;
            } else
                cp = 0xfffd;
        } else if (cp == 0 || cp > 0x10ffff || (cp >= 0xdc00 && cp <= 0xdfff))
            cp = 0xfffd;
        if (cp < 0x80)
            buffer[used++] = (char)cp;
        else if (cp < 0x800) {
            buffer[used++] = (char)(0xc0 | (cp >> 6));
            buffer[used++] = (char)(0x80 | (cp & 0x3f));
        } else if (cp < 0x10000) {
            buffer[used++] = (char)(0xe0 | (cp >> 12));
            buffer[used++] = (char)(0x80 | ((cp >> 6) & 0x3f));
            buffer[used++] = (char)(0x80 | (cp & 0x3f));
        } else {
            buffer[used++] = (char)(0xf0 | (cp >> 18));
            buffer[used++] = (char)(0x80 | ((cp >> 12) & 0x3f));
            buffer[used++] = (char)(0x80 | ((cp >> 6) & 0x3f));
            buffer[used++] = (char)(0x80 | (cp & 0x3f));
        }
    }
    buffer[used] = 0;
    *out = buffer;
    return true;
}

static bool snss_parse_update_navigation(snss_state *state, const unsigned char *payload,
                                         size_t size)
{
    if (size < 12)
        return true; /* ignore malformed commands rather than abort whole file */
    size_t pos = 0;
    int32_t pickle_size = 0, tab_id = 0, index = 0;
    const unsigned char *url = NULL, *title = NULL, *state_data = NULL;
    size_t url_size = 0, title_size = 0, state_size = 0;
    if (!pickle_int(payload, size, &pos, &pickle_size) || pickle_size < 0 ||
        (size_t)pickle_size + 4 > size ||
        !pickle_int(payload, size, &pos, &tab_id) ||
        !pickle_int(payload, size, &pos, &index) ||
        !pickle_string(payload, size, &pos, &url, &url_size) ||
        !pickle_string16(payload, size, &pos, &title, &title_size))
        return true;
    (void)index;
    (void)state_data;
    (void)state_size;
    snss_tab *tab = snss_find(state, tab_id);
    if (!tab) {
        if (state->count == state->capacity) {
            size_t next = state->capacity ? state->capacity * 2 : 16;
            snss_tab *grown = realloc(state->tabs, next * sizeof *grown);
            if (!grown)
                return false;
            state->tabs = grown;
            state->capacity = next;
        }
        tab = &state->tabs[state->count++];
        memset(tab, 0, sizeof *tab);
        tab->window = tab_id;
    }
    char *decoded_title = NULL;
    if (!snss_utf16le_to_utf8(title, title_size, &decoded_title))
        return false;
    bool ok = snss_set_string(&tab->url, url, url_size) &&
              snss_set_string(&tab->title, (const unsigned char *)decoded_title,
                              strlen(decoded_title));
    free(decoded_title);
    return ok;
}

static bool snss_parse_file(const unsigned char *data, size_t size, const char *generation,
                            const char *path, json_t *out, size_t *bytes_used, bool *encrypted,
                            bs_error *e)
{
    if (size < 8 || (memcmp(data, "SNSS", 4) && memcmp(data, "SSNS", 4))) {
        bs_fail(e, BS_SOURCE, "Invalid Chrome SNSS session header");
        return false;
    }
    uint32_t version = le32(data + 4);
    if (version == 5) {
        *encrypted = true;
        return true;
    }
    if (version != 3 && version != 1 && version != 2) {
        bs_fail(e, BS_SOURCE, "Unsupported Chrome SNSS session version");
        return false;
    }
    snss_state state = {0};
    size_t pos = 8;
    bool ok = true;
    while (pos + 2 <= size) {
        uint16_t size_field = (uint16_t)(data[pos] | (uint16_t)data[pos + 1] << 8);
        if (!size_field) {
            pos += 2;
            continue;
        }
        if (size_field < 1 || pos + 2 + size_field > size) {
            /* Trailing partial command at end of rotated file is ignored. */
            break;
        }
        unsigned char id = data[pos + 2];
        const unsigned char *payload = data + pos + 3;
        size_t payload_size = (size_t)size_field - 1;
        pos += 2 + (size_t)size_field;
        if (id == 255)
            continue;
        if (id == 6) {
            if (!snss_parse_update_navigation(&state, payload, payload_size)) {
                ok = false;
                break;
            }
        } else if (id == 16 || id == 17) {
            if (payload_size >= 4) {
                int32_t id_value = (int32_t)le32(payload);
                for (size_t i = 0; i < state.count; ++i) {
                    if (state.tabs[i].window == id_value) {
                        free(state.tabs[i].url);
                        free(state.tabs[i].title);
                        state.tabs[i] = state.tabs[state.count - 1];
                        --state.count;
                        --i;
                    }
                }
            }
        } else if (id == 0 && payload_size >= 8) {
            int32_t tab_id = (int32_t)le32(payload + 4);
            snss_tab *tab = snss_find(&state, tab_id);
            if (!tab) {
                if (state.count == state.capacity) {
                    size_t next = state.capacity ? state.capacity * 2 : 16;
                    snss_tab *grown = realloc(state.tabs, next * sizeof *grown);
                    if (!grown) {
                        ok = false;
                        break;
                    }
                    state.tabs = grown;
                    state.capacity = next;
                }
                tab = &state.tabs[state.count++];
                memset(tab, 0, sizeof *tab);
                tab->window = tab_id;
            }
        }
    }
    if (!ok) {
        snss_free(&state);
        bs_fail(e, BS_IO, "Out of memory reading Chrome SNSS session");
        return false;
    }
    for (size_t i = 0; i < state.count; ++i) {
        snss_tab *tab = &state.tabs[i];
        if (!tab->url || !*tab->url)
            continue;
        char id[128];
        snprintf(id, sizeof id, "%s:%d", generation, tab->window);
        json_t *record = json_pack(
            "{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:b,s:s,s:i}", "id", id, "url", tab->url, "title",
            tab->title ? tab->title : "", "context", "default", "generation", generation,
            "browser", "chrome", "backend", "offline", "persisted_only", 1, "session_file", path,
            "window_id", (int)tab->window);
        if (!record || json_array_append_new(out, record)) {
            snss_free(&state);
            bs_fail(e, BS_IO, "Out of memory reading Chrome SNSS tab");
            return false;
        }
        (*bytes_used) += strlen(tab->url) + strlen(tab->title ? tab->title : "");
    }
    snss_free(&state);
    return true;
}

static bool read_regular(const char *path, unsigned char **data, size_t *size, struct stat *st,
                         bs_error *e)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    if (fstat(fd, st) || !S_ISREG(st->st_mode) || st->st_size < 0 ||
        (uintmax_t)st->st_size > SNSS_LIMIT) {
        close(fd);
        *size = 0;
        *data = NULL;
        return false;
    }
    size_t length = (size_t)st->st_size;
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
            free(buffer);
            close(fd);
            bs_fail(e, BS_BUSY, "Chrome session file changed while reading");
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

static int string_compare(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static bool scan_sessions_dir(const char *dir_path, json_t *out, size_t *bytes, bool *encrypted,
                              bs_error *e)
{
    DIR *dir = opendir(dir_path);
    if (!dir)
        return true;
    char **names = NULL;
    size_t count = 0, capacity = 0;
    struct dirent *ent;
    while ((ent = readdir(dir))) {
        if (ent->d_name[0] == '.')
            continue;
        if (strncmp(ent->d_name, "Session_", 8) && strncmp(ent->d_name, "Tabs_", 5))
            continue;
        if (strstr(ent->d_name, ".log"))
            continue;
        if (count == capacity) {
            size_t next = capacity ? capacity * 2 : 8;
            char **grown = realloc(names, next * sizeof *grown);
            if (!grown)
                break;
            names = grown;
            capacity = next;
        }
        names[count] = strdup(ent->d_name);
        if (!names[count])
            break;
        ++count;
    }
    closedir(dir);
    qsort(names, count, sizeof *names, string_compare);
    bool ok = true;
    for (size_t i = 0; i < count && ok; ++i) {
        char *path = NULL;
        if (asprintf(&path, "%s/%s", dir_path, names[i]) < 0) {
            ok = false;
            break;
        }
        unsigned char *data = NULL;
        size_t size = 0;
        struct stat st;
        if (!read_regular(path, &data, &size, &st, e)) {
            free(path);
            if (e->code)
                ok = false;
            continue;
        }
        char generation[80];
        snprintf(generation, sizeof generation, "%lx-%lx", (unsigned long)st.st_dev,
                 (unsigned long)st.st_ino);
        ok = snss_parse_file(data, size, generation, path, out, bytes, encrypted, e);
        free(data);
        free(path);
    }
    for (size_t i = 0; i < count; ++i)
        free(names[i]);
    free(names);
    return ok;
}

static bool chrome_session_roots(const char *profile, char **root1, char **root2)
{
    *root1 = *root2 = NULL;
    if (asprintf(root1, "%s/Sessions", profile) < 0)
        return false;
    if (asprintf(root2, "%s/Default/Sessions", profile) < 0)
        return false;
    return true;
}

json_t *bs_sessions_list(const char *browser, const char *profile, json_t **source, bs_error *e)
{
    if (source)
        *source = NULL;
    if (!browser || !profile) {
        bs_fail(e, BS_USAGE, "Session restore listing requires browser and profile");
        return NULL;
    }
    if (!strcmp(browser, "firefox")) {
        json_t *tabs = bs_ff_tabs(profile, e);
        if (!tabs)
            return NULL;
        size_t i;
        json_t *tab;
        json_array_foreach(tabs, i, tab)
        {
            json_object_set_new(tab, "browser", json_string("firefox"));
            json_object_set_new(tab, "backend", json_string("offline"));
            json_object_set_new(tab, "restored_only", json_true());
            json_object_set_new(tab, "session_file",
                                json_string("Firefox sessionstore snapshot"));
        }
        if (source)
            *source = json_pack("{s:s,s:s,s:s}", "browser", "firefox", "backend", "offline",
                                "format", "Firefox sessionstore recovery (mozLz4/JSON)");
        return tabs;
    }
    char *root1 = NULL, *root2 = NULL;
    if (!chrome_session_roots(profile, &root1, &root2)) {
        free(root1);
        free(root2);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    json_t *out = json_array();
    bool encrypted = false;
    size_t bytes = 0;
    bool ok = out && scan_sessions_dir(root1, out, &bytes, &encrypted, e);
    if (!encrypted && ok)
        ok = scan_sessions_dir(root2, out, &bytes, &encrypted, e);
    free(root1);
    free(root2);
    if (!ok) {
        json_decref(out);
        return NULL;
    }
    if (source) {
        *source = json_pack(
            "{s:s,s:s,s:s,s:i,s:b,s:s}", "browser", "chrome", "backend", "offline", "format",
            "Chrome SNSS session files", "count", (int)json_array_size(out), "encrypted", encrypted,
            "limitations",
            encrypted ? "Encrypted or newer Chromium SNSS sessions (version 5) are not decrypted "
                        "here; cleartext v3 session commands are parsed."
                      : "Only persisted Session_*/Tabs_* files are read; closed tabs and volatile "
                        "navigation state may be absent.");
    }
    return out;
}
