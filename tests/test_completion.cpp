// Synthetic completion tests. Run: test-completion /path/to/seshpeek.
#include "harness.hpp"

using namespace bs_test;

namespace {

const std::set<std::string> kFlags = {
    "fetch", "all", "cookie", "session", "browser", "profile", "tab", "url",
    "context", "top-level-site", "instance", "backend", "format", "output",
    "redact", "binary", "patterns", "headless", "temporary", "timeout-ms",
    "help", "version", "key-store", "json", "color", "details", "pick", "name",
    "include-expired", "verify", "diff", "min-score", "relaunch"};
const std::set<std::string> kShort = {"-f", "-a", "-c", "-s", "-b", "-d", "-h", "-v"};
const std::set<std::string> kRoot = {
    "profiles", "tabs", "urls", "session", "cookies", "extract", "help",
    "doctor", "completion", "browser", "tui", "mcp", "storage", "sessions",
    "passwords", "artifacts", "audit"};
const std::regex kCaseMarker("^@@BSESS_CASE_([0-9]+)@@$");

std::string fish_quote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\\' || c == '\'') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

std::vector<std::string> set_sorted(const std::set<std::string>& values) {
    return {values.begin(), values.end()};
}

struct CompletionFixture {
    TempDir temp{"bsess-completion-"};
    fs::path root = temp.path();
    Env env;
    fs::path bin_dir = root / "bin";
    fs::path marker = root / "browser-started";
    std::map<std::string, fs::path> scripts;
    fs::path binary;

    CompletionFixture() {
        binary = fs::path(binary_path());
        env = env_current();
        env["HOME"] = root.string();
        env["XDG_CONFIG_HOME"] = (root / "config").string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["XDG_DATA_HOME"] = (root / "data").string();
        env["XDG_RUNTIME_DIR"] = (root / "runtime").string();
        mkdir_path(root / "runtime", 0700);
        mkdir_path(bin_dir, 0700);
        symlink_path(binary, bin_dir / "bsess");
        env["PATH"] = bin_dir.string() + ":" + env_get(env, "PATH", "/usr/bin:/bin");
        fs::path fake_browser = bin_dir / "firefox";
        write_file(fake_browser,
                   "#!/bin/sh\n: > " + shell_quote(marker.string()) + "\nexit 99\n",
                   0700);
        for (const char* name : {"google-chrome", "google-chrome-stable", "chromium"})
            symlink_path(fake_browser, bin_dir / name);
        env["BSESS_FIREFOX_BINARY"] = fake_browser.string();
        env["BSESS_CHROME_BINARY"] = fake_browser.string();
        for (const std::string shell : {"bash", "zsh", "fish"}) {
            RunResult result = run_command({binary.string(), "completion", shell});
            CHECK_EQ(result.code, 0);
            fs::path path = root / ("completion." + shell);
            write_file(path, result.out);
            scripts[shell] = path;
        }
    }

    RunResult run_command(const std::vector<std::string>& args, const Env* env_override = nullptr,
                          int code = 0) {
        RunResult result = run(args, env_override ? *env_override : env, 20000);
        CHECK_EQ(result.code, code);
        return result;
    }

    std::vector<std::string> candidates(const std::vector<std::string>& words) {
        std::vector<std::string> args = {binary.string(), "__complete"};
        args.insert(args.end(), words.begin(), words.end());
        return split_lines(run_command(args).out);
    }

    std::map<int, std::vector<std::string>> split_cases(const std::string& stdout_text,
                                                        int count) {
        std::map<int, std::vector<std::string>> sections;
        std::vector<std::string> preamble;
        int current = -1;
        for (const auto& line : split_lines(stdout_text)) {
            std::smatch match;
            if (std::regex_match(line, match, kCaseMarker)) {
                current = std::stoi(match[1].str());
                sections[current] = {};
            } else if (current < 0) {
                preamble.push_back(line);
            } else {
                sections[current].push_back(line);
            }
        }
        CHECK(preamble.empty());
        CHECK_EQ(static_cast<int>(sections.size()), count);
        for (int i = 0; i < count; ++i) CHECK(sections.count(i) == 1);
        return sections;
    }

