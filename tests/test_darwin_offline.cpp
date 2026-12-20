// Experimental Darwin capability gate; synthetic Firefox state only.
#include "harness.hpp"

using namespace bs_test;

namespace {

const std::string kUrl = "https://example.test/app/page";
const std::vector<std::string> kSecrets = {
    "TEST-SESSION-ONLY", "TEST-CSRF-ONLY", "TEST-AUTH-ONLY"};

struct DarwinOfflineFixture {
    TempDir temp{"bsess-darwin-"};
    fs::path root = fs::path(temp.path()).lexically_normal();
    fs::path registry = root / "Library/Application Support/Firefox";
    fs::path profile = registry / "Profiles/synthetic.default";
    Sqlite db;
    fs::path runtime = root / "runtime";
    Env env;
    fs::path marker = root / "browser-started";

    DarwinOfflineFixture() {
        mkdir_p(profile.parent_path(), 0700);
        db = firefox_fixture(profile);
        write_file(registry / "profiles.ini",
                   "[Profile0]\nName=Synthetic\nIsRelative=1\n"
                   "Path=Profiles/synthetic.default\nDefault=1\n");
        mkdir_path(runtime, 0700);
        env = env_current();
        env_remove_prefix(env, {"BSESS_", "SESHPEEK_"});
        env["HOME"] = root.string();
        env["TMPDIR"] = root.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CONFIG_HOME"] = (root / "config").string();
        env["XDG_DATA_HOME"] = (root / "data").string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
        fs::path browser = root / "synthetic-browser";
        write_file(browser, "#!/bin/sh\ntouch \"" + marker.string() + "\"\nexit 99\n", 0700);
        env["BSESS_FIREFOX_BINARY"] = browser.string();
        env["BSESS_CHROME_BINARY"] = browser.string();
    }

    RunResult run_cli(const std::vector<std::string>& args, int code = 0) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env, 10000);
        CHECK_EQ(result.code, code);
        for (const auto& secret : kSecrets) CHECK_NOT_CONTAINS(result.err, secret);
        if (code) CHECK_EQ(result.out, std::string());
        CHECK(!path_exists(marker));
        return result;
    }
};

std::set<std::string> relative_entries(const fs::path& root) {
    std::set<std::string> result;
    for (const auto& path : rglob(root, "*"))
        result.insert(fs::relative(path, root).string());
    return result;
}

}  // namespace

TEST(darwin_offline, native_profile_discovery_tabs_and_urls) {
    DarwinOfflineFixture f;
    Json profiles = parse_json(f.run_cli({"profiles", "--json"}).out);
    CHECK_EQ(json_array_size(profiles.get()), static_cast<size_t>(1));
    CHECK_CONTAINS(dump_json(profiles.get()), f.profile.string());
    Json tabs = parse_json(f.run_cli({"tabs", "--json"}).out);
    CHECK_EQ(json_array_size(tabs.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(tabs.get(), 0), "url"), kUrl + "?private=TEST-QUERY");
    Json urls = parse_json(f.run_cli({"urls", "--json"}).out);
    CHECK_EQ(json_array_size(urls.get()), static_cast<size_t>(1));
    CHECK_EQ(jstr(jat(urls.get(), 0)), kUrl + "?private=TEST-QUERY");
}

TEST(darwin_offline, sessions_cookies_and_legacy_compatibility) {
    DarwinOfflineFixture f;
    struct Case {
        std::string command;
        std::string flags;
        std::string key;
        int count;
    };
    for (const auto& item : std::vector<Case>{
             {"session", "-sf", "sessions", 3}, {"cookies", "-ac", "cookies", 4}}) {
        Json modern = parse_json(
            f.run_cli({item.command, kUrl, "--json"}).out);
        std::vector<std::string> legacy_args = {
            "extract", "-b", "firefox", "--profile", f.profile.string(), "--url",
            kUrl, item.flags, "--format", "json"};
        Json legacy = parse_json(f.run_cli(legacy_args).out);
        CHECK_JSON_EQ(jget(modern.get(), item.key.c_str()),
                      jget(legacy.get(), item.key.c_str()));
        CHECK_EQ(jint(jget(modern.get(), "count")), static_cast<int64_t>(item.count));
        auto modern_keys = keys_of_json(modern.get());
        auto legacy_keys = keys_of_json(legacy.get());
        CHECK(std::set<std::string>(modern_keys.begin(), modern_keys.end()) ==
              std::set<std::string>(legacy_keys.begin(), legacy_keys.end()));
    }
}

TEST(darwin_offline, native_getopt_ordering_and_option_terminator) {
    DarwinOfflineFixture f;
    for (const auto& args :
         std::vector<std::vector<std::string>>{
             {"--json", "cookies", kUrl},
             {"cookies", kUrl, "--json"},
             {"--profile", f.profile.string(), "cookies", "--json", kUrl}}) {
        Json report = parse_json(f.run_cli(args).out);
        CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(4));
    }
    f.run_cli({"cookies", "--", "--json"}, 2);
}

