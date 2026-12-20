// Synthetic-only offline backend tests; run inside `nix develop`.
#include "harness.hpp"

using namespace bs_test;

namespace {

const char* kDriver = R"DRIVER(
#include "bsess.h"
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
    bs_error e = {0};
    json_t *result = NULL, *source = NULL;
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "profiles")) result = bs_ff_profiles(&e);
    else if (!strcmp(argv[1], "default")) {
        char *path = bs_ff_default_profile(&e);
        if (path) { result = json_string(path); free(path); }
    } else if (!strcmp(argv[1], "profile")) {
        char *path = bs_ff_profile(argc > 2 ? argv[2] : NULL, &e);
        if (path) { result = json_string(path); free(path); }
    } else if (!strcmp(argv[1], "tabs")) result = bs_ff_tabs(argv[2], &e);
    else if (!strcmp(argv[1], "doctor")) result = bs_ff_doctor(argv[2], &e);
    else if (!strcmp(argv[1], "cookies")) {
        bs_options o = {.all=true, .context=argc > 4 ? argv[4] : NULL};
        json_t *cookies = bs_ff_cookies(argv[2], &o, argv[3], &source, &e);
        if (cookies) result = json_pack("{s:o,s:o}", "cookies", cookies, "source", source);
    }
    if (!result) {
        fprintf(stderr, "offline error %d: %s\n", e.code, e.message);
        return e.code ? e.code : 1;
    }
    json_dumpf(result, stdout, JSON_ENCODE_ANY | JSON_COMPACT);
    json_decref(result);
    return 0;
}
)DRIVER";

struct OfflineFixture {
    static fs::path build_driver() {
        static fs::path cached;
        if (!cached.empty()) return cached;
        static TempDir build("offline-build-");
        fs::path source = build.path() / "driver.c";
        write_file(source, kDriver);
        fs::path driver = build.path() / "driver";
        fs::path root = source_root({"include/bsess.h", "src/offline.c",
                                     "src/offline_sessionstore.c", "src/util.c",
                                     "src/cookie.c", "src/cookie_json.c",
                                     "src/platform_posix.c", "src/platform_linux.c"});
        RunResult flags = run({"pkg-config", "--cflags", "--libs", "sqlite3", "liblz4",
                               "jansson", "libcurl"});
        CHECK_EQ(flags.code, 0);
        std::vector<std::string> args = {
            env_get(env_current(), "CC", "cc"), "-D_GNU_SOURCE", "-std=c17", "-Wall",
            "-Wextra", "-Wpedantic", "-Wconversion"};
        const std::string extra = env_get(env_current(), "BSESS_TEST_CFLAGS");
        if (!extra.empty()) {
            for (const auto& token : split_string(extra, ' '))
                if (!token.empty()) args.push_back(token);
        }
        args.push_back("-I" + (root / "include").string());
        args.push_back(source.string());
        for (const char* file : {"src/offline.c", "src/offline_sessionstore.c",
                                 "src/util.c", "src/cookie.c", "src/cookie_json.c",
                                 "src/platform_posix.c", "src/platform_linux.c"})
            args.push_back((root / file).string());
        args.push_back("-o");
        args.push_back(driver.string());
        for (const auto& token : split_string(trim(flags.out), ' '))
            if (!token.empty()) args.push_back(token);
        RunResult compile = run(args);
        if (compile.code != 0)
            throw Failure(__FILE__, __LINE__, "driver compile failed: " + compile.err);
        cached = driver;
        return cached;
    }

    TempDir temp{"offline-fixture-"};
    fs::path root = temp.path();
    fs::path home = root / "home";
    fs::path runtime = root / "runtime";
    fs::path profile = home / ".mozilla/firefox/synthetic.default";
    Env env;
    fs::path driver;

    OfflineFixture() {
        mkdir_path(home, 0700);
        mkdir_path(runtime, 0700);
        mkdir_p(profile, 0700);
        env = env_current();
        env["HOME"] = home.string();
        env["XDG_CONFIG_HOME"] = (home / ".config").string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        driver = build_driver();
    }

    RunResult raw(const std::vector<std::string>& args, int code = 0) {
        std::vector<std::string> argv = {driver.string()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env, 20000);
        CHECK_EQ(result.code, code);
        return result;
    }

