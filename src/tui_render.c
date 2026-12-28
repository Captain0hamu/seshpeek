#define _XOPEN_SOURCE 700
#include "bsess_tui.h"
#include <openssl/crypto.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* Clipboard text is payload-encoded and bounded like other captured output. */
#define TUI_CLIPBOARD_TEXT_LIMIT (1024u * 1024u)
#define TUI_CLIPBOARD_SEQUENCE_LIMIT (2u * 1024u * 1024u)

/* Fixed storage and bounded field scans keep rendering independent of payload size. */
typedef struct {
    char text[8192];
    size_t length;
    unsigned cells, limit;
    bool clipped;
    bool color;
    bool selected;
    bool styled;
} tui_line;

/* 256-color semantic palette shared with the CLI's information classes.
 * Parameters only; set_style() adds the CSI wrapper and selected-row background.
 * Base 16 names remain readable on 16-color and 256-color terminals alike. */
#define S_BRAND "1;38;5;177"   /* brand / screen heading (bright magenta) */
#define S_ACCENT "38;5;141"    /* tagline / divider (magenta) */
#define S_HEAD "1;38;5;75"     /* help heading (bright blue) */
#define S_LABEL "1;38;5;81"    /* field labels, JSON keys, key hints (bright cyan) */
#define S_REF "1;38;5;213"     /* refs, ids, contexts, roles (bright magenta) */
#define S_URL "38;5;114"       /* URLs, origins, paths, hosts (green) */
#define S_TITLE "1;38;5;255"   /* titles and names (bright white) */
#define S_VALUE "1;38;5;221"   /* secret values, tokens, warnings in values (yellow) */
#define S_BUSY "1;38;5;221"    /* working indicator */
#define S_OK "1;38;5;114"      /* idle / positive indicator */
#define S_READY "38;5;114"     /* ready status text */
#define S_WARN "1;38;5;221"    /* caution, redacted, canceled */
#define S_ERR "1;38;5;203"     /* errors, values visible (red) */
#define S_DIM "2;38;5;245"     /* secondary metadata, separators */
#define S_TEXT "38;5;252"      /* ordinary result text */
#define S_PUNCT "38;5;240"     /* JSON punctuation */
#define S_NUM "38;5;177"       /* JSON numbers */
#define S_LIT "38;5;141"       /* JSON true / false / null */
#define S_SELECT "1;38;5;141;48;5;53"

static void raw(tui_line *line, const char *s, size_t n)
{
    if (line->clipped)
        return;
    if (n >= sizeof line->text - line->length) {
        line->clipped = true;
        return;
    }
    memcpy(line->text + line->length, s, n);
    line->length += n;
}

static void set_style(tui_line *line, const char *params)
{
    if (!line->color || !params)
        return;
    char sequence[64];
    int count = line->selected
                    ? snprintf(sequence, sizeof sequence, "\033[0;%s;48;5;53m", params)
                    : snprintf(sequence, sizeof sequence, "\033[0;%sm", params);
    if (count <= 0 || (size_t)count >= sizeof sequence)
        return;
    raw(line, sequence, (size_t)count);
    line->styled = true;
}

static void bytes(tui_line *line, const char *s, size_t n, unsigned cells)
{
    if (line->clipped)
        return;
    if (cells > line->limit - line->cells || n >= sizeof line->text - line->length) {
        line->clipped = true;
        return;
    }
    memcpy(line->text + line->length, s, n);
    line->length += n;
    line->cells += cells;
}

static void text_n(tui_line *line, const char *s, size_t maximum)
{
    if (!s)
        return;
    size_t i = 0;
    while (i < maximum && s[i] && !line->clipped) {
        unsigned char c = (unsigned char)s[i];
        size_t n = c < 0x80                 ? 1
                   : c >= 0xc2 && c <= 0xdf ? 2
                   : c >= 0xe0 && c <= 0xef ? 3
                   : c >= 0xf0 && c <= 0xf4 ? 4
                                            : 0;
        uint32_t cp = n == 1 ? c : n ? (uint32_t)(c & (0x7fu >> n)) : 0;
        bool valid = n != 0 && n <= maximum - i;
        for (size_t j = 1; valid && j < n; ++j) {
            unsigned char next = (unsigned char)s[i + j];
            valid = next && (next & 0xc0) == 0x80;
            cp = (cp << 6) | (uint32_t)(next & 0x3f);
        }
        valid = valid && !(n == 3 && cp < 0x800) && !(n == 4 && cp < 0x10000) && cp <= 0x10ffff &&
                !(cp >= 0xd800 && cp <= 0xdfff);
        bool control = cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) || cp == 0x061c ||
                       (cp >= 0x200b && cp <= 0x200f) || (cp >= 0x2028 && cp <= 0x202e) ||
                       (cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff;
        /* musl wcwidth accepts Unicode even in the single-byte C locale. */
        bool encodable = cp < 0x80 || MB_CUR_MAX > 1;
        int width = valid && !control && encodable ? wcwidth((wchar_t)cp) : -1;
        /* Zero-width marks are visible escapes, so they cannot alter UI chrome. */
        if (!valid || control || width <= 0) {
            char escaped[16];
            int count;
            if (!valid || cp < 0x100)
                count = snprintf(escaped, sizeof escaped, "\\x%02x", valid ? (unsigned)cp : c);
            else
                count = snprintf(escaped, sizeof escaped, "\\u%04x", (unsigned)cp);
            bytes(line, escaped, (size_t)count, (unsigned)count);
        } else {
            bytes(line, s + i, n, (unsigned)width);
        }
        i += valid ? n : 1;
    }
}

static void text(tui_line *line, const char *s)
{
    if (s) {
        size_t length = strnlen(s, 4097);
        text_n(line, s, length < 4096 ? length : 4096);
        if (length > 4096)
            line->clipped = true;
    }
}

