#define _POSIX_C_SOURCE 200809L
#include "bsess.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Validate whole UTF-8 sequences before distinguishing C1 from continuation bytes. */
static void escape_bytes(FILE *f, const char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) {
            if (c == '\n')
                fputs("\\n", f);
            else if (c == '\r')
                fputs("\\r", f);
            else if (c == '\t')
                fputs("\\t", f);
            else
                fprintf(f, "\\x%02x", (unsigned)c);
            ++i;
            continue;
        }
        if (c < 0x80) {
            fputc(c, f);
            ++i;
            continue;
        }
        size_t width = c >= 0xc2 && c <= 0xdf   ? 2
                       : c >= 0xe0 && c <= 0xef ? 3
                       : c >= 0xf0 && c <= 0xf4 ? 4
                                                : 0;
        uint32_t code = width ? (uint32_t)(c & (0x7fu >> width)) : 0;
        bool valid = width && width <= n - i;
        for (size_t j = 1; valid && j < width; ++j) {
            unsigned char next = (unsigned char)s[i + j];
            valid = (next & 0xc0) == 0x80;
            code = (code << 6) | (uint32_t)(next & 0x3f);
        }
        valid = valid && !(width == 3 && code < 0x800) && !(width == 4 && code < 0x10000) &&
                code <= 0x10ffff && !(code >= 0xd800 && code <= 0xdfff);
        if (!valid) {
            fprintf(f, "\\x%02x", (unsigned)c);
            ++i;
        } else if ((code >= 0x80 && code <= 0x9f) || code == 0x2028 || code == 0x2029 ||
                   (code >= 0x202a && code <= 0x202e) || (code >= 0x2066 && code <= 0x2069)) {
            fprintf(f, "\\u%04x", (unsigned)code);
            i += width;
        } else {
            fwrite(s + i, 1, width, f);
            i += width;
        }
    }
}

void bs_ux_escape(FILE *f, const char *s)
{
    if (s)
        escape_bytes(f, s, strlen(s));
}

bool bs_ux_color(const bs_options *o, int fd)
{
    if (!o || o->output || (o->format && strcmp(o->format, "text")) ||
        (o->command && !strcmp(o->command, "urls")))
        return false;
    if (o->color && !strcmp(o->color, "always"))
        return true;
    if (o->color && !strcmp(o->color, "never"))
        return false;
    const char *no_color = getenv("NO_COLOR"), *term = getenv("TERM");
    return isatty(fd) && !(no_color && *no_color) && !(term && !strcmp(term, "dumb"));
}

/* Semantic palette: each information class has one distinct, stable color. */
#define C_HEAD "\033[1;34m"    /* headings / section titles */
#define C_KEY "\033[1;36m"     /* field labels */
#define C_REF "\033[1;35m"     /* refs / ids / selectors */
#define C_URL "\033[32m"       /* URLs, origins, domains */
#define C_TITLE "\033[1;37m"   /* titles / names */
#define C_VALUE "\033[1;33m"   /* secret values, credentials, tokens */
#define C_SECRET "\033[1;31m"  /* secrets needing attention / secret values */
#define C_FLAG "\033[1;32m"    /* secure / httpOnly / valid flags */
#define C_WARN "\033[1;33m"    /* warnings, stale, caveats */
#define C_DIM "\033[2m"        /* metadata, timestamps, auxiliary */
#define C_RESET "\033[0m"

static void paint(FILE *f, bool color, const char *style)
{
    if (color)
        fputs(style, f);
}

static void heading(FILE *f, const char *text, bool color)
{
    paint(f, color, C_HEAD);
    fputs(text, f);
    paint(f, color, C_RESET);
}

static void label(FILE *f, const char *text, bool color)
{
    paint(f, color, C_KEY);
    fputs(text, f);
    paint(f, color, C_RESET);
}

static void styled_value(FILE *f, json_t *v, bool color, const char *style)
{
    if (!v || json_is_null(v))
        fputs("unknown", f);
    else if (json_is_string(v)) {
        paint(f, color, style);
        if (!json_string_length(v))
            fputs("\"\" (empty)", f);
        else
            escape_bytes(f, json_string_value(v), json_string_length(v));
        paint(f, color, C_RESET);
    } else if (json_is_true(v))
        fputs("yes", f);
    else if (json_is_false(v))
        fputs("no", f);
    else {
        char *s = json_dumps(v, JSON_COMPACT | JSON_ENCODE_ANY);
        paint(f, color, style);
        bs_ux_escape(f, s ? s : "unknown");
        paint(f, color, C_RESET);
        free(s);
    }
}

static void field_style(FILE *f, const char *name, json_t *record, const char *key, bool color,
                        const char *style)
{
    label(f, name, color);
    fputs(": ", f);
    styled_value(f, json_object_get(record, key), color, style);
    fputc('\n', f);
}

static void optional_style(FILE *f, const char *name, json_t *record, const char *key, bool color,
                           const char *style)
{
    if (json_object_get(record, key))
        field_style(f, name, record, key, color, style);
}

static void messages(FILE *f, const char *name, json_t *items, bool color)
{
    if (json_is_array(items)) {
        size_t i;
        json_t *item;
        json_array_foreach(items, i, item)
        {
            label(f, name, color);
            fputs(": ", f);
            styled_value(f, item, color, C_WARN);
            fputc('\n', f);
        }
    } else if (items) {
        label(f, name, color);
        fputs(": ", f);
        styled_value(f, items, color, C_WARN);
        fputc('\n', f);
    }
}

static void scope(FILE *f, json_t *record, bool color, bool details)
{
    field_style(f, "Context", record, "context", color, C_REF);
    if (details) {
        optional_style(f, "Origin attributes", record, "origin_attributes", color, C_DIM);
        optional_style(f, "Partition", record, "partition", color, C_DIM);
        optional_style(f, "Partition key opaque", record, "partition_key_opaque", color, C_DIM);
    } else {
        const char *oa = bs_str(record, "origin_attributes");
        json_t *part = json_object_get(record, "partition");
        if (*oa || (part && !json_is_null(part))) {
            label(f, "Scope", color);
            fputs(": ", f);
            bool first = true;
            if (*oa) {
                styled_value(f, json_object_get(record, "origin_attributes"), color, C_DIM);
                first = false;
            }
            if (part && !json_is_null(part)) {
                if (!first)
                    fputs(" ", f);
                styled_value(f, part, color, C_DIM);
            }
            fputc('\n', f);
        }
    }
}

