// Synthetic Firefox sessionstore cookie merge tests; no real profile/network.
#include "harness.hpp"

using namespace bs_test;

namespace {

std::string default_origin_attributes(
    const std::map<std::string, std::string>& overrides = {}) {
    Json object = parse_json(
        "{\"firstPartyDomain\":\"\",\"geckoViewSessionContextId\":\"\","
        "\"partitionKey\":\"\",\"privateBrowsingId\":0,\"userContextId\":0}");
    for (const auto& [key, value] : overrides) {
        Json parsed = parse_json(value);
        json_object_set_new(object.get(), key.c_str(), parsed.release());
    }
    return dump_json(object.get());
}

std::string origin_json(const std::map<std::string, std::string>& overrides = {}) {
    return default_origin_attributes(overrides);
}

struct SessionStoreFixture {
    TempDir temp{"bsess-sessionstore-"};
    fs::path root = temp.path();
    fs::path home = root / "home";
    fs::path runtime = root / "runtime";
    Env env;

    SessionStoreFixture() {
        mkdir_path(home, 0700);
        mkdir_path(runtime, 0700);
        env = env_current();
        env["HOME"] = home.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
    }

    RunResult command(const std::vector<std::string>& args, int code = 0) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env, 30000);
        CHECK_EQ(result.code, code);
        return result;
    }

    Json report(const std::vector<std::string>& args, int code = 0) {
        RunResult result = command(args, code);
        return parse_json(result.out);
    }

    fs::path profile(const std::string& name = "profile",
                      const std::vector<std::vector<std::string>>& rows = {},
                      const std::string* snapshot = nullptr,
                      const std::string* raw_snapshot = nullptr,
                      const std::string& snapshot_file =
                          "sessionstore-backups/recovery.jsonlz4") {
        fs::path path = root / name;
        mkdir_p(path, 0700);
        Sqlite db(path / "cookies.sqlite");
        db.exec("CREATE TABLE moz_cookies ("
                "name TEXT, value TEXT, host TEXT, path TEXT, expiry INTEGER, "
                "isSecure INTEGER, isHttpOnly INTEGER, sameSite INTEGER, "
                "isSession INTEGER, originAttributes TEXT)");
        for (const auto& row : rows) {
            std::vector<SqlValue> values;
            for (const auto& field : row) {
                if (field == "<NULL>")
                    values.emplace_back(nullptr);
                else if (starts_with(field, "<INT>"))
                    values.emplace_back(std::stoll(field.substr(5)));
                else
                    values.emplace_back(field);
            }
            db.exec_bind("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?)",
                         values);
        }
        db.close();
        if (snapshot || raw_snapshot) {
            fs::path file = path / snapshot_file;
            mkdir_p(file.parent_path(), 0700);
            write_file(file, raw_snapshot ? *raw_snapshot : mozlz4(*snapshot));
        }
        return path;
    }

    std::vector<std::string> db_row(const std::string& name,
                                     const std::string& value = "db-value",
                                     const std::string& host = ".example.test",
                                     const std::string& path = "/",
                                     int64_t expiry = 4102444800, int secure = 0,
                                     int http_only = 1, int same_site = 1,
                                     int session = 0, const std::string& origin = "") {
        return {name, value, host, path, std::to_string(expiry),
                std::to_string(secure), std::to_string(http_only),
                std::to_string(same_site), std::to_string(session), origin};
    }

    void assert_session_metadata(json_t* source, const std::string& source_name,
                                 int added, int duplicates, int skipped,
                                 bool present = true) {
        CHECK_EQ(jfield(source, "source"), source_name);
        if (present) {
            CHECK_REGEX(jfield(source, "sessionstore_generation"), "^[0-9a-f]{16}$");
            CHECK_EQ(jint(jget(source, "sessionstore_added_count")),
                     static_cast<int64_t>(added));
            CHECK_EQ(jint(jget(source, "sessionstore_duplicate_count")),
                     static_cast<int64_t>(duplicates));
            CHECK_EQ(jint(jget(source, "sessionstore_skipped_count")),
                     static_cast<int64_t>(skipped));
            CHECK_CONTAINS(jfield(source, "sessionstore_limitations"),
                           "saved restart data");
        } else {
            for (const char* key : {"sessionstore_generation",
                                    "sessionstore_added_count",
                                    "sessionstore_duplicate_count",
                                    "sessionstore_skipped_count",
                                    "sessionstore_limitations"})
                CHECK(!jhas(source, key));
        }
    }

    std::vector<std::string> session_names(json_t* report) {
        std::vector<std::string> names;
        json_t* sessions = jget(report, "sessions");
        for (size_t i = 0; i < json_array_size(sessions); ++i) {
            json_t* bundle = jat(sessions, i);
            for (const char* bucket : {"authentication", "csrf", "unclassified"}) {
                json_t* items = jget(bundle, bucket);
                for (size_t k = 0; k < json_array_size(items); ++k)
                    names.push_back(jfield(jat(items, k), "name"));
            }
        }
        return names;
    }
};

}  // namespace

