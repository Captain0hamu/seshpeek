#include "bsess.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bs_cookie_flag flag(const json_t *record, const char *key)
{
    json_t *v = json_object_get(record, key);
    return json_is_true(v) ? BS_COOKIE_TRUE : json_is_false(v) ? BS_COOKIE_FALSE : BS_COOKIE_UNKNOWN;
}

bs_cookie_metadata bs_cookie_decode(const json_t *record)
{
    json_t *expiry = json_object_get(record, "expires");
    return (bs_cookie_metadata){
        .name = bs_str(record, "name"), .domain = bs_str(record, "domain"),
        .path = bs_str(record, "path"),
        .context = json_string_value(json_object_get(record, "context")),
        .host_only = flag(record, "host_only"), .secure = flag(record, "secure"),
        .session_only = flag(record, "session_only"),
        .has_expiry = json_is_number(expiry), .expiry = json_number_value(expiry)};
}

static const char *strip_dot(const char *s)
{
    return s && *s == '.' ? s + 1 : s;
}

static bool json_value_equal(const json_t *record, const char *key, const json_t *other)
{
    json_t *a = json_object_get(record, key);
    json_t *b = json_object_get(other, key);
    if (!a && !b)
        return true;
    return json_equal(a, b) != 0;
}

/* Two records collide only inside the same logical cookie scope. */
static bool same_scope(const json_t *a, const json_t *b)
{
    if (!json_is_string(json_object_get(a, "name")) ||
        !json_is_string(json_object_get(b, "name")) ||
        strcmp(bs_str(a, "name"), bs_str(b, "name")))
        return false;
    if (strcasecmp(strip_dot(bs_str(a, "domain")), strip_dot(bs_str(b, "domain"))))
        return false;
    if (strcmp(bs_str(a, "path"), bs_str(b, "path")))
        return false;
    if (flag(a, "host_only") != flag(b, "host_only"))
        return false;
    const char *ac = json_string_value(json_object_get(a, "context"));
    const char *bc = json_string_value(json_object_get(b, "context"));
    if ((ac && bc && strcmp(ac, bc)) || (!ac != !bc))
        return false;
    return json_value_equal(a, "partition", b) && json_value_equal(a, "origin_attributes", b);
}

static uint64_t hash_bytes(uint64_t h, const void *data, size_t size)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < size; ++i) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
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

static uint64_t hash_json_value(uint64_t h, const json_t *value, bool *ok)
{
    if (!value) {
        return (h ^ UINT64_C(3)) * UINT64_C(1099511628211);
    }
    if (json_is_null(value)) {
        return (h ^ UINT64_C(4)) * UINT64_C(1099511628211);
    }
    char *text = json_dumps(value, JSON_COMPACT | JSON_SORT_KEYS | JSON_ENSURE_ASCII |
                                       JSON_ENCODE_ANY);
    if (!text) {
        *ok = false;
        return h;
    }
    h = (h ^ UINT64_C(5)) * UINT64_C(1099511628211);
    h = hash_bytes(h, text, strlen(text));
    free(text);
    return h;
}

/* A stable hash over the same fields same_scope compares. */
static uint64_t scope_hash(const json_t *record, bool *ok)
{
    uint64_t h = UINT64_C(14695981039346656037);
    h = hash_text(h, bs_str(record, "name"), false);
    h = hash_text(h, strip_dot(bs_str(record, "domain")), true);
    h = hash_text(h, bs_str(record, "path"), false);
    h = (h ^ (uint64_t)(flag(record, "host_only") + 1)) * UINT64_C(1099511628211);
    const char *context = json_string_value(json_object_get(record, "context"));
    if (context)
        h = hash_text(h, context, false);
    else
        h = (h ^ UINT64_C(6)) * UINT64_C(1099511628211);
    h = hash_json_value(h, json_object_get(record, "partition"), ok);
    h = hash_json_value(h, json_object_get(record, "origin_attributes"), ok);
    return h;
}

typedef struct {
    bool present;
    double value;
} stamp;

static stamp record_stamp(const json_t *record, const char *key)
{
    json_t *v = json_object_get(record, key);
    return json_is_number(v) ? (stamp){true, json_number_value(v)} : (stamp){false, 0};
}

/* Compare creation_utc first, then last_accessed. Positive: a is newer. */
static int recency_compare(const json_t *a, const json_t *b)
{
    static const char *keys[] = {"creation_utc", "last_accessed"};
    for (size_t i = 0; i < sizeof keys / sizeof *keys; ++i) {
        stamp sa = record_stamp(a, keys[i]), sb = record_stamp(b, keys[i]);
        if (sa.present != sb.present)
            return sa.present ? 1 : -1;
        if (sa.present && sa.value != sb.value)
            return sa.value > sb.value ? 1 : -1;
    }
    return 0;
}