static void expiry(FILE *f, json_t *cookie, bool color)
{
    json_t *v = json_object_get(cookie, "expires");
    label(f, "Expiry", color);
    fputs(": ", f);
    if (json_is_number(v)) {
        double seconds = json_number_value(v);
        if (seconds >= 0 && seconds <= 253402300799.0) {
            time_t t = (time_t)seconds;
            struct tm utc;
            char text[64];
            if (gmtime_r(&t, &utc) && strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc)) {
                paint(f, color, C_DIM);
                fputs(text, f);
                paint(f, color, C_RESET);
                if ((double)t != seconds) {
                    fputs(" (fractional epoch seconds: ", f);
                    styled_value(f, v, color, C_DIM);
                    fputc(')', f);
                }
                fputc('\n', f);
                return;
            }
        }
        fputs("unknown (reported epoch: ", f);
        styled_value(f, v, color, C_DIM);
        fputs(")\n", f);
    } else {
        styled_value(f, v, color, C_DIM);
        fputc('\n', f);
    }
}

static void cookie(FILE *f, json_t *c, bool color, bool details)
{
    heading(f, "  Cookie", color);
    fputc('\n', f);
    label(f, "  Name", color);
    fputs(": ", f);
    styled_value(f, json_object_get(c, "name"), color, C_TITLE);
    fputs("  ", f);
    label(f, "Domain", color);
    fputs(": ", f);
    styled_value(f, json_object_get(c, "domain"), color, C_URL);
    fputs("  ", f);
    label(f, "Path", color);
    fputs(": ", f);
    styled_value(f, json_object_get(c, "path"), color, C_DIM);
    fputc('\n', f);
    label(f, "  Value", color);
    fputs(": ", f);
    json_t *value = json_object_get(c, "value");
    styled_value(f, value, color, C_VALUE);
    optional_style(f, "  Value status", c, "value_status", color, C_WARN);
    optional_style(f, "  Value encoding", c, "value_encoding", color, C_DIM);
    fputc('\n', f);
    expiry(f, c, color);
    label(f, "  Flags", color);
    fputs(": ", f);
    bool first = true;
    struct {
        const char *key, *text;
    } flags[] = {{"secure", "Secure"}, {"http_only", "HttpOnly"},
                 {"session_only", "Session-only"}, {"host_only", "Host-only"}};
    for (size_t i = 0; i < sizeof flags / sizeof flags[0]; ++i) {
        if (!json_is_true(json_object_get(c, flags[i].key)))
            continue;
        if (!first)
            fputs(" ", f);
        paint(f, color, C_FLAG);
        fputs(flags[i].text, f);
        paint(f, color, C_RESET);
        first = false;
    }
    json_t *same = json_object_get(c, "same_site");
    if (same && !json_is_null(same)) {
        if (!first)
            fputs(" ", f);
        fputs("SameSite=", f);
        styled_value(f, same, color, C_FLAG);
        first = false;
    }
    if (first)
        fputs("none", f);
    fputc('\n', f);
    label(f, "  Context", color);
    fputs(": ", f);
    styled_value(f, json_object_get(c, "context"), color, C_REF);
    if (details) {
        optional_style(f, "  Origin attributes", c, "origin_attributes", color, C_DIM);
        optional_style(f, "  Partition", c, "partition", color, C_DIM);
        optional_style(f, "  Partition key opaque", c, "partition_key_opaque", color, C_DIM);
    } else {
        const char *oa = bs_str(c, "origin_attributes");
        json_t *part = json_object_get(c, "partition");
        if (*oa || (part && !json_is_null(part))) {
            fputs("  ", f);
            label(f, "Scope", color);
            fputs(": ", f);
            bool has = false;
            if (*oa) {
                styled_value(f, json_object_get(c, "origin_attributes"), color, C_DIM);
                has = true;
            }
            if (part && !json_is_null(part)) {
                if (has)
                    fputs(" ", f);
                styled_value(f, part, color, C_DIM);
            }
        }
    }
    fputs("  ", f);
    label(f, "Applicability", color);
    fputs(": ", f);
    styled_value(f, json_object_get(c, "applicability"), color, C_WARN);
    fputc('\n', f);
    optional_style(f, "  Role", c, "role", color, C_REF);
    optional_style(f, "  Chunk base", c, "chunk_base", color, C_DIM);
    optional_style(f, "  Chunk index", c, "chunk_index", color, C_DIM);
    if (details) {
        optional_style(f, "  Record kind", c, "record_kind", color, C_DIM);
        optional_style(f, "  Validation", c, "validation", color, C_WARN);
        optional_style(f, "  Host-only basis", c, "host_only_basis", color, C_DIM);
        optional_style(f, "  Evidence", c, "evidence", color, C_DIM);
        optional_style(f, "  Creation UTC", c, "creation_utc", color, C_DIM);
        optional_style(f, "  Last accessed", c, "last_accessed", color, C_DIM);
        optional_style(f, "  Encryption", c, "encryption", color, C_DIM);
        optional_style(f, "  Integrity", c, "integrity", color, C_DIM);
        optional_style(f, "  Protocol value", c, "protocol_value", color, C_DIM);
        size_t i;
        json_t *hint;
        json_array_foreach(json_object_get(c, "rule_hints"), i, hint)
        {
            label(f, "  Rule hint", color);
            fputc('\n', f);
            field_style(f, "    Framework", hint, "id", color, C_REF);
            field_style(f, "    Evidence source", hint, "source", color, C_DIM);
            field_style(f, "    CSRF header hint (not verified)", hint, "csrf_header_hint", color,
                        C_DIM);
        }
    } else {
        optional_style(f, "  Validation", c, "validation", color, C_WARN);
        optional_style(f, "  Record kind", c, "record_kind", color, C_DIM);
    }
    json_t *verification = json_object_get(c, "verification");
    if (details && json_is_object(verification)) {
        field_style(f, "  Verification", verification, "status", color, C_WARN);
        field_style(f, "  Verification method", verification, "method", color, C_DIM);
    }
    messages(f, "  Warning", json_object_get(c, "warnings"), color);
    fputc('\n', f);
}

