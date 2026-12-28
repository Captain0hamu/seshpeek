#include "bsess.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Deterministic static cookie hygiene. This module never emits cookie values,
 * never performs network or browser access, and never promotes a naming
 * heuristic or a flag combination into proof of authentication or server risk. */

typedef enum { AUDIT_LOW = 0, AUDIT_MEDIUM = 1, AUDIT_HIGH = 2 } audit_level;

typedef enum {
    ROLE_UNCLASSIFIED = 0,
    ROLE_SESSION = 1,
    ROLE_ACCESS_TOKEN = 2,
    ROLE_REFRESH_TOKEN = 3,
    ROLE_ID_TOKEN = 4,
    ROLE_CSRF = 5
} audit_role;

/* One helper for every fixed-name object field keeps the error paths simple. */
static bool put(json_t *object, const char *key, json_t *owned)
{
    if (!owned)
        return false;
    return json_object_set_new(object, key, owned) == 0;
}

static const char *role_name(audit_role role)
{
    switch (role) {
    case ROLE_SESSION:
        return "session";
    case ROLE_ACCESS_TOKEN:
        return "access_token";
    case ROLE_REFRESH_TOKEN:
        return "refresh_token";
    case ROLE_ID_TOKEN:
        return "id_token";
    case ROLE_CSRF:
        return "csrf";
    default:
        return "unclassified";
    }
}

static bool role_sensitive(audit_role role)
{
    return role == ROLE_SESSION || role == ROLE_ACCESS_TOKEN ||
           role == ROLE_REFRESH_TOKEN || role == ROLE_ID_TOKEN;
}

static const char *level_name(audit_level level)
{
    return level == AUDIT_HIGH ? "high" : level == AUDIT_MEDIUM ? "medium" : "low";
}

static char *dup_text(const char *s, size_t n)
{
    char *out = malloc(n + 1);
    if (!out)
        return NULL;
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

/* Canonical chunk suffix "base.N": digits only, no leading zero, at most 9
 * digits, so ordinary names such as "v1.2" are not misread as chunks. */
typedef struct {
    char *base;
    unsigned long index;
} chunk_name;


static bool chunk_index_ok(const unsigned char *digits, size_t length, unsigned long *index)
{
    if (!length || length > 9)
        return false;
    if (length > 1 && digits[0] == '0')
        return false;
    unsigned long value = 0;
    for (size_t i = 0; i < length; ++i) {
        if (!isdigit(digits[i]))
            return false;
        value = value * 10ul + (unsigned long)(digits[i] - '0');
    }
    *index = value;
    return true;
}

static bool parse_chunk_name(const char *name, chunk_name *out)
{
    *out = (chunk_name){0};
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name)
        return false;
    const unsigned char *digits = (const unsigned char *)dot + 1;
    unsigned long index = 0;
    if (!chunk_index_ok(digits, strlen((const char *)digits), &index))
        return false;
    char *base = dup_text(name, (size_t)(dot - name));
    if (!base)
        return false;
    *out = (chunk_name){base, index};
    return true;
}

static uint64_t hash_text(uint64_t h, const char *s, bool fold_ascii)
{
    h ^= UINT64_C(1);
    h *= UINT64_C(1099511628211);
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (fold_ascii && c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        h ^= c;
        h *= UINT64_C(1099511628211);
    }
    h ^= UINT64_C(2);
    h *= UINT64_C(1099511628211);
    return h;
}

static uint64_t hash_opt(uint64_t h, const char *s, bool fold)
{
    return s ? hash_text(h, s, fold) : hash_text(h, "\x01missing", false);
}

static uint64_t hash_json(uint64_t h, const json_t *value, bool *ok)
{
    if (!value)
        return hash_text(h, "\x01missing", false);
    if (json_is_null(value))
        return hash_text(h, "\x01null", false);
    char *text = json_dumps(value, JSON_COMPACT | JSON_SORT_KEYS | JSON_ENSURE_ASCII |
                                       JSON_ENCODE_ANY);
    if (!text) {
        *ok = false;
        return h;
    }
    h = hash_text(h, text, false);
    free(text);
    return h;
}

