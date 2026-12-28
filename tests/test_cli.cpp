// Synthetic-only CLI integration tests; no installed browser profile is read.
#include "harness.hpp"

using namespace bs_test;

namespace {

// Preserve the invoked installation's bin directory: installed entrypoints may
// be symlinks into a versioned payload that has no sibling seshui alias.
struct CliFixture {
    TempDir temp{"bsess-tests-"};
    fs::path root = temp.path();
    fs::path profile = root / "profile";
    Sqlite db;
    Env env;

    CliFixture() {
        db = firefox_fixture(profile);
        env = env_current();
        env_remove_prefix(env, {"BSESS_", "SESHPEEK_"});
        env["HOME"] = root.string();
        env["TMPDIR"] = root.string();
        env["XDG_CONFIG_HOME"] = (root / "config").string();
        env["XDG_DATA_HOME"] = (root / "data").string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["DBUS_SESSION_BUS_ADDRESS"] =
            "unix:path=" + (root / "missing-session-bus").string();
        env.erase("XDG_RUNTIME_DIR");
    }

    RunResult run_cli(const std::vector<std::string>& args, int code = 0,
                      const Env* env_override = nullptr) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env_override ? *env_override : env, 30000);
        CHECK_EQ(result.code, code);
        CHECK_NOT_CONTAINS(result.err, "TEST-SESSION-ONLY");
        CHECK_NOT_CONTAINS(result.err, "TEST-AUTH-ONLY");
        return result;
    }

    RunResult extract(const std::vector<std::string>& args) {
        std::vector<std::string> full = {"-b", "firefox", "--profile",
                                         profile.string(), "--url",
                                         "https://example.test/app/page"};
        bool has_format = false;
        for (const auto& arg : args)
            if (arg == "--format") has_format = true;
        if (!has_format) full.insert(full.end(), {"--format", "json"});
        full.insert(full.end(), args.begin(), args.end());
        return run_cli(full);
    }

    void insert_cookie(const std::string& name, const std::string& value,
                       const std::string& host = "example.test",
                       const std::string& path = "/",
                       std::optional<int64_t> expiry = std::nullopt, int secure = 0,
                       int http_only = 0, const std::string& origin = "",
                       int same_site = 0, int partitioned = 0,
                       std::optional<int64_t> created = std::nullopt,
                       std::optional<int64_t> accessed = std::nullopt,
                       int session = 0) {
        int64_t now = unix_time();
        if (!expiry) expiry = now + 3600;
        if (!created) created = now * 1000000LL + 900000000LL;
        if (!accessed) accessed = *created;
        db.exec_bind(
            "INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
            {host, path, name, value, *expiry, static_cast<int64_t>(secure),
             static_cast<int64_t>(http_only), origin,
             static_cast<int64_t>(same_site), static_cast<int64_t>(partitioned),
             *created, *accessed, static_cast<int64_t>(session)});
    }
};

std::set<std::string> names_of(json_t* report) {
    std::set<std::string> names;
    json_t* cookies = jget(report, "cookies");
    for (size_t i = 0; i < json_array_size(cookies); ++i)
        names.insert(jfield(jat(cookies, i), "name"));
    return names;
}

json_t* cookie_named(json_t* report, const std::string& name) {
    json_t* cookies = jget(report, "cookies");
    for (size_t i = 0; i < json_array_size(cookies); ++i) {
        json_t* cookie = jat(cookies, i);
        if (jfield(cookie, "name") == name) return cookie;
    }
    throw Failure(__FILE__, __LINE__, "missing cookie: " + name);
}

}  // namespace

TEST(cli, usage_and_mutually_exclusive) {
    CliFixture f;
    CHECK_CONTAINS(f.run_cli({}).out, "Usage:");
    f.run_cli({"-a"}, 2);
    f.run_cli({"-b", "firefox", "-af", "--url", "https://example.test"}, 2);
    f.run_cli({"-b", "firefox", "--url", "https://example.test"}, 2);
    f.run_cli({"-b", "invalid"}, 2);
    f.run_cli({"--not-an-option"}, 2);
    f.run_cli({"--timeout-ms", "-1"}, 2);
    f.run_cli({"-b", "firefox", "-f", "--url", "file:///etc/passwd"}, 2);
    f.run_cli({"-b", "firefox", "-f", "--url", "https://user:pass@example.test"}, 2);
    f.run_cli({"-b", "firefox", "-f", "--url", "https://@example.test"}, 2);
    f.run_cli({"--", "-af"}, 2);
}