    Json command(const std::vector<std::string>& args, int code = 0) {
        RunResult result = raw(args, code);
        if (code != 0) return Json(json_null());
        return parse_json(result.out);
    }

    void registry(const std::string& extra = "") {
        write_file(profile.parent_path() / "profiles.ini",
                   "[Profile0]\nName=synthetic\nIsRelative=1\nPath=synthetic.default\n"
                   "Default=1\n" + extra);
    }

    fs::path session(const std::string& file =
                         "sessionstore-backups/recovery.jsonlz4",
                     const std::string* custom = nullptr) {
        static const std::string default_session =
            "{\"windows\":[{\"tabs\":[{\"index\":1,\"userContextId\":4,"
            "\"entries\":[{\"url\":\"https://fixture.test/current\","
            "\"title\":\"synthetic\"},{\"url\":\"https://fixture.test/forward\"}]}]}]}";
        fs::path path = profile / file;
        mkdir_p(path.parent_path(), 0700);
        write_file(path, mozlz4_compressed(custom ? *custom : default_session));
        return path;
    }

    Sqlite database(bool optional = true, bool wal = false) {
        Sqlite db(profile / "cookies.sqlite");
        if (wal) {
            db.exec("PRAGMA journal_mode=WAL");
            db.exec("PRAGMA wal_autocheckpoint=0");
        }
        if (optional)
            db.exec("CREATE TABLE moz_cookies ("
                    "name TEXT, value TEXT, host TEXT, path TEXT, expiry INTEGER, "
                    "isSecure INTEGER, isHttpOnly INTEGER, sameSite INTEGER, "
                    "isSession INTEGER, originAttributes TEXT)");
        else
            db.exec("CREATE TABLE moz_cookies (name TEXT, value TEXT, host TEXT, path TEXT)");
        return db;
    }

    void insert(Sqlite& db, const std::string& name, const std::string& host = ".fixture.test",
                const std::string& path = "/", const std::string& origin = "",
                int64_t expiry = 4102444800, int secure = 0, int session = 0) {
        db.exec_bind("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?)",
                     {name, std::string("synthetic-value"), host, path, expiry,
                      static_cast<int64_t>(secure), static_cast<int64_t>(1),
                      static_cast<int64_t>(1), static_cast<int64_t>(session), origin});
    }

    void assert_clean() {
        CHECK(rglob(runtime, "offline-*").empty());
    }
};

}  // namespace

TEST(offline_extra, profile_registry_and_ambiguity) {
    OfflineFixture f;
    f.registry();
    Json profiles = f.command({"profiles"});
    CHECK_EQ(json_array_size(profiles.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(profiles.get(), 0), "id"), std::string("Profile0"));
    CHECK_EQ(jstr(f.command({"profile", "synthetic"}).get()), f.profile.string());
    CHECK_EQ(jstr(f.command({"profile", "Profile0"}).get()), f.profile.string());
    CHECK_EQ(jstr(f.command({"profile"}).get()), f.profile.string());
    fs::path other = f.profile.parent_path() / "other";
    mkdir_path(other, 0700);
    f.registry("[Profile1]\nName=other\nIsRelative=1\nPath=other\n");
    f.command({"profile"}, 2);
    CHECK_EQ(jstr(f.command({"profile", other.string()}).get()), other.string());
}

TEST(offline_extra, profile_aliases_retain_selectable_ids) {
    OfflineFixture f;
    f.registry("[Profile1]\nName=alias\nIsRelative=1\nPath=synthetic.default\n");
    CHECK_EQ(jstr(f.command({"profile"}).get()), f.profile.string());
    CHECK_EQ(jstr(f.command({"profile", "Profile1"}).get()), f.profile.string());
    CHECK_EQ(jstr(f.command({"profile", "alias"}).get()), f.profile.string());
}