static tui_line line_new(unsigned columns, bool color, bool selected)
{
    /* Reserve one cell for a truncation marker, plus the terminal's right margin. */
    tui_line line = {.limit = columns > 2 ? columns - 2 : 0,
                     .color = color,
                     .selected = selected};
    return line;
}

static void draw(FILE *out, unsigned row, tui_line *line)
{
    fprintf(out, "\033[%u;1H", row);
    bool base = line->color && line->selected;
    if (base)
        fputs("\033[" S_SELECT "m", out);
    fwrite(line->text, 1, line->length, out);
    if (line->clipped)
        fputc('~', out);
    if (line->color && (base || line->styled))
        fputs("\033[0m", out);
}

static void label(FILE *out, unsigned row, unsigned columns, const char *s, bool color,
                  const char *style)
{
    tui_line line = line_new(columns, color, false);
    set_style(&line, style);
    text(&line, s);
    draw(out, row, &line);
}

static void field(tui_line *line, json_t *record, const char *key, const char *style)
{
    json_t *value = json_object_get(record, key);
    bool present = json_is_string(value) || json_is_integer(value);
    set_style(line, present ? style : S_DIM);
    if (json_is_string(value)) {
        size_t length = json_string_length(value);
        text_n(line, json_string_value(value), length < 4096 ? length : 4096);
        if (length > 4096)
            line->clipped = true;
    } else if (json_is_integer(value)) {
        char number[32];
        snprintf(number, sizeof number, "%" JSON_INTEGER_FORMAT, json_integer_value(value));
        text(line, number);
    } else
        text(line, "-");
}

static void separator(tui_line *line)
{
    set_style(line, S_DIM);
    text(line, " | ");
}

static void record_line(tui_line *line, const bs_tui_view *view, json_t *record, size_t index)
{
    if (index == view->selected)
        text(line, "> ");
    else {
        set_style(line, S_DIM);
        text(line, "  ");
    }
    if (view->screen == BS_TUI_TABS) {
        field(line, record, json_object_get(record, "ref") ? "ref" : "id", S_REF);
        separator(line);
        field(line, record, "context", S_REF);
        separator(line);
        field(line, record, "title", S_TITLE);
        separator(line);
        field(line, record, "url", S_URL);
    } else {
        field(line, record, "id", S_REF);
        separator(line);
        if (json_object_get(record, "name")) {
            field(line, record, "name", S_TITLE);
            separator(line);
            field(line, record,
                  view->screen != BS_TUI_PROFILES && json_object_get(record, "description")
                      ? "description"
                      : "path",
                  view->screen != BS_TUI_PROFILES && json_object_get(record, "description")
                      ? S_DIM
                      : S_URL);
        } else {
            field(line, record, "browser", S_REF);
            separator(line);
            field(line, record, "source", S_DIM);
        }
    }
}

static bool contains(const char *text, const char *needle)
{
    return strstr(text, needle) != NULL;
}

static const char *json_value_style(const char *key)
{
    if (contains(key, "value") || contains(key, "password") || contains(key, "secret") ||
        contains(key, "token") || contains(key, "encrypted") || contains(key, "authorization") ||
        contains(key, "credential"))
        return S_VALUE;
    if (contains(key, "url") || contains(key, "origin") || contains(key, "domain") ||
        contains(key, "path") || contains(key, "host") || contains(key, "profile"))
        return S_URL;
    if (contains(key, "warning") || contains(key, "validation") || contains(key, "stale") ||
        contains(key, "limitation") || contains(key, "error"))
        return S_WARN;
    if (contains(key, "title") || contains(key, "name"))
        return S_TITLE;
    if (!strcmp(key, "context") || !strcmp(key, "role") || !strcmp(key, "ref") ||
        !strcmp(key, "id") || !strcmp(key, "source") || !strcmp(key, "browser") ||
        !strcmp(key, "backend") || !strcmp(key, "record_kind") || !strcmp(key, "status"))
        return S_REF;
    return S_TEXT;
}

/* Color JSON-like result text without changing a single printable byte. When
 * color is disabled the concatenated output is identical to text_n(). */