TEST(cli, rfc6265_scope_expiry_and_include_expired) {
    CliFixture f;
    f.insert_cookie("hostonly", "TEST-HOST-ONLY");
    f.insert_cookie("domaincookie", "TEST-DOMAIN-ONLY", ".example.test");
    f.insert_cookie("secureonly", "TEST-SECURE-ONLY", "example.test", "/", std::nullopt, 1);
    f.insert_cookie("pathcookie", "TEST-PATH-ONLY", "example.test", "/app");
    f.insert_cookie("sessiononly", "TEST-SESSION-COOKIE", "example.test", "/", 0, 0,
                    0, "", 0, 0, std::nullopt, std::nullopt, 1);
    f.insert_cookie("iphost", "TEST-IP-HOST", "127.0.0.1");
    f.insert_cookie("ipdomain", "TEST-IP-DOMAIN", ".0.0.1");

    auto names = [&](const std::string& url, const std::vector<std::string>& extra = {}) {
        std::vector<std::string> args = {"-b", "firefox", "--profile",
                                         f.profile.string(), "--url", url, "-ac",
                                         "--format", "json"};
        args.insert(args.end(), extra.begin(), extra.end());
        Json report = parse_json(f.run_cli(args).out);
        return report;
    };

    Json sub = names("https://sub.example.test/");
    CHECK(names_of(sub.get()) ==
          std::set<std::string>{"sessionid", "domaincookie"});
    Json http = names("http://example.test/app/page");
    CHECK(names_of(http.get()) ==
          std::set<std::string>{"theme", "hostonly", "pathcookie", "domaincookie",
                                "sessiononly"});
    Json apple = names("https://example.test/apple");
    auto apple_names = names_of(apple.get());
    CHECK(!apple_names.count("auth_token"));
    CHECK(!apple_names.count("pathcookie"));
    CHECK(apple_names.count("sessionid"));
    Json secure = names("https://example.test/app/page");
    CHECK(!names_of(secure.get()).count("expired"));
    json_t* session = cookie_named(secure.get(), "sessiononly");
    CHECK(jbool(jget(session, "session_only")));
    CHECK(json_is_null(jget(session, "expires")));
    CHECK(json_is_number(jget(session, "creation_utc")));
    CHECK(json_is_number(jget(session, "last_accessed")));
    Json expired = names("https://example.test/app/page", {"--include-expired"});
    CHECK(names_of(expired.get()).count("expired"));
    json_t* expired_cookie = cookie_named(expired.get(), "expired");
    CHECK(!jbool(jget(expired_cookie, "session_only")));
    CHECK(json_is_number(jget(expired_cookie, "expires")));
    CHECK_LT(jdouble(jget(expired_cookie, "expires")),
             static_cast<double>(unix_time()));
    CHECK(jbool(jget(cookie_named(expired.get(), "sessiononly"), "session_only")));
    CHECK(names_of(names("http://127.0.0.1/").get()) ==
          std::set<std::string>{"iphost"});
}

TEST(cli, duplicate_scope_keeps_newest_and_warns) {
    CliFixture f;
    int64_t now = unix_time();
    f.insert_cookie("theme", "TEST-NEWER-THEME", "example.test", "/", std::nullopt,
                    0, 0, "", 0, 0, (now + 100) * 1000000LL,
                    (now + 10) * 1000000LL);
    f.insert_cookie("theme", "TEST-NEWEST-THEME", "example.test", "/", std::nullopt,
                    0, 0, "", 0, 0, (now + 100) * 1000000LL,
                    (now + 20) * 1000000LL);
    f.insert_cookie("theme", "TEST-PATH-THEME", "example.test", "/app",
                    std::nullopt, 0, 0, "", 0, 0, (now + 50) * 1000000LL);
    RunResult result = f.extract({"-ac"});
    Json report = parse_json(result.out);
    std::set<std::pair<std::string, std::string>> themes;
    json_t* cookies = jget(report.get(), "cookies");
    for (size_t i = 0; i < json_array_size(cookies); ++i) {
        json_t* cookie = jat(cookies, i);
        if (jfield(cookie, "name") == "theme")
            themes.insert({jfield(cookie, "path"), jfield(cookie, "value")});
    }
    std::set<std::pair<std::string, std::string>> expected = {
        {"/", "TEST-NEWEST-THEME"}, {"/app", "TEST-PATH-THEME"}};
    CHECK(themes == expected);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(5));
    CHECK_CONTAINS(result.err, "warning: duplicate cookie scope");
    CHECK_CONTAINS(result.err, "name=theme");
    CHECK_CONTAINS(result.err, "path=/");
    for (const char* secret : {"TEST-PREFERENCE", "TEST-NEWER-THEME",
                               "TEST-NEWEST-THEME", "TEST-PATH-THEME"})
        CHECK_NOT_CONTAINS(result.err, secret);
}