/* Metadata-only view of one selected record. `annotation` stays alive for the
 * entire audit call and owns any role string copied out of it. */
typedef struct {
    const json_t *record;
    const json_t *annotation;
    bs_cookie_metadata view;
    const char *domain_key;
    const char *context_key;
    const char *same_site;
    char *partition;
    bool partition_structured;
    bool has_partition;
    audit_role role;
    size_t order;
    uint64_t chunk_scope;
} cookie_item;

static int compare_items(const void *left, const void *right)
{
    const cookie_item *a = *(const cookie_item *const *)left;
    const cookie_item *b = *(const cookie_item *const *)right;
    int cmp = strcmp(a->view.name, b->view.name);
    if (cmp)
        return cmp;
    cmp = strcasecmp(a->view.domain, b->view.domain);
    if (cmp)
        return cmp;
    cmp = strcmp(a->view.path, b->view.path);
    if (cmp)
        return cmp;
    cmp = strcmp(a->context_key, b->context_key);
    if (cmp)
        return cmp;
    cmp = (int)a->view.host_only - (int)b->view.host_only;
    if (cmp)
        return cmp;
    cmp = strcmp(a->partition, b->partition);
    if (cmp)
        return cmp;
    cmp = strcmp(a->same_site ? a->same_site : "", b->same_site ? b->same_site : "");
    if (cmp)
        return cmp;
    if (a->view.has_expiry != b->view.has_expiry)
        return a->view.has_expiry ? -1 : 1;
    if (a->view.has_expiry && a->view.expiry != b->view.expiry)
        return a->view.expiry < b->view.expiry ? -1 : 1;
    return a->order < b->order ? -1 : a->order > b->order;
}

static json_t *tri_bool(bs_cookie_flag flag)
{
    return flag == BS_COOKIE_TRUE ? json_true() : flag == BS_COOKIE_FALSE ? json_false()
                                                                         : json_null();
}

static json_t *finding_scope(const cookie_item *item, double now, const char *detail,
                             bool has_index, unsigned long index)
{
    const bs_cookie_metadata *m = &item->view;
    json_t *cookie = json_object();
    if (!cookie)
        return NULL;
    json_t *expired = json_null();
    if (m->session_only != BS_COOKIE_TRUE && m->has_expiry)
        expired = m->expiry <= now ? json_true() : json_false();
    bool ok = put(cookie, "name", json_string(m->name)) &&
              put(cookie, "domain", json_string(m->domain)) &&
              put(cookie, "path", json_string(m->path)) &&
              put(cookie, "context", json_string(item->context_key)) &&
              put(cookie, "role", json_string(role_name(item->role))) &&
              put(cookie, "same_site",
                  item->same_site ? json_string(item->same_site) : json_null()) &&
              put(cookie, "host_only", json_deep_copy(tri_bool(m->host_only))) &&
              put(cookie, "secure", json_deep_copy(tri_bool(m->secure))) &&
              put(cookie, "session_only", json_deep_copy(tri_bool(m->session_only))) &&
              put(cookie, "expires", m->has_expiry ? json_real(m->expiry) : json_null()) &&
              put(cookie, "expired", expired);
    if (ok && item->has_partition && item->partition[0]) {
        ok = put(cookie, "partition", json_string(item->partition));
        if (ok && item->partition_structured)
            ok = put(cookie, "partition_kind", json_string("structured"));
    }
    if (ok && detail)
        ok = put(cookie, "detail", json_string(detail));
    if (ok && has_index)
        ok = put(cookie, "chunk_index", json_integer((json_int_t)index));
    if (!ok) {
        json_decref(cookie);
        return NULL;
    }
    return cookie;
}

typedef struct {
    json_t *list;
} finding_list;

