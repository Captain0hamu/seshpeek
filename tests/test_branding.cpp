// Brand migration uses synthetic profiles only; legacy interfaces stay usable.
#include "harness.hpp"

using namespace bs_test;

namespace {

fs::path root_dir() {
    static fs::path cached;
    if (cached.empty())
        cached = source_root({"cmake/sync_brand.cmake", "cmake/brand.h.in"});
    return cached;
}

Json release_json() { return load_release_json(root_dir()); }

struct BrandFixture {
    TempDir temp{"brand-tests-"};
    fs::path root = temp.path();
    fs::path profile = root / "profile";
    Sqlite db;
    fs::path runtime = root / "runtime";
    Env env;
    fs::path binary;
    fs::path alias;
    std::string url = "https://example.test/app/page";
    Json release;

    BrandFixture() : release(release_json()) {
        db = firefox_fixture(profile);
        mkdir_path(runtime, 0700);
        env = env_current();
        env_remove_prefix(env, {"BSESS_", jfield(release.get(), "env_prefix") + "_"});
        env["HOME"] = root.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
        binary = fs::path(binary_path());
        alias = binary.parent_path() / jfield(release.get(), "legacy_name");
    }

    RunResult run_cli(const std::vector<std::string>& args,
                      const fs::path* binary_override = nullptr,
                      const Env* env_override = nullptr, int code = 0) {
        std::vector<std::string> argv;
        argv.push_back((binary_override ? *binary_override : binary).string());
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env_override ? *env_override : env, 15000);
        CHECK_EQ(result.code, code);
        if (code) CHECK_EQ(result.out, std::string());
        return result;
    }
};

std::string version_line(const Json& release) {
    return jfield(release.get(), "name") + " " + jfield(release.get(), "version") + "\n";
}

}  // namespace

TEST(branding, release_identity_and_legacy_entrypoint) {
    BrandFixture f;
    CHECK_EQ(f.binary.filename().string(), jfield(f.release.get(), "name"));
    CHECK(path_is_file(f.alias));
    const std::string expected = version_line(f.release);
    CHECK_EQ(f.run_cli({"--version"}).out, expected);
    CHECK_EQ(f.run_cli({"--version"}, &f.alias).out, expected);
    CHECK_EQ(f.run_cli({"--help"}).out, f.run_cli({"--help"}, &f.alias).out);
    CHECK_CONTAINS(f.run_cli({"--help"}).out,
                   "Usage: " + jfield(f.release.get(), "name"));
}

TEST(branding, environment_alias_priority_and_explicit_empty) {
    BrandFixture f;
    fs::path rules = f.root / "rules.json";
    write_file(rules, "{\"schema_version\":1,\"generic\":{},\"frameworks\":[]}");
    std::vector<std::string> flags = {
        "session", f.url, "--profile", f.profile.string(), "--json"};
    const std::string canonical = jfield(f.release.get(), "env_prefix") + "_PATTERNS";
    const std::string missing = (f.root / "missing.json").string();
    std::vector<std::pair<Env, int>> cases = {
        {Env{{"BSESS_PATTERNS", rules.string()}}, 0},
        {Env{{canonical, rules.string()}}, 0},
        {Env{{canonical, rules.string()}, {"BSESS_PATTERNS", missing}}, 0}};
    for (auto& [changes, code] : cases) {
        Env env = f.env;
        for (const auto& [key, value] : changes) env[key] = value;
        RunResult result = f.run_cli(flags, nullptr, &env, code);
        if (code == 0) {
            Json parsed = parse_json(result.out);
            CHECK_EQ(jint(jget(parsed.get(), "count")), static_cast<int64_t>(0));
        }
    }
    for (const std::string& value : {missing, std::string()}) {
        Env env = f.env;
        env[canonical] = value;
        env["BSESS_PATTERNS"] = rules.string();
        f.run_cli(flags, nullptr, &env, 3);
    }
}

TEST(branding, dedicated_tui_entry_and_completion_context) {
    BrandFixture f;
    fs::path entry = f.binary.parent_path() / jfield(f.release.get(), "tui_name");
    CHECK(path_is_file(entry));
    CHECK_CONTAINS(f.run_cli({"--help"}, &entry).out,
                   "Usage: " + jfield(f.release.get(), "tui_name"));
    CHECK_EQ(f.run_cli({"--version"}, &entry).out, version_line(f.release));
    for (const std::vector<std::string>& flags :
         {std::vector<std::string>{"__complete"},
          std::vector<std::string>{"__complete", "--"}}) {
        std::vector<std::string> candidates =
            split_lines(f.run_cli(flags, &entry).out);
        std::set<std::string> set(candidates.begin(), candidates.end());
        CHECK(set.count("--profile") == 1);
        CHECK(set.count("--json") == 0);
        CHECK(set.count("--headless") == 0);
    }
}