TEST(darwin_offline, metadata_never_reads_cookie_database) {
    DarwinOfflineFixture f;
    f.db.close();
    unlink_path(f.profile / "cookies.sqlite");
    mkfifo_path(f.profile / "cookies.sqlite", 0600);
    for (const std::string command : {"profiles", "tabs", "urls"})
        f.run_cli({command, "--json"});
}

TEST(darwin_offline, private_cache_and_stale_refs) {
    DarwinOfflineFixture f;
    Json tabs = parse_json(f.run_cli({"tabs", "--json"}).out);
    std::string ref = jfield(jat(tabs.get(), 0), "ref");
    CHECK_EQ(jint(jget(parse_json(f.run_cli({"session", "--tab", ref, "--json"}).out).get(),
                       "count")),
             static_cast<int64_t>(3));
    fs::path cache_dir = f.runtime / "bsess";
    CHECK_EQ(file_mode(cache_dir), static_cast<mode_t>(0700));
    for (const auto& path : list_dir(cache_dir)) {
        CHECK_EQ(file_mode(path), static_cast<mode_t>(0600));
        std::string text = read_file(path);
        for (const std::string& private_value :
             {f.profile.string(), std::string("https://"), std::string("example.test"),
              std::string("TEST-SESSION-ONLY"), std::string("TEST-CSRF-ONLY"),
              std::string("TEST-AUTH-ONLY")})
            CHECK_NOT_CONTAINS(text, private_value);
    }
    fs::path session = f.profile / "sessionstore-backups/recovery.jsonlz4";
    write_file(session,
               mozlz4("{\"windows\":[{\"tabs\":[{\"entries\":[{\"url\":\"" +
                      kUrl + "/changed\"}],\"index\":1}]}]}"));
    set_mtime_ns(session, mtime_ns(session) + 1000000000LL);
    f.run_cli({"session", "--tab", ref, "--json"}, 3);
}

TEST(darwin_offline, unsafe_runtime_and_ref_permissions_fail_closed) {
    DarwinOfflineFixture f;
    f.run_cli({"tabs", "--json"});
    fs::path cache = f.runtime / "bsess/tab-refs.json";
    chmod_path(cache, 0644);
    f.run_cli({"session", "--tab", "1:1"}, 3);
    chmod_path(cache, 0600);
    chmod_path(f.runtime, 0777);
    f.run_cli({"tabs", "--json"}, 5);
}

TEST(darwin_offline, source_database_and_session_are_not_modified) {
    DarwinOfflineFixture f;
    std::vector<fs::path> paths = {
        f.profile / "cookies.sqlite",
        f.profile / "sessionstore-backups/recovery.jsonlz4"};
    auto snapshot = [&]() {
        std::vector<std::string> values;
        for (const auto& path : paths) {
            struct stat info {};
            ::stat(path.c_str(), &info);
            values.push_back(std::to_string(info.st_ino) + ":" +
                             std::to_string(mtime_ns(path)) + ":" +
                             std::to_string(info.st_size) + ":" + sha256_file(path));
        }
        return values;
    };
    auto before = snapshot();
    f.run_cli({"cookies", kUrl, "--json"});
    CHECK(before == snapshot());
}

TEST(darwin_offline, unavailable_capabilities_fail_without_profiles_or_side_effects) {
    DarwinOfflineFixture f;
    fs::path blocked = f.root / "blocked-profile";
    mkdir_path(blocked, 0700);
    for (const char* filename : {"Cookies", "cookies.sqlite", "Local State"})
        mkfifo_path(blocked / filename, 0600);
    for (const fs::path& profile : {f.root / "missing-profile", blocked}) {
        std::vector<std::vector<std::string>> commands = {
            {"browser", "launch", "firefox", "--temporary", "--headless"},
            {"browser", "launch", "chrome", "--temporary", "--headless"},
            {"browser", "stop", "--instance", "synthetic-missing"},
            {"tabs", "--backend", "live", "--profile", profile.string()},
            {"doctor", "-b", "firefox", "--backend", "live", "--profile", profile.string()},
            {"session", "--instance", "synthetic-missing", kUrl},
            {"profiles", "-b", "firefox", "--backend", "live", "--json"}};
        for (const auto& args : commands) {
            auto before = relative_entries(f.root);
            RunResult result = f.run_cli(args, 4);
            CHECK_CONTAINS(result.err, "Darwin");
            CHECK_CONTAINS(result.err, "not implemented");
            CHECK(before == relative_entries(f.root));
        }
    }
}

int main(int argc, char** argv) { return test_main(argc, argv); }
