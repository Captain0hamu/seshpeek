// Synthetic session adapter compatibility tests; no browser/profile access.
#include "harness.hpp"

using namespace bs_test;

namespace {

std::string model_binary() {
    if (binary_path().empty())
        throw Failure(__FILE__, __LINE__, "test-session-model binary argument missing");
    return binary_path();
}

Json run_model(const std::string& cookies, const std::string* rules = nullptr,
               bool fetch = false) {
    TempDir temp("bs-session-model-");
    fs::path records = temp / "cookies.json";
    write_file(records, cookies);
    std::string patterns = "-";
    if (rules) {
        fs::path rules_path = temp / "rules.json";
        write_file(rules_path, *rules);
        patterns = rules_path.string();
    }
    RunResult result = run({model_binary(), records.string(), patterns,
                            fetch ? "fetch" : "all"});
    if (result.code != 0)
        throw Failure(__FILE__, __LINE__,
                      "model harness failed: " + result.err);
    return parse_json(result.out);
}

std::string cookie_json(const std::string& name, const std::string& extra = "") {
    Json object(json_pack("{s:s,s:s,s:s,s:n,s:o,s:n}",
                          "name", name.c_str(), "domain", "example.test",
                          "path", "/", "context", "origin_attributes",
                          json_object(), "partition"));
    if (!object) throw Failure(__FILE__, __LINE__, "cookie_json pack failed");
    if (!extra.empty()) {
        Json patch = parse_json("{" + extra + "}");
        if (!patch || !json_is_object(patch.get()))
            throw Failure(__FILE__, __LINE__, "cookie_json patch is not an object");
        if (json_object_update(object.get(), patch.get()) != 0)
            throw Failure(__FILE__, __LINE__, "cookie_json update failed");
    }
    return dump_json(object.get());
}

std::vector<std::string> keys_of(json_t* object) {
    std::vector<std::string> keys;
    void* iter = json_object_iter(object);
    while (iter) {
        keys.emplace_back(json_object_iter_key(iter));
        iter = json_object_iter_next(object, iter);
    }
    return keys;
}

std::vector<std::string> roles_of(json_t* result) {
    std::vector<std::string> roles;
    json_t* cookies = jget(result, "cookies");
    for (size_t i = 0; i < json_array_size(cookies); ++i)
        roles.push_back(jfield(jat(cookies, i), "role"));
    return roles;
}

std::vector<size_t> bundle_counts(json_t* result) {
    std::vector<size_t> counts;
    json_t* bundles = jget(result, "bundles");
    for (size_t i = 0; i < json_array_size(bundles); ++i)
        counts.push_back(json_array_size(jget(jat(bundles, i), "authentication")));
    return counts;
}

}  // namespace

TEST(session_model, roles_hints_and_fetch) {
    const std::vector<std::string> names = {
        "sessionid", "csrftoken", "__Secure-AUTH_TOKEN", "refresh_token",
        "id_token", "unknown", "SESSIONID"};
    std::string records = "[";
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) records += ",";
        records += cookie_json(names[i]);
    }
    records += "]";
    Json result = run_model(records, nullptr, true);
    CHECK_EQ(jint(jget(result.get(), "error")), static_cast<int64_t>(0));
    std::vector<std::string> expected_roles = {
        "session", "csrf", "access_token", "refresh_token", "id_token",
        "unclassified", "session"};
    CHECK(roles_of(result.get()) == expected_roles);
    json_t* cookies = jget(result.get(), "cookies");
    CHECK_EQ(jfield(jat(cookies, 0), "evidence"),
             std::string("framework-default-name"));
    CHECK_EQ(jfield(jat(cookies, 6), "evidence"),
             std::string("generic-name-only"));
    CHECK_EQ(jfield(jat(jget(jat(cookies, 0), "rule_hints"), 0), "id"),
             std::string("django-default"));
    json_t* bundle = jat(jget(result.get(), "bundles"), 0);
    CHECK_EQ(json_array_size(jget(bundle, "unclassified")), static_cast<size_t>(0));
    CHECK_EQ(json_array_size(jget(bundle, "authentication")), static_cast<size_t>(5));
    auto keys = keys_of(jat(cookies, 0));
    std::vector<std::string> tail(keys.end() - 4, keys.end());
    std::vector<std::string> expected_tail = {"role", "evidence", "rule_hints",
                                              "applicability"};
    CHECK(tail == expected_tail);
}