static bool append_finding(finding_list *out, const char *rule, audit_level level, int score,
                           const char *message, const cookie_item *item, double now,
                           const char *detail, bool has_index, unsigned long index)
{
    json_t *finding = json_object();
    if (!finding)
        return false;
    json_t *cookie = finding_scope(item, now, detail, has_index, index);
    bool ok = cookie && put(finding, "rule", json_string(rule)) &&
              put(finding, "severity", json_string(level_name(level))) &&
              put(finding, "score", json_integer(score)) &&
              put(finding, "message", json_string(message)) &&
              put(finding, "cookie", cookie);
    if (ok)
        ok = json_array_append_new(out->list, finding) == 0;
    else
        json_decref(finding);
    return ok;
}

typedef struct {
    size_t cookie;
    unsigned long index;
} chunk_entry;

static int compare_chunk_entries(const void *left, const void *right)
{
    const chunk_entry *a = left, *b = right;
    if (a->index != b->index)
        return a->index < b->index ? -1 : 1;
    return a->cookie < b->cookie ? -1 : a->cookie > b->cookie;
}

typedef struct {
    char *base;
} base_info;

static int compare_bases(const void *left, const void *right)
{
    const base_info *a = left, *b = right;
    return strcmp(a->base, b->base);
}

typedef struct {
    const cookie_item *items;
    const cookie_item *const *sorted;
    size_t count;
    double now;
    finding_list *out;
} audit_ctx;

static bool report_chunk_gap(const audit_ctx *ctx, size_t cookie_index, const char *detail)
{
    const cookie_item *item = &ctx->items[cookie_index];
    bool sensitive = role_sensitive(item->role);
    audit_level level = sensitive ? AUDIT_HIGH : AUDIT_MEDIUM;
    int score = sensitive ? BS_AUDIT_HIGH_SEVERITY_SCORE : 10;
    chunk_name parsed;
    if (!parse_chunk_name(item->view.name, &parsed))
        return false;
    char message[512];
    int length = snprintf(
        message, sizeof message,
        "Chunked cookie \"%s.%lu\" for base \"%.160s\" has a non-contiguous series (%s); "
        "chunks are never assembled or verified",
        parsed.base, parsed.index, parsed.base, detail);
    bool ok = length > 0 && (size_t)length < sizeof message &&
              append_finding(ctx->out, "chunk-gap", level, score, message, item, ctx->now, detail,
                             true, parsed.index);
    free(parsed.base);
    return ok;
}

static bool report_missing_base(const audit_ctx *ctx, size_t cookie_index,
                                const chunk_name *parsed)
{
    const cookie_item *item = &ctx->items[cookie_index];
    bool sensitive = role_sensitive(item->role);
    audit_level level = sensitive ? AUDIT_HIGH : AUDIT_MEDIUM;
    int score = sensitive ? BS_AUDIT_HIGH_SEVERITY_SCORE : 10;
    char message[512];
    int length = snprintf(message, sizeof message,
                          "Chunked cookie \"%s.%lu\" is missing its base cookie \"%.160s\"; "
                          "chunks are never assembled or verified",
                          parsed->base, parsed->index, parsed->base);
    return length > 0 && (size_t)length < sizeof message &&
           append_finding(ctx->out, "chunk-gap", level, score, message, item, ctx->now,
                          "missing-chunk-base", true, parsed->index);
}

/* Process the chunks of one base inside one logical scope. Missing base is
 * reported on every chunk; otherwise index 0 is the base cookie and chunks
 * must start at index 1 and increase by one. The offending cookie of each
 * break (skipped index) is reported once. */