    struct CacheGuard {
        CompletionFixture* fixture;
        fs::path directory;
        fs::path cache;
        CacheGuard(const CacheGuard&) = delete;
        CacheGuard& operator=(const CacheGuard&) = delete;
        CacheGuard(CacheGuard&& other) noexcept : fixture(other.fixture),
            directory(std::move(other.directory)), cache(std::move(other.cache)) {
            other.fixture = nullptr;
        }
        CacheGuard(CompletionFixture* f, const std::string& raw, bool use_data)
            : fixture(f) {
            directory = f->root / "runtime" / "bsess";
            mkdir_path(directory, 0700);
            cache = directory / "metadata-cache.json";
            std::string data = raw;
            if (!use_data) {
                Json value = parse_json(
                    "{\"schema_version\":1,\"updated_at\":" +
                    std::to_string(unix_time()) +
                    ",\"profiles\":[\"Profile0\",\"Profile1\"],"
                    "\"tabs\":[\"generation-1:0:1\",\"target-2\"],"
                    "\"instances\":[\"instance-1\"]}");
                data = dump_json(value.get());
            }
            write_file(cache, data, 0600);
        }
        ~CacheGuard() {
            if (!fixture) return;
            unlink_path(cache);
            if (path_is_dir(directory)) {
                chmod_path(directory, 0700);
                std::error_code error;
                fs::remove(directory, error);
            }
        }
    };

    CacheGuard metadata_cache(const std::string* raw = nullptr) {
        return CacheGuard(this, raw ? *raw : std::string(), raw != nullptr);
    }

    RunResult complete_raw(const std::vector<std::string>& words, const Env& env_override) {
        std::vector<std::string> args = {binary.string(), "__complete"};
        args.insert(args.end(), words.begin(), words.end());
        return run_command(args, &env_override);
    }
};

}  // namespace

TEST(completion, metadata_cache) {
    CompletionFixture f;
    {
        auto cache = f.metadata_cache();
        CHECK(f.candidates({"--profile", ""}) ==
              (std::vector<std::string>{"Profile0", "Profile1"}));
        CHECK(f.candidates({"--profile", "Profile0"}) ==
              (std::vector<std::string>{"Profile0"}));
        CHECK(f.candidates({"--profile=Profile0"}) ==
              (std::vector<std::string>{"--profile=Profile0"}));
        CHECK(f.candidates({"--tab", "generation"}) ==
              (std::vector<std::string>{"generation-1:0:1"}));
        CHECK(f.candidates({"--tab=target"}) ==
              (std::vector<std::string>{"--tab=target-2"}));
        CHECK(f.candidates({"--instance", "inst"}) ==
              (std::vector<std::string>{"instance-1"}));
        CHECK(f.candidates({"--instance=inst"}) ==
              (std::vector<std::string>{"--instance=instance-1"}));
        CHECK(f.candidates({"browser", "stop", "--instance", "inst"}) ==
              (std::vector<std::string>{"instance-1"}));
        CHECK(f.candidates({"--", "--profile", ""}).empty());
        CHECK(f.candidates({"--url", ""}).empty());
    }
    CHECK(f.candidates({"--profile", ""}).empty());
    CHECK(!path_exists(f.root / "runtime/bsess"));
}

TEST(completion, key_store_enum_is_static) {
    CompletionFixture f;
#ifdef __APPLE__
    CHECK(f.candidates({"--key-store", ""}) ==
          (std::vector<std::string>{"auto", "keychain"}));
    CHECK(f.candidates({"--key-store", "k"}) ==
          (std::vector<std::string>{"keychain"}));
    CHECK(f.candidates({"--key-store=key"}) ==
          (std::vector<std::string>{"--key-store=keychain"}));
#else
    CHECK(f.candidates({"--key-store", "s"}) ==
          (std::vector<std::string>{"secret-service"}));
    CHECK(f.candidates({"--key-store=kw"}) ==
          (std::vector<std::string>{"--key-store=kwallet"}));
#endif
    CHECK(!path_exists(f.marker));
}