TEST(cli, cookie_exports) {
    CliFixture f;
    f.insert_cookie("sessiononly", "TEST-SESSION-COOKIE", "example.test", "/", 0, 0,
                    0, "", 0, 0, std::nullopt, std::nullopt, 1);
    Json report = parse_json(f.extract({"-ac"}).out);
    json_t* cookies = jget(report.get(), "cookies");
    std::map<std::string, json_t*> by_name;
    std::vector<std::string> order;
    for (size_t i = 0; i < json_array_size(cookies); ++i) {
        json_t* cookie = jat(cookies, i);
        by_name[jfield(cookie, "name")] = cookie;
        order.push_back(jfield(cookie, "name"));
    }
    std::vector<std::string> expected_order = {
        "auth_token", "sessionid", "csrftoken", "theme", "sessiononly"};
    CHECK(order == expected_order);
    const std::string url = "https://example.test/app/page";

    std::string netscape = f.extract({"-ac", "--format", "netscape"}).out;
    CHECK_STARTS_WITH(netscape, "# Netscape HTTP Cookie File\n");
    std::vector<std::vector<std::string>> rows;
    for (const auto& line : split_lines(netscape)) {
        if (line.empty() || starts_with(line, "# ")) continue;
        rows.push_back(split_string(line, '\t'));
    }
    CHECK_EQ(rows.size(), order.size());
    std::map<std::string, std::vector<std::string>> row_by_name;
    for (size_t i = 0; i < rows.size(); ++i) {
        CHECK_EQ(rows[i].size(), static_cast<size_t>(7));
        CHECK_EQ(rows[i][5], order[i]);
        row_by_name[rows[i][5]] = rows[i];
    }
    CHECK_EQ(row_by_name["sessionid"][0], std::string("#HttpOnly_.example.test"));
    CHECK_EQ(row_by_name["sessionid"][1], std::string("TRUE"));
    CHECK_EQ(row_by_name["sessionid"][3], std::string("TRUE"));
    CHECK_EQ(row_by_name["sessionid"][4],
             std::to_string(static_cast<int64_t>(jdouble(jget(by_name["sessionid"], "expires")))));
    CHECK_EQ(row_by_name["csrftoken"][0], std::string("example.test"));
    CHECK_EQ(row_by_name["csrftoken"][1], std::string("FALSE"));
    CHECK_EQ(row_by_name["auth_token"][0], std::string("#HttpOnly_example.test"));
    CHECK_EQ(row_by_name["auth_token"][1], std::string("FALSE"));
    CHECK_EQ(row_by_name["auth_token"][2], std::string("/app"));
    CHECK_EQ(row_by_name["sessiononly"][4], std::string("0"));
    CHECK_EQ(row_by_name["sessiononly"][6], std::string("TEST-SESSION-COOKIE"));
    int http_only_count = 0;
    for (const auto& row : rows)
        if (starts_with(row[0], "#HttpOnly_")) ++http_only_count;
    CHECK_EQ(http_only_count, 2);

    std::string curl = f.extract({"-ac", "--format", "curl"}).out;
    CHECK_STARTS_WITH(curl, "curl -b '");
    CHECK_CONTAINS(curl, url);
    std::vector<std::string> header_parts =
        split_string(curl.substr(std::string("curl -b '").size(),
                                 curl.find('\'', std::string("curl -b '").size()) -
                                     std::string("curl -b '").size()),
                     ';');
    (void)header_parts;
    CHECK_CONTAINS(curl, "sessionid=TEST-SESSION-ONLY");
    CHECK_CONTAINS(curl, "theme=TEST-PREFERENCE");

    Json har = parse_json(f.extract({"-ac", "--format", "har"}).out);
    CHECK_EQ(jstr(jget(jget(har.get(), "log"), "version")), std::string("1.2"));
    json_t* creator = jget(jget(har.get(), "log"), "creator");
    CHECK(json_is_string(jget(creator, "name")));
    CHECK_EQ(jfield(creator, "version"), jfield(report.get(), "tool_version"));
    json_t* entries = jget(jget(har.get(), "log"), "entries");
    CHECK_EQ(json_array_size(entries), static_cast<size_t>(1));
    json_t* entry = jat(entries, 0);
    CHECK_REGEX(jfield(entry, "startedDateTime"),
                "^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\\.000Z$");
    CHECK_EQ(jint(jget(entry, "time")), static_cast<int64_t>(0));
    CHECK_EQ(jfield(jget(entry, "request"), "url"), url);
    json_t* har_cookies = jget(jget(entry, "request"), "cookies");
    std::map<std::string, json_t*> har_by_name;
    for (size_t i = 0; i < json_array_size(har_cookies); ++i) {
        json_t* cookie = jat(har_cookies, i);
        CHECK_EQ(jfield(cookie, "name"), order[i]);
        har_by_name[jfield(cookie, "name")] = cookie;
    }
    CHECK_EQ(jfield(har_by_name["sessionid"], "domain"), std::string(".example.test"));
    CHECK(jbool(jget(har_by_name["sessionid"], "httpOnly")));
    CHECK(jbool(jget(har_by_name["sessionid"], "secure")));
    CHECK_REGEX(jfield(har_by_name["sessionid"], "expires"),
                "^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\\.000Z$");
    CHECK(!jhas(har_by_name["sessiononly"], "expires"));

    Json burp = parse_json(f.extract({"-ac", "--format", "burp-json"}).out);
    CHECK(json_is_array(burp.get()));
    std::map<std::string, json_t*> burp_by_name;
    for (size_t i = 0; i < json_array_size(burp.get()); ++i) {
        json_t* cookie = jat(burp.get(), i);
        burp_by_name[jfield(cookie, "name")] = cookie;
    }
    CHECK(!jbool(jget(burp_by_name["sessionid"], "hostOnly")));
    CHECK(jbool(jget(burp_by_name["sessionid"], "httpOnly")));
    CHECK(jbool(jget(burp_by_name["sessionid"], "secure")));
    CHECK(jbool(jget(burp_by_name["theme"], "hostOnly")));
    CHECK(!jbool(jget(burp_by_name["theme"], "session")));
    CHECK(json_is_number(jget(burp_by_name["theme"], "expires")));
    CHECK(jbool(jget(burp_by_name["sessiononly"], "session")));
    CHECK(json_is_null(jget(burp_by_name["sessiononly"], "expires")));
    CHECK(json_is_null(jget(burp_by_name["sessiononly"], "expirationDate")));
    for (const char* key : {"name", "value", "domain", "path", "secure", "httpOnly",
                            "hostOnly", "session", "expirationDate", "expires"})
        CHECK(jhas(burp_by_name["theme"], key));

    std::string env = f.extract({"-ac", "--format", "env"}).out;
    auto env_lines = split_lines(env);
    CHECK_EQ(env_lines.size(), static_cast<size_t>(5));
    CHECK_CONTAINS(env, "theme='TEST-PREFERENCE'");

    for (const std::string format : {"netscape", "curl", "har", "burp-json", "env",
                                     "playwright"}) {
        std::string redacted = f.extract({"-ac", "--redact", "--format", format}).out;
        for (const char* secret : {"TEST-SESSION-ONLY", "TEST-CSRF-ONLY",
                                    "TEST-AUTH-ONLY", "TEST-PREFERENCE",
                                    "TEST-SESSION-COOKIE"})
            CHECK_NOT_CONTAINS(redacted, secret);
        CHECK_CONTAINS(redacted, "[redacted]");
    }
    f.insert_cookie("bad-name", "TEST-BAD-NAME");
    RunResult invalid = f.run_cli({"-b", "firefox", "--profile", f.profile.string(),
                                   "--url", url, "-ac", "--format", "env"}, 3);
    CHECK_EQ(invalid.out, std::string());
    CHECK_CONTAINS(invalid.err, "environment variable");
}

