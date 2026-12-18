#include "bsess.h"
#include "default_patterns.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef BS_COOKIE_WRAP_ALLOCATIONS
static bool fail_native;
static size_t native_allocations, native_fail_at;
void *__real_malloc(size_t n);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *p, size_t n);
char *__real_strdup(const char *s);
static bool native_failure(void)
{
    return fail_native && ++native_allocations == native_fail_at;
}
void *__wrap_malloc(size_t n)
{
    return native_failure() ? NULL : __real_malloc(n);
}
void *__wrap_calloc(size_t count, size_t size)
{
    return native_failure() ? NULL : __real_calloc(count, size);
}
void *__wrap_realloc(void *p, size_t n)
{
    return native_failure() ? NULL : __real_realloc(p, n);
}
char *__wrap_strdup(const char *s)
{
    return native_failure() ? NULL : __real_strdup(s);
}
#endif

static void core(void)
{
    bs_url url = {"https", "sub.example.test", "/app/page"};
    bs_cookie_query q = {&url, "01", "sid", false};
    bs_cookie_metadata c = {.name = "sid", .domain = ".EXAMPLE.test", .path = "/app",
        .context = "1", .host_only = BS_COOKIE_TRUE, .secure = BS_COOKIE_TRUE,
        .session_only = BS_COOKIE_FALSE, .has_expiry = true, .expiry = 10.5};
    assert(bs_cookie_applies(&c, &q, 10.25));
    assert(!bs_cookie_applies(&c, &q, 10.5));
    c.session_only = BS_COOKIE_TRUE;
    assert(bs_cookie_applies(&c, &q, 20));
    c.session_only = BS_COOKIE_UNKNOWN;
    c.expiry = -0.5;
    assert(bs_cookie_applies(&c, &q, -1));
    assert(!bs_cookie_applies(&c, &q, 0));
    c.has_expiry = false;
    url.scheme = "http";
    assert(!bs_cookie_applies(&c, &q, 0));
    c.secure = BS_COOKIE_UNKNOWN;
    assert(bs_cookie_applies(&c, &q, 0));
    c.secure = BS_COOKIE_FALSE;
    c.domain = "example.test";
    assert(!bs_cookie_applies(&c, &q, 0));
    c.host_only = BS_COOKIE_UNKNOWN;
    assert(!bs_cookie_applies(&c, &q, 0));
    c.host_only = BS_COOKIE_FALSE;
    assert(bs_cookie_applies(&c, &q, 0));
    url.host = "notexample.test";
    assert(!bs_cookie_applies(&c, &q, 0));
    url.host = "EXAMPLE.test";
    c.host_only = BS_COOKIE_TRUE;
    assert(bs_cookie_applies(&c, &q, 0));
    url.path = "/application";
    assert(!bs_cookie_applies(&c, &q, 0));
    url.path = "/app";
    assert(bs_cookie_applies(&c, &q, 0));
    c.path = "/app/";
    assert(!bs_cookie_applies(&c, &q, 0));
    url.path = "/app/page";
    assert(bs_cookie_applies(&c, &q, 0));
    c.path = "";
    c.context = NULL;
    assert(bs_cookie_applies(&c, &q, 0));
    c.context = "";
    assert(!bs_cookie_applies(&c, &q, 0));
    q.context = "";
    assert(bs_cookie_applies(&c, &q, 0));
    q.context = "184467440737095516160";
    c.context = q.context; /* Exact equality precedes numeric overflow. */
    assert(bs_cookie_applies(&c, &q, 0));
    c.context = "0184467440737095516160";
    assert(!bs_cookie_applies(&c, &q, 0));
    q.context = "1";
    c.context = "1x";
    assert(!bs_cookie_applies(&c, &q, 0));
    c.context = "+1";
    assert(!bs_cookie_applies(&c, &q, 0));
    q.context = NULL;
    q.exact_name = "SID";
    assert(!bs_cookie_applies(&c, &q, 0));
    q.exact_name = NULL;
    assert(bs_cookie_applies(&c, &q, 0));
}

static size_t allocations, fail_at;
static void *fail_alloc(size_t n)
{
    return ++allocations == fail_at ? NULL : malloc(n);
}