TEST(completion, metadata_cache_invalid) {
    CompletionFixture f;
    std::string base = "{\"schema_version\":1,\"updated_at\":" +
                       std::to_string(unix_time()) +
                       ",\"profiles\":[\"Profile0\"],\"tabs\":[],\"instances\":[]}";
    std::vector<std::string> changes = {
        replace_all(base, "\"schema_version\":1", "\"schema_version\":2"),
        replace_all(base, "\"schema_version\":1", "\"schema_version\":true"),
        replace_all(base, "\"updated_at\":" + std::to_string(unix_time()),
                    "\"updated_at\":" + std::to_string(unix_time() - 360)),
        replace_all(base, "\"updated_at\":" + std::to_string(unix_time()),
                    "\"updated_at\":" + std::to_string(unix_time() + 60)),
        replace_all(base, "\"updated_at\":" + std::to_string(unix_time()),
                    "\"updated_at\":-1"),
        replace_all(base, "\"updated_at\":" + std::to_string(unix_time()),
                    "\"updated_at\":\"1\""),
        replace_all(base, "[\"Profile0\"]", "\"Profile0\""),
    };
    std::string many = "{\"schema_version\":1,\"updated_at\":" +
                       std::to_string(unix_time()) + ",\"profiles\":[";
    for (int i = 0; i < 4097; ++i) {
        if (i) many += ",";
        many += "\"Profile0\"";
    }
    many += "],\"tabs\":[],\"instances\":[]}";
    changes.push_back(many);
    for (const auto& change : changes) {
        auto cache = f.metadata_cache(&change);
        CHECK(f.candidates({"--profile", ""}).empty());
    }
    for (const std::string raw : {std::string(""), std::string("{"),
                                  std::string("[]"),
                                  std::string("{\"schema_version\":1,\"schema_version\":2}"),
                                  std::string(1024 * 1024 + 1, ' ')}) {
        auto cache = f.metadata_cache(&raw);
        CHECK(f.candidates({"--profile", ""}).empty());
    }
    std::string unsafe =
        "{\"schema_version\":1,\"updated_at\":" + std::to_string(unix_time()) +
        ",\"profiles\":[\"safe-id\",\"\",\".\",\"..\",\"/private/path\","
        "\"space profile\",\"日本語\",\"'quoted'\",\"$(touch synthetic-marker)\","
        "\"`touch synthetic-marker`\",\"line\\nbreak\",\"\\u001b[31m\","
        "\"" + std::string(257, 'x') + "\",42,{}],\"tabs\":[],\"instances\":[]}";
    auto cache = f.metadata_cache(&unsafe);
    CHECK(f.candidates({"--profile", ""}) ==
          (std::vector<std::string>{"safe-id"}));
}

TEST(completion, metadata_cache_permissions) {
    CompletionFixture f;
    {
        auto cache = f.metadata_cache();
        chmod_path(cache.cache, 0644);
        CHECK(f.candidates({"--profile", ""}).empty());
        chmod_path(cache.cache, 0600);
        chmod_path(cache.directory, 0755);
        CHECK(f.candidates({"--profile", ""}).empty());
        chmod_path(cache.directory, 0700);
        fs::path replacement = cache.cache.parent_path() / "synthetic-target.json";
        std::error_code error;
        fs::rename(cache.cache, replacement, error);
        CHECK(!error);
        symlink_path(replacement, cache.cache);
        CHECK(f.candidates({"--profile", ""}).empty());
        unlink_path(cache.cache);
        CHECK(::link(replacement.c_str(), cache.cache.c_str()) == 0);
        CHECK(f.candidates({"--profile", ""}).empty());
        unlink_path(cache.cache);
        mkfifo_path(cache.cache, 0600);
        CHECK(f.candidates({"--profile", ""}).empty());
        unlink_path(cache.cache);
        unlink_path(replacement);
    }
    {
        auto cache = f.metadata_cache();
        fs::path directory = cache.directory;
        fs::path renamed = directory.parent_path() / "synthetic-runtime";
        std::error_code error;
        fs::rename(directory, renamed, error);
        CHECK(!error);
        symlink_path(renamed, directory);
        CHECK(f.candidates({"--profile", ""}).empty());
        unlink_path(directory);
        fs::rename(renamed, directory, error);
    }
}

TEST(completion, metadata_cache_no_creation) {
    CompletionFixture f;
    for (const fs::path base : {f.root / "missing-runtime", f.root / "runtime"}) {
        Env env = f.env;
        env["XDG_RUNTIME_DIR"] = base.string();
        RunResult result = f.complete_raw({"--profile", ""}, env);
        CHECK_EQ(result.code, 0);
        CHECK_EQ(result.out, std::string());
        CHECK_EQ(result.err, std::string());
        CHECK(!path_exists(base / "bsess"));
    }
    CHECK(!path_exists(f.root / "missing-runtime"));
}