TEST(branding, new_and_legacy_share_safe_runtime_and_schema) {
    BrandFixture f;
    Json tabs = parse_json(
        f.run_cli({"tabs", "--profile", f.profile.string(), "--json"}).out);
    CHECK_EQ(json_array_size(tabs.get()), static_cast<size_t>(1));
    fs::path cache = f.runtime / jfield(f.release.get(), "runtime_namespace") /
                     "tab-refs.json";
    CHECK(path_is_file(cache));
    std::vector<std::string> flags = {
        "session", "--tab", jfield(jat(tabs.get(), 0), "ref"), "--profile",
        f.profile.string(), "--json"};
    Json modern = parse_json(f.run_cli(flags).out);
    Json legacy = parse_json(f.run_cli(flags, &f.alias).out);
    CHECK_EQ(keys_of_json(modern.get()).size(),
             keys_of_json(legacy.get()).size());
    for (const char* key : {"browser", "backend", "url", "context", "mode", "count",
                            "sessions", "validation"}) {
        CHECK_JSON_EQ(jget(modern.get(), key), jget(legacy.get(), key));
    }
    CHECK_EQ(jfield(modern.get(), "tool_version"), jfield(f.release.get(), "version"));
    CHECK_EQ(jint(jget(modern.get(), "schema_version")), static_cast<int64_t>(1));
}

TEST(branding, shells_register_both_names) {
    BrandFixture f;
    for (const std::string shell : {"bash", "zsh", "fish"}) {
        auto executable = which(shell);
        if (!executable)
            throw Failure(__FILE__, __LINE__, shell + " is required for this gate");
        fs::path script = f.root / ("completion." + shell);
        write_file(script, f.run_cli({"completion", shell}).out);
        const std::string newer = jfield(f.release.get(), "name");
        const std::string older = jfield(f.release.get(), "legacy_name");
        std::vector<std::string> argv;
        if (shell == "bash") {
            argv = {*executable, "-c",
                    "source \"$1\"; complete -p " + newer + " " + older,
                    "test", script.string()};
        } else if (shell == "zsh") {
            argv = {*executable, "-c",
                    "source \"$1\"; [[ ${_comps[" + newer +
                        "]} == _bsess_complete && ${_comps[" + older +
                        "]} == _bsess_complete ]]",
                    "test", script.string()};
        } else {
            argv = {*executable, "-c",
                    "source $argv[1]; complete -c " + newer + "; complete -c " +
                        older,
                    script.string()};
        }
        RunResult result = run(argv, f.env, 20000);
        CHECK_EQ(result.code, 0);
    }
}

TEST(branding, build_metadata_rejects_unsafe_or_unverified_values) {
    BrandFixture f;
    fs::path root = root_dir();
    fs::path project = f.root / "manifest-project";
    mkdir_p(project / "cmake");
    mkdir_path(project / "include");
    write_file(project / "cmake/sync_brand.cmake",
               read_file(root / "cmake/sync_brand.cmake"));
    write_file(project / "cmake/brand.h.in", read_file(root / "cmake/brand.h.in"));

    struct Change {
        const char* key;
        Json value;
    };
    Json release = f.release;
    auto with = [&](const std::string& key, json_t* value) {
        Json copy = parse_json(dump_json(release.get()));
        json_object_set_new(copy.get(), key.c_str(), value);
        return copy;
    };
    std::vector<Json> cases;
    cases.push_back(with("schema_version", json_integer(2)));
    cases.push_back(with("schema_version", json_string("1")));
    cases.push_back(with("name", json_string("../../outside")));
    cases.push_back(with("tui_name", json_string(jfield(release.get(), "name").c_str())));
    cases.push_back(with("tui_name", json_string(jfield(release.get(), "legacy_name").c_str())));
    cases.push_back(with("tui_name", json_string("../outside")));
    cases.push_back(with("legacy_name", json_string(jfield(release.get(), "name").c_str())));
    cases.push_back(with("env_prefix", json_string("lowercase")));
    cases.push_back(with("runtime_namespace", json_string("../runtime")));
    cases.push_back(with("version", json_string("latest")));
    cases.push_back(with("repository", json_string("not/a/repository")));
    cases.push_back(with("supported_targets", json_pack("[s]", "darwin-arm64")));
    cases.push_back(with("supported_targets",
                         json_pack("{s:s}", "0", "linux-x86_64")));
    for (const auto& change : cases) {
        write_file(project / "release.json", dump_json(change.get()));
        remove_path(project / "include/bsess_brand.h");
        RunResult result = run({"cmake", "-P", (project / "cmake/sync_brand.cmake").string()},
                               f.env, 15000, project.string());
        CHECK_NE(result.code, 0);
        CHECK(!path_exists(project / "include/bsess_brand.h"));
    }
}

int main(int argc, char** argv) { return test_main(argc, argv); }