static void boundary(void)
{
    json_t *input = json_loads("[{\"name\":\"sid\",\"domain\":\"example.test\","
        "\"path\":false,\"secure\":1,\"session_only\":1,\"expires\":true,"
        "\"context\":42,\"extra\":{\"arbitrary\":[1,null,\"kept\"]}},"
        "{\"name\":\"skip\",\"domain\":\"other.test\"},"
        "{\"name\":\"sessionid\",\"domain\":\"example.test\",\"context\":null},"
        "{\"name\":\"empty\",\"domain\":\"example.test\",\"context\":\"\"}]", 0, NULL);
    assert(input);
    json_t *snapshot = json_deep_copy(input);
    bs_url url = {"http", "example.test", "/"};
    bs_cookie_query q = {&url, "0", NULL, false};
    bs_cookie_metadata c = bs_cookie_decode(json_array_get(input, 0));
    assert(!strcmp(c.path, "") && !c.context && !c.has_expiry);
    assert(c.secure == BS_COOKIE_UNKNOWN && c.session_only == BS_COOKIE_UNKNOWN);
    assert(c.host_only == BS_COOKIE_UNKNOWN);
    json_t *typed = json_loads("{\"name\":false,\"domain\":null,\"path\":null,"
        "\"context\":\"\",\"host_only\":false,\"secure\":true,\"session_only\":false,"
        "\"expires\":-0.25}", 0, NULL);
    assert(typed);
    bs_cookie_metadata decoded = bs_cookie_decode(typed);
    assert(!*decoded.name && !*decoded.domain && !*decoded.path);
    assert(decoded.context && !*decoded.context);
    assert(decoded.host_only == BS_COOKIE_FALSE && decoded.secure == BS_COOKIE_TRUE &&
           decoded.session_only == BS_COOKIE_FALSE && decoded.has_expiry && decoded.expiry == -0.25);
    json_decref(typed);
    decoded = bs_cookie_decode(NULL);
    assert(!*decoded.name && !*decoded.domain && !*decoded.path && !decoded.context &&
           !decoded.has_expiry && decoded.host_only == BS_COOKIE_UNKNOWN &&
           decoded.secure == BS_COOKIE_UNKNOWN && decoded.session_only == BS_COOKIE_UNKNOWN);
    bs_error e = {0};
    json_t *selected = bs_cookie_select(input, &q, 0, &e);
    assert(selected && json_array_size(selected) == 2);
    assert(json_array_get(selected, 0) == json_array_get(input, 0));
    assert(json_array_get(selected, 1) == json_array_get(input, 2));
    assert(json_equal(input, snapshot));
    json_decref(selected);
    q.exact_name = "sessionid";
    selected = bs_cookie_select(input, &q, 0, &e);
    assert(selected && json_array_size(selected) == 1);
    json_decref(selected);
    q.exact_name = NULL;
    size_t failures = 0;
    for (size_t n = 1; n < 100; n++) {
        allocations = 0;
        fail_at = n;
        json_set_alloc_funcs(fail_alloc, free);
        selected = bs_cookie_select(input, &q, 0, &e);
        json_set_alloc_funcs(malloc, free);
        assert(json_equal(input, snapshot));
        if (!selected) {
            assert(e.code == BS_IO);
            failures++;
        }
        json_decref(selected);
        if (allocations < n)
            break;
    }
    assert(failures > 0);
    json_t *invalid = json_pack("[i]", 1);
    assert(!bs_cookie_select(invalid, &q, 0, &e) && e.code == BS_SOURCE);
    json_decref(invalid);
    json_decref(snapshot);
    json_decref(input);
}

