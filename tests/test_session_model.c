#include "bsess.h"
#include "bsess_session.h"
#include "default_patterns.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static size_t allocation, fail_at;
#ifdef BS_SESSION_WRAP_ALLOCATIONS
static bool fail_native;
static size_t native_allocation, native_fail_at;
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
char *__real_strdup(const char *text);
static bool native_failure(void)
{
    return fail_native && ++native_allocation == native_fail_at;
}
void *__wrap_malloc(size_t size)
{
    return native_failure() ? NULL : __real_malloc(size);
}
void *__wrap_calloc(size_t count, size_t size)
{
    return native_failure() ? NULL : __real_calloc(count, size);
}
void *__wrap_realloc(void *pointer, size_t size)
{
    return native_failure() ? NULL : __real_realloc(pointer, size);
}
char *__wrap_strdup(const char *text)
{
    return native_failure() ? NULL : __real_strdup(text);
}
#endif

static void *failing_alloc(size_t size)
{
    return ++allocation == fail_at ? NULL : malloc(size);
}

static void core_tests(void)
{
    char *auth[] = {"token"}, *csrf[] = {"token", "csrf"}, *generic_names[] = {"SID"};
    bs_session_framework frameworks[] = {
        {.names = {auth, 1}, .chunked = true},
        {.csrf_names = {csrf, 2}}
    };
    bs_session_generic generic[] = {
        {BS_ROLE_ACCESS_TOKEN, {generic_names, 1}},
        {BS_ROLE_SESSION, {generic_names, 1}}
    };
    bs_session_rules rules = {.frameworks = frameworks, .framework_count = 2,
                               .generic = generic, .generic_count = 2};
    bs_session_cookie input[] = {
        {.metadata = {.name = "token", .domain = "a", .path = "/"}, .chunk_base = ""},
        {.metadata = {.name = "token.2", .domain = "a", .path = "/"}, .chunk_base = ""},
        {.metadata = {.name = "__hOsT-sid", .domain = "a", .path = "/"}, .chunk_base = ""},
        {.metadata = {.name = "unknown", .domain = "a", .path = "/"}, .chunk_base = ""},
        {.metadata = {.name = "token", .domain = "a", .path = "/else"}, .chunk_base = ""}
    };
    bs_session_model model;
    assert(bs_session_classify(&rules, input, 5, false, &model));
    assert(model.group_count == 1);
    assert(model.cookies[0].role == BS_ROLE_CSRF); /* Last framework wins. */
    assert(model.cookies[0].hint_count == 2);
    assert(model.cookies[0].hints[0] == 0 && model.cookies[0].hints[1] == 1);
    assert(model.cookies[1].role == BS_ROLE_SESSION && model.cookies[1].chunk_index == 2);
    assert(!strcmp(model.cookies[1].chunk_base, "token"));
    assert(model.cookies[2].role == BS_ROLE_ACCESS_TOKEN); /* First generic wins. */
    assert(model.cookies[2].evidence == BS_EVIDENCE_GENERIC);
    assert(model.cookies[3].role == BS_ROLE_UNCLASSIFIED);
    assert(model.groups[0].warning_count == 3);
    assert(model.groups[0].warnings[1] == BS_WARNING_DUPLICATE);
    assert(model.groups[0].warnings[2] == BS_WARNING_CHUNK);
    assert(!input[1].has_chunk && !*input[1].chunk_base);
    bs_session_model_clear(&model);
    assert(bs_session_classify(&rules, input, 5, true, &model));
    assert(model.cookies[3].group == SIZE_MAX);
    bs_session_model_clear(&model);
    /* Missing does not match missing. A subsequent null matches the first
     * group's normalized null, preserving the historical adapter behavior. */
    input[0].scope[0] = input[1].scope[0] = SIZE_MAX;
    assert(bs_session_classify(&rules, input, 3, false, &model));
    assert(model.group_count == 2 && model.cookies[2].group == 0);
    bs_session_model_clear(&model);
    assert(bs_session_classify(&rules, NULL, 0, false, &model));
    bs_session_model_clear(&model);
    /* Overflow must fail before touching the borrowed input. */
    volatile size_t impossible = SIZE_MAX;
    assert(!bs_session_classify(&rules, NULL, impossible, false, &model));
    assert(!model.cookies && !model.groups && !model.cookie_count);
    bs_session_model_clear(&model);
}