TEST(session_model, order_precedence_and_nullable_hint) {
    std::string rules =
        "{\"schema_version\":1,\"generic\":{\"csrf\":[\"both\"],\"session\":[\"both\"]},"
        "\"frameworks\":[{\"id\":\"a\",\"source\":\"synthetic\",\"names\":[\"specific\"],"
        "\"csrf_names\":[],\"chunked\":false,\"csrf_hint\":null},"
        "{\"id\":\"b\",\"source\":\"synthetic\",\"names\":[],"
        "\"csrf_names\":[\"specific\"],\"chunked\":false,\"csrf_hint\":\"X-CSRF\"}]}";
    std::string records = "[" + cookie_json("both") + "," + cookie_json("specific") + "]";
    Json result = run_model(records, &rules);
    json_t* cookies = jget(result.get(), "cookies");
    CHECK_EQ(jfield(jat(cookies, 0), "role"), std::string("csrf"));
    CHECK_EQ(jfield(jat(cookies, 1), "role"), std::string("csrf"));
    json_t* hints = jget(jat(cookies, 1), "rule_hints");
    CHECK_EQ(json_array_size(hints), static_cast<size_t>(2));
    CHECK_EQ(jfield(jat(hints, 0), "id"), std::string("a"));
    CHECK_EQ(jfield(jat(hints, 1), "id"), std::string("b"));
    CHECK(json_is_null(jget(jat(hints, 0), "csrf_header_hint")));

    rules = replace_all(rules,
                        "\"generic\":{\"csrf\":[\"both\"],\"session\":[\"both\"]}",
                        "\"generic\":{\"session\":[\"both\"],\"csrf\":[\"both\"]}");
    Json changed = run_model("[" + cookie_json("both") + "]", &rules);
    CHECK_EQ(jfield(jat(jget(changed.get(), "cookies"), 0), "role"),
             std::string("session"));
}

TEST(session_model, missing_null_and_structural_scope) {
    std::vector<std::string> cookies(7, cookie_json("sessionid"));
    cookies[0] = "{\"name\":\"sessionid\",\"domain\":\"example.test\",\"path\":\"/\","
                 "\"origin_attributes\":{},\"partition\":null}";
    cookies[1] = "{\"name\":\"sessionid\",\"domain\":\"example.test\",\"path\":\"/\","
                 "\"origin_attributes\":{},\"partition\":null}";
    cookies[3] = cookie_json("sessionid",
                             "\"origin_attributes\":{\"a\":1,\"b\":2}");
    cookies[4] = cookie_json("sessionid",
                             "\"origin_attributes\":{\"b\":2,\"a\":1}");
    cookies[5] = cookie_json("sessionid", "\"partition\":\"separate\"");
    cookies[6] = cookie_json("sessionid", "\"context\":\"separate\"");
    std::string records = "[";
    for (size_t i = 0; i < cookies.size(); ++i) {
        if (i) records += ",";
        records += cookies[i];
    }
    records += "]";
    Json result = run_model(records);
    std::vector<size_t> expected = {2, 1, 2, 1, 1};
    CHECK(bundle_counts(result.get()) == expected);
    CHECK(!jhas(jat(jget(result.get(), "cookies"), 0), "context"));
    CHECK(json_is_null(jget(jat(jget(result.get(), "bundles"), 0), "context")));

    for (const std::string key : {"context", "origin_attributes", "partition"}) {
        std::string base = cookie_json("sessionid");
        std::string pair_first, pair_second;
        if (key == "context") {
            pair_first = "{\"name\":\"sessionid\",\"domain\":\"example.test\",\"path\":\"/\","
                         "\"origin_attributes\":{},\"partition\":null}";
            pair_second = cookie_json("sessionid", "\"context\":null");
        } else if (key == "origin_attributes") {
            pair_first = "{\"name\":\"sessionid\",\"domain\":\"example.test\",\"path\":\"/\","
                         "\"context\":null,\"partition\":null}";
            pair_second = cookie_json("sessionid", "\"origin_attributes\":null");
        } else {
            pair_first = "{\"name\":\"sessionid\",\"domain\":\"example.test\",\"path\":\"/\","
                         "\"context\":null,\"origin_attributes\":{}}";
            pair_second = cookie_json("sessionid", "\"partition\":null");
        }
        Json forward = run_model("[" + pair_first + "," + pair_second + "]");
        CHECK_EQ(json_array_size(jget(forward.get(), "bundles")),
                 static_cast<size_t>(1));
        Json reverse = run_model("[" + pair_second + "," + pair_first + "]");
        CHECK_EQ(json_array_size(jget(reverse.get(), "bundles")),
                 static_cast<size_t>(2));
        (void)base;
    }
}