TEST(sessionstore, session_only_snapshot_cookie_in_cookies_and_session) {
    SessionStoreFixture f;
    std::string snapshot = R"({"windows":[],"cookies":[
        {"host":"example.test","path":"/","name":"sessionid",
         "value":"synthetic-session-value","secure":true,"httponly":true,
         "sameSite":1,"originAttributes":)" +
                              default_origin_attributes() + R"(},
        {"host":"example.test","path":"/","name":"sid",
         "value":"synthetic-container-value","sameSite":1,
         "originAttributes":{"userContextId":3}}]})";
    fs::path profile = f.profile("session-only", {}, &snapshot);

    Json report = f.report({"cookies", "https://example.test/", "-b", "firefox",
                            "--profile", profile.string(), "--format", "json"});
    json_t* cookies = jget(report.get(), "cookies");
    CHECK_EQ(json_array_size(cookies), static_cast<size_t>(1));
    json_t* cookie = jat(cookies, 0);
    CHECK_EQ(jfield(cookie, "name"), std::string("sessionid"));
    CHECK_EQ(jfield(cookie, "value"), std::string("synthetic-session-value"));
    CHECK_EQ(jfield(cookie, "domain"), std::string("example.test"));
    CHECK_EQ(jfield(cookie, "path"), std::string("/"));
    CHECK(jbool(jget(cookie, "session_only")));
    CHECK(json_is_null(jget(cookie, "expires")));
    CHECK(jbool(jget(cookie, "secure")));
    CHECK(jbool(jget(cookie, "http_only")));
    CHECK_EQ(jfield(cookie, "same_site"), std::string("lax"));
    CHECK(jbool(jget(cookie, "host_only")));
    CHECK_EQ(jfield(cookie, "context"), std::string("0"));
    CHECK_EQ(jfield(cookie, "partition"), std::string(""));
    CHECK_EQ(jfield(cookie, "origin_attributes"), std::string(""));
    CHECK_EQ(jfield(cookie, "applicability"), std::string("unknown"));
    f.assert_session_metadata(jget(report.get(), "source"),
                              "moz_cookies+sessionstore", 1, 0, 0);

    Json session = f.report({"session", "https://example.test/", "-b", "firefox",
                             "--profile", profile.string(), "--format", "json"});
    CHECK_EQ(json_array_size(jget(session.get(), "sessions")),
             static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(jget(session.get(), "sessions"), 0), "context"),
             std::string("0"));
    CHECK(f.session_names(session.get()) ==
          std::vector<std::string>{"sessionid"});
    CHECK_EQ(jfield(jat(jget(jat(jget(session.get(), "sessions"), 0),
                              "authentication"), 0),
                    "value"),
             std::string("synthetic-session-value"));
    f.assert_session_metadata(jget(session.get(), "source"),
                              "moz_cookies+sessionstore", 1, 0, 0);

    Json other_url = f.report({"cookies", "https://other.test/", "-b", "firefox",
                               "--profile", profile.string(), "--format", "json"});
    CHECK_EQ(jint(jget(other_url.get(), "count")), static_cast<int64_t>(0));
    f.assert_session_metadata(jget(other_url.get(), "source"), "moz_cookies", 0, 0, 0);
    Json other_session = f.report({"session", "https://other.test/", "-b", "firefox",
                                   "--profile", profile.string(), "--format", "json"});
    CHECK_EQ(json_array_size(jget(other_session.get(), "sessions")),
             static_cast<size_t>(0));

    Json container = f.report({"cookies", "https://example.test/", "-b", "firefox",
                               "--profile", profile.string(), "--context", "3",
                               "--format", "json"});
    json_t* container_cookies = jget(container.get(), "cookies");
    CHECK_EQ(json_array_size(container_cookies), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(container_cookies, 0), "name"), std::string("sid"));
    CHECK_EQ(jfield(jat(container_cookies, 0), "context"), std::string("3"));
    f.assert_session_metadata(jget(container.get(), "source"),
                              "moz_cookies+sessionstore", 1, 0, 0);
    Json container_session =
        f.report({"session", "https://example.test/", "-b", "firefox", "--profile",
                  profile.string(), "--context", "3", "--format", "json"});
    CHECK_EQ(jfield(jat(jget(container_session.get(), "sessions"), 0), "context"),
             std::string("3"));
    CHECK(f.session_names(container_session.get()) ==
          std::vector<std::string>{"sid"});

    Json other_context = f.report({"cookies", "https://example.test/", "-b", "firefox",
                                   "--profile", profile.string(), "--context", "2",
                                   "--format", "json"});
    CHECK_EQ(jint(jget(other_context.get(), "count")), static_cast<int64_t>(0));
    f.assert_session_metadata(jget(other_context.get(), "source"), "moz_cookies", 0, 0, 0);
    Json no_sessions = f.report({"session", "https://example.test/", "-b", "firefox",
                                 "--profile", profile.string(), "--context", "2",
                                 "--format", "json"});
    CHECK_EQ(json_array_size(jget(no_sessions.get(), "sessions")),
             static_cast<size_t>(0));
}