static void allocation_tests(void)
{
    json_t *original = json_loads("[{\"name\":\"authjs.session-token.2\","
        "\"context\":null,\"origin_attributes\":{},\"partition\":null},"
        "{\"name\":\"sessionid\",\"context\":null,\"origin_attributes\":{},"
        "\"partition\":null},{\"name\":\"sessionid\",\"context\":null,"
        "\"origin_attributes\":{},\"partition\":null}]", 0, NULL);
    assert(original);
    bs_options options = {0};
    /* Exercise our adapter, not allocation recovery inside Jansson's lexer.
     * Count its allocations using the exact embedded bytes before arming the
     * failpoint. External parser OOM behavior is outside this core harness. */
    allocation = 0;
    fail_at = SIZE_MAX;
    json_set_alloc_funcs(failing_alloc, free);
    json_t *parsed = json_loadb((const char *)bs_default_patterns, sizeof bs_default_patterns,
                                JSON_REJECT_DUPLICATES, NULL);
    size_t parser_allocations = allocation;
    json_set_alloc_funcs(malloc, free);
    assert(parsed);
    json_decref(parsed);
    size_t failures = 0;
    for (size_t n = parser_allocations + 1; n < 20000; n++) {
        json_t *cookies = json_deep_copy(original);
        assert(cookies);
        allocation = 0;
        fail_at = n;
        json_set_alloc_funcs(failing_alloc, free);
        bs_error error = {0};
        json_t *bundles = bs_session_bundles(cookies, &options, &error);
        json_set_alloc_funcs(malloc, free);
        if (!bundles) {
            failures++;
            assert(error.code && json_equal(cookies, original));
        } else {
            assert(!strcmp(bs_str(json_array_get(cookies, 0), "role"), "session"));
            assert(json_array_get(json_object_get(json_array_get(bundles, 0),
                                                   "authentication"), 0) ==
                   json_array_get(cookies, 0));
        }
        json_decref(bundles);
        json_decref(cookies);
        if (allocation < n)
            break;
        assert(n < 19999);
    }
    assert(failures > 100);
    printf("JSON construction allocation failures checked: %zu\n", failures);
#ifdef BS_SESSION_WRAP_ALLOCATIONS
    size_t native_failures = 0;
    /* Keep Jansson's indirect allocator outside the linker-wrapped native
     * allocation sweep, including the parser described above. */
    json_set_alloc_funcs(__real_malloc, free);
    for (size_t n = 1; n < 20000; n++) {
        json_t *cookies = json_deep_copy(original);
        assert(cookies);
        native_allocation = 0;
        native_fail_at = n;
        fail_native = true;
        bs_error error = {0};
        json_t *bundles = bs_session_bundles(cookies, &options, &error);
        fail_native = false;
        if (!bundles) {
            native_failures++;
            assert(error.code == BS_IO && json_equal(cookies, original));
        }
        json_decref(bundles);
        json_decref(cookies);
        if (native_allocation < n)
            break;
        assert(n < 19999);
    }
    assert(native_failures > 50);
    printf("Native model/rules allocation failures checked: %zu\n", native_failures);
#endif
    json_decref(original);
}

static void invalid_record_tests(void)
{
    const char *inputs[] = {"{}", "null", "3", "[3]", "[null]", "[{},[]]"};
    bs_options options = {0};
    for (size_t i = 0; i < sizeof inputs / sizeof *inputs; i++) {
        json_t *cookies = json_loads(inputs[i], JSON_DECODE_ANY, NULL);
        assert(cookies);
        json_t *before = json_deep_copy(cookies);
        assert(before);
        bs_error error = {0};
        assert(!bs_session_bundles(cookies, &options, &error));
        assert(error.code == BS_SOURCE);
        assert(!strcmp(error.message,
                       "Invalid session cookie records: expected an array of objects"));
        assert(json_equal(cookies, before));
        json_decref(before);
        json_decref(cookies);
    }
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        core_tests();
        invalid_record_tests();
        allocation_tests();
        puts("session core and JSON allocation rollback PASS");
        return 0;
    }
    assert(argc == 4);
    json_t *cookies = json_load_file(argv[1], JSON_REJECT_DUPLICATES, NULL);
    assert(cookies);
    bs_options options = {.patterns = strcmp(argv[2], "-") ? argv[2] : NULL,
                           .fetch = !strcmp(argv[3], "fetch")};
    bs_error error = {0};
    json_t *bundles = bs_session_bundles(cookies, &options, &error);
    json_t *output = json_pack("{s:O,s:O,s:i}", "cookies", cookies,
                               "bundles", bundles ? bundles : json_null(), "error", error.code);
    assert(output);
    char *text = json_dumps(output, JSON_COMPACT);
    assert(text);
    puts(text);
    free(text);
    json_decref(output);
    json_decref(bundles);
    json_decref(cookies);
    return 0;
}