static bool report_series(const audit_ctx *ctx, size_t *member, size_t member_count,
                          const char *base)
{
    bool present = false;
    size_t chunk_count = 0;
    for (size_t m = 0; m < member_count; ++m) {
        const cookie_item *item = &ctx->items[member[m]];
        if (!strcmp(item->view.name, base)) {
            present = true;
            continue;
        }
        chunk_name parsed;
        if (!parse_chunk_name(item->view.name, &parsed))
            continue;
        bool same = !strcmp(parsed.base, base);
        free(parsed.base);
        if (same)
            ++chunk_count;
    }
    if (!chunk_count)
        return true;
    chunk_entry *chunks = calloc(chunk_count, sizeof *chunks);
    if (!chunks)
        return false;
    size_t used = 0;
    for (size_t m = 0; m < member_count; ++m) {
        const cookie_item *item = &ctx->items[member[m]];
        if (!strcmp(item->view.name, base)) {
            present = true;
            continue;
        }
        chunk_name parsed;
        if (!parse_chunk_name(item->view.name, &parsed))
            continue;
        if (!strcmp(parsed.base, base)) {
            chunks[used++] = (chunk_entry){member[m], parsed.index};
        }
        free(parsed.base);
    }
    if (used > 1)
        qsort(chunks, used, sizeof *chunks, compare_chunk_entries);
    bool ok = true;
    if (!present) {
        for (size_t k = 0; k < used && ok; ++k) {
            chunk_name parsed;
            if (!parse_chunk_name(ctx->items[chunks[k].cookie].view.name, &parsed))
                continue;
            ok = report_missing_base(ctx, chunks[k].cookie, &parsed);
            free(parsed.base);
        }
        free(chunks);
        return ok;
    }
    /* More than one base cookie in one logical scope is a chunk/base
     * ambiguity; report it once on the base-like control cookie and continue
     * checking indices so a missing chunk is still visible. */
    size_t base_cookies = 0, base_cookie = SIZE_MAX;
    for (size_t m = 0; m < member_count; ++m)
        if (!strcmp(ctx->items[member[m]].view.name, base)) {
            ++base_cookies;
            if (base_cookie == SIZE_MAX)
                base_cookie = member[m];
        }
    if (base_cookies > 1 && ok && base_cookie != SIZE_MAX) {
        const cookie_item *item = &ctx->items[base_cookie];
        bool sensitive = role_sensitive(item->role);
        char message[512];
        int length = snprintf(message, sizeof message,
                              "Chunked cookie base \"%.160s\" is defined more than once in one "
                              "logical scope; chunks are never assembled or verified",
                              base);
        ok = length > 0 && (size_t)length < sizeof message &&
             append_finding(ctx->out, "chunk-gap",
                            sensitive ? AUDIT_HIGH : AUDIT_MEDIUM,
                            sensitive ? BS_AUDIT_HIGH_SEVERITY_SCORE : 10, message, item,
                            ctx->now, "duplicate-base", false, 0);
    }
    /* Index 0 is the base cookie for this rule; chunks must follow a
     * contiguous 1..N sequence. Report each chunk cookie that breaks that
     * sequence so a gap at .2 is visible even when .0 is present. */
    unsigned long expected = 0;
    for (size_t k = 0; k < used && ok; ++k) {
        if (chunks[k].index != expected) {
            const char *detail = "non-contiguous-chunk-index";
            if (chunks[k].index > expected)
                detail = "skipped-chunk-index";
            else if (k > 0 && chunks[k].index == chunks[k - 1].index)
                detail = "duplicate-chunk-index";
            ok = report_chunk_gap(ctx, chunks[k].cookie, detail);
        }
        expected = chunks[k].index + 1;
    }
    free(chunks);
    return ok;
}

/* Group split cookie names by logical scope (domain/path/host-only/context/
 * partition/origin attributes). Each series is independent and nothing is
 * assembled or verified across chunks. */