TEST(session_model, chunks_duplicate_scope_and_warning_order) {
    auto c = [](const std::string& suffix) {
        return cookie_json("authjs.session-token" + suffix);
    };
    std::vector<std::string> cookies = {
        c(".0"), c(".1"), c(".3"), c(""), c(".3"), c(".99999999"),
        c(".123456789"), c(".x")};
    std::string records = "[";
    for (size_t i = 0; i < cookies.size(); ++i) {
        if (i) records += ",";
        records += cookies[i];
    }
    records += "]";
    Json result = run_model(records);
    json_t* warnings = jget(jat(jget(result.get(), "bundles"), 0), "warnings");
    CHECK_CONTAINS(jstr(jat(warnings, 0)), "SameSite");
    CHECK_CONTAINS(jstr(jat(warnings, 1)), "Duplicate");
    CHECK_EQ(json_array_size(warnings), static_cast<size_t>(7));
    json_t* cookie_list = jget(result.get(), "cookies");
    CHECK_EQ(jint(jget(jat(cookie_list, 5), "chunk_index")),
             static_cast<int64_t>(99999999));
    auto keys = keys_of(jat(cookie_list, 0));
    std::vector<std::string> tail(keys.end() - 6, keys.end());
    std::vector<std::string> expected_tail = {
        "chunk_index", "chunk_base", "role", "evidence", "rule_hints",
        "applicability"};
    CHECK(tail == expected_tail);
    CHECK_EQ(jfield(jat(cookie_list, 6), "role"), std::string("unclassified"));
    CHECK(!jhas(jat(cookie_list, 7), "chunk_index"));

    Json contiguous = run_model("[" + c(".0") + "," + c(".1") + "]");
    CHECK_EQ(json_array_size(jget(jat(jget(contiguous.get(), "bundles"), 0),
                                  "warnings")),
             static_cast<size_t>(1));
    Json different_scope = run_model(
        "[" + c(".0") + ","
        "{\"name\":\"authjs.session-token.1\",\"domain\":\"example.test\","
        "\"path\":\"/other\",\"context\":null,"
        "\"origin_attributes\":{},\"partition\":null}]");
    CHECK_EQ(json_array_size(jget(jat(jget(different_scope.get(), "bundles"), 0),
                                  "warnings")),
             static_cast<size_t>(2));
}

TEST(session_model, unknown_metadata_and_existing_chunks_preserved) {
    std::string cookie = cookie_json(
        "unknown",
        "\"value\":\"synthetic\",\"expires\":null,\"chunk_index\":4,"
        "\"arbitrary\":{\"nested\":[null,false]}");
    Json result = run_model("[" + cookie + "]");
    json_t* output = jat(jget(result.get(), "cookies"), 0);
    Json expected = parse_json(cookie);
    for (const char* key : {"role", "evidence", "rule_hints", "applicability"})
        json_object_set_new(expected.get(), key, json_deep_copy(jget(output, key)));
    CHECK_JSON_EQ(output, expected.get());
    CHECK(!jhas(output, "chunk_base"));
    CHECK_EQ(json_array_size(jget(jat(jget(result.get(), "bundles"), 0),
                                  "warnings")),
             static_cast<size_t>(2));
    Json fetched = run_model("[" + cookie + "]", nullptr, true);
    CHECK_EQ(json_array_size(jget(fetched.get(), "bundles")), static_cast<size_t>(0));
    CHECK_EQ(jfield(jat(jget(fetched.get(), "cookies"), 0), "applicability"),
             std::string("unknown"));
}

TEST(session_model, schema_errors_are_atomic) {
    std::string cookie = cookie_json("sessionid", "\"role\":\"original\"");
    const std::string valid =
        "{\"schema_version\":1,\"generic\":{},\"frameworks\":[]}";
    std::vector<std::string> invalid = {
        "{\"schema_version\":2,\"generic\":{},\"frameworks\":[]}",
        "{\"schema_version\":1,\"generic\":{\"unknown\":[]},\"frameworks\":[]}",
        "{\"schema_version\":1,\"generic\":{\"session\":[false]},\"frameworks\":[]}",
    };
    std::string many = "{\"schema_version\":1,\"generic\":{\"session\":[";
    for (int i = 0; i < 513; ++i) {
        if (i) many += ",";
        many += "\"x\"";
    }
    many += "]},\"frameworks\":[]}";
    invalid.push_back(many);
    invalid.push_back(
        "{\"schema_version\":1,\"generic\":{},\"frameworks\":[{\"id\":\"a\","
        "\"source\":\"s\",\"names\":[],\"csrf_names\":[],\"chunked\":true}]}");

    Json cookie_value = parse_json(cookie);
    for (const auto& rules : invalid) {
        Json result = run_model("[" + cookie + "]", &rules);
        CHECK_EQ(jint(jget(result.get(), "error")), static_cast<int64_t>(3));
        CHECK(json_is_null(jget(result.get(), "bundles")));
        CHECK_EQ(json_array_size(jget(result.get(), "cookies")), static_cast<size_t>(1));
        CHECK_JSON_EQ(jat(jget(result.get(), "cookies"), 0), cookie_value.get());
    }
    Json empty = run_model("[]", &valid);
    CHECK_EQ(jint(jget(empty.get(), "error")), static_cast<int64_t>(0));
    CHECK_EQ(json_array_size(jget(empty.get(), "cookies")), static_cast<size_t>(0));
    CHECK_EQ(json_array_size(jget(empty.get(), "bundles")), static_cast<size_t>(0));
}