TEST(completion, metadata_shells) {
    CompletionFixture f;
    auto cache = f.metadata_cache();
    for (const std::string name : {"bash", "zsh", "fish"}) {
        auto shell = which(name);
        if (!shell) continue;
        std::string source = "source " + shell_quote(f.scripts[name].string()) + "\n";
        std::vector<std::string> argv;
        if (name == "bash") {
            std::string program =
                source +
                "COMP_WORDS=(bsess --profile Profile0)\nCOMP_CWORD=2\n_bsess_complete\n"
                "printf \"%s\\n\" \"${COMPREPLY[@]}\"\n";
            argv = {*shell, "--noprofile", "--norc", "-c", program};
        } else if (name == "zsh") {
            std::string program =
                source +
                "words=(bsess --profile Profile0)\nCURRENT=3\n"
                "compadd() { shift; printf \"%s\\n\" \"${(@P)1}\"; }\n_bsess_complete\n";
            argv = {*shell, "-f", "-c", program};
        } else {
            std::string program = source + "complete -C 'bsess --profile Profile0'\n";
            argv = {*shell, "--no-config", "-c", program};
        }
        CHECK(split_lines(f.run_command(argv).out) == std::vector<std::string>{"Profile0"});
    }
}

TEST(completion, registry_and_root) {
    CompletionFixture f;
    auto result = f.candidates({""});
    std::set<std::string> found(result.begin(), result.end());
    std::set<std::string> expected;
    for (const auto& flag : kFlags) expected.insert("--" + flag);
    expected.insert(kShort.begin(), kShort.end());
    expected.insert(kRoot.begin(), kRoot.end());
    CHECK(found == expected);
    auto long_only = f.candidates({"--"});
    std::set<std::string> long_set(long_only.begin(), long_only.end());
    std::set<std::string> expected_long;
    for (const auto& flag : kFlags) expected_long.insert("--" + flag);
    CHECK(long_set == expected_long);
}

TEST(completion, tui_scope_options_exclude_machine_and_launch_flags) {
    CompletionFixture f;
    auto tui = f.candidates({"tui", "--"});
    std::set<std::string> candidates(tui.begin(), tui.end());
    for (const char* option : {"--browser", "--profile", "--instance", "--color"})
        CHECK(candidates.count(option) == 1);
    for (const char* option : {"--json", "--format", "--output", "--headless", "--pick"})
        CHECK(candidates.count(option) == 0);
    CHECK(f.candidates({"tui", "--format", ""}).empty());
    CHECK(f.candidates({"--time"}) == (std::vector<std::string>{"--timeout-ms"}));
    CHECK(f.candidates({"bro"}) == (std::vector<std::string>{"browser"}));
    for (const auto& [name, path] : f.scripts) {
        std::string script = read_file(path);
        for (const auto& flag : kFlags) CHECK_CONTAINS(script, "# --" + flag);
        CHECK_NOT_CONTAINS(script, "eval ");
    }
}

TEST(completion, mcp_scope_options_exclude_machine_and_scope_flags) {
    CompletionFixture f;
    auto mcp = f.candidates({"mcp", "--"});
    std::set<std::string> candidates(mcp.begin(), mcp.end());
    CHECK(candidates ==
          (std::set<std::string>{"--redact", "--timeout-ms", "--help", "--version"}));
    CHECK(f.candidates({"mcp", "--format", ""}).empty());
    CHECK(f.candidates({"mcp", "--color", ""}).empty());
    CHECK(f.candidates({"mcp", "--profile", ""}).empty());
    CHECK(f.candidates({"mcp", "--browser", ""}).empty());
    CHECK(f.candidates({"mcp", "--backend", ""}).empty());
    CHECK(f.candidates({"mcp", "--timeout-ms", "10"}).empty());
}