TEST(sessionstore, database_merge_prefers_db_and_reports_counts) {
    SessionStoreFixture f;
    std::vector<std::vector<std::string>> rows = {
        f.db_row("shared", "db-value", ".example.test", "/", 4102444800, 0, 1, 1, 0, ""),
        f.db_row("dbonly", "db-only-value", ".example.test", "/", 4102444800, 0, 1, 1, 0, "")};
    std::string snapshot = R"({"windows":[],"cookies":[
        {"host":".example.test","path":"/","name":"shared","value":"snapshot-value",
         "originAttributes":)" +
                              default_origin_attributes() + R"(},
        {"host":"example.test","path":"/","name":"snaponly","value":"snapshot-only-value",
         "originAttributes":{"userContextId":0}},
        {"host":"other.test","path":"/","name":"elsewhere","value":"other-value",
         "originAttributes":{"userContextId":0}},
        "not-an-object",
        {"host":"example.test","name":"novalue"},
        {"name":"nohost","value":"v"}]})";
    fs::path profile = f.profile("merge", rows, &snapshot);
    Json report = f.report({"cookies", "https://example.test/", "-b", "firefox",
                            "--profile", profile.string(), "--format", "json"});
    std::map<std::string, json_t*> cookies;
    json_t* list = jget(report.get(), "cookies");
    for (size_t i = 0; i < json_array_size(list); ++i)
        cookies[jfield(jat(list, i), "name")] = jat(list, i);
    CHECK_EQ(cookies.size(), static_cast<size_t>(3));
    CHECK(cookies.count("shared") && cookies.count("dbonly") && cookies.count("snaponly"));
    CHECK_EQ(jfield(cookies["shared"], "value"), std::string("db-value"));
    CHECK_EQ(jfield(cookies["shared"], "domain"), std::string(".example.test"));
    CHECK(!jbool(jget(cookies["shared"], "host_only")));
    CHECK_EQ(jfield(cookies["snaponly"], "value"), std::string("snapshot-only-value"));
    CHECK_EQ(jfield(cookies["snaponly"], "domain"), std::string("example.test"));
    CHECK(jbool(jget(cookies["snaponly"], "host_only")));
    CHECK_EQ(jfield(cookies["snaponly"], "context"), std::string("0"));
    f.assert_session_metadata(jget(report.get(), "source"),
                              "moz_cookies+sessionstore", 1, 1, 3);
    CHECK_REGEX(jfield(jget(report.get(), "source"), "generation"), "^[0-9a-f]{16}$");
}