static void session_selection(void)
{
    json_t *original = json_loads("[{\"name\":\"unknown\",\"role\":\"session\"},"
        "{\"name\":\"sessionid\",\"role\":\"unclassified\",\"extra\":[1,2]}]", 0, NULL);
    assert(original);
    bs_options o = {.fetch = true};
    /* Skip parser allocation recovery; sweep every staged JSON allocation. */
    allocations = 0;
    fail_at = SIZE_MAX;
    json_set_alloc_funcs(fail_alloc, free);
    json_t *rules = json_loadb((const char *)bs_default_patterns, sizeof bs_default_patterns,
                               JSON_REJECT_DUPLICATES, NULL);
    size_t parser_allocations = allocations;
    json_set_alloc_funcs(malloc, free);
    assert(rules);
    json_decref(rules);
    size_t failures = 0;
    for (size_t n = parser_allocations + 1; n < 20000; n++) {
        json_t *records = json_deep_copy(original), *alias = records;
        json_incref(alias);
        allocations = 0;
        fail_at = n;
        json_set_alloc_funcs(fail_alloc, free);
        bs_error e = {0};
        json_t *bundles = bs_session_select(&records, &o, &e);
        json_set_alloc_funcs(malloc, free);
        assert(json_equal(alias, original));
        if (!bundles) {
            assert(e.code == BS_IO && records == alias);
            failures++;
        } else {
            assert(json_array_size(records) == 1);
            assert(!strcmp(bs_str(json_array_get(records, 0), "name"), "sessionid"));
            assert(json_equal(json_object_get(json_array_get(records, 0), "extra"),
                              json_object_get(json_array_get(original, 1), "extra")));
            assert(json_array_get(json_object_get(json_array_get(bundles, 0),
                                                  "authentication"), 0) == json_array_get(records, 0));
        }
        json_decref(alias);
        json_decref(records);
        json_decref(bundles);
        if (allocations < n)
            break;
        assert(n < 19999);
    }
    assert(failures > 20);
#ifdef BS_COOKIE_WRAP_ALLOCATIONS
    /* Jansson's parser allocator remains outside the native failure sweep. */
    json_set_alloc_funcs(__real_malloc, free);
    failures = 0;
    for (size_t n = 1; n < 20000; n++) {
        json_t *records = json_deep_copy(original), *alias = records;
        assert(records);
        json_incref(alias);
        native_allocations = 0;
        native_fail_at = n;
        fail_native = true;
        bs_error error = {0};
        json_t *bundles = bs_session_select(&records, &o, &error);
        fail_native = false;
        assert(json_equal(alias, original));
        if (!bundles) {
            assert(error.code == BS_IO && records == alias);
            failures++;
        } else
            assert(json_array_size(records) == 1);
        json_decref(alias);
        json_decref(records);
        json_decref(bundles);
        if (native_allocations < n)
            break;
        assert(n < 19999);
    }
    json_set_alloc_funcs(malloc, free);
    assert(failures > 20);
#endif
    bs_error e = {0};
    json_t *records = json_deep_copy(original);
    json_t *bundles = bs_session_bundles(records, &o, &e);
    assert(bundles && json_array_size(records) == 2); /* Public API is unchanged. */
    json_decref(bundles);
    json_decref(records);
    json_decref(original);
}