static void json_text(tui_line *line, const char *s, size_t length, size_t offset)
{
    size_t i = 0;
    char key[64] = {0};
    bool have_key = false;
    while (i < length && !line->clipped) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') {
            size_t start = i++;
            while (i < length) {
                if (s[i] == '\\' && i + 1 < length) {
                    i += 2;
                    continue;
                }
                if (s[i] == '"') {
                    ++i;
                    break;
                }
                ++i;
            }
            size_t n = i - start;
            size_t j = i;
            while (j < length && s[j] == ' ')
                ++j;
            if (j < length && s[j] == ':') {
                size_t emit = start > offset ? start : offset;
                if (emit < i) {
                    set_style(line, S_LABEL);
                    text_n(line, s + emit, i - emit);
                }
                size_t k = 0;
                for (size_t p = start + 1; p + 1 < i && k + 1 < sizeof key; ++p) {
                    unsigned char ch = (unsigned char)s[p];
                    if (ch == '\\' && p + 2 < i) {
                        ++p;
                        ch = (unsigned char)s[p];
                    }
                    key[k++] = (char)((ch >= 'A' && ch <= 'Z') ? ch + 32 : ch);
                }
                key[k] = 0;
                have_key = true;
            } else {
                bool redacted = n == 12 && memcmp(s + start + 1, "[redacted]", 10) == 0;
                const char *style = S_TEXT;
                if (redacted)
                    style = S_VALUE;
                else if (have_key)
                    style = json_value_style(key);
                else if (n > 8 && memcmp(s + start + 1, "https://", 8) == 0)
                    style = S_URL;
                else if (n > 7 && memcmp(s + start + 1, "http://", 7) == 0)
                    style = S_URL;
                size_t emit = start > offset ? start : offset;
                if (emit < i) {
                    set_style(line, style);
                    text_n(line, s + emit, i - emit);
                }
            }
            continue;
        }
        if (c == ':' || c == ',' || c == '{' || c == '}' || c == '[' || c == ']') {
            if (i >= offset) {
                set_style(line, S_PUNCT);
                bytes(line, s + i, 1, 1);
            }
            ++i;
            if (c == ',' || c == '}' || c == ']')
                have_key = false;
            continue;
        }
        if (c == ' ') {
            if (i >= offset)
                bytes(line, s + i, 1, 1);
            ++i;
            continue;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            size_t start = i++;
            while (i < length) {
                unsigned char d = (unsigned char)s[i];
                if ((d >= '0' && d <= '9') || d == '.' || d == 'e' || d == 'E' || d == '+' ||
                    d == '-')
                    ++i;
                else
                    break;
            }
            size_t emit = start > offset ? start : offset;
            if (emit < i) {
                set_style(line, S_NUM);
                text_n(line, s + emit, i - emit);
            }
            continue;
        }
        if (c >= 'a' && c <= 'z') {
            size_t start = i;
            while (i < length && s[i] >= 'a' && s[i] <= 'z')
                ++i;
            size_t n = i - start;
            bool literal = (n == 4 && !memcmp(s + start, "true", 4)) ||
                           (n == 5 && !memcmp(s + start, "false", 5)) ||
                           (n == 4 && !memcmp(s + start, "null", 4));
            size_t emit = start > offset ? start : offset;
            if (emit < i) {
                set_style(line, literal ? S_LIT : S_TEXT);
                text_n(line, s + emit, i - emit);
            }
            continue;
        }
        /* Controls, UTF-8 and other bytes: let text_n escape or measure them. */
        size_t start = i++;
        while (i < length) {
            unsigned char d = (unsigned char)s[i];
            if (d == '"' || d == ':' || d == ',' || d == '{' || d == '}' || d == '[' || d == ']' ||
                d == ' ' || (d >= '0' && d <= '9') || (d >= 'a' && d <= 'z') || d == '-' || d == '+')
                break;
            ++i;
        }
        size_t emit = start > offset ? start : offset;
        if (emit < i) {
            set_style(line, S_TEXT);
            text_n(line, s + emit, i - emit);
        }
    }
}

/* Structured cookie results keep the existing result envelope but replace each
 * cookie object with a one-line summary. Only the selected cookie can be opened
 * to show its full object fields. The same line stream feeds rendering and the
 * controller's scroll/selection metrics so they cannot drift apart. */
typedef bool (*result_line_emit)(const char *line, size_t length, bool selected,
                                 size_t cookie, bool header, void *context);

typedef struct {
    char *data;
    size_t length, capacity;
} result_buffer;

static bool result_buffer_reserve(result_buffer *buffer, size_t extra)
{
    if (extra > SIZE_MAX - buffer->length - 1)
        return false;
    size_t needed = buffer->length + extra + 1;
    if (needed <= buffer->capacity)
        return true;
    size_t capacity = buffer->capacity ? buffer->capacity : 256;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    char *grown = realloc(buffer->data, capacity);
    if (!grown)
        return false;
    buffer->data = grown;
    buffer->capacity = capacity;
    return true;
}