TEST(sessionstore, origin_attributes_object_string_and_scope) {
    SessionStoreFixture f;
    std::string snapshot = R"JSON({"windows":[],"cookies":[
        {"host":"example.test","path":"/","name":"objctx","value":"object-context",
         "sameSite":1,"originAttributes":)JSON" +
                              origin_json({{"userContextId", "3"},
                                           {"partitionKey", "\"(https,top.test)\""}}) +
                              R"JSON(},
        {"host":"example.test","path":"/","name":"strctx","value":"string-context",
         "originAttributes":"^userContextId=4&partitionKey=%28https%2Ctop.test%29"},
        {"host":"example.test","path":"/","name":"container0","value":"container-zero",
         "originAttributes":{"userContextId":0}},
        {"host":"example.test","path":"/","name":"partitioned",
         "value":"partitioned-zero",
         "originAttributes":{"userContextId":0,"partitionKey":"(https,top.test)"}},
        {"host":"example.test","path":"/","name":"firstparty",
         "value":"legacy-isolation",
         "originAttributes":{"userContextId":3,"firstPartyDomain":"top.test"}},
        {"host":"example.test","path":"/","name":"emptyobj","value":"empty-object",
         "originAttributes":{}}]})JSON";
    fs::path profile = f.profile("origins", {}, &snapshot);
    Json context3 = f.report({"cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile.string(), "--context", "3",
                              "--format", "json"});
    std::map<std::string, json_t*> cookies;
    json_t* list = jget(context3.get(), "cookies");
    for (size_t i = 0; i < json_array_size(list); ++i)
        cookies[jfield(jat(list, i), "name")] = jat(list, i);
    CHECK_EQ(cookies.size(), static_cast<size_t>(2));
    CHECK_EQ(jfield(cookies["objctx"], "context"), std::string("3"));
    CHECK_EQ(jfield(cookies["objctx"], "partition"), std::string("(https,top.test)"));
    CHECK_EQ(jfield(cookies["objctx"], "origin_attributes"),
             std::string("^userContextId=3&partitionKey=%28https%2Ctop.test%29"));
    CHECK_EQ(jfield(cookies["firstparty"], "context"), std::string("3"));
    CHECK(json_is_null(jget(cookies["firstparty"], "partition")));
    CHECK_CONTAINS(jfield(cookies["firstparty"], "origin_attributes"),
                   "firstPartyDomain=");

    Json context4 = f.report({"cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile.string(), "--context", "4",
                              "--format", "json"});
    CHECK_EQ(json_array_size(jget(context4.get(), "cookies")),
             static_cast<size_t>(1));
    json_t* string_cookie = jat(jget(context4.get(), "cookies"), 0);
    CHECK_EQ(jfield(string_cookie, "name"), std::string("strctx"));
    CHECK_EQ(jfield(string_cookie, "context"), std::string("4"));
    CHECK_EQ(jfield(string_cookie, "partition"), std::string("(https,top.test)"));
    CHECK_EQ(jfield(string_cookie, "origin_attributes"),
             std::string("^userContextId=4&partitionKey=%28https%2Ctop.test%29"));

    Json context0 = f.report({"cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile.string(), "--format", "json"});
    cookies.clear();
    list = jget(context0.get(), "cookies");
    for (size_t i = 0; i < json_array_size(list); ++i)
        cookies[jfield(jat(list, i), "name")] = jat(list, i);
    CHECK_EQ(cookies.size(), static_cast<size_t>(3));
    CHECK_EQ(jfield(cookies["container0"], "context"), std::string("0"));
    CHECK_EQ(jfield(cookies["container0"], "partition"), std::string(""));
    CHECK_EQ(jfield(cookies["partitioned"], "partition"),
             std::string("(https,top.test)"));
    CHECK_EQ(jfield(cookies["emptyobj"], "context"), std::string("0"));
    CHECK_EQ(jfield(cookies["emptyobj"], "partition"), std::string(""));
    CHECK_EQ(jfield(cookies["emptyobj"], "origin_attributes"), std::string(""));
    f.assert_session_metadata(jget(context0.get(), "source"),
                              "moz_cookies+sessionstore", 3, 0, 0);
}

TEST(sessionstore, snapshot_cookie_normalization) {
    SessionStoreFixture f;
    std::string snapshot = R"({"windows":[],"cookies":[
        {"host":".example.test","path":"/app","name":"flags","value":"flag-value",
         "secure":true,"httponly":true,"sameSite":2,
         "originAttributes":{"userContextId":0}},
        {"host":"example.test","path":"/","name":"altflags","value":"alt-value",
         "isSecure":true,"isHttpOnly":true,"sameSite":"Lax",
         "originAttributes":{"userContextId":0}},
        {"host":"example.test","path":"/","name":"persistent",
         "value":"persistent-value","isSession":false,"expiry":4102444800,
         "secure":false,"httponly":false,"sameSite":0,
         "originAttributes":{"userContextId":0}},
        {"host":"example.test","path":"/","name":"expired","value":"expired-value",
         "isSession":false,"expiry":1,"originAttributes":{"userContextId":0}},
        {"host":"example.test","name":"missing","value":"missing-path",
         "originAttributes":{"userContextId":0}},
        {"host":"example.test","value":"nameless-value",
         "originAttributes":{"userContextId":0}},
        {"host":"example.test","path":"/","name":"badflags","value":"bad-flag-types",
         "secure":"yes","httponly":1,"sameSite":256,
         "originAttributes":{"userContextId":0}},
        {"host":"example.test","path":"/","name":"secureonly","value":"secure-value",
         "secure":true,"sameSite":1,"originAttributes":{"userContextId":0}}]})";
    fs::path profile = f.profile("normalize", {}, &snapshot);
    Json report = f.report({"cookies", "https://example.test/app/page", "-b",
                            "firefox", "--profile", profile.string(), "--format",
                            "json"});
    std::map<std::string, json_t*> cookies;
    json_t* list = jget(report.get(), "cookies");
    for (size_t i = 0; i < json_array_size(list); ++i)
        cookies[jfield(jat(list, i), "name")] = jat(list, i);
    CHECK_EQ(cookies.size(), static_cast<size_t>(7));
    CHECK_EQ(jfield(cookies["flags"], "domain"), std::string(".example.test"));
    CHECK(!jbool(jget(cookies["flags"], "host_only")));
    CHECK_EQ(jfield(cookies["flags"], "path"), std::string("/app"));
    CHECK(jbool(jget(cookies["flags"], "secure")));
    CHECK(jbool(jget(cookies["flags"], "http_only")));
    CHECK_EQ(jfield(cookies["flags"], "same_site"), std::string("strict"));
    CHECK(jbool(jget(cookies["flags"], "session_only")));
    CHECK(json_is_null(jget(cookies["flags"], "expires")));
    CHECK_EQ(jfield(cookies["altflags"], "domain"), std::string("example.test"));
    CHECK(jbool(jget(cookies["altflags"], "host_only")));
    CHECK(jbool(jget(cookies["altflags"], "secure")));
    CHECK(jbool(jget(cookies["altflags"], "http_only")));
    CHECK_EQ(jfield(cookies["altflags"], "same_site"), std::string("lax"));
    CHECK_EQ(jint(jget(cookies["persistent"], "expires")),
             static_cast<int64_t>(4102444800));
    CHECK(!jbool(jget(cookies["persistent"], "session_only")));
    CHECK(!jbool(jget(cookies["persistent"], "secure")));
    CHECK(!jbool(jget(cookies["persistent"], "http_only")));
    CHECK_EQ(jfield(cookies["persistent"], "same_site"), std::string("none"));
    CHECK_EQ(jfield(cookies["missing"], "path"), std::string(""));
    CHECK(json_is_null(jget(cookies["missing"], "secure")));
    CHECK(json_is_null(jget(cookies["missing"], "http_only")));
    CHECK(json_is_null(jget(cookies["missing"], "same_site")));
    CHECK(jbool(jget(cookies["missing"], "session_only")));
    CHECK(json_is_null(jget(cookies["missing"], "expires")));
    CHECK(jbool(jget(cookies["missing"], "host_only")));
    CHECK_EQ(jfield(cookies[""], "value"), std::string("nameless-value"));
    CHECK_EQ(jfield(cookies[""], "path"), std::string(""));
    CHECK(json_is_null(jget(cookies["badflags"], "secure")));
    CHECK(json_is_null(jget(cookies["badflags"], "http_only")));
    CHECK(json_is_null(jget(cookies["badflags"], "same_site")));
    f.assert_session_metadata(jget(report.get(), "source"),
                              "moz_cookies+sessionstore", 7, 0, 0);

    Json expired = f.report({"cookies", "https://example.test/app/page", "-b",
                             "firefox", "--profile", profile.string(),
                             "--include-expired", "--format", "json"});
    std::map<std::string, json_t*> expired_cookies;
    for (size_t i = 0; i < json_array_size(jget(expired.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(expired.get(), "cookies"), i);
        expired_cookies[jfield(cookie, "name")] = cookie;
    }
    CHECK(expired_cookies.count("expired"));
    CHECK_EQ(jint(jget(expired_cookies["expired"], "expires")),
             static_cast<int64_t>(1));
    CHECK(!jbool(jget(expired_cookies["expired"], "session_only")));

    Json http = f.report({"cookies", "http://example.test/", "-b", "firefox",
                          "--profile", profile.string(), "--format", "json"});
    std::set<std::string> http_names;
    for (size_t i = 0; i < json_array_size(jget(http.get(), "cookies")); ++i)
        http_names.insert(jfield(jat(jget(http.get(), "cookies"), i), "name"));
    CHECK(http_names ==
          std::set<std::string>{"persistent", "missing", "badflags", ""});

    Json subdomain = f.report({"cookies", "https://sub.example.test/app/page",
                                "-b", "firefox", "--profile", profile.string(),
                                "--format", "json"});
    std::set<std::string> sub_names;
    for (size_t i = 0; i < json_array_size(jget(subdomain.get(), "cookies")); ++i)
        sub_names.insert(jfield(jat(jget(subdomain.get(), "cookies"), i), "name"));
    CHECK(sub_names.count("flags"));
    CHECK(!sub_names.count("altflags"));
    CHECK(!sub_names.count("secureonly"));
}