static void source(FILE *f, json_t *s, bool color, bool details)
{
    if (!json_is_object(s)) {
        label(f, "Source", color);
        fputs(": ", f);
        styled_value(f, s, color, C_DIM);
        fputc('\n', f);
        return;
    }
    field_style(f, "Source", s, "source", color, C_DIM);
    optional_style(f, "Source backend", s, "backend", color, C_DIM);
    if (!details) {
        if (json_is_true(json_object_get(s, "stale")) ||
            json_is_true(json_object_get(s, "persisted_only"))) {
            paint(f, color, C_WARN);
            fputs("  (saved snapshot; may be stale)", f);
            paint(f, color, C_RESET);
            fputc('\n', f);
        }
        return;
    }
    optional_style(f, "Protocol", s, "protocol", color, C_DIM);
    optional_style(f, "Live source", s, "live", color, C_DIM);
    optional_style(f, "Snapshot generation", s, "generation", color, C_DIM);
    optional_style(f, "Persisted records only", s, "persisted_only", color, C_DIM);
    optional_style(f, "Potentially stale", s, "stale", color, C_WARN);
    if (details) {
        optional_style(f, "Source browser", s, "browser", color, C_DIM);
        optional_style(f, "Source version", s, "version", color, C_DIM);
        optional_style(f, "Schema version", s, "schema_version", color, C_DIM);
        optional_style(f, "SQLite version", s, "sqlite_version", color, C_DIM);
        optional_style(f, "Browser version", s, "browser_version", color, C_DIM);
        optional_style(f, "Browser version basis", s, "browser_version_basis", color, C_DIM);
        optional_style(f, "Access path", s, "access_path", color, C_DIM);
        optional_style(f, "Copied bytes", s, "copied_bytes", color, C_DIM);
        optional_style(f, "Database bytes", s, "database_bytes", color, C_DIM);
        optional_style(f, "Snapshot atomicity proven", s, "atomic_snapshot_proven", color, C_DIM);
        optional_style(f, "Key store", s, "key_store", color, C_DIM);
        optional_style(f, "Crypto source revision", s, "crypto_source_revision", color, C_DIM);
        optional_style(f, "Instance", s, "instance", color, C_DIM);
        optional_style(f, "WebSocket transport", s, "websocket_transport", color, C_DIM);
        optional_style(f, "Runtime version", s, "runtime_version", color, C_DIM);
        optional_style(f, "Source validation", s, "validation", color, C_DIM);
        optional_style(f, "Source context", s, "context", color, C_DIM);
        optional_style(f, "Source tab", s, "tab", color, C_DIM);
        optional_style(f, "Source URL", s, "url", color, C_URL);
        optional_style(f, "Relaunch", s, "relaunch", color, C_DIM);
        optional_style(f, "Profile copy", s, "profile_copy", color, C_DIM);
        optional_style(f, "Storage error", s, "storage_error", color, C_WARN);
    }
    messages(f, "Source limitation", json_object_get(s, "limitations"), color);
}

static void tabs(FILE *f, json_t *data, const bs_options *o, bool color, bool details)
{
    heading(f, "Tabs", color);
    fprintf(f, " (%zu)\n", json_array_size(data));
    size_t i;
    json_t *tab;
    json_array_foreach(data, i, tab)
    {
        fputc('\n', f);
        label(f, "Ref", color);
        fputs(": ", f);
        styled_value(f, json_object_get(tab, "ref") ? json_object_get(tab, "ref") : json_null(),
                     color, C_REF);
        fputs("  ", f);
        label(f, "Context", color);
        fputs(": ", f);
        styled_value(f, json_object_get(tab, "context"), color, C_REF);
        fputs("  ", f);
        label(f, "Title", color);
        fputs(": ", f);
        styled_value(f, json_object_get(tab, "title"), color, C_TITLE);
        fputc('\n', f);
        label(f, "URL", color);
        fputs(": ", f);
        styled_value(f, json_object_get(tab, "url"), color, C_URL);
        if (json_is_true(json_object_get(tab, "stale")) || json_is_true(json_object_get(tab, "persisted_only")))
            fputs("  (saved snapshot; may be stale)", f);
        else if (o && (o->instance || (o->backend && !strcmp(o->backend, "live"))))
            fputs("  (live metadata)", f);
        fputc('\n', f);
        if (details) {
            field_style(f, "  ID", tab, "id", color, C_REF);
            field_style(f, "  Snapshot generation", tab, "generation", color, C_DIM);
            optional_style(f, "  Source", tab, "source", color, C_DIM);
            optional_style(f, "  Persisted records only", tab, "persisted_only", color, C_DIM);
            optional_style(f, "  Potentially stale", tab, "stale", color, C_WARN);
            if (json_is_true(json_object_get(tab, "persisted_only")))
                fputs("  State: saved snapshot; may be stale, not current live browser state\n", f);
            else if (o && (o->instance || (o->backend && !strcmp(o->backend, "live"))))
                fputs("  State: live metadata; may change after listing\n", f);
        }
    }
    if (!json_array_size(data))
        fputs("  No tabs in the selected scope.\n", f);
}

static void profiles(FILE *f, json_t *data, bool color, bool details)
{
    heading(f, "Profiles / managed instances", color);
    fprintf(f, " (%zu)\n", json_array_size(data));
    size_t i;
    json_t *p;
    json_array_foreach(data, i, p)
    {
        fputc('\n', f);
        label(f, "ID", color);
        fputs(": ", f);
        styled_value(f, json_object_get(p, "id"), color, C_REF);
        if (json_is_true(json_object_get(p, "default"))) {
            fputs(" ", f);
            paint(f, color, C_FLAG);
            fputs("(default)", f);
            paint(f, color, C_RESET);
        }
        fputc('\n', f);
        optional_style(f, "Name", p, "name", color, C_TITLE);
        label(f, "Path", color);
        fputs(": ", f);
        styled_value(f, json_object_get(p, "path"), color, C_URL);
        fputc('\n', f);
        label(f, "Browser", color);
        fputs(": ", f);
        styled_value(f, json_object_get(p, "browser"), color, C_REF);
        fputs("  ", f);
        label(f, "Backend", color);
        fputs(": ", f);
        styled_value(f, json_object_get(p, "backend"), color, C_DIM);
        fputc('\n', f);
        if (details)
            optional_style(f, "Source", p, "source", color, C_DIM);
    }
}