static bool result_buffer_append_n(result_buffer *buffer, const char *text, size_t length)
{
    if (!result_buffer_reserve(buffer, length))
        return false;
    memcpy(buffer->data + buffer->length, text, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return true;
}

static bool result_buffer_append(result_buffer *buffer, const char *text)
{
    return result_buffer_append_n(buffer, text, strlen(text));
}

static bool result_buffer_indent(result_buffer *buffer, size_t spaces)
{
    static const char spaces_text[] = "                                ";
    while (spaces) {
        size_t chunk = spaces < sizeof spaces_text - 1 ? spaces : sizeof spaces_text - 1;
        if (!result_buffer_append_n(buffer, spaces_text, chunk))
            return false;
        spaces -= chunk;
    }
    return true;
}

static void result_buffer_clear(result_buffer *buffer)
{
    buffer->length = 0;
    if (buffer->data)
        buffer->data[0] = '\0';
}

static bool result_buffer_key(result_buffer *buffer, const char *key)
{
    json_t *value = json_string(key);
    if (!value)
        return false;
    char *text = json_dumps(value, JSON_ENCODE_ANY | JSON_ENSURE_ASCII);
    json_decref(value);
    if (!text)
        return false;
    bool ok = result_buffer_append(buffer, text);
    free(text);
    return ok;
}

static char *result_dump_value(const json_t *value)
{
    size_t flags = JSON_ENSURE_ASCII;
    if (json_is_object(value) || json_is_array(value))
        flags |= JSON_INDENT(2) | JSON_SORT_KEYS;
    else
        flags |= JSON_ENCODE_ANY;
    return json_dumps(value, flags);
}

typedef struct structured_result {
    const bs_tui_view *view;
    result_line_emit emit;
    void *context;
    result_buffer buffer;
    bool failed;
} structured_result;

static bool gen_emit(struct structured_result *gen, bool selected, size_t cookie, bool header)
{
    const char *line = gen->buffer.data ? gen->buffer.data : "";
    if (!gen->emit(line, gen->buffer.length, selected, cookie, header, gen->context))
        return false;
    result_buffer_clear(&gen->buffer);
    return true;
}

static bool gen_emit_plain(struct structured_result *gen, const char *text, bool selected,
                           size_t cookie, bool header)
{
    result_buffer_clear(&gen->buffer);
    if (!result_buffer_append(&gen->buffer, text)) {
        gen->failed = true;
        return false;
    }
    return gen_emit(gen, selected, cookie, header);
}

static bool gen_value_lines(struct structured_result *gen, size_t indent, const char *key,
                            const json_t *value, bool comma, size_t cookie)
{
    char *text = result_dump_value(value);
    if (!text) {
        gen->failed = true;
        return false;
    }
    const char *cursor = text;
    bool first = true;
    bool ok = true;
    for (;;) {
        const char *newline = strchr(cursor, '\n');
        size_t length = newline ? (size_t)(newline - cursor) : strlen(cursor);
        bool last = newline == NULL;
        result_buffer_clear(&gen->buffer);
        if (!result_buffer_indent(&gen->buffer, indent) ||
            (first && key &&
             (!result_buffer_key(&gen->buffer, key) ||
              !result_buffer_append(&gen->buffer, ": "))) ||
            !result_buffer_append_n(&gen->buffer, cursor, length) ||
            (last && comma && !result_buffer_append(&gen->buffer, ","))) {
            gen->failed = true;
            ok = false;
            break;
        }
        if (!gen_emit(gen, false, cookie, false)) {
            ok = false;
            break;
        }
        if (last)
            break;
        first = false;
        cursor = newline + 1;
    }
    free(text);
    return ok;
}

static int compare_result_keys(const void *left, const void *right)
{
    const char *a = *(const char *const *)left;
    const char *b = *(const char *const *)right;
    return strcmp(a, b);
}

static bool sorted_result_keys(json_t *object, const char ***out, size_t *count)
{
    *out = NULL;
    *count = 0;
    if (!json_is_object(object))
        return false;
    size_t size = json_object_size(object);
    if (!size)
        return true;
    const char **keys = malloc(size * sizeof *keys);
    if (!keys)
        return false;
    size_t used = 0;
    void *iter = json_object_iter(object);
    while (iter && used < size) {
        keys[used++] = json_object_iter_key(iter);
        iter = json_object_iter_next(object, iter);
    }
    if (used != size) {
        free(keys);
        return false;
    }
    qsort(keys, size, sizeof *keys, compare_result_keys);
    *out = keys;
    *count = size;
    return true;
}

static bool cookie_summary_key(const char *key)
{
    return !strcmp(key, "name") || !strcmp(key, "domain") || !strcmp(key, "path");
}

static bool gen_cookie_summary_body(result_buffer *buffer, const json_t *cookie)
{
    static const char *const keys[] = {"name", "domain", "path"};
    if (!result_buffer_append(buffer, "{ "))
        return false;
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
        if (i && !result_buffer_append(buffer, ", "))
            return false;
        if (!result_buffer_key(buffer, keys[i]) || !result_buffer_append(buffer, ": "))
            return false;
        json_t *value = json_object_get(cookie, keys[i]);
        char *text = json_dumps(value ? value : json_null(),
                                JSON_ENCODE_ANY | JSON_ENSURE_ASCII);
        if (!text)
            return false;
        bool ok = result_buffer_append(buffer, text);
        free(text);
        if (!ok)
            return false;
    }
    return true;
}

static bool gen_cookie_entry(struct structured_result *gen, const json_t *cookie, size_t index,
                             size_t count, bool selected)
{
    bool last = index + 1 == count;
    bool expanded = gen->view->result_expanded == index + 1;
    const char *prefix = selected ? "  > " : "    ";
    if (!json_is_object(cookie)) {
        char *text = json_dumps(cookie, JSON_ENCODE_ANY | JSON_ENSURE_ASCII);
        if (!text) {
            gen->failed = true;
            return false;
        }
        result_buffer_clear(&gen->buffer);
        bool ok = result_buffer_append(&gen->buffer, prefix) &&
                  result_buffer_append(&gen->buffer, text) &&
                  (last || result_buffer_append(&gen->buffer, ","));
        free(text);
        if (!ok) {
            gen->failed = true;
            return false;
        }
        return gen_emit(gen, selected, index, true);
    }
    if (!expanded) {
        result_buffer_clear(&gen->buffer);
        if (!result_buffer_append(&gen->buffer, prefix) ||
            !gen_cookie_summary_body(&gen->buffer, cookie) ||
            !result_buffer_append(&gen->buffer, " }") ||
            (!last && !result_buffer_append(&gen->buffer, ","))) {
            gen->failed = true;
            return false;
        }
        return gen_emit(gen, selected, index, true);
    }
    const char **keys = NULL;
    size_t key_count = 0;
    if (!sorted_result_keys((json_t *)cookie, &keys, &key_count)) {
        gen->failed = true;
        return false;
    }
    size_t remaining = 0;
    for (size_t i = 0; i < key_count; ++i)
        if (!cookie_summary_key(keys[i]))
            ++remaining;
    result_buffer_clear(&gen->buffer);
    if (!result_buffer_append(&gen->buffer, prefix) ||
        !gen_cookie_summary_body(&gen->buffer, cookie) ||
        !result_buffer_append(&gen->buffer, remaining ? "," : " }") ||
        (!remaining && !last && !result_buffer_append(&gen->buffer, ","))) {
        free(keys);
        gen->failed = true;
        return false;
    }
    if (!gen_emit(gen, selected, index, true)) {
        free(keys);
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < key_count && ok; ++i) {
        if (cookie_summary_key(keys[i]))
            continue;
        --remaining;
        ok = gen_value_lines(gen, 6, keys[i], json_object_get(cookie, keys[i]), remaining > 0,
                             index);
    }
    if (ok && remaining == 0) {
        result_buffer_clear(&gen->buffer);
        if (!result_buffer_append(&gen->buffer, "    }") ||
            (!last && !result_buffer_append(&gen->buffer, ","))) {
            gen->failed = true;
            ok = false;
        } else if (!gen_emit(gen, false, index, false)) {
            ok = false;
        }
    }
    free(keys);
    return ok;
}