TEST(completion, enums) {
    CompletionFixture f;
    const std::vector<std::pair<std::string, std::vector<std::string>>> enums = {
        {"--browser", {"firefox", "chrome"}},
        {"--backend", {"auto", "offline", "live"}},
        {"--format", {"text", "json", "ndjson", "netscape", "curl", "har",
                      "burp-json", "env", "playwright"}},
        {"--color", {"auto", "always", "never"}}};
    for (const auto& [option, values] : enums) {
        CHECK(f.candidates({option, ""}) == values);
        for (const auto& value : values)
            CHECK(f.candidates({option, value.substr(0, 2)}) ==
                  (std::vector<std::string>{value}));
        CHECK(f.candidates({option + "=" + values[0].substr(0, 2)}) ==
              (std::vector<std::string>{option + "=" + values[0]}));
    }
    CHECK(f.candidates({"-b", ""}) == (std::vector<std::string>{"firefox", "chrome"}));
    CHECK(f.candidates({"-b", "fi"}) == (std::vector<std::string>{"firefox"}));
    CHECK(f.candidates({"-bfi"}) == (std::vector<std::string>{"-bfirefox"}));
    CHECK(f.candidates({"-sbf"}) == (std::vector<std::string>{"-sbfirefox"}));
    CHECK(f.candidates({"-sb", "ch"}) == (std::vector<std::string>{"chrome"}));
    CHECK(f.candidates({"--backend=bogus"}).empty());
    CHECK(f.candidates({"--help="}).empty());
}

TEST(completion, commands_and_option_values) {
    CompletionFixture f;
    CHECK(f.candidates({"browser", "l"}) == (std::vector<std::string>{"launch"}));
    CHECK(f.candidates({"browser", "s"}) == (std::vector<std::string>{"stop"}));
    CHECK(f.candidates({"browser", "launch", "ch"}) ==
          (std::vector<std::string>{"chrome"}));
    CHECK(f.candidates({"completion", "z"}) == (std::vector<std::string>{"zsh"}));
    CHECK(f.candidates({"--profile", "browser", "l"}).empty());
    CHECK(f.candidates({"--profile", "browser", "browser", "l"}) ==
          (std::vector<std::string>{"launch"}));
    CHECK(f.candidates({"browser", "--profile", "launch", "l"}) ==
          (std::vector<std::string>{"launch"}));
    CHECK(f.candidates({"browser", "launch", "chrome", "f"}).empty());
    CHECK(f.candidates({"completion", "bash", "z"}).empty());
    CHECK(f.candidates({"--browser=chrome", "pro"}) ==
          (std::vector<std::string>{"profiles"}));
    CHECK(f.candidates({"-sfbchrome", "pro"}) ==
          (std::vector<std::string>{"profiles"}));
    CHECK(f.candidates({"tabs", "--fo"}) ==
          (std::vector<std::string>{"--format"}));
}

TEST(completion, delimiter) {
    CompletionFixture f;
    for (const auto& words :
         std::vector<std::vector<std::string>>{{"--", ""}, {"browser", "--", "l"},
                                               {"--profile=synthetic", "--", "--bro"},
                                               {"browser", "launch", "chrome", "--", "--"}})
        CHECK(f.candidates(words).empty());
    CHECK(f.candidates({"--profile", "--", "--bro"}) ==
          (std::vector<std::string>{"--browser"}));
}

TEST(completion, private_and_untrusted_values) {
    CompletionFixture f;
    fs::path marker = f.root / "injected";
    std::vector<std::string> values = {
        "space profile", "日本語 profile", "'quoted value'", "\"quoted value\"",
        "$(touch " + marker.string() + ")", "`touch " + marker.string() + "`",
        "x; touch " + marker.string(), "line\nbreak",
        "https://synthetic.invalid/private"};
    std::vector<std::string> options = {
        "--profile", "--tab", "--url", "--context", "--output", "--binary",
        "--patterns", "--instance", "--top-level-site", "--name"};
    for (const auto& value : values) {
        for (const std::string option : {"--profile", "--output"}) {
            CHECK(f.candidates({option, value}).empty());
            CHECK(f.candidates({option + "=" + value}).empty());
            CHECK(f.candidates({option, value, "--bro"}) ==
                  (std::vector<std::string>{"--browser"}));
        }
    }
    for (size_t i = 2; i < options.size(); ++i) {
        for (const std::string& value :
             {std::string("$(touch ") + marker.string() + ")",
              std::string("'quoted value'"), std::string("line\nbreak")}) {
            CHECK(f.candidates({options[i], value}).empty());
            CHECK(f.candidates({options[i] + "=" + value}).empty());
            CHECK(f.candidates({options[i], value, "--bro"}) ==
                  (std::vector<std::string>{"--browser"}));
        }
    }
    CHECK(!path_exists(marker));
    CHECK(!path_exists(f.marker));
}