TEST(session_model, mixed_type_scopes_nested_fields_and_key_order_survive) {
    std::vector<std::string> contexts = {
        "\"3\"", "3", "true", "null",
        "{\"id\":3,\"future\":[false,null,{\"a\":1,\"b\":2}]}",
        "{\"future\":[false,null,{\"b\":2,\"a\":1}],\"id\":3}"};
    std::string records = "[";
    std::vector<std::string> inputs;
    for (size_t i = 0; i < contexts.size(); ++i) {
        std::string cookie =
            "{\"name\":\"sessionid\",\"domain\":\"example.test\",\"path\":\"/\","
            "\"value\":\"synthetic-" + std::to_string(i) + "\","
            "\"secure\":1,\"session_only\":\"unknown\",\"expires\":4102444800.25,"
            "\"arbitrary\":{\"records\":[null,true,{\"nested\":[1,\"1\"]}]},"
            "\"context\":" + contexts[i] + ","
            "\"origin_attributes\":{\"firstPartyDomain\":\"top.test\","
            "\"future\":[1,false]},"
            "\"partition\":{\"topLevelSite\":\"https://top.test\","
            "\"unknown\":{\"opaque\":[null,{\"x\":\"y\"}]}}}";
        inputs.push_back(cookie);
        if (i) records += ",";
        records += cookie;
    }
    records += "]";
    Json result = run_model(records);
    CHECK_EQ(jint(jget(result.get(), "error")), static_cast<int64_t>(0));
    std::vector<size_t> expected = {1, 1, 1, 1, 2};
    CHECK(bundle_counts(result.get()) == expected);
    json_t* outputs = jget(result.get(), "cookies");
    for (size_t i = 0; i < inputs.size(); ++i) {
        Json before_holder = parse_json(inputs[i]);
        json_t* before = before_holder.get();
        json_t* after = jat(outputs, i);
        auto before_keys = keys_of(before);
        auto after_keys = keys_of(after);
        for (size_t k = 0; k < before_keys.size(); ++k)
            CHECK_EQ(after_keys[k], before_keys[k]);
        for (const auto& key : before_keys)
            CHECK_JSON_EQ(jget(after, key.c_str()), jget(before, key.c_str()));
        auto tail = std::vector<std::string>(after_keys.end() - 4, after_keys.end());
        std::vector<std::string> expected_tail = {"role", "evidence", "rule_hints",
                                                  "applicability"};
        CHECK(tail == expected_tail);
    }
    Json first = parse_json(inputs[0]);
    Json second = parse_json(inputs[0]);
    json_object_set_new(second.get(), "partition",
                        parse_json("{\"unknown\":{\"opaque\":[null,{\"x\":\"y\"}]},"
                                   "\"topLevelSite\":\"https://top.test\"}")
                            .release());
    Json pair_forward = parse_json("[" + dump_json(first.get()) + "," +
                                   dump_json(second.get()) + "]");
    (void)pair_forward;
    std::string pair_records = "[" + dump_json(first.get()) + "," +
                               dump_json(second.get()) + "]";
    Json equal_bundles = run_model(pair_records);
    CHECK_EQ(json_array_size(jget(equal_bundles.get(), "bundles")),
             static_cast<size_t>(1));
    json_object_set_new(second.get(), "partition",
                        parse_json("{\"unknown\":{\"opaque\":[{\"x\":\"y\"},null]},"
                                   "\"topLevelSite\":\"https://top.test\"}")
                            .release());
    Json reversed = run_model("[" + dump_json(first.get()) + "," +
                              dump_json(second.get()) + "]");
    CHECK_EQ(json_array_size(jget(reversed.get(), "bundles")),
             static_cast<size_t>(2));
}

TEST(session_model, invalid_record_containers_are_source_errors) {
    std::vector<std::string> cases = {
        "{}", "[3]", "[null]",
        "[" + cookie_json("sessionid") + ",[]]"};
    for (const auto& records : cases) {
        Json result = run_model(records);
        CHECK_EQ(jint(jget(result.get(), "error")), static_cast<int64_t>(3));
        CHECK(json_is_null(jget(result.get(), "bundles")));
        CHECK_JSON_EQ(jget(result.get(), "cookies"),
                      parse_json(records).get());
    }
}

int main(int argc, char** argv) { return test_main(argc, argv); }