static void sessions(FILE *f, json_t *bundles, bool color, bool details)
{
    heading(f, "Session candidate bundles", color);
    if (!json_is_array(bundles)) {
        fputs(" (unavailable)\n", f);
        return;
    }
    fprintf(f, " (%zu)\n", json_array_size(bundles));
    if (!json_array_size(bundles))
        fputs("  No session candidates in the selected scope; this is not a login test.\n", f);
    size_t i;
    json_t *bundle;
    json_array_foreach(bundles, i, bundle)
    {
        heading(f, "Bundle ", color);
        fprintf(f, "%zu\n", i + 1);
        scope(f, bundle, color, details);
        field_style(f, "Validation", bundle, "validation", color, C_WARN);
        messages(f, "Warning", json_object_get(bundle, "warnings"), color);
        const char *keys[] = {"authentication", "csrf", "unclassified"};
        const char *labels[] = {"Authentication candidates", "CSRF candidates", "Unclassified"};
        for (size_t k = 0; k < 3; ++k) {
            json_t *records = json_object_get(bundle, keys[k]), *c;
            size_t j;
            heading(f, labels[k], color);
            if (!json_is_array(records)) {
                fputs(" (unavailable)\n", f);
                continue;
            }
            fprintf(f, " (%zu)\n", json_array_size(records));
            json_array_foreach(records, j, c) cookie(f, c, color, details);
        }
    }
}

static void storage_record(FILE *f, json_t *r, bool color, bool details)
{
    fputc('\n', f);
    label(f, "Origin", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "origin"), color, C_URL);
    fputs("  ", f);
    label(f, "Area", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "area"), color, C_REF);
    optional_style(f, "  Database", r, "database", color, C_DIM);
    optional_style(f, "  Store", r, "store", color, C_DIM);
    optional_style(f, "  Extension ID", r, "extension_id", color, C_DIM);
    fputc('\n', f);
    label(f, "Key", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "key"), color, C_TITLE);
    fputs("  ", f);
    label(f, "Value", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "value"), color, C_VALUE);
    optional_style(f, "  Value encoding", r, "value_encoding", color, C_DIM);
    if (details) {
        optional_style(f, "  Key encoding", r, "key_encoding", color, C_DIM);
        optional_style(f, "  Value encoding detail", r, "value_encoding_detail", color, C_DIM);
        optional_style(f, "  Compressed", r, "compressed", color, C_DIM);
        optional_style(f, "  Context", r, "context", color, C_DIM);
        optional_style(f, "  Protocol", r, "protocol", color, C_DIM);
        optional_style(f, "  Tab", r, "tab", color, C_REF);
        optional_style(f, "  Origin scope", r, "origin_scope", color, C_DIM);
        optional_style(f, "  Persisted only", r, "persisted_only", color, C_DIM);
        optional_style(f, "  Source", r, "source", color, C_DIM);
        optional_style(f, "  Browser", r, "browser", color, C_DIM);
        optional_style(f, "  Backend", r, "backend", color, C_DIM);
    }
    messages(f, "  Limitation", json_object_get(r, "limitation"), color);
}

static void session_record(FILE *f, json_t *r, bool color, bool details)
{
    fputc('\n', f);
    label(f, "Ref", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "ref"), color, C_REF);
    fputs("  ", f);
    label(f, "Context", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "context"), color, C_REF);
    fputc('\n', f);
    label(f, "Title", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "title"), color, C_TITLE);
    fputc('\n', f);
    label(f, "URL", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "url"), color, C_URL);
    if (json_is_true(json_object_get(r, "stale")) ||
        json_is_true(json_object_get(r, "restored_only")) ||
        json_is_true(json_object_get(r, "persisted_only")))
        fputs("  (saved snapshot; may be stale)", f);
    fputc('\n', f);
    if (details) {
        optional_style(f, "  ID", r, "id", color, C_REF);
        optional_style(f, "  Generation", r, "generation", color, C_DIM);
        optional_style(f, "  Browser", r, "browser", color, C_DIM);
        optional_style(f, "  Backend", r, "backend", color, C_DIM);
        optional_style(f, "  Session file", r, "session_file", color, C_DIM);
        optional_style(f, "  Window ID", r, "window_id", color, C_DIM);
        optional_style(f, "  Restored only", r, "restored_only", color, C_DIM);
        optional_style(f, "  Persisted only", r, "persisted_only", color, C_DIM);
        optional_style(f, "  Potentially stale", r, "stale", color, C_WARN);
    }
}

static void password_record(FILE *f, json_t *r, bool color, bool details)
{
    fputc('\n', f);
    label(f, "Origin", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "origin"), color, C_URL);
    fputs("  ", f);
    label(f, "Username", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "username"), color, C_TITLE);
    fputc('\n', f);
    label(f, "Password", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "password"), color, C_VALUE);
    optional_style(f, "  Password encoding", r, "password_encoding", color, C_DIM);
    fputc('\n', f);
    label(f, "Decryption", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "decryption"), color, C_WARN);
    optional_style(f, "  Key verified", r, "key_verified", color, C_DIM);
    optional_style(f, "  Key source", r, "key_source", color, C_DIM);
    optional_style(f, "  Validation", r, "validation", color, C_WARN);
    if (details) {
        optional_style(f, "  Realm", r, "realm", color, C_DIM);
        optional_style(f, "  Source", r, "source", color, C_DIM);
        optional_style(f, "  Browser", r, "browser", color, C_DIM);
        optional_style(f, "  Backend", r, "backend", color, C_DIM);
        optional_style(f, "  Encryption", r, "encryption", color, C_DIM);
        optional_style(f, "  GUID", r, "guid", color, C_DIM);
        optional_style(f, "  Username field", r, "username_field", color, C_DIM);
        optional_style(f, "  Password field", r, "password_field", color, C_DIM);
        optional_style(f, "  Host digest prefix stripped", r, "host_digest_prefix_stripped", color,
                        C_DIM);
        optional_style(f, "  Encrypted hex", r, "_encrypted_hex", color, C_DIM);
        optional_style(f, "  Decryption detail", r, "decryption_detail", color, C_WARN);
        optional_style(f, "  Persisted only", r, "persisted_only", color, C_DIM);
    }
}