static void warn_field(const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x20 || *p == 0x7f)
            fprintf(stderr, "\\x%02x", (unsigned)*p);
        else
            fputc(*p, stderr);
    }
}

static void warn_duplicate(const json_t *kept, const json_t *discarded)
{
    fputs(BS_APP_NAME ": warning: duplicate cookie scope; keeping newest record: name=", stderr);
    warn_field(bs_str(kept, "name"));
    fputs(" domain=", stderr);
    warn_field(bs_str(kept, "domain"));
    fputs(" path=", stderr);
    warn_field(bs_str(kept, "path"));
    fputs(" replaced_creation=", stderr);
    json_t *creation = json_object_get(discarded, "creation_utc");
    if (json_is_number(creation))
        fprintf(stderr, "%.6f", json_number_value(creation));
    else
        fputs("unknown", stderr);
    fputc('\n', stderr);
}

typedef struct {
    json_t *record;
    size_t input_order;
} ordered_cookie;

static int compare_cookie_order(const void *left, const void *right)
{
    const ordered_cookie *a = left, *b = right;
    size_t al = strlen(bs_str(a->record, "path"));
    size_t bl = strlen(bs_str(b->record, "path"));
    if (al != bl)
        return al > bl ? -1 : 1; /* RFC 6265 section 5.4: longer paths first. */
    json_t *ac = json_object_get(a->record, "creation_utc");
    json_t *bc = json_object_get(b->record, "creation_utc");
    if (json_is_number(ac) && json_is_number(bc)) {
        double av = json_number_value(ac), bv = json_number_value(bc);
        if (av != bv)
            return av < bv ? -1 : 1; /* Earlier creation time first on a path tie. */
    }
    return a->input_order < b->input_order ? -1 : a->input_order > b->input_order;
}

json_t *bs_cookie_select(const json_t *records, const bs_cookie_query *query, double now, bs_error *e)
{
    if (!json_is_array(records)) {
        bs_fail(e, BS_SOURCE, "Invalid cookie records: expected an array of objects");
        return NULL;
    }
    size_t total = json_array_size(records);
    if (total > SIZE_MAX / 4) {
        bs_fail(e, BS_IO, "Too many cookie records");
        return NULL;
    }
    json_t **winners = calloc(total ? total : 1, sizeof *winners);
    size_t capacity = 1;
    while (capacity < total * 2 + 1)
        capacity <<= 1;
    size_t *slots = malloc(capacity * sizeof *slots);
    if (!winners || !slots) {
        free(winners);
        free(slots);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    for (size_t j = 0; j < capacity; ++j)
        slots[j] = SIZE_MAX;
    size_t winner_count = 0;
    json_t *record;
    size_t i;
    json_array_foreach(records, i, record) {
        if (!json_is_object(record)) {
            free(slots);
            free(winners);
            bs_fail(e, BS_SOURCE, "Invalid cookie records: expected an array of objects");
            return NULL;
        }
        bs_cookie_metadata view = bs_cookie_decode(record);
        if (!bs_cookie_applies(&view, query, now))
            continue;
        bool hash_ok = true;
        uint64_t hash = scope_hash(record, &hash_ok);
        if (!hash_ok) {
            free(slots);
            free(winners);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
        size_t slot = (size_t)hash & (capacity - 1);
        size_t match = SIZE_MAX;
        while (slots[slot] != SIZE_MAX) {
            size_t candidate = slots[slot];
            if (same_scope(winners[candidate], record)) {
                match = candidate;
                break;
            }
            slot = (slot + 1) & (capacity - 1);
        }
        if (match != SIZE_MAX) {
            json_t *old = winners[match];
            if (recency_compare(record, old) > 0) {
                winners[match] = record;
                warn_duplicate(record, old);
            } else
                warn_duplicate(old, record);
        } else {
            winners[winner_count] = record;
            slots[slot] = winner_count;
            ++winner_count;
        }
    }
    free(slots);
    ordered_cookie *order = calloc(winner_count ? winner_count : 1, sizeof *order);
    if (!order) {
        free(winners);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    for (size_t j = 0; j < winner_count; ++j)
        order[j] = (ordered_cookie){winners[j], j};
    qsort(order, winner_count, sizeof *order, compare_cookie_order);
    json_t *selected = json_array();
    if (!selected) {
        free(order);
        free(winners);
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    for (size_t j = 0; j < winner_count; ++j) {
        if (json_array_append(selected, order[j].record)) {
            free(order);
            free(winners);
            json_decref(selected);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
    }
    free(order);
    free(winners);
    return selected;
}