TEST(completion, multi_command_segments_and_details) {
    CompletionFixture f;
    CHECK(std::find(f.candidates({"--d"}).begin(), f.candidates({"--d"}).end(),
                    "--details") != f.candidates({"--d"}).end());
    auto dash = f.candidates({"-"});
    CHECK(std::find(dash.begin(), dash.end(), "-d") != dash.end());
    CHECK(f.candidates({"tabs", "u"}) == (std::vector<std::string>{"urls"}));
    CHECK(f.candidates({"tabs", "--", "u"}) == (std::vector<std::string>{"urls"}));
    auto tab_root = f.candidates({"tabs", "--", ""});
    CHECK(std::set<std::string>(tab_root.begin(), tab_root.end()) == kRoot);
    CHECK(f.candidates({"tabs", "--", "urls", "--js"}) ==
          (std::vector<std::string>{"--json"}));
    CHECK(f.candidates({"tabs", "--", "--json"}).empty());
    CHECK(f.candidates({"help", "tabs", "u"}) == (std::vector<std::string>{"urls"}));
}

TEST(completion, unknown_shell) {
    CompletionFixture f;
    RunResult result = f.run_command({f.binary.string(), "completion", "invalid"}, nullptr, 2);
    CHECK_EQ(result.out, std::string());
}

TEST(completion, bash) {
    CompletionFixture f;
    auto shell = which("bash");
    if (!shell) return;
    f.run_command({*shell, "-n", f.scripts["bash"].string()});
    using Case = std::pair<std::vector<std::string>, std::vector<std::string>>;
    std::vector<Case> cases = {
        {{"bsess", "ur"}, {"urls"}},
        {{"bsess", "sess"}, {"session", "sessions"}},
        {{"bsess", "cook"}, {"cookies"}},
        {{"bsess", "aud"}, {"audit"}},
        {{"bsess", "ext"}, {"extract"}},
        {{"bsess", "hel"}, {"help"}},
        {{"bsess", "session", "--js"}, {"--json"}},
        {{"bsess", "session", "--pi"}, {"--pick"}},
        {{"bsess", "cookies", "--na"}, {"--name"}},
        {{"bsess", "tabs", "--color", "al"}, {"always"}},
        {{"bsess", "--bro"}, {"--browser"}},
        {{"bsess", "--browser", "fi"}, {"firefox"}},
        {{"bsess", "--browser", "=", "fi"}, {"firefox"}},
        {{"bsess", "--browser=fi"}, {"--browser=firefox"}},
        {{"bsess", "browser", "launch", "ch"}, {"chrome"}},
        {{"bsess", "--", "--bro"}, {}},
        {{"bsess", "--profile", "日本語 profile", "--fo"}, {"--format"}},
        {{"bsess", "--url", "$(touch " + (f.root / "injected").string() + ")", "--fo"},
         {"--format"}}};
    std::string program = "source " + shell_quote(f.scripts["bash"].string());
    for (size_t index = 0; index < cases.size(); ++index) {
        program += "\nprintf '@@BSESS_CASE_" + std::to_string(index) + "@@\\n'\n";
        program += "COMP_WORDS=(";
        for (const auto& word : cases[index].first)
            program += shell_quote(word) + " ";
        program += ")\nCOMP_CWORD=" + std::to_string(cases[index].first.size() - 1) +
                   "\n_bsess_complete\nfor x in \"${COMPREPLY[@]}\"; do printf \"%s\\n\" \"$x\"; done";
    }
    RunResult result = f.run_command({*shell, "--noprofile", "--norc", "-c", program + "\n"});
    auto sections = f.split_cases(result.out, static_cast<int>(cases.size()));
    for (size_t index = 0; index < cases.size(); ++index)
        CHECK(sections[static_cast<int>(index)] == cases[index].second);
    CHECK(!path_exists(f.root / "injected"));
}