static void artifact_record(FILE *f, json_t *r, bool color, bool details)
{
    fputc('\n', f);
    label(f, "Type", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "artifact_type"), color, C_REF);
    fputs("  ", f);
    label(f, "Format", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "format"), color, C_REF);
    fputc('\n', f);
    label(f, "Path", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "path"), color, C_URL);
    if (json_is_integer(json_object_get(r, "line"))) {
        fputc(':', f);
        char number[32];
        snprintf(number, sizeof number, "%" JSON_INTEGER_FORMAT,
                 json_integer_value(json_object_get(r, "line")));
        fputs(number, f);
    }
    fputc('\n', f);
    label(f, "Name", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "name"), color, C_TITLE);
    fputs("  ", f);
    label(f, "Score", color);
    fputs(": ", f);
    json_t *score = json_object_get(r, "score");
    if (json_is_integer(score)) {
        char number[32];
        snprintf(number, sizeof number, "%" JSON_INTEGER_FORMAT, json_integer_value(score));
        paint(f, color, C_FLAG);
        fputs(number, f);
        paint(f, color, C_RESET);
    } else
        fputs("unknown", f);
    optional_style(f, "  Entropy", r, "entropy", color, C_DIM);
    fputc('\n', f);
    label(f, "Value", color);
    fputs(": ", f);
    styled_value(f, json_object_get(r, "value"), color, C_VALUE);
    fputc('\n', f);
    if (details) {
        optional_style(f, "  Source", r, "source", color, C_DIM);
        optional_style(f, "  Kind", r, "kind", color, C_DIM);
        optional_style(f, "  Validation", r, "validation", color, C_WARN);
        optional_style(f, "  Encrypted", r, "encrypted", color, C_DIM);
        optional_style(f, "  Plaintext key probable", r, "plaintext_key_probable", color, C_WARN);
        json_t *components = json_object_get(r, "score_components");
        if (json_is_object(components)) {
            label(f, "  Score components", color);
            fputs(": format=", f);
            styled_value(f, json_object_get(components, "format"), color, C_DIM);
            fputs(" entropy=", f);
            styled_value(f, json_object_get(components, "entropy"), color, C_DIM);
            fputs(" name_dictionary=", f);
            styled_value(f, json_object_get(components, "name_dictionary"), color, C_DIM);
            fputc('\n', f);
        }
    }
    json_t *jwt = json_object_get(r, "jwt");
    if (json_is_object(jwt)) {
        if (details || json_is_string(json_object_get(r, "value"))) {
            label(f, "  JWT", color);
            fputs(": ", f);
            paint(f, color, C_WARN);
            fputs("decoded (signature not verified)", f);
            paint(f, color, C_RESET);
            fputc('\n', f);
        }
        if (details) {
            json_t *claims = json_object_get(jwt, "claims");
            if (json_is_object(claims)) {
                const char *keys[] = {"sub", "iss", "aud", "scope", "exp", "iat", "nbf", "expired"};
                for (size_t i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
                    if (!json_object_get(claims, keys[i]))
                        continue;
                    char name[64];
                    snprintf(name, sizeof name, "    %s", keys[i]);
                    field_style(f, name, claims, keys[i], color,
                                !strcmp(keys[i], "expired") ? C_WARN : C_DIM);
                }
            }
            field_style(f, "    Signature verified", jwt, "signature_verified", color, C_DIM);
        }
    }
}

static void source_summary(FILE *f, json_t *s, bool color, bool details)
{
    if (!json_is_object(s))
        return;
    if (json_is_string(json_object_get(s, "source")))
        optional_style(f, "Source", s, "source", color, C_DIM);
    optional_style(f, "Source backend", s, "backend", color, C_DIM);
    optional_style(f, "Format", s, "format", color, C_DIM);
    optional_style(f, "Scope", s, "scope", color, C_DIM);
    optional_style(f, "Storage", s, "storage", color, C_DIM);
    optional_style(f, "Files scanned", s, "files_scanned", color, C_DIM);
    optional_style(f, "Minimum score", s, "minimum_score", color, C_DIM);
    optional_style(f, "Effective minimum score", s, "effective_min_score", color, C_DIM);
    optional_style(f, "Truncated", s, "truncated", color, C_WARN);
    optional_style(f, "Symlinks skipped", s, "symlinks_skipped", color, C_DIM);
    optional_style(f, "Depth skipped", s, "depth_skipped", color, C_DIM);
    optional_style(f, "Oversized skipped", s, "oversized_skipped", color, C_DIM);
    optional_style(f, "Encrypted", s, "encrypted", color, C_WARN);
    optional_style(f, "Key status", s, "key_status", color, C_WARN);
    optional_style(f, "Key source", s, "key_source", color, C_DIM);
    optional_style(f, "Key fallback candidate", s, "key_fallback_candidate", color, C_WARN);
    optional_style(f, "NSS status", s, "nss_status", color, C_WARN);
    optional_style(f, "Persisted only", s, "persisted_only", color, C_DIM);
    if (json_object_get(s, "key_error")) {
        label(f, "Key error", color);
        fputs(": ", f);
        styled_value(f, json_object_get(s, "key_error"), color, C_WARN);
        fputc('\n', f);
    }
    messages(f, "Source limitation", json_object_get(s, "limitations"), color);
    if (details) {
        const char *extra[] = {"instance", "protocol", "live", "context", "tab", "url",
                               "relaunch", "profile_copy", "copied_bytes", "database_bytes",
                               "generation", "key_store", "access_path", "stale",
                               "validation", "runtime_version", "capabilities",
                               "excluded_sources"};
        for (size_t i = 0; i < sizeof extra / sizeof extra[0]; ++i) {
            if (!json_object_get(s, extra[i]))
                continue;
            char name[64];
            snprintf(name, sizeof name, "Source %s", extra[i]);
            optional_style(f, name, s, extra[i], color,
                           !strcmp(extra[i], "url") || !strcmp(extra[i], "profile") ? C_URL
                                                                                      : C_DIM);
        }
    }
}

static void diff_identity(FILE *f, json_t *identity, bool color)
{
    if (!json_is_object(identity)) {
        fputs("unknown", f);
        return;
    }
    char *text = json_dumps(identity, JSON_COMPACT | JSON_SORT_KEYS | JSON_ENSURE_ASCII);
    json_t *value = text ? json_string(text) : NULL;
    styled_value(f, value, color, C_REF);
    json_decref(value);
    free(text);
}