TEST(sessionstore, missing_malformed_and_cookieless_snapshot) {
    SessionStoreFixture f;
    std::vector<std::vector<std::string>> rows = {
        f.db_row("dbrow", "db-only-value", ".example.test", "/", 4102444800, 0, 1, 1, 0, "")};
    fs::path missing = f.profile("missing", rows);
    Json report = f.report({"cookies", "https://example.test/", "-b", "firefox",
                            "--profile", missing.string(), "--format", "json"});
    CHECK_EQ(json_array_size(jget(report.get(), "cookies")), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(jget(report.get(), "cookies"), 0), "name"),
             std::string("dbrow"));
    f.assert_session_metadata(jget(report.get(), "source"), "moz_cookies", 0, 0, 0,
                              false);

    std::vector<std::string> malformed = {
        "garbage", mozlz4("{not json"), mozlz4("{\"windows\":[],\"cookies\":{}}"),
        mozlz4("{\"windows\":[]}")};
    for (size_t index = 0; index < malformed.size(); ++index) {
        fs::path profile =
            f.profile("malformed-" + std::to_string(index), rows, nullptr,
                      &malformed[index]);
        Json parsed = f.report({"cookies", "https://example.test/", "-b", "firefox",
                                "--profile", profile.string(), "--format", "json"});
        CHECK_EQ(json_array_size(jget(parsed.get(), "cookies")),
                 static_cast<size_t>(1));
        CHECK_EQ(jfield(jat(jget(parsed.get(), "cookies"), 0), "name"),
                 std::string("dbrow"));
        f.assert_session_metadata(jget(parsed.get(), "source"), "moz_cookies", 0, 0,
                                  0, false);
    }

    std::string empty_snapshot = "{\"windows\":[],\"cookies\":[]}";
    fs::path empty_array = f.profile("empty-array", rows, &empty_snapshot);
    Json empty = f.report({"cookies", "https://example.test/", "-b", "firefox",
                           "--profile", empty_array.string(), "--format", "json"});
    CHECK_EQ(json_array_size(jget(empty.get(), "cookies")), static_cast<size_t>(1));
    f.assert_session_metadata(jget(empty.get(), "source"), "moz_cookies", 0, 0, 0);
    CHECK_EQ(jfield(jget(empty.get(), "source"), "source"),
             std::string("moz_cookies"));

    std::string out_of_scope = R"({"windows":[],"cookies":[
        {"host":"other.test","path":"/","name":"other","value":"other-value",
         "originAttributes":{"userContextId":0}}]})";
    fs::path out_profile = f.profile("out-of-scope", rows, &out_of_scope);
    Json out = f.report({"cookies", "https://example.test/", "-b", "firefox",
                         "--profile", out_profile.string(), "--format", "json"});
    CHECK_EQ(json_array_size(jget(out.get(), "cookies")), static_cast<size_t>(1));
    f.assert_session_metadata(jget(out.get(), "source"), "moz_cookies", 0, 0, 0);

    std::string garbage = "garbage";
    fs::path fallback = f.profile("fallback", rows, nullptr, &garbage);
    write_file(fallback / "sessionstore-backups/previous.jsonlz4",
               mozlz4(R"({"windows":[],"cookies":[
                   {"host":"example.test","path":"/","name":"fallback",
                    "value":"fallback-value",
                    "originAttributes":{"userContextId":0}}]})"));
    Json merged = f.report({"cookies", "https://example.test/", "-b", "firefox",
                            "--profile", fallback.string(), "--format", "json"});
    std::set<std::string> names;
    for (size_t i = 0; i < json_array_size(jget(merged.get(), "cookies")); ++i)
        names.insert(jfield(jat(jget(merged.get(), "cookies"), i), "name"));
    CHECK(names == std::set<std::string>{"dbrow", "fallback"});
    f.assert_session_metadata(jget(merged.get(), "source"),
                              "moz_cookies+sessionstore", 1, 0, 0);
}