static bool chunk_findings(const audit_ctx *ctx, bs_error *e)
{
    size_t count = ctx->count;
    unsigned char *scope_done = calloc(count ? count : 1, 1);
    base_info *bases = calloc(count ? count : 1, sizeof *bases);
    if (!scope_done || !bases) {
        free(scope_done);
        free(bases);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    bool ok = true;
    for (size_t c = 0; c < count && ok; ++c) {
        const cookie_item *anchor = &ctx->items[c];
        if (scope_done[c])
            continue;
        size_t member_count = 0;
        for (size_t i = 0; i < count; ++i)
            if (ctx->items[i].chunk_scope == anchor->chunk_scope) {
                scope_done[i] = 1;
                ++member_count;
            }
        if (!member_count)
            continue;
        size_t *member = calloc(member_count, sizeof *member);
        if (!member) {
            ok = false;
            break;
        }
        size_t mi = 0;
        for (size_t i = 0; i < count; ++i)
            if (ctx->items[i].chunk_scope == anchor->chunk_scope)
                member[mi++] = i;
        size_t base_count = 0;
        /* Derive distinct base names from chunk suffixes in sorted order. */
        for (size_t p = 0; p < count; ++p) {
            const cookie_item *item = ctx->sorted[p];
            if (item->chunk_scope != anchor->chunk_scope)
                continue;
            chunk_name parsed;
            if (!parse_chunk_name(item->view.name, &parsed))
                continue;
            bool known = false;
            for (size_t b = 0; b < base_count; ++b)
                if (!strcmp(bases[b].base, parsed.base))
                    known = true;
            if (known) {
                free(parsed.base);
                continue;
            }
            bases[base_count++].base = parsed.base;
        }
        if (base_count > 1)
            qsort(bases, base_count, sizeof *bases, compare_bases);
        /* Only series whose base cookie exists for the chunk family. A base
         * name with no base cookie is reported as a missing-chunk-base gap. */
        for (size_t b = 0; b < base_count && ok; ++b)
            ok = report_series(ctx, member, member_count, bases[b].base);
        for (size_t b = 0; b < base_count; ++b)
            free(bases[b].base);
        free(member);
    }
    free(bases);
    free(scope_done);
    if (!ok)
        bs_fail(e, BS_IO, "Out of memory");
    return ok;
}

/* The session classifier annotates copies; original caller records are never
 * modified. Role evidence is an annotation only: the record is still only a
 * candidate identified by name, never proven authentication. */
static bool annotate_roles(json_t *copies, cookie_item *items, size_t count, bs_error *e)
{
    /* Missing/unknown partition and origin attributes are kept out of scope
     * grouping so unknown values never split or merge a series. */
    bs_options options = {0};
    json_t *bundles = bs_session_bundles(copies, &options, e);
    if (!bundles)
        return false;
    json_decref(bundles);
    for (size_t i = 0; i < count; ++i) {
        json_t *copy = json_array_get(copies, i);
        items[i].annotation = copy;
        const char *role = bs_str(copy, "role");
        
        if (!json_object_get(copy, "role"))
            continue;
        if (!strcmp(role, "session"))
            items[i].role = ROLE_SESSION;
        else if (!strcmp(role, "access_token"))
            items[i].role = ROLE_ACCESS_TOKEN;
        else if (!strcmp(role, "refresh_token"))
            items[i].role = ROLE_REFRESH_TOKEN;
        else if (!strcmp(role, "id_token"))
            items[i].role = ROLE_ID_TOKEN;
        else if (!strcmp(role, "csrf"))
            items[i].role = ROLE_CSRF;
    }
    return true;
}

static void free_items(cookie_item *items, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        if (items[i].partition_structured)
            free(items[i].partition);
}

json_t *bs_audit_records(const json_t *cookies, double now, bs_error *e)
{
    if (!json_is_array(cookies)) {
        bs_fail(e, BS_SOURCE, "Invalid cookie records: expected an array of objects");
        return NULL;
    }
    size_t count = json_array_size(cookies);
    cookie_item *items = calloc(count ? count : 1, sizeof *items);
    const cookie_item **sorted = calloc(count ? count : 1, sizeof *sorted);
    if (!items || !sorted) {
        free(items);
        free(sorted);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    bool ok = true;
    json_t *copies = NULL;
    for (size_t i = 0; i < count && ok; ++i) {
        json_t *record = json_array_get(cookies, i);
        if (!json_is_object(record) || !json_is_string(json_object_get(record, "name")) ||
            !json_is_string(json_object_get(record, "domain")) ||
            !json_is_string(json_object_get(record, "path"))) {
            bs_fail(e, BS_SOURCE, "Invalid cookie records: expected an array of objects");
            ok = false;
        }
    }
    if (ok && count) {
        copies = json_deep_copy(cookies);
        if (!copies)
            ok = false;
        else
            ok = annotate_roles(copies, items, count, e);
    }
    for (size_t i = 0; i < count && ok; ++i) {
        if (!items[i].annotation)
            items[i].role = ROLE_UNCLASSIFIED;

        const json_t *record = items[i].annotation ? items[i].annotation
                                                   : json_array_get(cookies, i);
        items[i].record = record;
        items[i].order = i;
        items[i].view = bs_cookie_decode(record);
        const char *domain = bs_str(record, "domain");
        items[i].domain_key = *domain == '.' ? domain + 1 : domain;
        const char *context = json_string_value(json_object_get(record, "context"));
        items[i].context_key = context ? context : "unknown";
        items[i].same_site = json_string_value(json_object_get(record, "same_site"));
        json_t *partition = json_object_get(record, "partition");
        items[i].has_partition = partition && !json_is_null(partition);
        if (items[i].has_partition) {
            if (json_is_string(partition))
                items[i].partition = (char *)json_string_value(partition);
            else {
                items[i].partition = json_dumps(partition, JSON_COMPACT | JSON_SORT_KEYS |
                                                              JSON_ENSURE_ASCII | JSON_ENCODE_ANY);
                items[i].partition_structured = true;
                if (!items[i].partition)
                    ok = false;
            }
        }
        if (!items[i].partition)
            items[i].partition = "";
        bool hash_ok = true;
        uint64_t h = UINT64_C(14695981039346656037);
        h = hash_text(h, items[i].view.domain, true);
        h = hash_text(h, items[i].view.path, false);
        h = (h ^ (uint64_t)((int)items[i].view.host_only + 1)) * UINT64_C(1099511628211);
        h = hash_opt(h, context, false);
        h = hash_json(h, items[i].has_partition && items[i].partition[0] &&
                             json_object_get(record, "partition")
                          ? json_object_get(record, "partition")
                          : NULL,
                      &hash_ok);
        h = hash_json(h, json_object_get(record, "origin_attributes"), &hash_ok);
        items[i].chunk_scope = h;
        if (!hash_ok)
            ok = false;
        sorted[i] = &items[i];
    }
    finding_list out = {.list = ok ? json_array() : NULL};
    if (ok && !out.list)
        ok = false;
    if (ok && count > 1)
        qsort(sorted, count, sizeof *sorted, compare_items);
    /* Rule evaluation order per cookie is fixed (same-site, persistent expiry,
     * broad domain, long-lived), and cookie order is sorted metadata order.
     * Chunk-gap findings follow grouped by logical scope and base name. */
    for (size_t i = 0; i < count && ok; ++i) {
        cookie_item *item = &items[i];
        const bs_cookie_metadata *m = &item->view;
        bool sensitive = role_sensitive(item->role);
        if (item->same_site && !strcasecmp(item->same_site, "none") &&
            m->secure == BS_COOKIE_FALSE) {

            ok = append_finding(&out, "samesite-none-without-secure",
                                sensitive ? AUDIT_HIGH : AUDIT_MEDIUM,
                                sensitive ? BS_AUDIT_HIGH_SEVERITY_SCORE : 15,
                                sensitive ? "SameSite=None without Secure on a session/auth-name "
                                            "candidate; cross-site eligibility is not validated"
                                          : "SameSite=None without Secure",
                                item, now, NULL, false, 0);
        }
        if (ok && m->session_only == BS_COOKIE_FALSE && !m->has_expiry)
            ok = append_finding(&out, "persistent-without-expires",
                                sensitive ? AUDIT_HIGH : AUDIT_MEDIUM,
                                sensitive ? BS_AUDIT_HIGH_SEVERITY_SCORE : 10,
                                sensitive ? "Persistent session/auth-name candidate has no known "
                                            "expiry; lifetime is not validated"
                                          : "Persistent cookie has no known expiry",
                                item, now, NULL, false, 0);
        if (ok && m->host_only == BS_COOKIE_FALSE)
            ok = append_finding(&out, "broad-domain", sensitive ? AUDIT_MEDIUM : AUDIT_LOW,
                                sensitive ? 8 : 3,
                                sensitive ? "Domain cookie (not host-only) on a session/auth-name "
                                            "candidate is visible to matching subdomains"
                                          : "Domain cookie (not host-only) is visible to matching "
                                            "subdomains",
                                item, now, NULL, false, 0);
        if (ok && m->session_only != BS_COOKIE_TRUE && m->has_expiry &&
            m->expiry - now > BS_AUDIT_LONG_LIVED_SECONDS) {
            double days = (m->expiry - now) / 86400.0;
            if (days > 99999.0)
                days = 99999.0;
            char detail[64];
            (void)snprintf(detail, sizeof detail, "expires-in-days:%.0f", days);
            ok = append_finding(&out, "long-lived", sensitive ? AUDIT_MEDIUM : AUDIT_LOW,
                                sensitive ? 10 : 5,
                                sensitive ? "Long-lived session/auth-name candidate expires beyond "
                                            "the 180-day hygiene threshold"
                                          : "Expiry is beyond the 180-day hygiene threshold",
                                item, now, detail, false, 0);
        }
    }
    if (ok) {
        audit_ctx ctx = {.items = items,
                         .sorted = sorted,
                         .count = count,
                         .now = now,
                         .out = &out};
        ok = chunk_findings(&ctx, e);
    }
    json_t *report = NULL;
    if (ok) {
        size_t high = 0, medium = 0, low = 0;
        int raw = 0;
        for (size_t i = 0; i < json_array_size(out.list); ++i) {
            json_t *finding = json_array_get(out.list, i);
            int add = (int)json_integer_value(json_object_get(finding, "score"));
            raw = add > INT32_MAX - raw ? INT32_MAX : raw + add;
            const char *severity = bs_str(finding, "severity");
            if (!strcmp(severity, "high"))
                ++high;
            else if (!strcmp(severity, "medium"))
                ++medium;
            else
                ++low;
        }
        /* Score is a reference hygiene value: each finding subtracts its
         * severity-weighted score, and the deduction is capped per severity
         * class so one noisy cookie family cannot zero the whole report. */
        int score = 100 - raw;
        int capped = 100 - ((int)high * 20 + (int)medium * 8 + (int)low * 2);
        if (capped < 0)
            capped = 0;
        if (score > capped)
            score = capped;
        if (score < 0)
            score = 0;
        report = json_object();
        if (report) {
            bool built =
                put(report, "schema_version", json_integer(1)) &&
                put(report, "tool_version", json_string(BSESS_VERSION)) &&
                put(report, "validation",
                    json_string("static candidate hygiene only; not server validation or proof "
                                "of authentication")) &&
                put(report, "score", json_integer(score)) &&
                put(report, "count", json_integer((json_int_t)json_array_size(out.list))) &&
                put(report, "findings", out.list) &&
                put(report, "analyzed_cookies", json_integer((json_int_t)count)) &&
                put(report, "raw_score", json_integer(raw));
            if (built) {
                out.list = NULL;
                json_t *counts = json_object();
                built = counts && put(counts, "high", json_integer((json_int_t)high)) &&
                        put(counts, "medium", json_integer((json_int_t)medium)) &&
                        put(counts, "low", json_integer((json_int_t)low)) &&
                        put(report, "severity_counts", counts);
                if (!built && counts)
                    json_decref(counts);
            }
            if (built) {
                json_t *thresholds = json_object();
                built = thresholds &&
                        put(thresholds, "long_lived_days", json_integer(180)) &&
                        put(thresholds, "persistent_cap_days", json_integer(400)) &&
                        put(thresholds, "note",
                            json_string("long-lived is >180 days from now; 400 days is the "
                                        "modern browser cap for context only")) &&
                        put(report, "thresholds", thresholds);
                if (!built && thresholds)
                    json_decref(thresholds);
            }
            if (built) {
                json_t *limits = json_array();
                built = limits &&
                        json_array_append_new(
                            limits,
                            json_string("Static cookie metadata heuristics only; cookie values "
                                        "are never included in audit findings.")) == 0 &&
                        json_array_append_new(
                            limits,
                            json_string("No requests, browser launch, or profile modification "
                                        "occur; server acceptance and SameSite/request "
                                        "eligibility are not validated.")) == 0 &&
                        json_array_append_new(
                            limits,
                            json_string("Auth/session roles come from name heuristics and are not "
                                        "proof of authentication or session validity.")) == 0 &&
                        json_array_append_new(
                            limits,
                            json_string("Chunk gaps are reported from selected records only; "
                                        "missing chunks may exist outside the requested scope "
                                        "and are never assembled.")) == 0 &&
                        json_array_append_new(
                            limits,
                            json_string("One cookie/item can emit several findings; the raw "
                                        "score is a reference deduction, not a probability or "
                                        "proof of risk.")) == 0 &&
                        json_array_append_new(
                            limits,
                            json_string("A score of 100 means no selected static rule matched; "
                                        "it does not mean cookies are safe, current, or "
                                        "authenticated.")) == 0 &&
                        put(report, "limitations", limits);
                if (!built && limits)
                    json_decref(limits);
            }
            if (!built) {
                json_decref(report);
                report = NULL;
            }
        }
        if (!report)
            ok = false;
    }
    if (!ok && !e->code)
        bs_fail(e, BS_IO, "Out of memory");
    json_decref(out.list);
    free_items(items, count);
    json_decref(copies);
    free(sorted);
    free(items);
    return ok ? report : NULL;
}

json_t *bs_audit_ndjson_objects(const json_t *report, bs_error *e)
{
    if (!json_is_object(report) || !json_is_array(json_object_get(report, "findings"))) {
        bs_fail(e, BS_SOURCE, "Invalid audit report");
        return NULL;
    }
    json_t *findings = json_object_get(report, "findings");
    json_t *lines = json_array();
    if (!lines) {
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    json_int_t count = (json_int_t)json_array_size(findings);
    size_t i;
    json_t *finding;
    json_array_foreach(findings, i, finding)
    {
        json_t *line = json_object();
        bool ok = line && put(line, "schema_version", json_integer(1)) &&
                  put(line, "kind", json_string("audit-finding")) &&
                  put(line, "finding", json_deep_copy(finding)) &&
                  put(line, "count", json_integer(count));
        if (ok)
            ok = json_array_append_new(lines, line) == 0;
        else if (line)
            json_decref(line);
        if (!ok) {
            json_decref(lines);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
    }
    json_t *summary = json_object();
    bool ok = summary && put(summary, "schema_version", json_integer(1)) &&
              put(summary, "kind", json_string("audit-summary"));
    const char *keys[] = {"score",     "count",     "validation",      "thresholds",
                          "limitations", "analyzed_cookies", "severity_counts"};
    for (size_t k = 0; ok && k < sizeof keys / sizeof keys[0]; ++k)
        if (json_object_get(report, keys[k]))
            ok = put(summary, keys[k], json_deep_copy(json_object_get(report, keys[k])));
    if (ok)
        ok = json_array_append_new(lines, summary) == 0;
    else if (summary)
        json_decref(summary);
    if (!ok) {
        json_decref(lines);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    return lines;
}