TEST(cli, playwright_storage_state) {
    CliFixture f;
    f.insert_cookie("sessiononly", "TEST-SESSION-COOKIE", "example.test", "/", 0, 0,
                    0, "", 0, 0, std::nullopt, std::nullopt, 1);
    f.insert_cookie("strict", "TEST-STRICT", "example.test", "/app", std::nullopt,
                    1, 0, "", 2);
    f.insert_cookie("lax", "TEST-LAX", "example.test", "/app", std::nullopt,
                    0, 1, "", 1);
    // The offline reader maps moz_cookies.sameSite 0/1/2 to none/lax/strict and
    // leaves other values unknown.
    f.insert_cookie("none", "TEST-NONE", "example.test", "/app", std::nullopt,
                    0, 0, "", 0);
    f.insert_cookie("weird", "TEST-WEIRD", "example.test", "/app", std::nullopt,
                    0, 0, "", 4);
    f.insert_cookie("escaped", "TEST-\"quoted\"\\line\nbreak\tend\x01", "example.test",
                    "/app", std::nullopt, 0, 0, "", 1);

    Json report = parse_json(f.extract({"-ac"}).out);
    json_t* cookies = jget(report.get(), "cookies");
    std::map<std::string, json_t*> by_name;
    std::vector<std::string> order;
    for (size_t i = 0; i < json_array_size(cookies); ++i) {
        json_t* cookie = jat(cookies, i);
        by_name[jfield(cookie, "name")] = cookie;
        order.push_back(jfield(cookie, "name"));
    }
    CHECK_EQ(order.size(), static_cast<size_t>(10));

    std::string raw = f.extract({"-ac", "--format", "playwright"}).out;
    Json state = parse_json(raw);
    CHECK(json_is_object(state.get()));
    json_t* list = jget(state.get(), "cookies");
    CHECK(json_is_array(list));
    CHECK_EQ(json_array_size(list), order.size());
    CHECK(json_is_array(jget(state.get(), "origins")));
    CHECK_EQ(json_array_size(jget(state.get(), "origins")), static_cast<size_t>(0));
    std::map<std::string, json_t*> out;
    for (size_t i = 0; i < json_array_size(list); ++i) {
        json_t* cookie = jat(list, i);
        CHECK_EQ(jfield(cookie, "name"), order[i]);
        out[jfield(cookie, "name")] = cookie;
    }
    for (const auto& [name, cookie] : out) {
        (void)name;
        for (const char* key : {"name", "value", "domain", "path", "expires",
                                "httpOnly", "secure"})
            CHECK(jhas(cookie, key));
        CHECK(json_is_string(jget(cookie, "name")));
        CHECK(json_is_string(jget(cookie, "value")));
        CHECK(json_is_string(jget(cookie, "domain")));
        CHECK(json_is_string(jget(cookie, "path")));
        CHECK(json_is_integer(jget(cookie, "expires")));
        CHECK(json_is_boolean(jget(cookie, "httpOnly")));
        CHECK(json_is_boolean(jget(cookie, "secure")));
        CHECK(!jhas(cookie, "hostOnly"));
        CHECK(!jhas(cookie, "session"));
    }
    CHECK_EQ(jfield(out["sessionid"], "domain"), std::string(".example.test"));
    CHECK_EQ(jfield(out["sessionid"], "path"), std::string("/"));
    CHECK_EQ(jfield(out["sessionid"], "value"), std::string("TEST-SESSION-ONLY"));
    CHECK(jbool(jget(out["sessionid"], "httpOnly")));
    CHECK(jbool(jget(out["sessionid"], "secure")));
    CHECK_EQ(jint(jget(out["sessionid"], "expires")),
             static_cast<int64_t>(jdouble(jget(by_name["sessionid"], "expires"))));
    CHECK_EQ(jint(jget(out["sessiononly"], "expires")), static_cast<int64_t>(-1));
    CHECK(!jbool(jget(out["sessiononly"], "httpOnly")));
    CHECK(!jbool(jget(out["sessiononly"], "secure")));
    CHECK_EQ(jfield(out["sessiononly"], "value"), std::string("TEST-SESSION-COOKIE"));
    CHECK_EQ(jfield(out["auth_token"], "path"), std::string("/app"));
    CHECK_EQ(jint(jget(out["auth_token"], "expires")),
             static_cast<int64_t>(jdouble(jget(by_name["auth_token"], "expires"))));
    CHECK_EQ(jfield(out["theme"], "domain"), std::string("example.test"));
    CHECK_EQ(jint(jget(out["theme"], "expires")),
             static_cast<int64_t>(jdouble(jget(by_name["theme"], "expires"))));
    CHECK_EQ(jfield(out["strict"], "sameSite"), std::string("Strict"));
    CHECK_EQ(jfield(out["lax"], "sameSite"), std::string("Lax"));
    CHECK_EQ(jfield(out["none"], "sameSite"), std::string("None"));
    CHECK(!jhas(out["weird"], "sameSite"));
    CHECK_EQ(jfield(out["escaped"], "sameSite"), std::string("Lax"));
    CHECK_EQ(jfield(out["escaped"], "value"),
             std::string("TEST-\"quoted\"\\line\nbreak\tend\x01"));
    CHECK_CONTAINS(raw, "\\\"quoted\\\"");
    CHECK_CONTAINS(raw, "\\nbreak\\tend\\u0001");

    RunResult empty = f.run_cli({"-b", "firefox", "--profile", f.profile.string(),
                                 "--url", "https://not-present.invalid/", "-ac",
                                 "--format", "playwright"});
    Json empty_state = parse_json(empty.out);
    CHECK(json_is_array(jget(empty_state.get(), "cookies")));
    CHECK_EQ(json_array_size(jget(empty_state.get(), "cookies")), static_cast<size_t>(0));
    CHECK(json_is_array(jget(empty_state.get(), "origins")));
    CHECK_EQ(json_array_size(jget(empty_state.get(), "origins")), static_cast<size_t>(0));

    std::string redacted = f.extract({"-ac", "--redact", "--format", "playwright"}).out;
    Json redacted_state = parse_json(redacted);
    for (size_t i = 0; i < json_array_size(jget(redacted_state.get(), "cookies")); ++i)
        CHECK_EQ(jfield(jat(jget(redacted_state.get(), "cookies"), i), "value"),
                 std::string("[redacted]"));
    for (const char* secret : {"TEST-SESSION-ONLY", "TEST-CSRF-ONLY", "TEST-AUTH-ONLY",
                               "TEST-PREFERENCE", "TEST-SESSION-COOKIE", "TEST-STRICT",
                               "TEST-LAX", "TEST-NONE", "TEST-WEIRD"})
        CHECK_NOT_CONTAINS(redacted, secret);

    RunResult unknown = f.run_cli({"-b", "firefox", "--profile", f.profile.string(),
                                   "--url", "https://example.test/app/page", "-ac",
                                   "--format", "playwright-unknown"}, 2);
    CHECK_EQ(unknown.out, std::string());
    CHECK_CONTAINS(unknown.err, "Unknown format");
    std::string help = f.run_cli({"--help"}).out;
    CHECK_CONTAINS(help, "--format VALUE");
    std::string completion = f.run_cli({"completion", "bash"}).out;
    CHECK_CONTAINS(completion, "playwright");
}