TEST(sessionstore, snapshot_duplicate_and_scope_counts) {
    SessionStoreFixture f;
    std::vector<std::vector<std::string>> rows = {
        f.db_row("dbdup", "db-value", ".example.test", "/", 4102444800, 0, 1, 1, 0, ""),
        f.db_row("dbctx", "db-context-value", ".example.test", "/", 4102444800, 0, 1,
                 1, 0, "^userContextId=3")};
    std::string snapshot = R"({"windows":[],"cookies":[
        {"host":".example.test","path":"/","name":"dbdup","value":"snapshot-value",
         "originAttributes":)" +
                              default_origin_attributes() + R"(},
        {"host":"example.test","path":"/","name":"snapdup",
         "value":"first-snapshot-value","originAttributes":{"userContextId":0}},
        {"host":"example.test","path":"/","name":"snapdup",
         "value":"second-snapshot-value","originAttributes":{"userContextId":0}},
        {"host":".example.test","path":"/","name":"dbctx",
         "value":"snapshot-context-value","originAttributes":{"userContextId":3}},
        {"host":"example.test","path":"/","name":"ctx2","value":"context-two-value",
         "originAttributes":{"userContextId":2}},
        {"host":"other.test","path":"/","name":"other","value":"other-value",
         "originAttributes":{"userContextId":0}},
        "invalid-entry"]})";
    fs::path profile = f.profile("duplicates", rows, &snapshot);

    Json context0 = f.report({"cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile.string(), "--format", "json"});
    std::map<std::string, json_t*> cookies;
    for (size_t i = 0; i < json_array_size(jget(context0.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(context0.get(), "cookies"), i);
        cookies[jfield(cookie, "name")] = cookie;
    }
    CHECK_EQ(cookies.size(), static_cast<size_t>(2));
    CHECK_EQ(jfield(cookies["dbdup"], "value"), std::string("db-value"));
    CHECK_EQ(jfield(cookies["snapdup"], "value"),
             std::string("first-snapshot-value"));
    f.assert_session_metadata(jget(context0.get(), "source"),
                              "moz_cookies+sessionstore", 1, 2, 1);

    Json context3 = f.report({"cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile.string(), "--context", "3",
                              "--format", "json"});
    CHECK_EQ(json_array_size(jget(context3.get(), "cookies")),
             static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(jget(context3.get(), "cookies"), 0), "value"),
             std::string("db-context-value"));
    f.assert_session_metadata(jget(context3.get(), "source"), "moz_cookies", 0, 1, 1);

    Json context2 = f.report({"cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile.string(), "--context", "2",
                              "--format", "json"});
    CHECK_EQ(json_array_size(jget(context2.get(), "cookies")),
             static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(jget(context2.get(), "cookies"), 0), "value"),
             std::string("context-two-value"));
    f.assert_session_metadata(jget(context2.get(), "source"),
                              "moz_cookies+sessionstore", 1, 0, 1);
}