static void rfc6265(void)
{
    bs_url url = {"https", "sub.example.test", "/app/page"};
    bs_cookie_query q = {&url, "0", NULL, false};
    bs_cookie_metadata c = {.name = "sid", .domain = "example.test", .path = "/app",
        .context = "0", .host_only = BS_COOKIE_TRUE, .secure = BS_COOKIE_FALSE,
        .session_only = BS_COOKIE_TRUE, .has_expiry = false};
    /* host-only requires the exact host; a domain cookie matches suffixes. */
    assert(!bs_cookie_applies(&c, &q, 0));
    url.host = "example.test";
    assert(bs_cookie_applies(&c, &q, 0));
    c.domain = ".example.test";
    c.host_only = BS_COOKIE_FALSE;
    url.host = "sub.example.test";
    assert(bs_cookie_applies(&c, &q, 0));
    url.host = "a.b.example.test";
    assert(bs_cookie_applies(&c, &q, 0));
    url.host = "notexample.test";
    assert(!bs_cookie_applies(&c, &q, 0));
    /* Legacy leading-dot storage without host_only is a domain cookie. */
    c.domain = ".EXAMPLE.test";
    c.host_only = BS_COOKIE_UNKNOWN;
    url.host = "sub.example.test";
    assert(bs_cookie_applies(&c, &q, 0));
    /* IP hosts match identically and never by suffix. */
    url.path = "/";
    c.path = "/";
    url.host = "127.0.0.1";
    c.domain = "127.0.0.1";
    c.host_only = BS_COOKIE_FALSE;
    assert(bs_cookie_applies(&c, &q, 0));
    url.host = "127.0.0.1";
    c.domain = "0.0.1";
    assert(!bs_cookie_applies(&c, &q, 0));
    url.host = "::1";
    c.domain = "::1";
    assert(bs_cookie_applies(&c, &q, 0));
    c.domain = "1";
    assert(!bs_cookie_applies(&c, &q, 0));
    /* Path-match is a segment-aware prefix match. */
    url.host = "example.test";
    c.domain = "example.test";
    c.host_only = BS_COOKIE_TRUE;
    c.path = "/app";
    url.path = "/app/page";
    assert(bs_cookie_applies(&c, &q, 0));
    url.path = "/app";
    assert(bs_cookie_applies(&c, &q, 0));
    url.path = "/app/";
    assert(bs_cookie_applies(&c, &q, 0));
    url.path = "/apple";
    assert(!bs_cookie_applies(&c, &q, 0));
    url.path = "/application";
    assert(!bs_cookie_applies(&c, &q, 0));
    c.path = "/app/";
    url.path = "/app";
    assert(!bs_cookie_applies(&c, &q, 0));
    url.path = "/app/page";
    assert(bs_cookie_applies(&c, &q, 0));
    c.path = "/";
    url.path = "/anything";
    assert(bs_cookie_applies(&c, &q, 0));
    c.path = "";
    url.path = "/app/page";
    assert(bs_cookie_applies(&c, &q, 0));
    url.path = "relative";
    assert(!bs_cookie_applies(&c, &q, 0));
    c.path = "/";
    /* Secure cookies require HTTPS; expiry is excluded unless requested. */
    url.path = "/";
    url.scheme = "http";
    c.secure = BS_COOKIE_TRUE;
    assert(!bs_cookie_applies(&c, &q, 0));
    url.scheme = "https";
    assert(bs_cookie_applies(&c, &q, 0));
    c.secure = BS_COOKIE_FALSE;
    c.session_only = BS_COOKIE_FALSE;
    c.has_expiry = true;
    c.expiry = 100;
    assert(bs_cookie_applies(&c, &q, 99));
    assert(!bs_cookie_applies(&c, &q, 100));
    q.include_expired = true;
    assert(bs_cookie_applies(&c, &q, 100));
    q.include_expired = false;
    c.session_only = BS_COOKIE_TRUE;
    assert(bs_cookie_applies(&c, &q, 200));

    /* Duplicate resolution: newest creation_utc, then last_accessed, per scope. */
    json_t *records = json_loads(
        "["
        "{\"name\":\"sid\",\"domain\":\"example.test\",\"path\":\"/\",\"context\":\"0\","
        "\"host_only\":true,\"session_only\":true,\"creation_utc\":100,"
        "\"last_accessed\":999,\"value\":\"A\"},"
        "{\"name\":\"sid\",\"domain\":\"example.test\",\"path\":\"/\",\"context\":\"0\","
        "\"host_only\":true,\"session_only\":true,\"creation_utc\":200,"
        "\"last_accessed\":1,\"value\":\"B\"},"
        "{\"name\":\"sid\",\"domain\":\"example.test\",\"path\":\"/\",\"context\":\"0\","
        "\"host_only\":true,\"session_only\":true,\"creation_utc\":200,"
        "\"last_accessed\":5,\"value\":\"C\"},"
        "{\"name\":\"sid\",\"domain\":\"example.test\",\"path\":\"/app\",\"context\":\"0\","
        "\"host_only\":true,\"session_only\":true,\"creation_utc\":50,\"value\":\"D\"},"
        "{\"name\":\"sid\",\"domain\":\".example.test\",\"path\":\"/\",\"context\":\"0\","
        "\"host_only\":false,\"session_only\":true,\"creation_utc\":60,\"value\":\"E\"},"
        "{\"name\":\"sid\",\"domain\":\"example.test\",\"path\":\"/\",\"context\":\"2\","
        "\"host_only\":true,\"session_only\":true,\"creation_utc\":70,\"value\":\"F\"},"
        "{\"name\":\"sid\",\"domain\":\"example.test\",\"path\":\"/\",\"context\":\"0\","
        "\"host_only\":true,\"session_only\":true,\"creation_utc\":80,"
        "\"partition\":{\"top_frame_site_key\":\"x\"},\"value\":\"G\"}"
        "]", 0, NULL);
    assert(records);
    url = (bs_url){"https", "example.test", "/app/page"};
    q = (bs_cookie_query){&url, "0", NULL, false};
    bs_error e = {0};
    json_t *selected = bs_cookie_select(records, &q, 0, &e);
    assert(selected && json_array_size(selected) == 4);
    const char *order[] = {"D", "E", "G", "C"};
    for (size_t i = 0; i < 4; ++i)
        assert(!strcmp(bs_str(json_array_get(selected, i), "value"), order[i]));
    json_decref(selected);
    json_decref(records);

    /* Persistent expired and session cookies are distinct. */
    json_t *lifetimes = json_loads(
        "[{\"name\":\"persistent\",\"domain\":\"example.test\",\"path\":\"/\","
        "\"context\":\"0\",\"host_only\":true,\"session_only\":false,\"expires\":5},"
        "{\"name\":\"session\",\"domain\":\"example.test\",\"path\":\"/\","
        "\"context\":\"0\",\"host_only\":true,\"session_only\":true,\"expires\":5}]", 0, NULL);
    assert(lifetimes);
    q = (bs_cookie_query){&url, "0", NULL, false};
    selected = bs_cookie_select(lifetimes, &q, 10, &e);
    assert(selected && json_array_size(selected) == 1);
    assert(!strcmp(bs_str(json_array_get(selected, 0), "name"), "session"));
    json_decref(selected);
    q.include_expired = true;
    selected = bs_cookie_select(lifetimes, &q, 10, &e);
    assert(selected && json_array_size(selected) == 2);
    json_decref(selected);
    json_decref(lifetimes);
}

int main(void)
{
    core();
    boundary();
    rfc6265();
    session_selection();
    return 0;
}