TEST(completion, zsh) {
    CompletionFixture f;
    auto shell = which("zsh");
    if (!shell) return;
    f.run_command({*shell, "-n", f.scripts["zsh"].string()});
    using Case = std::pair<std::vector<std::string>, std::vector<std::string>>;
    std::vector<Case> cases = {
        {{"bsess", "ur"}, {"urls"}},
        {{"bsess", "--browser", "fi"}, {"firefox"}},
        {{"bsess", "--browser=fi"}, {"--browser=firefox"}},
        {{"bsess", "--profile", "日本語 profile", "--fo"}, {"--format"}},
        {{"bsess", "--profile", "$(touch " + (f.root / "injected").string() + ")", "--fo"},
         {"--format"}},
        {{"bsess", "--", "--bro"}, {}},
        {{"bsess", "--profile", ""}, {}}};
    std::string program =
        "autoload -Uz compinit; compinit -D\nsource " +
        shell_quote(f.scripts["zsh"].string()) +
        "\n[[ ${_comps[bsess]} == _bsess_complete ]] || exit 90\n"
        "compadd() { shift; printf \"%s\\n\" \"${(@P)1}\"; }\n";
    for (size_t index = 0; index < cases.size(); ++index) {
        program += "printf '@@BSESS_CASE_" + std::to_string(index) + "@@\\n'\nwords=(";
        for (const auto& word : cases[index].first) program += shell_quote(word) + " ";
        program += ")\nCURRENT=" + std::to_string(cases[index].first.size()) +
                   "\n_bsess_complete\n";
    }
    program += "true\n";
    RunResult result = f.run_command({*shell, "-f", "-c", program});
    auto sections = f.split_cases(result.out, static_cast<int>(cases.size()));
    for (size_t index = 0; index < cases.size(); ++index)
        CHECK(sections[static_cast<int>(index)] == cases[index].second);
    CHECK(!path_exists(f.root / "injected"));
}

TEST(completion, fish) {
    CompletionFixture f;
    auto shell = which("fish");
    if (!shell) return;
    f.run_command({*shell, "--no-config", "-n", f.scripts["fish"].string()});
    RunResult result = f.run_command(
        {*shell, "--no-config", "-c",
         "bsess completion fish | source\ncomplete -C 'bsess ur'\n"});
    std::vector<std::string> candidates;
    for (const auto& line : split_lines(result.out))
        candidates.push_back(split_string(line, '\t')[0]);
    CHECK(candidates == (std::vector<std::string>{"urls"}));
    using Case = std::pair<std::string, std::vector<std::string>>;
    std::vector<Case> cases = {
        {"bsess ur", {"urls"}},
        {"bsess --browser fi", {"firefox"}},
        {"bsess --browser=fi", {"--browser=firefox"}},
        {"bsess --browser 'fi", {"firefox"}},
        {"bsess --browser \"fi", {"firefox"}},
        {"bsess --profile '日本語 profile' --fo", {"--format"}},
        {"bsess --profile '$(touch " + (f.root / "injected").string() + ")' --fo",
         {"--format"}},
        {"bsess --", set_sorted([&]() {
             std::set<std::string> values;
             for (const auto& flag : kFlags) values.insert("--" + flag);
             return values;
         }())},
        {"bsess -- --bro", {}},
        {"bsess --profile ", {}}};
    std::string program = "source " + fish_quote(f.scripts["fish"].string());
    for (size_t index = 0; index < cases.size(); ++index)
        program += "\nprintf '@@BSESS_CASE_" + std::to_string(index) + "@@\\n'\ncomplete -C " +
                   fish_quote(cases[index].first);
    result = f.run_command({*shell, "--no-config", "-c", program + "\n"});
    auto sections = f.split_cases(result.out, static_cast<int>(cases.size()));
    for (size_t index = 0; index < cases.size(); ++index) {
        std::vector<std::string> got;
        for (const auto& line : sections[static_cast<int>(index)])
            got.push_back(split_string(line, '\t')[0]);
        std::sort(got.begin(), got.end());
        std::vector<std::string> expected = cases[index].second;
        std::sort(expected.begin(), expected.end());
        CHECK(got == expected);
    }
    CHECK(!path_exists(f.marker));
    CHECK(!path_exists(f.root / "injected"));
}