TEST(sessionstore, unknown_isolation_attributes_do_not_collapse_as_duplicates) {
    SessionStoreFixture f;
    std::vector<std::vector<std::string>> rows = {
        f.db_row("shared", "db-value", ".example.test", "/", 4102444800, 0, 1, 1, 0,
                 "^userContextId=3&futureIsolation=a")};
    std::string snapshot = R"({"windows":[],"cookies":[
        {"host":"example.test","path":"/","name":"shared",
         "value":"snapshot-value",
         "originAttributes":{"userContextId":3,"futureIsolation":"b"}}]})";
    fs::path profile = f.profile("unknown-isolation", rows, &snapshot);
    Json report = f.report({"cookies", "https://example.test/", "-b", "firefox",
                            "--profile", profile.string(), "--context", "3",
                            "--format", "json"});
    std::map<std::pair<std::string, std::string>, std::string> cookies;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(report.get(), "cookies"), i);
        cookies[{jfield(cookie, "name"), jfield(cookie, "origin_attributes")}] =
            jfield(cookie, "value");
    }
    std::map<std::pair<std::string, std::string>, std::string> expected = {
        {{"shared", "^userContextId=3&futureIsolation=a"}, "db-value"},
        {{"shared", "^userContextId=3&futureIsolation=b"}, "snapshot-value"}};
    CHECK(cookies == expected);
    f.assert_session_metadata(jget(report.get(), "source"),
                              "moz_cookies+sessionstore", 1, 0, 0);
}