static void diff_report(FILE *f, json_t *diff, bool color, bool details)
{
    if (!json_is_object(diff))
        return;
    heading(f, "Diff", color);
    fputc('\n', f);
    label(f, "Baseline", color);
    fputs(": ", f);
    styled_value(f, json_object_get(diff, "baseline"), color, C_URL);
    fputc('\n', f);
    label(f, "Changed", color);
    fputs(": ", f);
    bool changed = json_is_true(json_object_get(diff, "changed"));
    json_t *changed_value = json_string(changed ? "yes" : "no");
    styled_value(f, changed_value, color, changed ? C_WARN : C_DIM);
    json_decref(changed_value);
    fputs("  ", f);
    label(f, "Added", color);
    fprintf(f, ": %zu  ", json_array_size(json_object_get(diff, "added")));
    label(f, "Removed", color);
    fprintf(f, ": %zu  ", json_array_size(json_object_get(diff, "removed")));
    label(f, "Rotated", color);
    fprintf(f, ": %zu\n", json_array_size(json_object_get(diff, "rotated")));
    if (!details)
        return;
    json_t *items = json_object_get(diff, "added"), *item;
    size_t i;
    json_array_foreach(items, i, item)
    {
        label(f, "  Added", color);
        fputs(": ", f);
        diff_identity(f, item, color);
        fputc('\n', f);
    }
    items = json_object_get(diff, "removed");
    json_array_foreach(items, i, item)
    {
        label(f, "  Removed", color);
        fputs(": ", f);
        diff_identity(f, item, color);
        fputc('\n', f);
    }
    items = json_object_get(diff, "rotated");
    json_array_foreach(items, i, item)
    {
        label(f, "  Rotated", color);
        fputs(": ", f);
        diff_identity(f, json_object_get(item, "identity"), color);
        fputs("  ", f);
        label(f, "Field", color);
        fputs(": ", f);
        styled_value(f, json_object_get(item, "field"), color, C_DIM);
        fputs("  ", f);
        label(f, "Old", color);
        fputs(": ", f);
        styled_value(f, json_object_get(json_object_get(item, "old"), "value"), color, C_VALUE);
        fputs("  ", f);
        label(f, "New", color);
        fputs(": ", f);
        styled_value(f, json_object_get(json_object_get(item, "new"), "value"), color, C_VALUE);
        fputc('\n', f);
    }
}

static void generic_records(FILE *f, const char *heading_text, const char *array_key,
                            json_t *data, bool color, bool details)
{
    json_t *records = json_object_get(data, array_key);
    heading(f, heading_text, color);
    if (!json_is_array(records)) {
        fputs(" (unavailable)\n", f);
    } else {
        fprintf(f, " (%zu)\n", json_array_size(records));
        if (!json_array_size(records))
            fputs("  No records in the selected scope.\n", f);
        size_t i;
        json_t *r;
        json_array_foreach(records, i, r)
        {
            if (!strcmp(array_key, "storage"))
                storage_record(f, r, color, details);
            else if (!strcmp(array_key, "sessions"))
                session_record(f, r, color, details);
            else if (!strcmp(array_key, "passwords"))
                password_record(f, r, color, details);
            else if (!strcmp(array_key, "artifacts"))
                artifact_record(f, r, color, details);
        }
    }
    if (details) {
        if (json_object_get(data, "browser")) {
            label(f, "Browser", color);
            fputs(": ", f);
            styled_value(f, json_object_get(data, "browser"), color, C_REF);
            fputs("  ", f);
            label(f, "Backend", color);
            fputs(": ", f);
            styled_value(f, json_object_get(data, "backend"), color, C_DIM);
            fputc('\n', f);
        }
        if (json_object_get(data, "profile")) {
            label(f, "Profile", color);
            fputs(": ", f);
            styled_value(f, json_object_get(data, "profile"), color, C_URL);
            fputc('\n', f);
        }
        if (json_object_get(data, "url")) {
            label(f, "URL", color);
            fputs(": ", f);
            styled_value(f, json_object_get(data, "url"), color, C_URL);
            fputc('\n', f);
        }
        if (json_object_get(data, "validation")) {
            label(f, "Validation", color);
            fputs(": ", f);
            styled_value(f, json_object_get(data, "validation"), color, C_WARN);
            fputc('\n', f);
        }
    }
    if (json_object_get(data, "diff"))
        diff_report(f, json_object_get(data, "diff"), color, details);
    json_t *src = json_object_get(data, "source");
    if (details) {
        source_summary(f, src, color, true);
        messages(f, "Limitation", json_object_get(data, "limitations"), color);
    } else if (json_is_object(src) && json_is_true(json_object_get(src, "truncated"))) {
        paint(f, color, C_WARN);
        fputs("Source truncated; results are partial.\n", f);
        paint(f, color, C_RESET);
    }
}

static void doctor(FILE *f, json_t *data, bool color, bool details)
{
    heading(f, "Doctor", color);
    fputc('\n', f);
    static const struct {
        const char *key, *label;
    } fields[] = {
        {"browser", "Browser"}, {"backend", "Backend"}, {"status", "Status"},
        {"profile", "Profile"}, {"live", "Live"}, {"persisted_only", "Persisted only"},
        {"cookie_extraction", "Cookie extraction"}, {"key_storage_provider", "Key storage provider"},
        {"key_store", "Key store"}, {"key_store_error_code", "Key store error code"},
        {"reason", "Reason"}, {"cookies", "Cookies"}, {"session_available", "Session available"},
        {"saved_tab_count", "Saved tab count"}, {"tab_control", "Tab control"},
        {"sqlite_version", "SQLite version"}, {"instance", "Instance"},
        {"protocol", "Protocol"}, {"websocket_transport", "WebSocket transport"},
        {"tab_count", "Tab count"}, {"validation", "Validation"},
        {"unsupported_reason", "Unsupported reason"}, {"note", "Note"}};
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
        json_t *v = json_object_get(data, fields[i].key);
        if (!v)
            continue;
        if (json_is_object(v) || json_is_array(v)) {
            char *encoded = json_dumps(v, JSON_COMPACT | JSON_ENCODE_ANY);
            label(f, fields[i].label, color);
            fputs(": ", f);
            styled_value(f, v, color, C_DIM);
            fputc('\n', f);
            free(encoded);
        } else {
            field_style(f, fields[i].label, data, fields[i].key, color,
                        !strcmp(fields[i].key, "profile") ? C_URL : C_DIM);
        }
    }
    messages(f, "Limitation", json_object_get(data, "limitations"), color);
    messages(f, "Warning", json_object_get(data, "warnings"), color);
    (void)details;
}