static bool gen_cookie_array(struct structured_result *gen, const json_t *cookies, bool comma)
{
    size_t count = json_array_size(cookies);
    if (!count)
        return gen_value_lines(gen, 2, "cookies", cookies, comma, SIZE_MAX);
    if (!gen_emit_plain(gen, "  \"cookies\": [", false, SIZE_MAX, false))
        return false;
    for (size_t i = 0; i < count; ++i) {
        json_t *cookie = json_array_get(cookies, i);
        if (!gen_cookie_entry(gen, cookie, i, count, i == gen->view->result_selected))
            return false;
    }
    result_buffer_clear(&gen->buffer);
    if (!result_buffer_append(&gen->buffer, "  ]") ||
        (comma && !result_buffer_append(&gen->buffer, ","))) {
        gen->failed = true;
        return false;
    }
    return gen_emit(gen, false, SIZE_MAX, false);
}

static bool has_cookie_result(const bs_tui_view *view)
{
    if (!view || !view->result_data || !json_is_object((json_t *)view->result_data))
        return false;
    json_t *cookies = json_object_get(view->result_data, "cookies");
    return json_is_array(cookies);
}

static bool structured_result_lines(const bs_tui_view *view, result_line_emit emit, void *context)
{
    json_t *data = view ? (json_t *)view->result_data : NULL;
    json_t *cookies = data && json_is_object(data) ? json_object_get(data, "cookies") : NULL;
    if (!json_is_array(cookies))
        return false;
    structured_result gen = {.view = view, .emit = emit, .context = context};
    const char **keys = NULL;
    size_t key_count = 0;
    bool ok = sorted_result_keys(data, &keys, &key_count);
    if (!ok)
        return false;
    if (!gen_emit_plain(&gen, "{", false, SIZE_MAX, false))
        ok = false;
    for (size_t i = 0; ok && i < key_count; ++i) {
        const char *key = keys[i];
        json_t *value = json_object_get(data, key);
        bool comma = i + 1 < key_count;
        if (!strcmp(key, "cookies") && json_is_array(value))
            ok = gen_cookie_array(&gen, value, comma);
        else
            ok = gen_value_lines(&gen, 2, key, value, comma, SIZE_MAX);
    }
    if (ok && !gen_emit_plain(&gen, "}", false, SIZE_MAX, false))
        ok = false;
    free(keys);
    free(gen.buffer.data);
    return ok;
}

typedef struct {
    size_t lines, width;
} result_measure;

static bool measure_result_line(const char *line, size_t length, bool selected, size_t cookie,
                                bool header, void *context)
{
    (void)line;
    (void)selected;
    (void)cookie;
    (void)header;
    result_measure *measure = context;
    ++measure->lines;
    if (length > measure->width)
        measure->width = length;
    return true;
}

size_t bs_tui_result_line_count(const bs_tui_view *view)
{
    if (!view)
        return 0;
    if (has_cookie_result(view)) {
        result_measure measure = {0};
        structured_result_lines(view, measure_result_line, &measure);
        return measure.lines;
    }
    if (!view->result)
        return 0;
    size_t lines = 1;
    for (const char *p = view->result; *p; ++p)
        if (*p == '\n')
            ++lines;
    return lines;
}

size_t bs_tui_result_width(const bs_tui_view *view)
{
    if (!view)
        return 0;
    if (has_cookie_result(view)) {
        result_measure measure = {0};
        structured_result_lines(view, measure_result_line, &measure);
        return measure.width;
    }
    if (!view->result)
        return 0;
    size_t maximum = 0, length = 0;
    for (const char *p = view->result; *p; ++p) {
        if (*p == '\n') {
            if (length > maximum)
                maximum = length;
            length = 0;
        } else
            ++length;
    }
    if (length > maximum)
        maximum = length;
    return maximum;
}

typedef struct {
    size_t target, line, found;
    bool have;
} cookie_line_search;

static bool find_cookie_line(const char *line, size_t length, bool selected, size_t cookie,
                             bool header, void *context)
{
    (void)line;
    (void)length;
    (void)selected;
    cookie_line_search *search = context;
    if (header && cookie == search->target) {
        search->found = search->line;
        search->have = true;
        return false;
    }
    ++search->line;
    return true;
}

size_t bs_tui_result_cookie_line(const bs_tui_view *view, size_t index)
{
    if (!view || !has_cookie_result(view))
        return 0;
    cookie_line_search search = {.target = index};
    structured_result_lines(view, find_cookie_line, &search);
    return search.have ? search.found : 0;
}

typedef struct {
    FILE *out;
    const bs_tui_view *view;
    unsigned columns, capacity;
    size_t scroll, rendered, current;
} structured_render;

static bool render_cookie_line(const char *line_text, size_t length, bool selected, size_t cookie,
                               bool header, void *context)
{
    (void)cookie;
    (void)header;
    structured_render *render = context;
    if (render->current++ < render->scroll)
        return true;
    if (render->rendered >= render->capacity)
        return false;
    tui_line line = line_new(render->columns, render->view->color, selected);
    size_t offset = render->view->result_column < length ? render->view->result_column : length;
    if (render->view->result_column) {
        set_style(&line, S_DIM);
        text(&line, "< ");
    }
    if (length > offset)
        json_text(&line, line_text, length, offset);
    if (length - offset > 4096)
        line.clipped = true;
    draw(render->out, (unsigned)(7 + render->rendered), &line);
    ++render->rendered;
    return true;
}

static const char *status_style(const bs_tui_view *view)
{
    if (view->busy || view->status_kind == BS_TUI_STATUS_BUSY)
        return S_BUSY;
    if (view->status_kind == BS_TUI_STATUS_ERR)
        return S_ERR;
    if (view->status_kind == BS_TUI_STATUS_WARN)
        return S_WARN;
    if (!view->status)
        return S_READY;
    return S_READY;
}