TEST(completion, interactive_readline_and_zle) {
    CompletionFixture f;
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"bsess --browser fi", "bsess --browser firefox "},
        {"bsess --browser=fi", "bsess --browser=firefox "},
        {"bsess --browser 'fi", "bsess --browser 'firefox' "},
        {"bsess --browser \"fi", "bsess --browser \"firefox\" "},
        {"bsess browser launch ch", "bsess browser launch chrome "},
        {"bsess --profile '日本語 profile' --fo", "bsess --profile '日本語 profile' --format "},
        {"bsess -- --bro", "bsess -- --bro"},
        {"bsess --profile ", "bsess --profile "},
        {"bsess --tab generation-1:", "bsess --tab generation-1:0:1 "},
        {"bsess --tab generation-1:0:", "bsess --tab generation-1:0:1 "},
        {"bsess --tab=generation-1:0", "bsess --tab=generation-1:0:1 "},
        {"bsess --tab 'generation-1:0", "bsess --tab 'generation-1:0:1' "}};
    for (const std::string name : {"bash", "zsh"}) {
        auto shell = which(name);
        if (name == "bash") {
            bool found = false;
            for (const auto& directory : split_string(env_get(f.env, "PATH"), ':')) {
                fs::path candidate = fs::path(directory) / "bash";
                if (!path_is_file(candidate) || ::access(candidate.c_str(), X_OK) != 0) continue;
                RunResult probe =
                    run({candidate.string(), "-c", "type bind >/dev/null 2>&1"}, f.env, 10000);
                if (probe.code == 0) {
                    shell = candidate.string();
                    found = true;
                    break;
                }
            }
            if (!found) continue;
        }
        if (!shell) continue;
        Env env = f.env;
        env["TERM"] = "xterm";
        env["LC_ALL"] = "C.UTF-8";
        std::vector<std::string> argv = {*shell};
        if (name == "bash") {
            argv.insert(argv.end(), {"--noprofile", "--norc", "-i"});
        } else {
            argv.insert(argv.end(), {"-f", "-i"});
        }
        PtyProcess process = PtyProcess::spawn(argv, &env, 40, 160, "", true);
        std::string buffer;
        auto read_until = [&](const std::regex& pattern) -> std::string {
            int64_t deadline = monotonic_ms() + 10000;
            for (;;) {
                std::smatch match;
                if (std::regex_search(buffer, match, pattern)) {
                    std::string result = match.size() > 1 ? match[1].str() : std::string();
                    buffer = match.suffix().str();
                    return result;
                }
                if (monotonic_ms() >= deadline) {
                    FAIL("interactive shell timed out");
                }
                struct pollfd entry {process.master_fd(), POLLIN, 0};
                if (::poll(&entry, 1, 20) > 0) {
                    char chunk[65536];
                    ssize_t got = ::read(process.master_fd(), chunk, sizeof chunk);
                    if (got > 0) buffer.append(chunk, static_cast<size_t>(got));
                }
            }
        };
        std::string source = "source <(bsess completion " + name + "); ";
        std::string setup;
        if (name == "bash") {
            setup = source +
                    "bind 'set show-all-if-ambiguous off'; "
                    "bind -x '\"\\C-t\": printf \"\\nBSESS_BUFFER:%s\\n\" \"$READLINE_LINE\"; "
                    "READLINE_LINE=\"\"; READLINE_POINT=0'; ";
        } else {
            setup = source +
                    "unsetopt beep; "
                    "function _bsess_dump() { print -r -- \"BSESS_BUFFER:$BUFFER\"; "
                    "BUFFER=''; CURSOR=0; }; "
                    "zle -N _bsess_dump; bindkey '^T' _bsess_dump; ";
        }
        process.write_all(setup + "printf '\\nBSESS_READY\\n'\n");
        read_until(std::regex("\r?\nBSESS_READY\r?\n"));
        for (const auto& [line, expected] : cases) {
            std::optional<CompletionFixture::CacheGuard> cache;
            if (line.find("--tab") != std::string::npos)
                cache.emplace(f.metadata_cache());
            process.write_all(line + "\t\x14");
            std::string match = read_until(std::regex("BSESS_BUFFER:([^\r\n]*)\r?\n"));
            CHECK_EQ(match, expected);
        }
        process.terminate();
    }
}

int main(int argc, char** argv) { return test_main(argc, argv); }