static void audit_cookie(FILE *f, json_t *c, bool color)
{
    label(f, "  Cookie", color);
    fputs(": ", f);
    bool first = true;
    if (json_is_string(json_object_get(c, "name"))) {
        paint(f, color, C_TITLE);
        escape_bytes(f, json_string_value(json_object_get(c, "name")),
                     json_string_length(json_object_get(c, "name")));
        paint(f, color, C_RESET);
        first = false;
    }
    static const struct {
        const char *key, *label;
    } fields[] = {{"domain", "Domain"}, {"path", "Path"}, {"context", "Context"},
                  {"role", "Role"},   {"same_site", "SameSite"}};
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
        json_t *v = json_object_get(c, fields[i].key);
        if (first)
            first = false;
        else
            fputs("  ", f);
        label(f, fields[i].label, color);
        fputs(": ", f);
        styled_value(f, v, color,
                     !strcmp(fields[i].key, "domain") ? C_URL
                     : !strcmp(fields[i].key, "context") || !strcmp(fields[i].key, "role")
                         ? C_REF
                         : C_DIM);
    }
    fputc('\n', f);
    label(f, "  Flags", color);
    fputs(": ", f);
    bool flag_first = true;
    static const struct {
        const char *key, *on, *off;
    } flags[] = {{"secure", "Secure", "insecure"}, {"host_only", "Host-only", "domain"},
                 {"session_only", "Session-only", "persistent"}};
    for (size_t i = 0; i < sizeof flags / sizeof flags[0]; ++i) {
        json_t *v = json_object_get(c, flags[i].key);
        if (!json_is_boolean(v))
            continue;
        if (!flag_first)
            fputc(' ', f);
        paint(f, color, json_is_true(v) ? C_FLAG : C_WARN);
        fputs(json_is_true(v) ? flags[i].on : flags[i].off, f);
        paint(f, color, C_RESET);
        flag_first = false;
    }
    if (flag_first)
        fputs("unknown", f);
    fputc('\n', f);
    label(f, "  Expiry", color);
    fputs(": ", f);
    json_t *expires = json_object_get(c, "expires");
    if (json_is_number(expires)) {
        double seconds = json_number_value(expires);
        if (seconds >= 0 && seconds <= 253402300799.0) {
            time_t t = (time_t)seconds;
            struct tm utc;
            char text[64];
            if (gmtime_r(&t, &utc) && strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc)) {
                paint(f, color, C_DIM);
                fputs(text, f);
                paint(f, color, C_RESET);
            } else
                styled_value(f, expires, color, C_DIM);
        } else
            styled_value(f, expires, color, C_DIM);
        if (json_is_true(json_object_get(c, "expired")))
            fputs(" (expired)", f);
    } else {
        fputs("unknown", f);
        json_t *session = json_object_get(c, "session_only");
        if (json_is_true(session))
            fputs(" (session-only)", f);
        else if (json_is_false(session))
            fputs(" (persistent, no expires)", f);
    }
    fputs("  ", f);
    label(f, "Detail", color);
    fputs(": ", f);
    styled_value(f, json_object_get(c, "detail"), color, C_DIM);
    json_t *partition = json_object_get(c, "partition");
    if (partition && !json_is_null(partition) &&
        !(json_is_string(partition) && json_string_length(partition) == 0)) {
        fputs("  ", f);
        label(f, "Partition", color);
        fputs(": ", f);
        styled_value(f, partition, color, C_DIM);
        if (json_is_string(json_object_get(c, "partition_kind"))) {
            fputs(" (", f);
            styled_value(f, json_object_get(c, "partition_kind"), color, C_DIM);
            fputc(')', f);
        }
    }
    json_t *index = json_object_get(c, "chunk_index");
    if (json_is_integer(index)) {
        fputs("  ", f);
        label(f, "Chunk index", color);
        fputs(": ", f);
        styled_value(f, index, color, C_DIM);
    }
}

static void audit_report(FILE *f, json_t *data, bool color, bool details)
{
    heading(f, "Audit", color);
    fputc('\n', f);
    const char *fields[][2] = {{"Validation", "validation"}};
    for (size_t i = 0; i < 1; ++i) {
        label(f, fields[i][0], color);
        fputs(": ", f);
        styled_value(f, json_object_get(data, fields[i][1]), color, C_WARN);
        fputc('\n', f);
    }
    label(f, "Score", color);
    fputs(": ", f);
    styled_value(f, json_object_get(data, "score"), color, C_FLAG);
    fputs("  ", f);
    label(f, "Findings", color);
    fputs(": ", f);
    styled_value(f, json_object_get(data, "count"), color, C_DIM);
    fputs("  ", f);
    label(f, "Analyzed cookies", color);
    fputs(": ", f);
    styled_value(f, json_object_get(data, "analyzed_cookies"), color, C_DIM);
    fputc('\n', f);
    json_t *counts = json_object_get(data, "severity_counts");
    if (json_is_object(counts)) {
        label(f, "Severity counts", color);
        fputs(": ", f);
        label(f, "high", color);
        fputs("=", f);
        styled_value(f, json_object_get(counts, "high"), color, C_SECRET);
        fputs(" ", f);
        label(f, "medium", color);
        fputs("=", f);
        styled_value(f, json_object_get(counts, "medium"), color, C_WARN);
        fputs(" ", f);
        label(f, "low", color);
        fputs("=", f);
        styled_value(f, json_object_get(counts, "low"), color, C_DIM);
        fputc('\n', f);
    }
    json_t *thresholds = json_object_get(data, "thresholds");
    if (details && json_is_object(thresholds)) {
        label(f, "Thresholds", color);
        fputs(": long-lived days=", f);
        styled_value(f, json_object_get(thresholds, "long_lived_days"), color, C_DIM);
        fputs(" persistent cap days=", f);
        styled_value(f, json_object_get(thresholds, "persistent_cap_days"), color, C_DIM);
        fputs(" raw score=", f);
        styled_value(f, json_object_get(data, "raw_score"), color, C_DIM);
        fputc('\n', f);
    }
    json_t *findings = json_object_get(data, "findings");
    if (!json_is_array(findings) || !json_array_size(findings)) {
        fputs("  No static findings in the selected scope.\n", f);
    } else {
        size_t i;
        json_t *finding;
        json_array_foreach(findings, i, finding)
        {
            fputc('\n', f);
            label(f, "Finding", color);
            fprintf(f, " %zu  ", i + 1);
            label(f, "Rule", color);
            fputs(": ", f);
            styled_value(f, json_object_get(finding, "rule"), color, C_REF);
            fputs("  ", f);
            label(f, "Severity", color);
            fputs(": ", f);
            const char *severity = bs_str(finding, "severity");
            styled_value(f, json_object_get(finding, "severity"), color,
                         !strcmp(severity, "high")   ? C_SECRET
                         : !strcmp(severity, "medium") ? C_WARN
                                                       : C_DIM);
            fputs("  ", f);
            label(f, "Score", color);
            fputs(": ", f);
            styled_value(f, json_object_get(finding, "score"), color, C_WARN);
            fputc('\n', f);
            label(f, "  Message", color);
            fputs(": ", f);
            styled_value(f, json_object_get(finding, "message"), color, C_TITLE);
            fputc('\n', f);
            json_t *cookie = json_object_get(finding, "cookie");
            if (json_is_object(cookie))
                audit_cookie(f, cookie, color);
        }
    }
    if (details) {
        messages(f, "Limitation", json_object_get(data, "limitations"), color);
        if (json_object_get(data, "diff"))
            diff_report(f, json_object_get(data, "diff"), color, details);
    }
}