TEST(cli, playwright_unknown_same_site_and_session_absence) {
    CliFixture f;
    fs::path profile = f.root / "minimal-playwright";
    Sqlite db = firefox_fixture(profile, false);
    int64_t now = unix_time();
    db.exec_bind("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?)",
                 {"example.test", "/", "plain", "TEST-PLAIN", now + 3600,
                  static_cast<int64_t>(0), static_cast<int64_t>(0), std::string()});
    db.close();
    RunResult result = f.run_cli({"-b", "firefox", "--profile", profile.string(),
                                  "--url", "https://example.test/", "-ac", "--format",
                                  "playwright"});
    Json state = parse_json(result.out);
    json_t* list = jget(state.get(), "cookies");
    CHECK_EQ(json_array_size(list), static_cast<size_t>(4));
    bool found_plain = false;
    for (size_t i = 0; i < json_array_size(list); ++i) {
        json_t* cookie = jat(list, i);
        // SameSite is unavailable in this schema and must not be invented.
        CHECK(!jhas(cookie, "sameSite"));
        if (jfield(cookie, "name") == "plain") {
            found_plain = true;
            CHECK_EQ(jfield(cookie, "value"), std::string("TEST-PLAIN"));
            CHECK_EQ(jfield(cookie, "domain"), std::string("example.test"));
            CHECK_EQ(jfield(cookie, "path"), std::string("/"));
            CHECK_EQ(jint(jget(cookie, "expires")), now + 3600);
            CHECK(json_is_false(jget(cookie, "httpOnly")));
            CHECK(json_is_false(jget(cookie, "secure")));
        }
    }
    CHECK(found_plain);
    CHECK(json_is_array(jget(state.get(), "origins")));
}

