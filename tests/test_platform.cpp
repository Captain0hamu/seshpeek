// Synthetic runtime-path tests; no browser, cookie database, or user config.
#include "harness.hpp"

using namespace bs_test;

namespace {

struct PlatformFixture {
    TempDir temp{"bsess-platform-"};
    fs::path root = temp.path();
    fs::path home = root / "home";
    fs::path profile = home / "synthetic-profile";
    fs::path base = root / "temporary";
    Env env;
    fs::path runtime;

    PlatformFixture() {
        mkdir_path(home, 0700);
        fs::path backups = profile / "sessionstore-backups";
        mkdir_p(backups, 0700);
        write_file(backups / "recovery.jsonlz4",
                   mozlz4("{\"windows\":[{\"tabs\":[{\"entries\":[{\"url\":"
                          "\"https://synthetic.invalid/\",\"title\":\"Synthetic\"}],"
                          "\"index\":1}]}]}"));
        mkdir_path(base, 0700);
        env = env_current();
        env["HOME"] = home.string();
        env["TMPDIR"] = base.string();
        env["XDG_CONFIG_HOME"] = (root / "config").string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["XDG_DATA_HOME"] = (root / "data").string();
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
        env.erase("XDG_RUNTIME_DIR");
        runtime = base / ("bsess-" + std::to_string(::geteuid()));
    }

    RunResult command(const std::vector<std::string>& args, const Env* env_override = nullptr) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        return run(argv, env_override ? *env_override : env, 10000);
    }

    RunResult tabs(const Env* env_override = nullptr) {
        return command({"tabs", "--profile", profile.string(), "--json"}, env_override);
    }

    std::vector<std::string> complete(const Env* env_override = nullptr) {
        RunResult result = command({"__complete", "--profile", ""}, env_override);
        CHECK_EQ(result.code, 0);
        CHECK_EQ(result.err, std::string());
        return split_lines(result.out);
    }

    void write_metadata(const fs::path& directory) {
        mkdir_p(directory, 0700);
        fs::path cache = directory / "metadata-cache.json";
        write_file(cache,
                   "{\"schema_version\":1,\"updated_at\":" +
                       std::to_string(unix_time()) +
                       ",\"profiles\":[\"synthetic-profile\"],\"tabs\":[],"
                       "\"instances\":[]}",
                   0600);
    }
};

}  // namespace

TEST(platform, tmpdir_without_configuration_and_completion_share_path) {
    PlatformFixture f;
    CHECK(f.complete().empty());
    CHECK(!path_exists(f.runtime));
    RunResult result = f.tabs();
    CHECK_EQ(result.code, 0);
    CHECK(path_is_file(f.runtime / "tab-refs.json"));
    CHECK_EQ(file_mode(f.runtime), static_cast<mode_t>(0700));
    f.write_metadata(f.runtime);
    CHECK(f.complete() == std::vector<std::string>{"synthetic-profile"});
    CHECK(!path_exists(f.root / "config"));
}

TEST(platform, firefox_registry_roots_are_metadata_only) {
    PlatformFixture f;
    std::vector<fs::path> roots = {
        f.home / ".mozilla/firefox",
        f.home / ".var/app/org.mozilla.firefox/.mozilla/firefox",
        f.home / ".var/app/org.mozilla.firefox/config/mozilla/firefox",
        f.home / "snap/firefox/common/.mozilla/firefox",
        fs::path(env_get(f.env, "XDG_CONFIG_HOME")) / "mozilla/firefox"};
    mkfifo_path(f.profile / "cookies.sqlite", 0600);
    std::map<fs::path, std::string> before;
    for (const auto& path : rglob(f.profile, "*")) {
        if (path_is_file(path)) before[path] = read_file(path);
    }
    for (const auto& root : roots) {
        mkdir_p(root, 0700);
        fs::path registry = root / "profiles.ini";
        write_file(registry,
                   "[Profile0]\nName=Synthetic\nIsRelative=0\nPath=" +
                       f.profile.string() + "\nDefault=1\n",
                   0400);
        RunResult result = f.command({"profiles", "--json"});
        CHECK_EQ(result.code, 0);
        CHECK_EQ(json_array_size(parse_json(result.out).get()),
                 static_cast<size_t>(1));
        result = f.command({"urls"});
        CHECK_EQ(result.code, 0);
        CHECK_EQ(result.out, std::string("https://synthetic.invalid/\n"));
        unlink_path(registry);
    }
    for (const auto& [path, data] : before) CHECK_EQ(read_file(path), data);
}

TEST(platform, registry_root_aliases_and_repeated_profile_paths_are_not_ambiguous) {
    PlatformFixture f;
    fs::path root = f.home / ".mozilla/firefox";
    mkdir_p(root, 0700);
    write_file(root / "profiles.ini",
               "[Profile0]\nName=Synthetic\nIsRelative=0\nPath=" +
                   f.profile.string() + "\nDefault=1\n");
    fs::path config = f.home / "config-alias";
    mkdir_path(config, 0700);
    symlink_path(f.home / ".mozilla", config / "mozilla");
    Env env = f.env;
    env["XDG_CONFIG_HOME"] = config.string();
    RunResult result = f.command({"profiles", "--json"}, &env);
    CHECK_EQ(result.code, 0);
    CHECK_EQ(json_array_size(parse_json(result.out).get()),
             static_cast<size_t>(1));
    CHECK_EQ(f.command({"tabs", "--json"}, &env).code, 0);
}