TEST(sessionstore, same_scope_db_and_snapshot_session_cookies_share_bundle) {
    SessionStoreFixture f;
    std::vector<std::vector<std::string>> rows = {
        f.db_row("sessionid", "db-session-value", ".example.test", "/", 4102444800, 0, 1,
                 1, 1, "")};
    std::string snapshot = R"({"windows":[],"cookies":[
        {"host":"example.test","path":"/","name":"sid","value":"snap-session-value",
         "originAttributes":)" +
                              default_origin_attributes() + R"(}]})";
    fs::path profile = f.profile("same-scope", rows, &snapshot);
    Json report = f.report({"session", "https://example.test/", "-b", "firefox",
                            "--profile", profile.string(), "--format", "json"});
    CHECK_EQ(json_array_size(jget(report.get(), "sessions")),
             static_cast<size_t>(1));
    CHECK(f.session_names(report.get()) ==
          (std::vector<std::string>{"sessionid", "sid"}));
}

TEST(sessionstore, invalid_context_and_record_error_handling) {
    SessionStoreFixture f;
    std::vector<std::vector<std::string>> rows = {
        f.db_row("dbrow", "db-value", ".example.test", "/", 4102444800, 0, 1, 1, 0, "")};
    std::string snapshot = R"JSON({"windows":[],"cookies":[
        {"host":"example.test","path":"/","name":"snap","value":"snap-value",
         "originAttributes":{"userContextId":"not-numeric",
                              "partitionKey":"(https,top.test)"}}]})JSON";
    fs::path profile = f.profile("errors", rows, &snapshot);
    RunResult error = f.command({"cookies", "https://example.test/", "-b", "firefox",
                                 "--profile", profile.string(), "--context",
                                 "not-numeric", "--format", "json"}, 2);
    CHECK_CONTAINS(error.err, "numeric container ID");
    Json report = f.report({"cookies", "https://example.test/", "-b", "firefox",
                            "--profile", profile.string(), "--format", "json"});
    std::map<std::string, json_t*> cookies;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(report.get(), "cookies"), i);
        cookies[jfield(cookie, "name")] = cookie;
    }
    CHECK_EQ(cookies.size(), static_cast<size_t>(2));
    CHECK(json_is_null(jget(cookies["snap"], "context")));
    CHECK_EQ(jfield(cookies["snap"], "partition"), std::string("(https,top.test)"));
    f.assert_session_metadata(jget(report.get(), "source"),
                              "moz_cookies+sessionstore", 1, 0, 0);
}

int main(int argc, char** argv) { return test_main(argc, argv); }