void bs_ux_render(FILE *f, json_t *data, const bs_options *o)
{
    const char *cmd = o && o->command ? o->command : "extract";
    bool color = bs_ux_color(o, f == stderr ? STDERR_FILENO : STDOUT_FILENO);
    bool details = o && o->details;
    if (!strcmp(cmd, "urls")) {
        size_t i;
        json_t *url;
        json_array_foreach(data, i, url)
        {
            if (!json_is_string(url))
                continue;
            escape_bytes(f, json_string_value(url), json_string_length(url));
            fputc('\n', f);
        }
        return;
    }
    if (!strcmp(cmd, "tabs")) {
        tabs(f, data, o, color, details);
        return;
    }
    if (!strcmp(cmd, "profiles")) {
        profiles(f, data, color, details);
        return;
    }
    if (!strcmp(cmd, "audit")) {
        audit_report(f, data, color, details);
        return;
    }
    if (!strcmp(cmd, "storage") || !strcmp(cmd, "sessions") || !strcmp(cmd, "passwords") ||
        !strcmp(cmd, "artifacts")) {
        const char *heading_text = !strcmp(cmd, "storage")    ? "Storage"
                                   : !strcmp(cmd, "sessions") ? "Sessions"
                                   : !strcmp(cmd, "passwords") ? "Saved passwords"
                                                                 : "Artifact candidates";
        generic_records(f, heading_text, cmd, data, color, details);
        return;
    }
    if (!strcmp(cmd, "doctor") || json_object_get(data, "cookie_extraction") ||
        json_object_get(data, "key_storage_provider")) {
        doctor(f, data, color, details);
        return;
    }
    if (json_object_get(data, "cookies") || json_object_get(data, "sessions") ||
        !strcmp(cmd, "cookies") || !strcmp(cmd, "session") || !strcmp(cmd, "extract")) {
        heading(f, "Scope", color);
        fputc('\n', f);
        label(f, "Target URL", color);
        fputs(": ", f);
        styled_value(f, json_object_get(data, "url"), color, C_URL);
        fputc('\n', f);
        label(f, "Browser", color);
        fputs(": ", f);
        styled_value(f, json_object_get(data, "browser"), color, C_REF);
        fputs("  ", f);
        label(f, "Backend", color);
        fputs(": ", f);
        styled_value(f, json_object_get(data, "backend"), color, C_DIM);
        fputc('\n', f);
        label(f, "Profile", color);
        fputs(": ", f);
        styled_value(f, json_object_get(data, "profile"), color, C_URL);
        fputc('\n', f);
        label(f, "Context", color);
        fputs(": ", f);
        styled_value(f, json_object_get(data, "context"), color, C_REF);
        fputc('\n', f);
        if (json_object_get(data, "top_level_site")) {
            label(f, "Top-level site", color);
            fputs(": ", f);
            styled_value(f, json_object_get(data, "top_level_site"), color, C_URL);
            fputc('\n', f);
        }
        source(f, json_object_get(data, "source"), color, details);
        label(f, "Validation", color);
        fputs(": ", f);
        styled_value(f, json_object_get(data, "validation"), color, C_WARN);
        fputc('\n', f);
        if (details) {
            field_style(f, "Mode", data, "mode", color, C_DIM);
            field_style(f, "Count", data, "count", color, C_DIM);
            json_t *verification = json_object_get(data, "verification");
            if (json_is_object(verification)) {
                field_style(f, "Verification", verification, "status", color, C_WARN);
                field_style(f, "Verification candidates", verification, "candidates", color, C_DIM);
                field_style(f, "Verification validated", verification, "validated", color, C_FLAG);
                field_style(f, "Verification request failed", verification, "request_failed", color,
                            C_WARN);
                field_style(f, "Verification not validated", verification, "not_validated", color,
                            C_DIM);
                field_style(f, "Verification method", verification, "method", color, C_DIM);
            }
        }
        json_t *records = json_object_get(data, "cookies");
        if (records || !strcmp(cmd, "cookies")) {
            heading(f, "Cookies", color);
            if (!json_is_array(records))
                fputs(" (unavailable)\n", f);
            else {
                fprintf(f, " (%zu)\n", json_array_size(records));
                if (!json_array_size(records))
                    fputs("  No Cookie records in the selected scope.\n", f);
                size_t i;
                json_t *c;
                json_array_foreach(records, i, c) cookie(f, c, color, details);
            }
        }
        if (json_object_get(data, "sessions") || !strcmp(cmd, "session"))
            sessions(f, json_object_get(data, "sessions"), color, details);
        if (details) {
            messages(f, "Limitation", json_object_get(data, "limitations"), color);
            messages(f, "Warning", json_object_get(data, "warnings"), color);
        }
        if (json_object_get(data, "diff"))
            diff_report(f, json_object_get(data, "diff"), color, details);
        return;
    }
    heading(f, "Browser status", color);
    fputc('\n', f);
    static const struct {
        const char *key, *label;
    } fields[] = {{"instance", "Instance"},
                  {"status", "Status"},
                  {"browser", "Browser"},
                  {"backend", "Backend"},
                  {"profile", "Profile"},
                  {"protocol", "Protocol"},
                  {"live", "Live"},
                  {"persisted_only", "Persisted records only"},
                  {"tab_control", "Tab control"},
                  {"tab_count", "Tab count"},
                  {"cookie_database_present", "Cookie database present"},
                  {"validation", "Validation"},
                  {"temporary", "Temporary profile"},
                  {"capabilities", "Capabilities"},
                  {"unsupported_reason", "Unsupported reason"},
                  {"note", "Note"}};
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i)
        optional_style(f, fields[i].label, data, fields[i].key, color,
                       !strcmp(fields[i].key, "profile") ? C_URL : C_DIM);
    messages(f, "Limitation", json_object_get(data, "limitations"), color);
    messages(f, "Warning", json_object_get(data, "warnings"), color);
}