TEST(platform, unset_xdg_config_uses_home_config_registry) {
    PlatformFixture f;
    fs::path registry = f.home / ".config/mozilla/firefox";
    mkdir_p(registry, 0700);
    write_file(registry / "profiles.ini",
               "[Profile0]\nName=Synthetic\nIsRelative=0\nPath=" +
                   f.profile.string() + "\nDefault=1\n");
    Env env = f.env;
    env.erase("XDG_CONFIG_HOME");
    RunResult result = f.command({"urls"}, &env);
    CHECK_EQ(result.code, 0);
    CHECK_EQ(result.out, std::string("https://synthetic.invalid/\n"));
}

TEST(platform, owned_nonprivate_and_sticky_temporary_bases) {
    PlatformFixture f;
    for (mode_t mode : {static_cast<mode_t>(0755), static_cast<mode_t>(01777)}) {
        fs::path base = f.root / ("temporary-" + std::to_string(mode));
        mkdir_path(base, 0700);
        chmod_path(base, mode);
        Env env = f.env;
        env["TMPDIR"] = base.string();
        RunResult result = f.tabs(&env);
        CHECK_EQ(result.code, 0);
        fs::path runtime = base / f.runtime.filename();
        CHECK_EQ(file_mode(runtime), static_cast<mode_t>(0700));
        f.write_metadata(runtime);
        CHECK(f.complete(&env) == std::vector<std::string>{"synthetic-profile"});
    }
}

TEST(platform, xdg_preferred_and_invalid_tmpdir_not_consulted) {
    PlatformFixture f;
    fs::path xdg = f.root / "xdg";
    mkdir_path(xdg, 0700);
    Env env = f.env;
    env["XDG_RUNTIME_DIR"] = xdg.string();
    env["TMPDIR"] = "relative-invalid";
    RunResult result = f.tabs(&env);
    CHECK_EQ(result.code, 0);
    CHECK(path_is_file(xdg / "bsess" / "tab-refs.json"));
    CHECK(!path_exists(f.runtime));
    f.write_metadata(xdg / "bsess");
    CHECK(f.complete(&env) == std::vector<std::string>{"synthetic-profile"});
}

TEST(platform, invalid_configured_paths_do_not_fall_back) {
    PlatformFixture f;
    fs::path missing = f.root / "missing";
    fs::path regular = f.root / "regular";
    write_file(regular, "");
    fs::path unsafe = f.root / "unsafe";
    mkdir_path(unsafe, 0700);
    chmod_path(unsafe, 0777);
    fs::path linked = f.root / "linked";
    symlink_path(f.base, linked);
    f.write_metadata(f.runtime);
    for (const std::string variable : {"TMPDIR", "XDG_RUNTIME_DIR"}) {
        std::vector<std::string> values = {
            "relative-invalid", missing.string(), regular.string(),
            unsafe.string(), linked.string(), linked.string() + "/"};
        if (variable == "XDG_RUNTIME_DIR") {
            fs::path nonprivate = f.root / "nonprivate-xdg";
            mkdir_path(nonprivate, 0700);
            chmod_path(nonprivate, 0755);
            values.push_back(nonprivate.string());
        }
        for (const auto& value : values) {
            Env env = f.env;
            env[variable] = value;
            RunResult result = f.tabs(&env);
            CHECK_NE(result.code, 0);
            CHECK_EQ(result.out, std::string());
            CHECK(f.complete(&env).empty());
            CHECK(!path_exists(f.runtime / "tab-refs.json"));
            CHECK(!path_exists(f.base / "bsess"));
        }
    }
    CHECK(!path_exists(missing));
}

TEST(platform, runtime_symlink_and_unsafe_permissions_rejected) {
    PlatformFixture f;
    fs::path target = f.root / "target";
    f.write_metadata(target);
    symlink_path(target, f.runtime);
    CHECK_NE(f.tabs().code, 0);
    CHECK(f.complete().empty());
    CHECK(!path_exists(target / "tab-refs.json"));
    unlink_path(f.runtime);
    f.write_metadata(f.runtime);
    chmod_path(f.runtime, 0755);
    CHECK_NE(f.tabs().code, 0);
    CHECK(f.complete().empty());
    CHECK_EQ(file_mode(f.runtime), static_cast<mode_t>(0755));
}

TEST(platform, completion_does_not_create_any_missing_directory) {
    PlatformFixture f;
    for (const std::string variable : {"TMPDIR", "XDG_RUNTIME_DIR"}) {
        fs::path missing = f.root / ("missing-" + variable);
        Env env = f.env;
        env[variable] = missing.string();
        CHECK(f.complete(&env).empty());
        CHECK(!path_exists(missing));
    }
    fs::path xdg = f.root / "xdg-empty";
    mkdir_path(xdg, 0700);
    Env env = f.env;
    env["XDG_RUNTIME_DIR"] = xdg.string();
    CHECK(f.complete(&env).empty());
    CHECK(list_dir(xdg).empty());
    CHECK(list_dir(f.base).empty());
}

int main(int argc, char** argv) { return test_main(argc, argv); }
