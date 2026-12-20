// Synthetic, isolated metadata-only Chrome profile discovery tests.
#include "harness.hpp"

using namespace bs_test;

namespace {

constexpr size_t kMetadataLimit = 1024 * 1024;
constexpr int kProfileLimit = 4096;

struct ChromeProfilesFixture {
    TempDir temp{"chrome-profiles-"};
    fs::path root = temp.path();
    fs::path home = root / "home";
    fs::path config = home / ".config";
    fs::path runtime = root / "runtime";
    fs::path chrome = config / "google-chrome";
    Env env;

    ChromeProfilesFixture() {
        mkdir_path(home, 0700);
        mkdir_path(runtime, 0700);
        env = env_current();
        env["HOME"] = home.string();
        env["XDG_CONFIG_HOME"] = config.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
        for (const char* key : {"CHROME_CONFIG_HOME", "CHROME_USER_DATA_DIR",
                                "BSESS_RUNTIME_DIR", "SESHPEEK_RUNTIME_DIR"})
            env.erase(key);
    }

    RunResult cli(const std::vector<std::string>& args, int code = 0) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env, 8000);
        CHECK_EQ(result.code, code);
        return result;
    }

    Json profiles(int code = 0, const std::string& backend = "offline") {
        RunResult result =
            cli({"profiles", "-b", "chrome", "--backend", backend, "--json"}, code);
        if (code != 0) return Json();
        return parse_json(result.out);
    }

    fs::path fixture(const fs::path* custom_root = nullptr, const std::string& leaf = "Default",
                     const std::string& name = "Synthetic profile", bool state = true) {
        fs::path root_dir = custom_root ? *custom_root : chrome;
        fs::path path = root_dir / leaf;
        mkdir_p(path, 0700);
        Json prefs = parse_json("{\"profile\":{\"name\":" +
                                json_string_value_escaped(name) + "}}");
        write_file(path / "Preferences", dump_json(prefs.get()));
        if (state) {
            Json cache = parse_json("{}");
            Json entry = parse_json("{\"name\":" +
                                    json_string_value_escaped(name) + "}");
            json_object_set_new(cache.get(), leaf.c_str(), entry.release());
            state_file(cache.get(), &root_dir);
        }
        return path;
    }

    void state_file(json_t* cache, const fs::path* custom_root = nullptr) {
        fs::path root_dir = custom_root ? *custom_root : chrome;
        Json state = parse_json(
            "{\"profile\":{\"last_used\":\"Default\"},"
            "\"os_crypt\":{\"encrypted_key\":\"SYNTHETIC-NOT-A-KEY\"}}");
        json_object_set_new(jget(state.get(), "profile"), "info_cache",
                            json_deep_copy(cache));
        write_file(root_dir / "Local State", dump_json(state.get()));
    }

    void state_raw(const std::string& content, const fs::path* custom_root = nullptr) {
        fs::path root_dir = custom_root ? *custom_root : chrome;
        write_file(root_dir / "Local State", content);
    }
};

}  // namespace

TEST(chrome_profiles, empty_and_browser_default) {
    ChromeProfilesFixture f;
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(0));
    CHECK_EQ(json_array_size(parse_json(f.cli({"profiles", "--json"}).out).get()),
             static_cast<size_t>(0));
}

TEST(chrome_profiles, metadata_stable_identity_and_private_cache) {
    ChromeProfilesFixture f;
    fs::path path = f.fixture(nullptr, "Default", "Synthetic 日本語\nname");
    Json first = f.profiles();
    Json second = f.profiles();
    CHECK_JSON_EQ(first.get(), second.get());
    json_t* record = jat(first.get(), 0);
    CHECK_EQ(jfield(record, "path"), path.string());
    CHECK_EQ(jfield(record, "name"), std::string("Synthetic 日本語\nname"));
    CHECK_EQ(jfield(record, "browser"), std::string("chrome"));
    CHECK_EQ(jfield(record, "backend"), std::string("offline"));
    CHECK(!jbool(jget(record, "default")));
    CHECK_REGEX(jfield(record, "id"), "^chrome-[0-9a-f]{64}$");
    auto caches = rglob(f.runtime, "metadata-cache.json");
    CHECK_EQ(caches.size(), static_cast<size_t>(1));
    std::string cache = read_file(caches[0]);
    for (const std::string& private_value :
         {path.string(), std::string("日本語"), std::string("SYNTHETIC-NOT-A-KEY")})
        CHECK_NOT_CONTAINS(cache, private_value);
    Json cached = parse_json(cache);
    CHECK_EQ(json_array_size(jget(cached.get(), "instances")), static_cast<size_t>(0));
}