TEST(cli, all_cookie_scope) {
    CliFixture f;
    Json report = parse_json(f.extract({"-ac"}).out);
    CHECK(names_of(report.get()) ==
          std::set<std::string>{"sessionid", "csrftoken", "auth_token", "theme"});
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(4));
    CHECK(!jhas(report.get(), "sessions"));
    CHECK(jhas(report.get(), "timings_ms"));
    json_t* cookies = jget(report.get(), "cookies");
    for (size_t i = 0; i < json_array_size(cookies); ++i) {
        json_t* cookie = jat(cookies, i);
        CHECK_EQ(jfield(cookie, "applicability"), std::string("unknown"));
        for (const char* key : {"host_only", "expires", "secure", "http_only",
                                "same_site", "session_only", "partition"})
            CHECK(jhas(cookie, key));
    }
}

TEST(cli, fetch_candidates_and_session_default) {
    CliFixture f;
    Json report = parse_json(f.extract({"-f"}).out);
    CHECK(!jhas(report.get(), "cookies"));
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(3));
    CHECK(json_is_array(jget(report.get(), "sessions")));
    CHECK_GT(json_array_size(jget(report.get(), "sessions")), static_cast<size_t>(0));
    std::string encoded = dump_json(report.get());
    CHECK_NOT_CONTAINS(encoded, "TEST-PREFERENCE");
    CHECK_CONTAINS(encoded, "TEST-SESSION-ONLY");
    Json both = parse_json(f.extract({"-acs"}).out);
    CHECK(jhas(both.get(), "cookies"));
    CHECK(jhas(both.get(), "sessions"));
}

TEST(cli, embedded_default_rules_and_explicit_overrides) {
    CliFixture f;
    fs::path relocated = f.root / "relocated";
    mkdir_p(relocated / "bin", 0700);
    mkdir_p(relocated / "share/bsess", 0700);
    fs::path executable = relocated / "bin/bsess";
    write_file(executable, read_file(binary_path()), 0700);
    fs::path adjacent = relocated / "share/bsess/auth-patterns.json";
    write_file(adjacent, "not valid JSON");
    std::vector<std::string> command = {
        executable.string(), "session", "--profile", f.profile.string(),
        "https://example.test/app/page", "--json"};
    RunResult result = run(command, f.env, 10000, relocated.string());
    CHECK_EQ(result.code, 0);
    CHECK_EQ(jint(jget(parse_json(result.out).get(), "count")), static_cast<int64_t>(3));
    fs::path override_rules = f.root / "patterns.json";
    write_file(override_rules,
               "{\"schema_version\":1,\"generic\":{},\"frameworks\":[]}");
    RunResult overridden = f.run_cli(
        {"session", "--profile", f.profile.string(), "https://example.test/app/page",
         "--json", "--patterns", override_rules.string()});
    CHECK_EQ(jint(jget(parse_json(overridden.out).get(), "count")),
             static_cast<int64_t>(0));
    Env env = f.env;
    env["BSESS_PATTERNS"] = override_rules.string();
    result = run(command, env, 10000, relocated.string());
    CHECK_EQ(result.code, 0);
    CHECK_EQ(jint(jget(parse_json(result.out).get(), "count")), static_cast<int64_t>(0));
    for (const fs::path& path : {adjacent, f.root / "missing-patterns.json"})
        f.run_cli({"session", "--profile", f.profile.string(),
                   "https://example.test/app/page", "--patterns", path.string()}, 3);
}