TEST(offline_extra, install_section_selects_firefox_default) {
    OfflineFixture f;
    fs::path other = f.profile.parent_path() / "other";
    mkdir_path(other, 0700);
    write_file(f.profile.parent_path() / "profiles.ini",
               "[Profile0]\nName=synthetic\nIsRelative=1\nPath=synthetic.default\n"
               "[Profile1]\nName=other\nIsRelative=1\nPath=other\nDefault=1\n"
               "[Install4F96D1932A9F858E]\nDefault=synthetic.default\nLocked=1\n");
    Json profiles = f.command({"profiles"});
    std::map<std::string, bool> flags;
    for (size_t i = 0; i < json_array_size(profiles.get()); ++i) {
        json_t* profile = jat(profiles.get(), i);
        flags[jfield(profile, "name")] = jbool(jget(profile, "default"));
    }
    std::map<std::string, bool> expected = {{"synthetic", true}, {"other", false}};
    CHECK(flags == expected);
    CHECK_EQ(jstr(f.command({"default"}).get()), f.profile.string());
}

TEST(offline_extra, matching_alias_order_preserves_selection_and_listing) {
    OfflineFixture f;
    std::vector<std::pair<std::string, std::string>> records = {
        {"Profile7", "unrelated"}, {"Profile2", "selected"}, {"Profile9", "selected"}};
    fs::path registry = f.profile.parent_path() / "profiles.ini";
    std::vector<size_t> order = {0, 1, 2};
    do {
        std::string content;
        for (size_t index : order)
            content += "[" + records[index].first + "]\nName=" + records[index].second +
                       "\nIsRelative=1\nPath=synthetic.default\n";
        write_file(registry, content);
        Json profiles = f.command({"profiles"});
        for (size_t i = 0; i < order.size(); ++i) {
            json_t* profile = jat(profiles.get(), i);
            CHECK_EQ(jfield(profile, "id"), records[order[i]].first);
            CHECK_EQ(jfield(profile, "name"), records[order[i]].second);
            CHECK_EQ(jfield(profile, "path"), f.profile.string());
        }
        for (const std::string& selection :
             {std::string("selected"), std::string("Profile2"), std::string(""),
              f.profile.string()})
            CHECK_EQ(jstr(f.command({"profile", selection}).get()), f.profile.string());
        CHECK_EQ(jstr(f.command({"profile"}).get()), f.profile.string());
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST(offline_extra, duplicate_name_counts_distinct_matching_paths) {
    OfflineFixture f;
    fs::path other = f.profile.parent_path() / "other";
    mkdir_path(other, 0700);
    f.registry("[Profile1]\nName=selected\nIsRelative=1\nPath=synthetic.default\n"
               "[Profile2]\nName=selected\nIsRelative=1\nPath=other\n"
               "[Profile3]\nName=selected\nIsRelative=1\nPath=other\n");
    for (const std::string& selection : {std::string("selected"), std::string("")}) {
        RunResult error = f.raw({"profile", selection}, 2);
        CHECK_EQ(error.err,
                 std::string("offline error 2: Firefox profile selection is ambiguous; run "
                             "profiles, then use --profile ID or session --pick\n"));
    }
    CHECK_EQ(jstr(f.command({"profile", "Profile1"}).get()), f.profile.string());
    CHECK_EQ(jstr(f.command({"profile", "Profile2"}).get()), other.string());
}

TEST(offline_extra, default_counts_only_default_marked_aliases) {
    OfflineFixture f;
    fs::path other = f.profile.parent_path() / "other";
    mkdir_path(other, 0700);
    fs::path registry = f.profile.parent_path() / "profiles.ini";
    for (const auto& flags : std::vector<std::array<bool, 3>>{
             {false, true, false}, {true, false, false}, {true, true, false},
             {false, true, true}}) {
        std::string content;
        std::vector<std::string> paths = {"synthetic.default", "synthetic.default", "other"};
        for (size_t i = 0; i < 3; ++i)
            content += "[Profile" + std::to_string(i) + "]\nName=alias" +
                       std::to_string(i) + "\nIsRelative=1\nPath=" + paths[i] +
                       "\nDefault=" + std::to_string(flags[i]) + "\n";
        write_file(registry, content);
        Json profiles = f.command({"profiles"});
        for (size_t i = 0; i < 3; ++i)
            CHECK_EQ(jbool(jget(jat(profiles.get(), i), "default")), flags[i]);
        if (flags[2]) {
            RunResult error = f.raw({"default"}, 2);
            CHECK_EQ(error.err,
                     std::string("offline error 2: Multiple default profiles; run profiles "
                                 "and use --profile ID or session --pick\n"));
        } else {
            CHECK_EQ(jstr(f.command({"default"}).get()), f.profile.string());
        }
        f.command({"profile"}, 2);
    }
}

TEST(offline_extra, profile_directory_bypass_and_errors_precede_registry_discovery) {
    OfflineFixture f;
    fs::path registry = f.profile.parent_path() / "profiles.ini";
    write_file(registry, std::string(8192, 'x') + "\n");
    CHECK_EQ(jstr(f.command({"profile", (f.profile / ".." / f.profile.filename()).string()}).get()),
             f.profile.string());
    for (const std::vector<std::string>& command :
         {std::vector<std::string>{"profiles"}, std::vector<std::string>{"default"},
          std::vector<std::string>{"profile", "missing"}}) {
        RunResult error = f.raw(command, 3);
        CHECK_EQ(error.err, std::string("offline error 3: Invalid Firefox profile registry\n"));
    }
    RunResult missing = f.raw({"profile", (f.profile / "missing").string()}, 3);
    CHECK_CONTAINS(missing.err, "Cannot access profile directory");
    CHECK_NOT_CONTAINS(missing.err, "registry");
    fs::path regular = f.profile / "not-directory";
    write_file(regular, "synthetic");
    RunResult regular_error = f.raw({"profile", regular.string()}, 7);
    CHECK_CONTAINS(regular_error.err, "Cannot access profile directory");
    CHECK_NOT_CONTAINS(regular_error.err, "registry");
    f.registry();
    RunResult not_found = f.raw({"profile", "missing"}, 3);
    CHECK_EQ(not_found.err,
             std::string("offline error 3: No matching Firefox profile; use --profile with "
                         "the Root Directory from Firefox about:profiles\n"));
}

TEST(offline_extra, install_defaults_count_distinct_paths_not_profile_aliases) {
    OfflineFixture f;
    fs::path other = f.profile.parent_path() / "other";
    mkdir_path(other, 0700);
    fs::path registry = f.profile.parent_path() / "profiles.ini";
    write_file(registry,
               "[Profile0]\nName=synthetic\nIsRelative=1\nPath=synthetic.default\n"
               "[Profile1]\nName=other\nIsRelative=1\nPath=other\nDefault=1\n"
               "[Profile2]\nName=alias\nIsRelative=1\nPath=synthetic.default\n"
               "[InstallA]\nDefault=synthetic.default\nLocked=1\n");
    CHECK_EQ(jstr(f.command({"default"}).get()), f.profile.string());
    CHECK_EQ(jstr(f.command({"profile", "Profile2"}).get()), f.profile.string());
    append_file(registry, "[InstallB]\nDefault=other\nLocked=1\n");
    f.command({"default"}, 2);
}

TEST(offline_extra, install_absolute_path_order_and_unmatched_legacy_fallback) {
    OfflineFixture f;
    fs::path other = f.profile.parent_path() / "other";
    mkdir_path(other, 0700);
    std::string profiles =
        "[Profile0]\nName=synthetic\nIsRelative=1\nPath=synthetic.default\n"
        "[Profile1]\nName=other\nIsRelative=1\nPath=other\nDefault=1\n";
    fs::path registry = f.profile.parent_path() / "profiles.ini";
    std::string install = "[InstallA]\nDefault=" + f.profile.string() + "\nLocked=1\n";
    for (const std::string& content : {install + profiles, profiles + install}) {
        write_file(registry, content);
        CHECK_EQ(jstr(f.command({"default"}).get()), f.profile.string());
    }
    write_file(registry, profiles + "[InstallA]\nDefault=missing\nLocked=1\n");
    CHECK_EQ(jstr(f.command({"default"}).get()), other.string());
}

TEST(offline_extra, tabs_history_index_and_generation) {
    OfflineFixture f;
    fs::path path = f.session();
    Json first = f.command({"tabs", f.profile.string()});
    Json again = f.command({"tabs", f.profile.string()});
    CHECK_JSON_EQ(first.get(), again.get());
    json_t* tab = jat(first.get(), 0);
    CHECK_EQ(jfield(tab, "url"), std::string("https://fixture.test/current"));
    CHECK_EQ(jfield(tab, "context"), std::string("4"));
    CHECK_EQ(jfield(tab, "id"), jfield(tab, "generation") + ":1:1");
    int64_t stamp = mtime_ns(path);
    set_mtime_ns(path, stamp + 1000000);
    Json changed = f.command({"tabs", f.profile.string()});
    CHECK_NE(jfield(jat(changed.get(), 0), "id"), jfield(tab, "id"));
}

TEST(offline_extra, session_fallback_and_bounds) {
    OfflineFixture f;
    f.session("sessionstore-backups/previous.jsonlz4");
    fs::path primary = f.profile / "sessionstore-backups/recovery.jsonlz4";
    write_file(primary, std::string("mozLz40\0", 8) + std::string("\xff\xff\xff\xffx", 5));
    CHECK_EQ(json_array_size(f.command({"tabs", f.profile.string()}).get()),
             static_cast<size_t>(1));
    unlink_path(f.profile / "sessionstore-backups/previous.jsonlz4");
    f.command({"tabs", f.profile.string()}, 3);
    const std::string malformed_session = R"({"windows":[{"tabs":[{"index":3,"entries":[
                  {"url":"https://fixture.test/"}]}]}]})";
    f.session("sessionstore-backups/recovery.jsonlz4", &malformed_session);
    f.command({"tabs", f.profile.string()}, 3);
}