TEST(chrome_profiles, profile_names_cannot_inject_terminal_controls) {
    ChromeProfilesFixture f;
    f.fixture(nullptr, "Default", "Synthetic\x1b[31m\nname");
    RunResult result = f.cli({"profiles", "-b", "chrome", "--backend", "offline",
                              "--color", "never"});
    CHECK_NOT_CONTAINS(result.out, "\x1b");
    CHECK_NOT_CONTAINS(result.out, "Synthetic\x1b[31m\nname");
}

TEST(chrome_profiles, official_channels_not_chromium) {
    ChromeProfilesFixture f;
    for (const std::string channel :
         {"google-chrome", "google-chrome-beta", "google-chrome-unstable",
          "google-chrome-canary", "google-chrome-for-testing", "chromium"}) {
        fs::path root = f.config / channel;
        f.fixture(&root);
    }
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(5));
}

TEST(chrome_profiles, environment_precedence) {
    ChromeProfilesFixture f;
    f.fixture();
    fs::path alternate = f.root / "chrome-config";
    fs::path beta_root = alternate / "google-chrome-beta";
    fs::path wanted = f.fixture(&beta_root);
    f.env["CHROME_CONFIG_HOME"] = alternate.string();
    Json selected = f.profiles();
    CHECK_EQ(json_array_size(selected.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(selected.get(), 0), "path"), wanted.string());
    fs::path user = f.root / "override";
    fs::path explicit_path = f.fixture(&user);
    f.env["CHROME_USER_DATA_DIR"] = user.string();
    selected = f.profiles();
    CHECK_EQ(json_array_size(selected.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(selected.get(), 0), "path"), explicit_path.string());
}

TEST(chrome_profiles, home_fallback) {
    ChromeProfilesFixture f;
    f.env.erase("XDG_CONFIG_HOME");
    f.fixture();
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
}

TEST(chrome_profiles, flatpak_metadata_fifo_and_dedup) {
    ChromeProfilesFixture f;
    fs::path flatpak =
        f.home / ".var/app/com.google.Chrome/config/google-chrome";
    fs::path path = f.fixture(&flatpak);
    mkdir_path(path / "Network", 0700);
    mkfifo_path(path / "Network/Cookies", 0600);
    mkfifo_path(path / "Cookies", 0600);
    Json listed = f.profiles();
    CHECK_EQ(json_array_size(listed.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(listed.get(), 0), "path"), path.string());
    mkdir_p(f.config, 0700);
    symlink_path(flatpak, f.chrome);
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
    unlink_path(flatpak / "Local State");
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
}

TEST(chrome_profiles, flatpak_suppressed_by_explicit_chrome_overrides) {
    ChromeProfilesFixture f;
    fs::path flatpak =
        f.home / ".var/app/com.google.Chrome/config/google-chrome";
    f.fixture(&flatpak);
    fs::path wanted = f.fixture();
    f.env["CHROME_CONFIG_HOME"] = f.config.string();
    Json listed = f.profiles();
    CHECK_EQ(json_array_size(listed.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(listed.get(), 0), "path"), wanted.string());
    f.env.erase("CHROME_CONFIG_HOME");
    f.env["CHROME_USER_DATA_DIR"] = f.chrome.string();
    listed = f.profiles();
    CHECK_EQ(json_array_size(listed.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(listed.get(), 0), "path"), wanted.string());
}

TEST(chrome_profiles, fallback_conventional_leaves_with_preferences) {
    ChromeProfilesFixture f;
    for (const std::string leaf : {"Default", "Profile 12", "Other", "Profile x"})
        f.fixture(nullptr, leaf, "Synthetic profile", false);
    mkdir_p(f.chrome / "Profile 99", 0700);
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(2));
}