TEST(cli, redaction_and_empty) {
    CliFixture f;
    std::string text = f.extract({"-acs", "--redact"}).out;
    for (const std::string& marker :
         {std::string("TEST-SESSION-ONLY"), std::string("TEST-CSRF-ONLY"),
          f.profile.string(), std::string("/app/page")})
        CHECK_NOT_CONTAINS(text, marker);
    Json report = parse_json(
        f.run_cli({"-b", "firefox", "--profile", f.profile.string(), "--url",
                   "https://not-present.invalid/", "-ac", "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(0));
}

TEST(cli, tabs_generation_and_url_guard) {
    CliFixture f;
    Json tabs = parse_json(
        f.run_cli({"tabs", "-b", "firefox", "--profile", f.profile.string(),
                   "--format", "json"}).out);
    CHECK_EQ(json_array_size(tabs.get()), static_cast<size_t>(1));
    json_t* tab = jat(tabs.get(), 0);
    CHECK_CONTAINS(jfield(tab, "url"), "/app/page");
    CHECK_NE(jfield(tab, "id"), std::string("1:1"));
    std::vector<std::string> args = {"-b", "firefox", "--profile", f.profile.string(),
                                     "--tab", jfield(tab, "id"), "-cf", "--format",
                                     "json"};
    CHECK_EQ(jint(jget(parse_json(f.run_cli(args).out).get(), "count")),
             static_cast<int64_t>(3));
    std::vector<std::string> wrong = args;
    wrong.insert(wrong.end(), {"--url", "https://example.test/wrong"});
    f.run_cli(wrong, 3);
    fs::path path = f.profile / "sessionstore-backups/recovery.jsonlz4";
    std::string content = read_file(path);
    write_file(path, content);
    f.run_cli(args, 3);
}

TEST(cli, missing_schema_and_unknown_optional) {
    CliFixture f;
    fs::path profile = f.root / "minimal";
    Sqlite db = firefox_fixture(profile, false);
    db.close();
    Json report = parse_json(
        f.run_cli({"-b", "firefox", "--profile", profile.string(), "--url",
                   "https://example.test/", "-ac", "--format", "json"}).out);
    json_t* cookies = jget(report.get(), "cookies");
    for (size_t i = 0; i < json_array_size(cookies); ++i)
        CHECK(json_is_null(jget(jat(cookies, i), "same_site")));
    f.db.exec("ALTER TABLE moz_cookies RENAME TO obsolete");
    f.run_cli({"-b", "firefox", "--profile", f.profile.string(), "--url",
               "https://example.test/", "-ac"}, 3);
}

TEST(cli, offline_formal_id_requires_exact_generation_and_nonzero_coordinates) {
    CliFixture f;
    Json tabs = parse_json(
        f.run_cli({"tabs", "--profile", f.profile.string(), "--json"}).out);
    json_t* tab = jat(tabs.get(), 0);
    std::string id = jfield(tab, "id");
    auto last = id.rfind(':');
    auto second = id.rfind(':', last - 1);
    CHECK(second != std::string::npos);
    std::string prefix = id.substr(0, second);
    CHECK_EQ(id.substr(second + 1), std::string("1:1"));
    CHECK_STARTS_WITH(id, jfield(tab, "generation"));
    for (const std::string& invalid : {
             prefix + ":0:1", prefix + ":1:0", prefix + ":1:1:1", prefix + ":01:1",
             prefix + ":1:01", prefix + ":+1:1", prefix + ":1:-1", prefix + "x:1:1",
             std::string("1:0"), std::string("0:1")}) {
        RunResult result = f.run_cli({"cookies", "--profile", f.profile.string(),
                                      "--tab", invalid, "--json"}, 3);
        CHECK_EQ(result.out, std::string());
    }
}

TEST(cli, private_new_file_output) {
    CliFixture f;
    fs::path output = f.root / "result.json";
    f.extract({"-ac", "--output", output.string()});
    CHECK_EQ(file_mode(output), static_cast<mode_t>(0600));
    CHECK_EQ(jint(jget(parse_json(read_file(output)).get(), "count")),
             static_cast<int64_t>(4));
    f.run_cli({"-b", "firefox", "--profile", f.profile.string(), "--url",
               "https://example.test/", "-ac", "--output", output.string()}, 7);
    fs::path link = f.root / "link";
    symlink_path(output, link);
    f.run_cli({"-b", "firefox", "--profile", f.profile.string(), "--url",
               "https://example.test/", "-ac", "--output", link.string()}, 7);
}

TEST(cli, exclusive_wal_copy) {
    CliFixture f;
    f.db.close();
    f.db.open(f.profile / "cookies.sqlite");
    f.db.exec("PRAGMA locking_mode=EXCLUSIVE");
    f.db.exec("PRAGMA journal_mode=WAL");
    int64_t now = unix_time();
    f.db.exec_bind(
        "INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {"example.test", "/", "sid", "TEST-WAL", now + 3600,
         static_cast<int64_t>(0), static_cast<int64_t>(1), std::string(),
         static_cast<int64_t>(0), static_cast<int64_t>(0), now * 1000000LL,
         now * 1000000LL, static_cast<int64_t>(0)});
    auto snapshot = [&]() {
        std::map<std::string, std::string> values;
        for (const auto& path : list_dir(f.profile)) {
            if (!path_is_file(path)) continue;
            struct stat info {};
            ::stat(path.c_str(), &info);
            values[path.filename().string()] =
                std::to_string(info.st_ino) + ":" +
                std::to_string(static_cast<int64_t>(info.st_mtim.tv_nsec)) + ":" +
                std::to_string(info.st_size) + ":" +
                std::to_string(info.st_mode & 0777) + ":" + sha256_file(path);
        }
        return values;
    };
    auto before = snapshot();
    Json report = parse_json(f.extract({"-ac"}).out);
    CHECK_CONTAINS(dump_json(report.get()), "TEST-WAL");
    std::string source = dump_json(jget(report.get(), "source"));
    std::transform(source.begin(), source.end(), source.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    CHECK_CONTAINS(source, "copy");
    for (const std::string format : {"netscape", "curl", "har", "burp-json", "env",
                                     "playwright"})
        f.extract({"-ac", "--format", format});
    CHECK(before == snapshot());
}

TEST(cli, malformed_session_and_invalid_rules) {
    CliFixture f;
    fs::path backup = f.profile / "sessionstore-backups/recovery.jsonlz4";
    for (const std::string& content :
         {std::string("invalid"),
          std::string("mozLz40\0", 8) + std::string("\xff\xff\xff\xff", 4) + "\0",
          std::string("mozLz40\0", 8) + std::string("\x14\0\0\0", 4) + "\xff"}) {
        write_file(backup, content);
        f.run_cli({"tabs", "-b", "firefox", "--profile", f.profile.string()}, 3);
    }
    fs::path rules = f.root / "rules.json";
    write_file(rules, "{\"schema_version\":2}");
    f.run_cli({"-b", "firefox", "--profile", f.profile.string(), "--url",
               "https://example.test/", "-f", "--patterns", rules.string()}, 3);
}

TEST(cli, ndjson_doctor_and_unsupported) {
    CliFixture f;
    std::string report = f.extract({"-ac", "--format", "ndjson"}).out;
    CHECK_EQ(split_lines(report).size(), static_cast<size_t>(1));
    parse_json(report);
    RunResult doctor = f.run_cli({"doctor", "-b", "firefox", "--profile",
                                  f.profile.string(), "--format", "json"});
    CHECK_NOT_CONTAINS(doctor.out, "TEST-SESSION-ONLY");
    f.run_cli({"-b", "chrome", "--backend", "offline", "--profile",
               f.profile.string(), "--url", "https://example.test/", "-ac"}, 3);
    f.run_cli({"-b", "firefox", "--backend", "offline", "--instance", "invalid",
               "-ac", "--url", "https://example.test/"}, 2);
}

TEST(cli, chrome_offline_metadata_diagnostic) {
    CliFixture f;
    fs::path chrome = f.root / "chrome";
    mkdir_path(chrome, 0700);
    Sqlite db(chrome / "Cookies");
    db.exec("CREATE TABLE cookies(host_key TEXT,value TEXT,encrypted_value BLOB)");
    db.exec_bind("INSERT INTO cookies VALUES ('example.test','',?)",
                 {std::vector<unsigned char>{'S', 'Y', 'N', 'T', 'H', 'E', 'T', 'I', 'C'}});
    db.close();
    Json report = parse_json(
        f.run_cli({"doctor", "-b", "chrome", "--backend", "offline", "--profile",
                   chrome.string(), "--format", "json"}).out);
    CHECK(!jbool(jget(report.get(), "cookie_extraction")));
    CHECK_EQ(jint(jget(report.get(), "encrypted_records")), static_cast<int64_t>(1));
    CHECK_EQ(jfield(report.get(), "key_storage_provider"),
             std::string("normal-user-session-api"));
    CHECK(jhas(report.get(), "key_store"));
    CHECK_NOT_CONTAINS(dump_json(report.get()), "SYNTHETIC-ENCRYPTED");
}

TEST(cli, chrome_wal_probe_has_no_source_side_effects) {
    CliFixture f;
    fs::path chrome = f.root / "chrome-wal";
    mkdir_path(chrome, 0700);
    Sqlite db(chrome / "Cookies");
    db.exec("PRAGMA locking_mode=EXCLUSIVE");
    db.exec("PRAGMA journal_mode=WAL");
    db.exec("CREATE TABLE cookies(host_key TEXT,value TEXT,encrypted_value BLOB)");
    std::map<std::string, std::string> before;
    for (const auto& path : list_dir(chrome))
        if (path_is_file(path)) before[path.filename().string()] = read_file(path);
    Json report = parse_json(
        f.run_cli({"doctor", "-b", "chrome", "--backend", "offline", "--profile",
                   chrome.string(), "--format", "json"}).out);
    CHECK_CONTAINS(jfield(report.get(), "schema_probe"), "deferred");
    CHECK(json_is_null(jget(report.get(), "records")));
    std::map<std::string, std::string> after;
    for (const auto& path : list_dir(chrome))
        if (path_is_file(path)) after[path.filename().string()] = read_file(path);
    CHECK(before == after);
    CHECK(!path_exists(chrome / "Cookies-shm"));
    db.close();
}

TEST(cli, rules_duplicates_and_chunks) {
    CliFixture f;
    int64_t now = unix_time() + 3600;
    for (const auto& [name, path] :
         std::vector<std::pair<std::string, std::string>>{
             {"sid", "/"}, {"sid", "/app"},
             {"__Secure-authjs.session-token.0", "/"},
             {"__Secure-authjs.session-token.2", "/"}}) {
        f.db.exec_bind(
            "INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
            {"example.test", path, name, "TEST-CHUNK", now, static_cast<int64_t>(1),
             static_cast<int64_t>(1), std::string(), static_cast<int64_t>(0),
             static_cast<int64_t>(0), unix_time() * 1000000LL,
             unix_time() * 1000000LL, static_cast<int64_t>(0)});
    }
    Json report = parse_json(f.extract({"-sf"}).out);
    std::string warnings;
    json_t* sessions = jget(report.get(), "sessions");
    for (size_t i = 0; i < json_array_size(sessions); ++i)
        warnings += dump_json(jget(jat(sessions, i), "warnings"));
    CHECK_CONTAINS(warnings, "Duplicate");
    CHECK_CONTAINS(warnings, "Chunk");
}

int main(int argc, char** argv) { return test_main(argc, argv); }