TEST(offline_extra, snapshot_missing_diagnostic_does_not_mask_corruption_or_permissions) {
    OfflineFixture f;
    RunResult missing = f.raw({"tabs", f.profile.string()}, 3);
    CHECK_CONTAINS(missing.err, "no saved session snapshot");
    fs::path primary = f.profile / "sessionstore-backups/recovery.jsonlz4";
    mkdir_p(primary.parent_path(), 0700);
    write_file(primary, "synthetic-corrupt-header");
    RunResult broken = f.raw({"tabs", f.profile.string()}, 3);
    CHECK_CONTAINS(broken.err, "Invalid Mozilla LZ4 session header");
    CHECK_NOT_CONTAINS(broken.err, "no saved session snapshot");
    if (::geteuid() != 0) {
        chmod_path(primary, 0);
        RunResult denied = f.raw({"tabs", f.profile.string()}, 5);
        CHECK_NOT_CONTAINS(denied.err, "no saved session snapshot");
        chmod_path(primary, 0600);
    }
}

TEST(offline_extra, all_saved_snapshot_fallback_locations) {
    OfflineFixture f;
    for (const std::string filename :
         {"sessionstore-backups/recovery.jsonlz4", "sessionstore.jsonlz4",
          "sessionstore-backups/recovery.baklz4", "sessionstore-backups/previous.jsonlz4",
          "sessionstore.js"}) {
        fs::path path;
        if (filename == "sessionstore.js") {
            path = f.profile / filename;
            write_file(path, "{\"windows\":[]}");
            CHECK_EQ(json_array_size(f.command({"tabs", f.profile.string()}).get()),
                     static_cast<size_t>(0));
        } else {
            path = f.session(filename);
            CHECK_EQ(json_array_size(f.command({"tabs", f.profile.string()}).get()),
                     static_cast<size_t>(1));
        }
        unlink_path(path);
    }
}