TEST(chrome_profiles, cookie_fifos_never_opened) {
    ChromeProfilesFixture f;
    fs::path path = f.fixture();
    mkdir_path(path / "Network", 0700);
    mkfifo_path(path / "Network/Cookies", 0600);
    mkfifo_path(path / "Cookies", 0600);
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
    unlink_path(f.chrome / "Local State");
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
}

TEST(chrome_profiles, nonconventional_registered_leaf_and_stale) {
    ChromeProfilesFixture f;
    f.fixture(nullptr, "Synthetic Custom");
    Json cache = parse_json("{\"Synthetic Custom\":{},\"Profile 88\":{}}");
    f.state_file(cache.get());
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
}

TEST(chrome_profiles, unsafe_leaves) {
    ChromeProfilesFixture f;
    f.fixture();
    for (const std::string leaf : {"..", ".", "../outside", "a/b", "a\\b",
                                   "bad\nname", ""}) {
        Json cache = parse_json("{}");
        json_object_set_new(cache.get(), leaf.c_str(), json_object());
        f.state_file(cache.get());
        f.profiles(3);
    }
}

TEST(chrome_profiles, symlink_escape_and_canonical_dedup) {
    ChromeProfilesFixture f;
    f.fixture();
    fs::path other = f.root / "other";
    mkdir_path(other, 0700);
    fs::path alias = f.chrome / "Profile 2";
    symlink_path(other, alias);
    Json cache = parse_json("{\"Default\":{},\"Profile 2\":{}}");
    f.state_file(cache.get());
    f.profiles(3);
    unlink_path(alias);
    symlink_path(f.chrome / "Default", alias);
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
    symlink_path(f.chrome, f.config / "google-chrome-beta");
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
}

TEST(chrome_profiles, invalid_oversized_nonregular_metadata) {
    ChromeProfilesFixture f;
    f.fixture();
    fs::path state = f.chrome / "Local State";
    for (const std::string content :
         {"{", "[]", "{\"profile\":[]}", "{\"profile\":{\"info_cache\":[]}}",
          "{\"profile\":{\"info_cache\":{\"Default\":{\"name\":4}}}}",
          "{\"profile\":{},\"profile\":{}}"}) {
        f.state_raw(content);
        f.profiles(3);
    }
    f.state_raw(std::string(kMetadataLimit + 1, ' '));
    f.profiles(3);
    unlink_path(state);
    mkfifo_path(state, 0600);
    f.profiles(3);
    unlink_path(state);
    symlink_path(f.chrome / "Default/Preferences", state);
    f.profiles(3);
}

TEST(chrome_profiles, bad_fallback_preferences) {
    ChromeProfilesFixture f;
    fs::path path = f.fixture(nullptr, "Default", "Synthetic profile", false);
    write_file(path / "Preferences", "broken");
    f.profiles(3);
    unlink_path(path / "Preferences");
    mkfifo_path(path / "Preferences", 0600);
    f.profiles(3);
}

TEST(chrome_profiles, fallback_symlink_escape) {
    ChromeProfilesFixture f;
    mkdir_p(f.chrome, 0700);
    fs::path outside = f.root / "outside";
    mkdir_path(outside, 0700);
    symlink_path(outside, f.chrome / "Default");
    f.profiles(3);
}

TEST(chrome_profiles, doctor_without_profile_remains_probe_only) {
    ChromeProfilesFixture f;
    f.fixture();
    fs::path state = f.chrome / "Local State";
    unlink_path(state);
    mkfifo_path(state, 0600);
    RunResult result = f.cli({"doctor", "-b", "chrome", "--json"});
    Json report = parse_json(result.out);
    CHECK_CONTAINS(jfield(report.get(), "schema_probe"), "not-requested");
}

TEST(chrome_profiles, profile_count_limit) {
    ChromeProfilesFixture f;
    f.fixture();
    std::string cache = "{";
    for (int i = 0; i <= kProfileLimit; ++i) {
        if (i) cache += ",";
        cache += "\"Profile " + std::to_string(i) + "\":{}";
    }
    cache += "}";
    f.state_raw("{\"profile\":{\"info_cache\":" + cache + "}}");
    f.profiles(3);
}