static void hint_line(FILE *out, unsigned row, unsigned columns, const char *s, bool color)
{
    tui_line line = line_new(columns, color, false);
    const char *p = s;
    bool first = true;
    while (*p) {
        const char *end = strstr(p, " | ");
        size_t length = end ? (size_t)(end - p) : strlen(p);
        if (!first) {
            set_style(&line, S_PUNCT);
            text(&line, " | ");
        }
        first = false;
        size_t key = 0;
        while (key < length && p[key] != ' ')
            ++key;
        set_style(&line, S_LABEL);
        text_n(&line, p, key);
        if (key < length) {
            set_style(&line, S_TEXT);
            text_n(&line, p + key, length - key);
        }
        if (!end)
            break;
        p = end + 3;
    }
    draw(out, row, &line);
}

static void shell_quote_text(FILE *stream, const char *s)
{
    fputc('\'', stream);
    for (const char *p = s; *p; ++p) {
        if (*p == '\'')
            fputs("'\\''", stream);
        else
            fputc(*p, stream);
    }
    fputc('\'', stream);
}

/* Build the same `curl -b 'NAME=VALUE' 'URL'` command as bs_export_cookies()
 * for curl, limited to the selected record and the scope URL. A redacted
 * value (`[redacted]`) therefore appears verbatim in the copied command. */
static char *cookie_curl_text(const json_t *cookie, const char *url, char **error)
{
    const char *name = json_string_value(json_object_get(cookie, "name"));
    const char *value = json_string_value(json_object_get(cookie, "value"));
    if (!name || !*name || !value) {
        if (error)
            *error = strdup("Cookie record is incomplete.");
        return NULL;
    }
    for (const char *p = name; *p; ++p)
        if (*p == '\n' || *p == '\r' || *p == '\t') {
            if (error)
                *error = strdup("Cookie contains control characters that cannot be exported.");
            return NULL;
        }
    for (const char *p = value; *p; ++p)
        if (*p == '\n' || *p == '\r' || *p == '\t') {
            if (error)
                *error = strdup("Cookie contains control characters that cannot be exported.");
            return NULL;
        }
    size_t name_length = strlen(name), value_length = strlen(value), url_length = strlen(url);
    /* Quoting can turn every quote into four bytes; bound before streaming. */
    if (name_length > TUI_CLIPBOARD_TEXT_LIMIT / 2 ||
        value_length > TUI_CLIPBOARD_TEXT_LIMIT / 2 ||
        url_length > TUI_CLIPBOARD_TEXT_LIMIT / 2 ||
        name_length + value_length + url_length + 32 > TUI_CLIPBOARD_TEXT_LIMIT) {
        if (error)
            *error = strdup("Curl command exceeds the clipboard limit.");
        return NULL;
    }
    char *command = NULL;
    size_t size = 0;
    FILE *stream = open_memstream(&command, &size);
    if (!stream) {
        if (error)
            *error = strdup("Cannot allocate curl copy buffer.");
        return NULL;
    }
    fputs("curl -b '", stream);
    for (const char *p = name; *p; ++p) {
        if (*p == '\'')
            fputs("'\\''", stream);
        else
            fputc(*p, stream);
    }
    fputc('=', stream);
    for (const char *p = value; *p; ++p) {
        if (*p == '\'')
            fputs("'\\''", stream);
        else
            fputc(*p, stream);
    }
    fputs("' ", stream);
    shell_quote_text(stream, url);
    fputc('\n', stream);
    int closed = fclose(stream);
    if (closed || !command || size > TUI_CLIPBOARD_TEXT_LIMIT) {
        if (command) {
            OPENSSL_cleanse(command, size + 1);
            free(command);
        }
        if (error)
            *error = strdup(closed ? "Cannot allocate curl copy buffer."
                                   : "Curl command exceeds the clipboard limit.");
        return NULL;
    }
    return command;
}

/* Copy one cookie into the envelope expected for a single-record curl export.
 * Nothing is inherited from other cookies or from unrelated metadata. */
char *bs_tui_cookie_curl(const json_t *result, size_t index, char **error)
{
    if (error)
        *error = NULL;
    if (!result || !json_is_object((json_t *)result))
        return NULL;
    json_t *cookies = json_object_get(result, "cookies");
    if (!json_is_array(cookies)) {
        if (error)
            *error = strdup("Curl copy is available only on a cookie result.");
        return NULL;
    }
    if (!json_array_size(cookies)) {
        if (error)
            *error = strdup("No cookie records to copy.");
        return NULL;
    }
    if (index >= json_array_size(cookies) || !json_is_object(json_array_get(cookies, index)) ||
        json_object_size(json_array_get(cookies, index)) > 4096) {
        if (error)
            *error = strdup("No selected cookie record to copy.");
        return NULL;
    }
    json_t *url = json_object_get(result, "url");
    const char *url_text = json_is_string(url) ? json_string_value(url) : NULL;
    if (!url_text || !*url_text || strlen(url_text) > TUI_CLIPBOARD_TEXT_LIMIT) {
        if (error)
            *error = strdup("Cookie result has no usable scope URL.");
        return NULL;
    }
    char *command = cookie_curl_text(json_array_get(cookies, index), url_text, error);
    if (!command && error && *error == NULL)
        *error = strdup("Cannot build curl copy.");
    return command;
}

char *bs_tui_osc52(const char *text, size_t length, size_t *output_length)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!text)
        length = 0;
    if (length > TUI_CLIPBOARD_TEXT_LIMIT)
        return NULL;
    size_t encoded = ((length + 2) / 3) * 4;
    size_t total = encoded + strlen("\033]52;c;") + 1;
    if (total > TUI_CLIPBOARD_SEQUENCE_LIMIT)
        return NULL;
    char *sequence = malloc(total + 1);
    if (!sequence)
        return NULL;
    memcpy(sequence, "\033]52;c;", 7);
    char *out = sequence + 7;
    for (size_t i = 0; i < length; i += 3) {
        uint32_t value = (uint32_t)(unsigned char)text[i] << 16;
        bool second = i + 1 < length;
        bool third = i + 2 < length;
        if (second)
            value |= (uint32_t)(unsigned char)text[i + 1] << 8;
        if (third)
            value |= (uint32_t)(unsigned char)text[i + 2];
        out[0] = alphabet[(value >> 18) & 0x3f];
        out[1] = alphabet[(value >> 12) & 0x3f];
        out[2] = second ? alphabet[(value >> 6) & 0x3f] : '=';
        out[3] = third ? alphabet[value & 0x3f] : '=';
        out += 4;
    }
    *out++ = '\a';
    *out = '\0';
    if (output_length)
        *output_length = encoded + 8;
    return sequence;
}