TEST(offline_extra, scoped_cookies_context_path_and_metadata) {
    OfflineFixture f;
    Sqlite db = f.database();
    f.insert(db, "in_scope");
    f.insert(db, "host_only", "fixture.test");
    f.insert(db, "other_site", ".other.test");
    f.insert(db, "wrong_path", ".fixture.test", "/unrelated");
    f.insert(db, "boundary_path", ".fixture.test", "/app");
    f.insert(db, "container_three", ".fixture.test", "/", "^userContextId=3");
    f.insert(db, "future_container", ".fixture.test", "/",
             "^userContextId=3&futureIsolation=x");
    f.insert(db, "expired", ".fixture.test", "/", "", 1);
    f.insert(db, "secure", ".fixture.test", "/", "", 4102444800, 1);
    f.insert(db, "session", ".fixture.test", "/", "", 0, 0, 1);
    f.insert(db, "partitioned", ".fixture.test", "/",
             "^userContextId=3&partitionKey=%28https%2Cfixture.test%29");
    std::string before = read_file(f.profile / "cookies.sqlite");
    db.close();
    Json result = f.command(
        {"cookies", f.profile.string(), "https://fixture.test/application"});
    std::set<std::string> names;
    for (size_t i = 0; i < json_array_size(jget(result.get(), "cookies")); ++i)
        names.insert(jfield(jat(jget(result.get(), "cookies"), i), "name"));
    CHECK(names ==
          (std::set<std::string>{"in_scope", "host_only", "secure", "session"}));
    CHECK_EQ(jfield(jget(result.get(), "source"), "access_path"),
             std::string("direct"));
    CHECK(jbool(jget(jget(result.get(), "source"), "persisted_only")));
    CHECK_EQ(before, read_file(f.profile / "cookies.sqlite"));
    Json container = f.command({"cookies", f.profile.string(),
                                "https://fixture.test/app/page", "3"});
    std::set<std::string> container_names;
    json_t* partitioned = nullptr;
    json_t* future = nullptr;
    for (size_t i = 0; i < json_array_size(jget(container.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(container.get(), "cookies"), i);
        container_names.insert(jfield(cookie, "name"));
        if (jfield(cookie, "name") == "partitioned") partitioned = cookie;
        if (jfield(cookie, "name") == "future_container") future = cookie;
    }
    CHECK(container_names ==
          (std::set<std::string>{"container_three", "future_container", "partitioned"}));
    CHECK_EQ(jfield(partitioned, "context"), std::string("3"));
    CHECK_EQ(jfield(partitioned, "partition"), std::string("(https,fixture.test)"));
    CHECK_EQ(jfield(partitioned, "applicability"), std::string("unknown"));
    CHECK_EQ(jfield(partitioned, "origin_attributes"),
             std::string("^userContextId=3&partitionKey=%28https%2Cfixture.test%29"));
    CHECK(json_is_null(jget(future, "partition")));
    f.command({"cookies", f.profile.string(), "https://fixture.test/", "not-numeric"}, 2);
    f.assert_clean();
}

TEST(offline_extra, optional_fields_unknown_and_missing_required) {
    OfflineFixture f;
    Sqlite db = f.database(false);
    db.exec("INSERT INTO moz_cookies VALUES ('minimal','synthetic-value','.fixture.test','/')");
    db.close();
    Json result =
        f.command({"cookies", f.profile.string(), "https://fixture.test/"});
    CHECK_EQ(json_array_size(jget(result.get(), "cookies")), static_cast<size_t>(1));
    json_t* cookie = jat(jget(result.get(), "cookies"), 0);
    for (const char* key : {"expires", "secure", "http_only", "same_site",
                            "session_only", "context", "origin_attributes", "partition"})
        CHECK(json_is_null(jget(cookie, key)));
    Sqlite alter(f.profile / "cookies.sqlite");
    alter.exec("ALTER TABLE moz_cookies RENAME COLUMN host TO not_host");
    alter.close();
    f.command({"cookies", f.profile.string(), "https://fixture.test/"}, 4);
}

TEST(offline_extra, origin_attributes_preserve_known_context_and_unknown_isolation) {
    OfflineFixture f;
    struct Case {
        const char* name;
        const char* origin;
        const char* context;
        const char* partition;
    };
    const std::vector<Case> cases = {
        {"encoded", "^userContextId=%30%33&partitionKey=%28https%2Ctop.test%29",
         "03", "(https,top.test)"},
        {"duplicate_context", "^userContextId=3&userContextId=4", nullptr, ""},
        {"bad_context", "^userContextId=%78", nullptr, ""},
        {"nul_context", "^userContextId=3%00", nullptr, nullptr},
        {"duplicate_partition", "^userContextId=3&partitionKey=a&partitionKey=b", "3", nullptr},
        {"bad_partition", "^userContextId=3&partitionKey=%zz", "3", nullptr},
        {"nul_partition", "^userContextId=3&partitionKey=top%00hidden", "3", nullptr},
        {"future", "^userContextId=3&futureIsolation=opaque", "3", nullptr},
        {"first_party", "^userContextId=3&firstPartyDomain=top.test", "3", nullptr},
        {"private", "^userContextId=3&privateBrowsingId=1", "3", nullptr},
        {"mobile", "^userContextId=3&geckoViewSessionContextId=opaque", "3", nullptr},
        {"known_empty",
         "^userContextId=3&privateBrowsingId=0&firstPartyDomain="
         "&geckoViewSessionContextId=",
         "3", ""},
        {"missing_equals", "^userContextId=3&broken", nullptr, nullptr},
        {"missing_prefix", "not-origin-attributes", nullptr, nullptr}};
    Sqlite db = f.database();
    for (const auto& item : cases) f.insert(db, item.name, ".fixture.test", "/", item.origin);
    db.close();
    Json result = f.command(
        {"cookies", f.profile.string(), "https://fixture.test/", "3"});
    std::map<std::string, json_t*> cookies;
    for (size_t i = 0; i < json_array_size(jget(result.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(result.get(), "cookies"), i);
        cookies[jfield(cookie, "name")] = cookie;
    }
    CHECK_EQ(cookies.size(), cases.size());
    for (const auto& item : cases) {
        json_t* cookie = cookies[item.name];
        CHECK_EQ(jfield(cookie, "origin_attributes"), std::string(item.origin));
        if (item.context) CHECK_EQ(jfield(cookie, "context"), std::string(item.context));
        else CHECK(json_is_null(jget(cookie, "context")));
        if (item.partition) CHECK_EQ(jfield(cookie, "partition"), std::string(item.partition));
        else CHECK(json_is_null(jget(cookie, "partition")));
        CHECK_EQ(jfield(cookie, "applicability"), std::string("unknown"));
    }
}

TEST(offline_extra, sqlite_partition_overrides_origin_without_losing_context) {
    OfflineFixture f;
    Sqlite db = f.database();
    db.exec("ALTER TABLE moz_cookies ADD COLUMN partitionKey TEXT");
    std::vector<std::string> origins = {"^userContextId=3&partitionKey=origin",
                                        "^userContextId=3&futureIsolation=opaque"};
    for (size_t index = 0; index < origins.size(); ++index)
        db.exec_bind("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?)",
                     {std::to_string(index), std::string("synthetic-value"),
                      std::string("fixture.test"), std::string("/"),
                      static_cast<int64_t>(4102444800), static_cast<int64_t>(0),
                      static_cast<int64_t>(1), static_cast<int64_t>(2),
                      static_cast<int64_t>(0), origins[index],
                      std::string("sqlite-partition")});
    db.close();
    Json result =
        f.command({"cookies", f.profile.string(), "https://fixture.test/", "3"});
    CHECK_EQ(json_array_size(jget(result.get(), "cookies")), static_cast<size_t>(2));
    for (size_t i = 0; i < origins.size(); ++i) {
        json_t* cookie = jat(jget(result.get(), "cookies"), i);
        CHECK_EQ(jfield(cookie, "partition"), std::string("sqlite-partition"));
        CHECK_EQ(jfield(cookie, "context"), std::string("3"));
        CHECK_EQ(jfield(cookie, "origin_attributes"), origins[i]);
        CHECK(jbool(jget(cookie, "host_only")));
        CHECK_EQ(jfield(cookie, "host_only_basis"),
                 std::string("Firefox leading-dot storage convention"));
        CHECK_EQ(jfield(cookie, "same_site"), std::string("strict"));
    }
}

TEST(offline_extra, exclusive_lock_private_copy) {
    OfflineFixture f;
    Sqlite db = f.database();
    f.insert(db, "locked");
    std::string before = read_file(f.profile / "cookies.sqlite");
    db.exec("BEGIN EXCLUSIVE");
    Json result = f.command({"cookies", f.profile.string(), "https://fixture.test/"});
    CHECK_EQ(json_array_size(jget(result.get(), "cookies")), static_cast<size_t>(1));
    CHECK_EQ(jfield(jget(result.get(), "source"), "access_path"),
             std::string("private-copy"));
    CHECK_EQ(before, read_file(f.profile / "cookies.sqlite"));
    f.assert_clean();
    db.exec("ROLLBACK");
    db.close();
}

TEST(offline_extra, wal_and_private_copy_without_shm) {
    OfflineFixture f;
    Sqlite db = f.database(true, true);
    f.insert(db, "wal");
    std::string before = read_file(f.profile / "cookies.sqlite");
    std::string before_wal = read_file(f.profile / "cookies.sqlite-wal");
    Json result = f.command({"cookies", f.profile.string(), "https://fixture.test/"});
    CHECK_EQ(json_array_size(jget(result.get(), "cookies")), static_cast<size_t>(1));
    CHECK_EQ(jfield(jget(result.get(), "source"), "access_path"),
             std::string("direct"));
    fs::path copied = f.root / "copied-profile";
    mkdir_path(copied, 0700);
    write_file(copied / "cookies.sqlite", read_file(f.profile / "cookies.sqlite"));
    write_file(copied / "cookies.sqlite-wal", read_file(f.profile / "cookies.sqlite-wal"));
    result = f.command({"cookies", copied.string(), "https://fixture.test/"});
    CHECK_EQ(json_array_size(jget(result.get(), "cookies")), static_cast<size_t>(1));
    CHECK_EQ(jfield(jget(result.get(), "source"), "access_path"),
             std::string("private-copy"));
    CHECK(!path_exists(copied / "cookies.sqlite-shm"));
    Json doctor = f.command({"doctor", copied.string()});
    CHECK_EQ(jfield(jget(doctor.get(), "cookies"), "access_path"),
             std::string("private-copy-required"));
    CHECK(json_is_null(jget(jget(doctor.get(), "cookies"), "schema_supported")));
    CHECK(!path_exists(copied / "cookies.sqlite-shm"));
    CHECK_EQ(before, read_file(f.profile / "cookies.sqlite"));
    CHECK_EQ(before_wal, read_file(f.profile / "cookies.sqlite-wal"));
    f.assert_clean();
    db.close();
}

TEST(offline_extra, private_copy_permissions_and_signal_cleanup) {
    OfflineFixture f;
    Sqlite db = f.database();
    f.insert(db, "signal_fixture");
    db.exec("CREATE TABLE synthetic_padding (data BLOB)");
    db.exec("INSERT INTO synthetic_padding VALUES (zeroblob(50331648))");
    db.exec("BEGIN EXCLUSIVE");
    Process process = Process::spawn(
        {f.driver.string(), "cookies", f.profile.string(), "https://fixture.test/"},
        &f.env, "", true);
    try {
        fs::path directory;
        int64_t deadline = monotonic_ms() + 10000;
        while (monotonic_ms() < deadline) {
            auto directories = rglob(f.runtime, "offline-*");
            if (!directories.empty()) {
                directory = directories[0];
                break;
            }
            if (process.exited()) break;
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        CHECK(!directory.empty());
        CHECK_EQ(file_mode(directory), static_cast<mode_t>(0700));
        for (const auto& child : list_dir(directory))
            CHECK_EQ(file_mode(child), static_cast<mode_t>(0600));
        process.send_signal(SIGTERM);
        RunResult result = process.communicate("", 20000);
        CHECK_EQ(result.code, -SIGTERM);
        f.assert_clean();
    } catch (...) {
        if (!process.exited()) process.kill_group();
        throw;
    }
    db.exec("ROLLBACK");
    db.close();
}

TEST(offline_extra, refuse_nonempty_journal_and_symlink) {
    OfflineFixture f;
    Sqlite db = f.database();
    db.close();
    fs::path journal = f.profile / "cookies.sqlite-journal";
    write_file(journal, "synthetic-hot-journal");
    f.command({"cookies", f.profile.string(), "https://fixture.test/"}, 6);
    unlink_path(journal);
    fs::path database = f.profile / "cookies.sqlite";
    fs::path moved = f.profile / "saved.sqlite";
    std::error_code error;
    fs::rename(database, moved, error);
    CHECK(!error);
    symlink_path(moved, database);
    f.command({"cookies", f.profile.string(), "https://fixture.test/"}, 3);
    f.assert_clean();
}

TEST(offline_extra, doctor_reports_schema_without_values_or_urls) {
    OfflineFixture f;
    Sqlite db = f.database();
    f.insert(db, "synthetic_cookie");
    db.close();
    f.session();
    Json result = f.command({"doctor", f.profile.string()});
    std::string encoded = dump_json(result.get());
    CHECK_NOT_CONTAINS(encoded, "synthetic-value");
    CHECK_NOT_CONTAINS(encoded, "https://fixture.test");
    CHECK(jbool(jget(jget(result.get(), "cookies"), "schema_supported")));
    CHECK_EQ(jint(jget(result.get(), "saved_tab_count")), static_cast<int64_t>(1));
}

int main(int argc, char** argv) { return test_main(argc, argv, false); }