TEST(chrome_profiles, metadata_size_limit_inclusive_for_both_sources) {
    ChromeProfilesFixture f;
    fs::path path = f.fixture();
    fs::path state = f.chrome / "Local State";
    std::string content = read_file(state);
    write_file(state, content + std::string(kMetadataLimit - content.size(), ' '));
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
    unlink_path(state);
    fs::path prefs = path / "Preferences";
    content = read_file(prefs);
    write_file(prefs, content + std::string(kMetadataLimit - content.size(), ' '));
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
    append_file(prefs, " ");
    f.profiles(3);
}

TEST(chrome_profiles, ambiguous_auto_and_duplicate_name) {
    ChromeProfilesFixture f;
    f.fixture();
    f.fixture(nullptr, "Profile 2", "Synthetic profile", false);
    unlink_path(f.chrome / "Local State");
    for (const std::vector<std::string>& extra :
         {std::vector<std::string>{},
          std::vector<std::string>{"--profile", "Synthetic profile"}}) {
        std::vector<std::string> args = {"cookies", "https://example.test/", "-b",
                                         "chrome", "--json"};
        args.insert(args.end(), extra.begin(), extra.end());
        RunResult result = f.cli(args, 2);
        CHECK_CONTAINS(result.err, "--backend offline");
    }
}

TEST(chrome_profiles, explicit_directory_overrides_malformed_discovery) {
    ChromeProfilesFixture f;
    fs::path path = f.fixture();
    f.state_raw("broken");
    RunResult result = f.cli({"cookies", "https://example.test/", "-b", "chrome",
                              "--profile", path.string(), "--json"}, 3);
    CHECK_CONTAINS(result.err, "Cookie DB");
}

TEST(chrome_profiles, name_id_selection_and_stale_id) {
    ChromeProfilesFixture f;
    f.fixture(nullptr, "Default", "Unique synthetic");
    Json listed = f.profiles();
    json_t* record = jat(listed.get(), 0);
    for (const std::string& selection :
         {jfield(record, "id"), jfield(record, "name")}) {
        RunResult result = f.cli({"cookies", "https://example.test/", "-b", "chrome",
                                  "--profile", selection, "--json"}, 3);
        CHECK_CONTAINS(result.err, "Cookie DB");
    }
    f.cli({"cookies", "https://example.test/", "-b", "chrome", "--profile",
           "chrome-stale", "--json"}, 3);
}

TEST(chrome_profiles, auto_managed_union_cache_separation) {
    ChromeProfilesFixture f;
    f.fixture();
    Json offline = f.profiles();
    auto caches = rglob(f.runtime, "metadata-cache.json");
    CHECK_EQ(caches.size(), static_cast<size_t>(1));
    fs::path cache = caches[0];
    write_file(cache.parent_path() / "synthetic.json",
               "{\"browser\":\"chrome\",\"id\":\"synthetic-managed\"}");
    CHECK_EQ(json_array_size(f.profiles().get()), static_cast<size_t>(1));
    Json records = f.profiles(0, "auto");
    CHECK_EQ(json_array_size(records.get()), static_cast<size_t>(2));
    CHECK_EQ(jfield(jat(records.get(), 1), "source"),
             std::string("managed-instance"));
    Json cached = parse_json(read_file(cache));
    CHECK_EQ(json_array_size(jget(cached.get(), "instances")), static_cast<size_t>(1));
    CHECK_EQ(jstr(jat(jget(cached.get(), "instances"), 0)),
             std::string("synthetic-managed"));
    CHECK_EQ(json_array_size(jget(cached.get(), "profiles")), static_cast<size_t>(1));
    CHECK_EQ(jstr(jat(jget(cached.get(), "profiles"), 0)),
             jfield(jat(offline.get(), 0), "id"));
    Json live = f.profiles(0, "live");
    CHECK_EQ(json_array_size(live.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(live.get(), 0), "id"), std::string("synthetic-managed"));
}

TEST(chrome_profiles, saved_tabs_stay_unsupported) {
    ChromeProfilesFixture f;
    f.fixture();
    f.cli({"tabs", "-b", "chrome", "--json"}, 4);
}

int main(int argc, char** argv) { return test_main(argc, argv); }