void bs_tui_render_clipboard(FILE *out, const char *sequence, size_t length)
{
    if (!out || !sequence)
        return;
    fwrite(sequence, 1, length, out);
    /* The clipboard sequence sits between frames; restore visible-row state. */
    fputs("\033[?25l\033[?7l", out);
    fflush(out);
}

void bs_tui_render(FILE *out, const bs_tui_view *view)
{
    if (!out || !view)
        return;
    unsigned columns = view->columns > 300 ? 300 : view->columns;
    unsigned rows = view->lines > 120 ? 120 : view->lines;
    fputs("\033[H\033[2J", out);
    if (!columns || !rows)
        return;
    if (columns <= 2) {
        fputc('q', out);
        return;
    }
    if (columns < 60 || rows < 16) {
        label(out, 1, columns,
              view->screen == BS_TUI_URL ? "Ctrl-C quit | Resize to at least 60x16"
                                          : "q quit | Resize to at least 60x16",
              view->color, S_WARN);
        if (rows > 1)
            label(out, 2, columns, BS_APP_NAME " TUI: terminal too small", view->color, S_ERR);
        return;
    }
    tui_line line = line_new(columns, view->color, false);
    /* The approved eye/stencil source is assets/brand/title.txt, not an SVG dump. */
    set_style(&line, S_BRAND);
    if (view->nerd_font) {
        text(&line, "[ ");
        /* Explicit opt-in glyph is one cell by Nerd Font convention. */
        bytes(&line, "\xef\x81\xae", 3, 1);
        text(&line, " ]  ");
    } else
        text(&line, "[ /<>\\ ]  ");
    set_style(&line, S_TITLE);
    text(&line, BS_APP_NAME);
    set_style(&line, S_OK);
    text(&line, "  >_");
    draw(out, 1, &line);
    line = line_new(columns, view->color, false);
    set_style(&line, S_ACCENT);
    text(&line, "SCOPE FIRST / INSPECT / EXTRACT");
    const char *step = view->screen == BS_TUI_BROWSERS   ? "  1/5 Browser"
                        : view->screen == BS_TUI_PROFILES ? "  2/5 Profile"
                        : view->screen == BS_TUI_TABS     ? "  3/5 Tabs"
                        : view->screen == BS_TUI_ACTIONS  ? "  4/5 Item"
                        : view->screen == BS_TUI_URL      ? "  3/5 URL"
                                                           : "  5/5 Result";
    set_style(&line, S_LABEL);
    text(&line, step);
    draw(out, 2, &line);
    line = line_new(columns, view->color, false);
    set_style(&line, S_LABEL);
    text(&line, "Browser: ");
    set_style(&line, S_TITLE);
    text(&line, view->browser ? view->browser : "unknown");
    set_style(&line, view->busy ? S_BUSY : S_OK);
    text(&line, view->busy ? "  [working...]" : "  [idle]");
    draw(out, 3, &line);
    line = line_new(columns, view->color, false);
    set_style(&line, S_LABEL);
    text(&line, "Scope: ");
    set_style(&line, view->scope && *view->scope ? S_URL : S_DIM);
    text(&line, view->scope ? view->scope : "not selected");
    draw(out, 4, &line);
    const char *heading = view->screen == BS_TUI_BROWSERS   ? "Choose a browser"
                          : view->screen == BS_TUI_PROFILES ? "Profiles / managed instances"
                          : view->screen == BS_TUI_TABS     ? "Tabs: ref / context / title / URL"
                          : view->screen == BS_TUI_ACTIONS  ? "Choose extraction item"
                          : view->screen == BS_TUI_URL      ? "Enter URL scope"
                          : view->redacted                  ? "Result [REDACTED]"
                                                            : "Result [VALUES VISIBLE]";
    const char *heading_style =
        view->help                    ? S_HEAD
        : view->screen == BS_TUI_URL ? S_LABEL
        : view->screen == BS_TUI_RESULT
            ? (view->redacted ? S_WARN : S_ERR)
            : S_BRAND;
    label(out, 5, columns, view->help ? "Help / key bindings" : heading, view->color,
          heading_style);
    label(out, 6, columns, "----------------------------------------------------------",
          view->color, S_ACCENT);
    unsigned capacity = rows - 10;
    if (view->help) {
        static const char *const help[] = {
            "h / Left            Back (discard extracted values)",
            "j / Down | k / Up   Move down / up / scroll result",
            "[/] horizontal | 0 reset (result only)",
            "l / Right / Enter   Select / expand cookie / details",
            "b browser (clear scope/values) | e extraction items",
            "r refresh | ? close help | q quit",
            "s session | c cookies | v values (result only)",
            "y copy curl (selected cookie, OSC 52 clipboard; terminal support varies)",
            "Clipboard keeps current redaction: [redacted] stays [redacted].",
            "Values are redacted until explicitly requested.",
            "Extraction is not server authentication; no HTTP sent.",
            "Colors: ref magenta | title white | URL green | value yellow | warning yellow",
            "Selected row is highlighted; dim text is secondary metadata."};
        size_t help_count = sizeof help / sizeof help[0];
        size_t help_maximum = help_count > capacity ? help_count - capacity : 0;
        size_t help_scroll = view->help_scroll < help_maximum ? view->help_scroll : help_maximum;
        for (unsigned i = 0; i < capacity && help_scroll + i < help_count; ++i) {
            unsigned line_index = (unsigned)(help_scroll + i);
            if (line_index >= 7) {
                label(out, 7 + i, columns, help[line_index], view->color,
                      line_index < 11 ? S_WARN : S_DIM);
                continue;
            }
            tui_line help_line = line_new(columns, view->color, false);
            const char *segment = help[line_index];
            bool first = true;
            while (*segment) {
                const char *bar = strstr(segment, " | ");
                size_t length = bar ? (size_t)(bar - segment) : strlen(segment);
                if (!first) {
                    set_style(&help_line, S_PUNCT);
                    text(&help_line, " | ");
                }
                first = false;
                size_t key = 0, gap = 0;
                const char *double_space = NULL;
                for (size_t j = 1; j + 1 < length; ++j)
                    if (segment[j] == ' ' && segment[j + 1] == ' ') {
                        double_space = segment + j;
                        break;
                    }
                if (double_space) {
                    key = (size_t)(double_space - segment);
                    while (key + gap < length && segment[key + gap] == ' ')
                        ++gap;
                } else {
                    const char *slash = NULL;
                    for (size_t j = 0; j + 2 < length; ++j)
                        if (segment[j] == ' ' && segment[j + 1] == '/' && segment[j + 2] == ' ') {
                            slash = segment + j;
                            break;
                        }
                    if (slash) {
                        key = length;
                    } else {
                        while (key < length && segment[key] != ' ')
                            ++key;
                    }
                }
                set_style(&help_line, S_LABEL);
                text_n(&help_line, segment, key);
                if (gap) {
                    set_style(&help_line, S_DIM);
                    text_n(&help_line, segment + key, gap);
                }
                if (key + gap < length) {
                    set_style(&help_line, S_TEXT);
                    text_n(&help_line, segment + key + gap, length - key - gap);
                }
                if (!bar)
                    break;
                segment = bar + 3;
            }
            draw(out, 7 + i, &help_line);
        }
    } else if (view->screen == BS_TUI_URL) {
        line = line_new(columns, view->color, false);
        set_style(&line, S_LABEL);
        text(&line, "URL> ");
        set_style(&line, S_URL);
        text(&line, view->url_input ? view->url_input : "");
        draw(out, 7, &line);
        label(out, 8, columns, "HTTP/HTTPS only; saved Chrome tabs are not read.", view->color,
              S_DIM);
        label(out, 9, columns, "q/h/b and other printable keys enter text, not commands.",
              view->color, S_DIM);
    } else if (view->screen == BS_TUI_RESULT) {
        if (has_cookie_result(view)) {
            structured_render render = {.out = out,
                                        .view = view,
                                        .columns = columns,
                                        .capacity = capacity,
                                        .scroll = view->result_scroll};
            structured_result_lines(view, render_cookie_line, &render);
        } else {
            const char *cursor = view->result
                                     ? view->result
                                     : view->busy
                                           ? "Loading result..."
                                           : "No result. Use e to choose an extraction item.";
            for (size_t skip = 0; skip < view->result_scroll && *cursor; ++skip) {
                const char *next = strchr(cursor, '\n');
                cursor = next ? next + 1 : cursor + strlen(cursor);
            }
            for (unsigned i = 0; i < capacity && *cursor; ++i) {
                const char *end = strchr(cursor, '\n');
                size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
                size_t offset = view->result_column < length ? view->result_column : length;
                line = line_new(columns, view->color, false);
                if (view->result_column) {
                    set_style(&line, S_DIM);
                    text(&line, "< ");
                }
                size_t shown = length > offset && length - offset < 4096 ? length - offset : 4096;
                if (view->result) {
                    if (shown) {
                        json_text(&line, cursor, length, offset);
                    }
                } else {
                    set_style(&line, view->busy ? S_BUSY : S_WARN);
                    text_n(&line, cursor + offset, shown);
                }
                /* A line delimiter is layout, never user-controlled terminal output. */
                if (length - offset > 4096)
                    line.clipped = true;
                draw(out, 7 + i, &line);
                if (!end)
                    break;
                cursor = end + 1;
            }
        }
    } else {
        size_t count = json_array_size(view->records);
        if (!count)
            label(out, 7, columns,
                  view->busy ? "Loading metadata..." : "No records. r refresh | h back",
                  view->color, view->busy ? S_BUSY : S_DIM);
        for (unsigned i = 0; i < capacity && view->first < count && i < count - view->first; ++i) {
            size_t index = view->first + i;
            line = line_new(columns, view->color, index == view->selected);
            record_line(&line, view, json_array_get(view->records, index), index);
            draw(out, 7 + i, &line);
        }
    }
    line = line_new(columns, view->color, false);
    if (view->busy) {
        set_style(&line, S_BUSY);
        text(&line, "Working | ");
    } else {
        set_style(&line, S_LABEL);
        text(&line, "Status: ");
    }
    const char *status = view->status ? view->status : "Ready";
    set_style(&line, status_style(view));
    text(&line, status);
    draw(out, rows - 3, &line);
    hint_line(out, rows - 2, columns,
              view->screen == BS_TUI_URL ? "Enter validate | Esc cancel | Ctrl-C/D quit"
                                          : "h back | j/k move | l/Enter select | ? help | q quit",
              view->color);
    const char *footer = view->screen == BS_TUI_URL
                             ? "Backspace delete | Ctrl-U clear | 4096 bytes maximum"
                         : view->screen == BS_TUI_RESULT
                             ? "[/] horizontal | 0 reset | b browser | e items | u URL | v values | y curl"
                             : "u URL | b browser | e items | s session | c cookies | r refresh";
    hint_line(out, rows - 1, columns, footer, view->color);
    label(out, rows, columns, "Candidates only; extraction is not authentication.", view->color,
          S_WARN);
}
