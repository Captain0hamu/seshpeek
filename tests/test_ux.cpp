// Synthetic UX acceptance tests; no installed profiles or browsers are used.
#include "harness.hpp"

using namespace bs_test;

namespace {

const std::string kUrl = "https://example.test/app/page";
const std::vector<std::string> kSecrets = {"TEST-SESSION-ONLY", "TEST-AUTH-ONLY",
                                           "TEST-CSRF-ONLY"};
const std::regex kAnsi("\x1b\\[[0-?]*[ -/]*[@-~]");

std::string strip_ansi(const std::string& text) {
    return std::regex_replace(text, kAnsi, "");
}

struct UxFixture {
    TempDir temp{"bsess-ux-"};
    fs::path root = temp.path();
    fs::path profile = root / "profile";
    Sqlite db;
    Env env;
    fs::path cache;
    fs::path launch_marker;

    UxFixture() {
        db = firefox_fixture(profile);
        fs::path runtime = root / "runtime";
        mkdir_path(runtime, 0700);
        env = env_current();
        env["HOME"] = root.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CONFIG_HOME"] = (root / "config").string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["XDG_DATA_HOME"] = (root / "data").string();
        env["TERM"] = "xterm-256color";
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
        env.erase("NO_COLOR");
        cache = runtime / "bsess" / "tab-refs.json";
        launch_marker = root / "browser-started";
        fs::path browser = root / "synthetic-browser";
        write_file(browser, "#!/bin/sh\ntouch '" + launch_marker.string() + "'\nexit 99\n",
                   0700);
        env["BSESS_FIREFOX_BINARY"] = browser.string();
        env["BSESS_CHROME_BINARY"] = browser.string();
    }

    ~UxFixture() {
        if (path_exists(launch_marker)) {
            // The failure message is asserted by the test body before teardown.
        }
    }

    void assert_no_launch() { CHECK(!path_exists(launch_marker)); }

    RunResult run_cli(const std::vector<std::string>& args, int code = 0,
                      const Env* env_override = nullptr) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env_override ? *env_override : env, 10000);
        CHECK_EQ(result.code, code);
        for (const auto& secret : kSecrets) CHECK_NOT_CONTAINS(result.err, secret);
        if (code) CHECK_EQ(result.out, std::string());
        return result;
    }

    RunResult command(const std::string& name, const std::vector<std::string>& args = {},
                      int code = 0, const Env* env_override = nullptr) {
        std::vector<std::string> full = {name, "--profile", profile.string()};
        full.insert(full.end(), args.begin(), args.end());
        return run_cli(full, code, env_override);
    }

    void registry(const std::vector<bool>& defaults) {
        fs::path directory = root / ".mozilla/firefox";
        mkdir_p(directory, 0700);
        std::string content;
        for (size_t i = 0; i < defaults.size(); ++i) {
            fs::path path = i == 0 ? profile : root / ("profile" + std::to_string(i));
            if (!path_exists(path)) {
                Sqlite other = firefox_fixture(path);
                other.close();
            }
            content += "[Profile" + std::to_string(i) + "]\nName=Synthetic" +
                       std::to_string(i) + "\nIsRelative=0\nPath=" + path.string() +
                       "\nDefault=" + std::to_string(defaults[i] ? 1 : 0) + "\n";
        }
        write_file(directory / "profiles.ini", content);
    }

    fs::path session_file(const std::vector<std::string>& urls = {},
                          const std::string& title = "Synthetic 日本語 🦊", int context = 0) {
        std::vector<std::string> actual = urls.empty() ? std::vector<std::string>{kUrl} : urls;
        Json snapshot = parse_json("{\"windows\":[{\"tabs\":[]}]}");
        json_t* tabs = jget(jat(jget(snapshot.get(), "windows"), 0), "tabs");
        for (const auto& url : actual) {
            Json tab = parse_json("{\"entries\":[],\"index\":1,\"userContextId\":0}");
            Json entry = parse_json("{}");
            json_object_set_new(entry.get(), "url", json_string(url.c_str()));
            json_object_set_new(entry.get(), "title", json_string(title.c_str()));
            json_array_append_new(jget(tab.get(), "entries"), entry.release());
            json_object_set_new(tab.get(), "userContextId", json_integer(context));
            json_array_append_new(tabs, tab.release());
        }
        fs::path path = profile / "sessionstore-backups/recovery.jsonlz4";
        write_file(path, mozlz4(dump_json(snapshot.get())));
        set_mtime_ns(path, mtime_ns(path) + 1000000);
        return path;
    }

    struct TerminalResult {
        int code = -1;
        std::string out;
        std::string terminal;
    };

    TerminalResult terminal(const std::vector<std::string>& args,
                            const std::vector<std::pair<std::function<void()>, std::string>>& actions = {},
                            const Env* env_override = nullptr, bool stdout_tty = false) {
        PtyPair pair = open_pty(24, 32, false);
        termios attrs = get_termios(pair.slave);
        attrs.c_lflag &= ~ECHO;
        set_termios(pair.slave, attrs);
        std::string executable = binary_path();
        std::vector<std::string> argv = {executable};
        argv.insert(argv.end(), args.begin(), args.end());
        PreparedEnv prepared = prepare_env(env_override ? env_override : &env);
        std::vector<char*> pointers;
        for (auto& arg : argv) pointers.push_back(arg.data());
        pointers.push_back(nullptr);
        int output_pipe[2] = {-1, -1};
        if (!stdout_tty && ::pipe(output_pipe) != 0)
            throw Failure(__FILE__, __LINE__, "pipe failed");
        pid_t pid = ::fork();
        if (pid < 0) throw Failure(__FILE__, __LINE__, "fork failed");
        if (pid == 0) {
            ::setsid();
            ::dup2(pair.slave, STDIN_FILENO);
            ::dup2(pair.slave, STDERR_FILENO);
            if (stdout_tty) {
                ::dup2(pair.slave, STDOUT_FILENO);
            } else {
                ::dup2(output_pipe[1], STDOUT_FILENO);
                ::close(output_pipe[0]);
                ::close(output_pipe[1]);
            }
            ::close(pair.master);
            ::close(pair.slave);
            ::execve(executable.c_str(), pointers.data(), prepared.pointers.data());
            ::_exit(127);
        }
        if (!stdout_tty) ::close(output_pipe[1]);
        ::close(pair.slave);
        int flags = ::fcntl(pair.master, F_GETFL, 0);
        ::fcntl(pair.master, F_SETFL, flags | O_NONBLOCK);
        std::string terminal_output;
        auto read_available = [&](int timeout_ms) {
            struct pollfd entry {pair.master, POLLIN, 0};
            int ready = ::poll(&entry, 1, timeout_ms);
            if (ready > 0) {
                char buffer[65536];
                ssize_t got = ::read(pair.master, buffer, sizeof buffer);
                if (got > 0) terminal_output.append(buffer, static_cast<size_t>(got));
            }
        };
        auto read_prompt = [&]() {
            int64_t deadline = monotonic_ms() + 5000;
            std::string::size_type search_start = 0;
            while (terminal_output.find("Number (", search_start) == std::string::npos) {
                if (monotonic_ms() >= deadline)
                    throw Failure(__FILE__, __LINE__, "Picker prompt timed out");
                read_available(20);
            }
        };
        try {
            for (const auto& action : actions) {
                read_prompt();
                if (action.first) action.first();
                if (!::write(pair.master, action.second.data(), action.second.size()))
                    throw Failure(__FILE__, __LINE__, "PTY write failed");
            }
            int64_t deadline = monotonic_ms() + 8000;
            int status = 0;
            bool exited = false;
            while (monotonic_ms() < deadline) {
                read_available(50);
                pid_t result = ::waitpid(pid, &status, WNOHANG);
                if (result == pid) {
                    exited = true;
                    break;
                }
            }
            if (!exited) {
                ::kill(pid, SIGKILL);
                ::waitpid(pid, &status, 0);
            }
            // Drain any final terminal bytes.
            for (;;) {
                struct pollfd entry {pair.master, POLLIN, 0};
                if (::poll(&entry, 1, 20) <= 0) break;
                char buffer[65536];
                ssize_t got = ::read(pair.master, buffer, sizeof buffer);
                if (got <= 0) break;
                terminal_output.append(buffer, static_cast<size_t>(got));
            }
            TerminalResult result;
            result.code = exited
                              ? (WIFEXITED(status) ? WEXITSTATUS(status)
                                                   : (WIFSIGNALED(status) ? -WTERMSIG(status) : -1))
                              : -9;
            result.terminal = terminal_output;
            if (!stdout_tty) {
                ::close(pair.master);
                std::string output;
                char buffer[4096];
                for (;;) {
                    ssize_t got = ::read(output_pipe[0], buffer, sizeof buffer);
                    if (got <= 0) break;
                    output.append(buffer, static_cast<size_t>(got));
                }
                ::close(output_pipe[0]);
                result.out = output;
            } else {
                ::close(pair.master);
            }
            return result;
        } catch (...) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
            ::close(pair.master);
            if (!stdout_tty) ::close(output_pipe[0]);
            throw;
        }
    }
};

}  // namespace

TEST(ux, help_and_command_help_are_metadata_free) {
    UxFixture f;
    f.db.close();
    unlink_path(f.profile / "cookies.sqlite");
    mkfifo_path(f.profile / "cookies.sqlite", 0600);
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{}, std::vector<std::string>{"--help"},
          std::vector<std::string>{"help"}}) {
        std::string text = f.run_cli(args).out;
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        for (const char* word : {"tabs", "urls", "session", "cookies", "candidate"})
            CHECK_CONTAINS(text, word);
    }
    for (const std::string& command : {"tabs", "urls", "session", "cookies", "extract"}) {
        std::string direct = f.run_cli({command, "--help"}).out;
        CHECK_EQ(direct, f.run_cli({"help", command}).out);
        CHECK_CONTAINS(direct, "--json");
        CHECK_CONTAINS(direct, "--color");
    }
    f.run_cli({"help", "nonexistent"}, 2);
}

TEST(ux, default_usage_is_short_and_details_require_help) {
    UxFixture f;
    std::string brief = f.run_cli({}).out;
    CHECK_STARTS_WITH(brief, "Usage: seshpeek COMMAND [options]\n");
    CHECK_LE(split_lines(brief).size(), static_cast<size_t>(14));
    for (const char* unwanted : {"|", "Purpose-command default:", "Also:", "Exit codes:",
                                 "--timeout-ms"})
        CHECK_NOT_CONTAINS(brief, unwanted);
    CHECK_CONTAINS(brief, "--help");
    CHECK_CONTAINS(brief, "seshui [options]");
    std::string full = f.run_cli({"--help"}).out;
    CHECK_EQ(full, f.run_cli({"help"}).out);
    for (const char* detail : {"Purpose-command default:", "Also:", "Options:",
                               "--timeout-ms", "--profile"})
        CHECK_CONTAINS(full, detail);
    CHECK_NOT_CONTAINS(brief + full, "\x1b");
    CHECK(!path_exists(f.cache));
}

TEST(ux, help_palette_and_color_policy) {
    UxFixture f;
    auto result = f.terminal({}, {}, nullptr, true);
    CHECK_EQ(result.code, 0);
    CHECK_CONTAINS(result.terminal, "\x1b[1;34mUsage\x1b[0m");
    CHECK_CONTAINS(result.terminal, "\x1b[1;32mtabs\x1b[0m");
    CHECK_CONTAINS(result.terminal, "\x1b[1;36m--help\x1b[0m");
    CHECK_CONTAINS(result.terminal, "\x1b[1;33mURL\x1b[0m");
    std::string plain = f.run_cli({}).out;
    std::string stripped = strip_ansi(result.terminal);
    std::string normalized;
    for (size_t i = 0; i < stripped.size(); ++i) {
        if (stripped[i] == '\r' && i + 1 < stripped.size() && stripped[i + 1] == '\n') continue;
        normalized.push_back(stripped[i]);
    }
    CHECK_EQ(normalized, plain);
    for (const Env& changes : {Env{{"NO_COLOR", "1"}}, Env{{"TERM", "dumb"}}}) {
        Env env = f.env;
        for (const auto& [key, value] : changes) env[key] = value;
        result = f.terminal({}, {}, &env, true);
        CHECK_EQ(result.code, 0);
        CHECK_NOT_CONTAINS(result.terminal, "\x1b");
    }
    for (const auto& [args, colored] :
         std::vector<std::pair<std::vector<std::string>, bool>>{
             {{"--help"}, true}, {{"--help", "--color", "never"}, false},
             {{"--help", "--json", "--color", "always"}, false}}) {
        result = f.terminal(args, {}, nullptr, true);
        CHECK_EQ(result.code, 0);
        CHECK_EQ(std::regex_search(result.terminal, kAnsi), colored);
    }
    Env forced_env = f.env;
    forced_env["NO_COLOR"] = "1";
    forced_env["TERM"] = "dumb";
    std::string forced = f.run_cli({"session", "--help", "--color", "always"}, 0, &forced_env).out;
    CHECK_CONTAINS(forced, "\x1b[1;32msession\x1b[0m");
    CHECK_CONTAINS(forced, "\x1b[1;36m--profile\x1b[0m");
    CHECK_CONTAINS(forced, "\x1b[1;36m-b\x1b[0m");
    CHECK_CONTAINS(forced, "\x1b[1;36m--browser\x1b[0m");
    CHECK_NOT_CONTAINS(forced, "\x1b[1;32m-b\x1b[0m");
    CHECK_EQ(strip_ansi(forced), f.run_cli({"session", "--help"}).out);
    CHECK_NOT_CONTAINS(strip_ansi(forced), "Usage: seshpeek tabs");
}

TEST(ux, detailed_help_keeps_browser_and_legacy_syntax) {
    UxFixture f;
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"--help"}, std::vector<std::string>{"help", "browser"},
          std::vector<std::string>{"browser", "--help"}}) {
        std::string text = f.run_cli(args).out;
        CHECK_CONTAINS(text, "browser launch BROWSER --temporary [options]");
        CHECK_CONTAINS(text, "browser stop --instance ID [options]");
        CHECK_CONTAINS(text, "BROWSER: firefox, chrome");
    }
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"--help"},
          std::vector<std::string>{"extract", "--help"}}) {
        std::string text = f.run_cli(args).out;
        CHECK_CONTAINS(text, "extract -b BROWSER --url URL -f [-c] [-s]");
        CHECK_CONTAINS(text, "extract -b BROWSER --tab ID -a [-c] [-s]");
    }
    std::string storage = f.run_cli({"help", "storage"}).out;
    CHECK_CONTAINS(storage, "--tab REF for live storage");
    CHECK_CONTAINS(storage, "--tab VALUE");
    CHECK_NOT_CONTAINS(storage, "explicit --pick");
    std::string passwords = f.run_cli({"help", "passwords"}).out;
    CHECK_CONTAINS(passwords, "optional URL");
    CHECK_NOT_CONTAINS(passwords, "explicit --pick");
    CHECK_NOT_CONTAINS(passwords, "--tab VALUE");
    std::string sessions = f.run_cli({"help", "sessions"}).out;
    CHECK_NOT_CONTAINS(sessions, "--tab VALUE");
    std::string artifacts = f.run_cli({"help", "artifacts"}).out;
    CHECK_NOT_CONTAINS(artifacts, "--browser VALUE");
    CHECK_NOT_CONTAINS(artifacts, "--profile VALUE");
}

TEST(ux, multi_command_and_separator) {
    UxFixture f;
    std::string tabs = f.command("tabs", {"--color", "never"}).out;
    std::string urls = f.command("urls", {"--color", "never"}).out;
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"tabs", "urls"},
          std::vector<std::string>{"tabs", "--", "urls"}}) {
        std::vector<std::string> full = args;
        full.push_back("--color");
        full.push_back("never");
        CHECK_EQ(f.command(full[0], {full.begin() + 1, full.end()}).out, tabs + urls);
    }
    std::string both = f.command("tabs", {"urls", "--json"}).out;
    auto first_text = f.command("tabs", {"--json"}).out;
    auto second_text = f.command("urls", {"--json"}).out;
    CHECK_STARTS_WITH(both, trim(first_text));
    std::string first = trim(first_text);
    std::string rest = both.substr(first.size());
    size_t start = rest.find_first_not_of(" \t\r\n");
    CHECK(start != std::string::npos);
    std::string second = trim(second_text);
    CHECK_STARTS_WITH(rest.substr(start), second);
    CHECK(trim(rest.substr(start + second.size())).empty());
    CHECK_JSON_EQ(parse_json(first).get(),
                  parse_json(f.command("tabs", {"--json"}).out).get());
    CHECK_JSON_EQ(parse_json(rest.substr(start)).get(),
                  parse_json(f.command("urls", {"--json"}).out).get());
    std::string redacted = f.command("tabs", {"urls", "--json", "--redact"}).out;
    CHECK_NOT_CONTAINS(redacted, kUrl);
    CHECK_EQ(f.run_cli({"tabs", "urls", "--profile", f.profile.string(), "--color",
                        "never"}).out, tabs + urls);
    Json tab_list = parse_json(f.command("tabs", {"--json"}).out);
    std::string ref = jfield(jat(tab_list.get(), 0), "ref");
    std::string text =
        f.run_cli({"urls", "--tab", ref, "urls", "--profile", f.profile.string(),
                   "--color", "never"}).out;
    auto lines = split_lines(text);
    CHECK_EQ(lines.size(), static_cast<size_t>(2));
    CHECK_EQ(lines[0], kUrl + "?private=TEST-QUERY");
    CHECK_EQ(lines[1], kUrl + "?private=TEST-QUERY");
    std::string multi = f.run_cli({"help", "tabs", "urls"}).out;
    CHECK_CONTAINS(multi, "Usage: seshpeek tabs");
    CHECK_CONTAINS(multi, "Usage: seshpeek urls");
    RunResult failed = f.command("tabs", {"cookies"}, 2);
    CHECK_EQ(failed.out, std::string());
    CHECK_CONTAINS(failed.err, "Target required");
    CHECK_EQ(f.command("tabs", {"--", "--json"}, 2).out, std::string());
    CHECK_EQ(f.run_cli({"--", "tabs", "urls"}, 2).out, std::string());
    for (const std::vector<std::string>& invalid :
         {std::vector<std::string>{"profiles", "doctor"},
          std::vector<std::string>{"profiles", "storage", "bad"},
          std::vector<std::string>{"profiles", "storage", "--tab", "1:1"},
          std::vector<std::string>{"profiles", "--json", "doctor"}}) {
        RunResult before = f.run_cli(invalid, 2);
        CHECK_EQ(before.out, std::string());
    }
    fs::path output = f.root / "must-not-be-created.json";
    RunResult invalid_output =
        f.run_cli({"profiles", "--output", output.string(), "--json", "doctor"}, 2);
    CHECK_EQ(invalid_output.out, std::string());
    CHECK(!path_exists(output));
    f.run_cli({"profiles", "--", "help", "tabs", "--format", "ndjson"}, 2);
    f.run_cli({"profiles", "--", "help", "tabs", "--json"}, 2);
}

TEST(ux, details_and_human_palette) {
    UxFixture f;
    std::string def = f.command("tabs", {"--color", "always"}).out;
    std::string details = f.command("tabs", {"--color", "always", "--details"}).out;
    CHECK(std::regex_search(def, kAnsi));
    CHECK(std::regex_search(details, kAnsi));
    for (const char* label : {"Ref", "Context", "Title", "URL"})
        CHECK_CONTAINS(def, label);
    CHECK_NOT_CONTAINS(def, "Snapshot generation");
    CHECK_NOT_CONTAINS(def, "ID:");
    CHECK_CONTAINS(details, "Snapshot generation");
    CHECK_CONTAINS(strip_ansi(details), "  ID");
    for (const char* style : {"\x1b[1;34m", "\x1b[1;36m", "\x1b[1;35m", "\x1b[1;37m",
                              "\x1b[32m"})
        CHECK_CONTAINS(def, style);
    std::string cookies = f.command("cookies", {kUrl, "--color", "always"}).out;
    std::string plain = strip_ansi(cookies);
    CHECK_REGEX(cookies, "\x1b\\[1;33mTEST-SESSION-ONLY");
    CHECK_REGEX(cookies, "\x1b\\[1;32mSecure");
    for (const char* label : {"Name:", "Domain:", "Path:", "Value:", "Expiry", "Flags"})
        CHECK_CONTAINS(plain, label);
    CHECK_NOT_CONTAINS(plain, "Creation UTC");
    CHECK_CONTAINS(f.command("cookies", {kUrl, "--details", "--color", "never"}).out,
                   "Creation UTC");
    CHECK_NOT_CONTAINS(f.command("cookies", {kUrl, "--color", "never"}).out, "\x1b");
    fs::path baseline = f.root / "cookies-baseline.ndjson";
    write_file(baseline, f.command("cookies", {kUrl, "--format", "ndjson"}).out);
    std::string diff_plain =
        f.command("cookies", {kUrl, "--diff", baseline.string(), "--color", "never"}).out;
    CHECK_CONTAINS(diff_plain, "Diff\nBaseline:");
    CHECK_CONTAINS(diff_plain, "Changed: no");
    std::string diff_details = f.command("cookies", {kUrl, "--details", "--diff", baseline.string(),
                                                    "--color", "never"}).out;
    CHECK_CONTAINS(diff_details, "Changed: no");
    CHECK_CONTAINS(diff_details, "Added: 0");
    CHECK_CONTAINS(f.command("cookies", {kUrl, "--diff", baseline.string(), "--color", "always"}).out,
                   "\x1b[1;34mDiff\x1b[0m");
    f.db.exec("UPDATE moz_cookies SET value='TEST-ROTATED' WHERE name='sessionid'");
    std::string rotated = f.command("cookies", {kUrl, "--details", "--diff", baseline.string(),
                                                "--color", "never"}).out;
    CHECK_CONTAINS(rotated, "Rotated: 1");
    CHECK_CONTAINS(rotated, "New: TEST-ROTATED");
    std::string rotated_redacted =
        f.command("cookies", {kUrl, "--details", "--diff", baseline.string(), "--redact",
                              "--color", "never"}).out;
    CHECK_NOT_CONTAINS(rotated_redacted, "TEST-ROTATED");
    CHECK_NOT_CONTAINS(rotated_redacted, "TEST-SESSION-ONLY");
    CHECK_CONTAINS(rotated_redacted, "Rotated: 1");
}

TEST(ux, redaction_covers_recon_fields) {
    UxFixture f;
    f.db.exec_bind("UPDATE moz_cookies SET value=? WHERE name='sessionid'",
                   {std::string("TEST-ESC\x1b]0;BAD\x07")});
    for (const auto& [command, args] :
         std::vector<std::pair<std::string, std::vector<std::string>>>{
             {"tabs", {}}, {"urls", {}}, {"cookies", {kUrl}}, {"session", {kUrl}}}) {
        std::vector<std::string> full = args;
        full.insert(full.end(), {"--redact", "--color", "never"});
        std::string text = f.command(command, full).out;
        for (const std::string& secret :
             {std::string("TEST-SESSION-ONLY"), std::string("TEST-CSRF-ONLY"),
              std::string("TEST-AUTH-ONLY"), std::string("TEST-PREFERENCE"),
              std::string("TEST-ESC"), f.profile.string(), kUrl})
            CHECK_NOT_CONTAINS(text, secret);
    }
    std::string plain = f.command("doctor", {"-b", "firefox", "--color", "never"}).out;
    CHECK_CONTAINS(plain, f.profile.string());
    std::string redacted =
        f.command("doctor", {"-b", "firefox", "--redact", "--color", "never"}).out;
    CHECK_NOT_CONTAINS(redacted, f.profile.string());
}

TEST(ux, presets_and_legacy_envelopes) {
    UxFixture f;
    for (const auto& [command, flags, key, count] :
         std::vector<std::tuple<std::string, std::string, std::string, int>>{
             {"session", "-sf", "sessions", 3}, {"cookies", "-ac", "cookies", 4}}) {
        Json report = parse_json(f.command(command, {kUrl, "--json"}).out);
        Json legacy = parse_json(
            f.run_cli({"extract", "-b", "firefox", "--profile", f.profile.string(),
                       "--url", kUrl, flags, "--format", "json"}).out);
        CHECK_JSON_EQ(jget(report.get(), key.c_str()), jget(legacy.get(), key.c_str()));
        CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(count));
        auto modern_keys = keys_of_json(report.get());
        auto legacy_keys = keys_of_json(legacy.get());
        std::set<std::string> m(modern_keys.begin(), modern_keys.end());
        std::set<std::string> l(legacy_keys.begin(), legacy_keys.end());
        CHECK(m == l);
        CHECK(jhas(report.get(), "source"));
        CHECK(jhas(report.get(), "timings_ms"));
    }
    f.run_cli({"extract", "--profile", f.profile.string(), "--url", kUrl, "-ac"}, 2);
    f.run_cli({"extract", "-b", "firefox", "--profile", f.profile.string(),
               "--url", kUrl}, 2);
}

TEST(ux, options_before_after_and_json_alias) {
    UxFixture f;
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"--profile", f.profile.string(), "--json", "cookies", kUrl},
          std::vector<std::string>{"--json", "cookies", "--profile", f.profile.string(), kUrl},
          std::vector<std::string>{"cookies", kUrl, "--profile", f.profile.string(), "--json"},
          std::vector<std::string>{"--profile", f.profile.string(), "cookies", "--url", kUrl,
                                   "--format", "json", "--json"}}) {
        CHECK_EQ(jint(jget(parse_json(f.run_cli(args).out).get(), "count")),
                 static_cast<int64_t>(4));
    }
}

TEST(ux, conflicts_fail_without_values) {
    UxFixture f;
    std::vector<std::vector<std::string>> cases = {
        {"cookies", kUrl, "--url", kUrl}, {"cookies", kUrl, kUrl},
        {"session"}, {"cookies"}, {"cookies", kUrl, "--pick"},
        {"session", "--tab", "1:1", "--pick"}, {"tabs", "--pick"},
        {"session", kUrl, "--name", "sessionid"},
        {"cookies", kUrl, "--json", "--format", "text"},
        {"cookies", kUrl, "--format", "ndjson", "--json"},
        {"cookies", kUrl, "--color", "invalid"},
        {"cookies", kUrl, "--browser", "firefox", "--browser", "chrome"},
        {"cookies", kUrl, "--url", kUrl, "--url", kUrl},
        {"cookies", kUrl, "--profile", f.profile.string()},
        {"cookies", kUrl, "--backend", "unknown"}};
    for (const std::string& command : {"session", "cookies"})
        for (const std::string& flag : {"-f", "-acs"})
            cases.push_back({command, kUrl, flag});
    for (const auto& args : cases) {
        std::vector<std::string> full = {"--profile", f.profile.string()};
        full.insert(full.end(), args.begin(), args.end());
        f.run_cli(full, 2);
    }
}

TEST(ux, exact_name_preserves_duplicate_scope) {
    UxFixture f;
    int64_t now = unix_time();
    f.db.exec_bind(
        "INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {std::string("example.test"), std::string("/app"), std::string("sessionid"),
         std::string("TEST-DUPLICATE"), now + 3600, static_cast<int64_t>(1),
         static_cast<int64_t>(1), std::string(), static_cast<int64_t>(0),
         static_cast<int64_t>(0), now * 1000000LL, now * 1000000LL,
         static_cast<int64_t>(0)});
    Json report = parse_json(f.command("cookies", {kUrl, "--name", "sessionid", "--json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(2));
    std::set<std::string> paths;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(report.get(), "cookies"), i);
        paths.insert(jfield(cookie, "path"));
        CHECK_EQ(jfield(cookie, "name"), std::string("sessionid"));
    }
    CHECK(paths == (std::set<std::string>{"/", "/app"}));
    Json unfiltered = parse_json(f.command("cookies", {kUrl, "--json"}).out);
    json_t* filtered = jget(report.get(), "cookies");
    size_t index = 0;
    for (size_t i = 0; i < json_array_size(jget(unfiltered.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(unfiltered.get(), "cookies"), i);
        if (jfield(cookie, "name") == "sessionid")
            CHECK_JSON_EQ(cookie, jat(filtered, index++));
    }
    CHECK_EQ(index, static_cast<size_t>(2));
    for (const std::string& name : {"", "session", "Sessionid", "SESSIONID", "missing"}) {
        Json empty = parse_json(f.command("cookies", {kUrl, "--name", name, "--json"}).out);
        CHECK_EQ(jint(jget(empty.get(), "count")), static_cast<int64_t>(0));
        CHECK_EQ(json_array_size(jget(empty.get(), "cookies")), static_cast<size_t>(0));
    }
}

TEST(ux, exact_name_json_ndjson_and_redaction_keep_metadata_and_order) {
    UxFixture f;
    f.db.exec_bind(
        "INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {std::string(".example.test"), std::string("/app"), std::string("sessionid"),
         std::string("TEST-DUPLICATE"), static_cast<int64_t>(4102444800),
         static_cast<int64_t>(1), static_cast<int64_t>(0),
         std::string("^userContextId=0&partitionKey=opaque"), static_cast<int64_t>(2),
         static_cast<int64_t>(0), static_cast<int64_t>(4102444700) * 1000000LL,
         static_cast<int64_t>(4102444700) * 1000000LL, static_cast<int64_t>(0)});
    Json reports[2][2];
    for (int redact = 0; redact < 2; ++redact) {
        for (int format = 0; format < 2; ++format) {
            std::vector<std::string> args = {"--name", "sessionid", "--format",
                                             format == 0 ? "json" : "ndjson"};
            if (redact) args.push_back("--redact");
            std::vector<std::string> full = args;
            full.push_back(kUrl);
            std::string text = f.command("cookies", full).out;
            CHECK_NOT_CONTAINS(text, "\x1b");
            reports[redact][format] = parse_json(text);
            CHECK_EQ(jint(jget(reports[redact][format].get(), "count")),
                     static_cast<int64_t>(2));
            if (redact) {
                for (const std::string& secret :
                     {std::string("TEST-SESSION-ONLY"), std::string("TEST-CSRF-ONLY"),
                      std::string("TEST-AUTH-ONLY"), std::string("TEST-PREFERENCE"),
                      std::string("TEST-DUPLICATE"), f.profile.string()})
                    CHECK_NOT_CONTAINS(text, secret);
            }
        }
    }
    for (int redact = 0; redact < 2; ++redact) {
        for (int format = 0; format < 2; ++format) {
            json_object_del(reports[redact][format].get(), "timings_ms");
            json_object_del(reports[redact][format].get(), "process_usage");
            json_object_del(jget(reports[redact][format].get(), "source"), "timing_ms");
        }
        CHECK_JSON_EQ(reports[redact][0].get(), reports[redact][1].get());
    }
    json_t* originals = jget(reports[0][0].get(), "cookies");
    json_t* redacted = jget(reports[1][0].get(), "cookies");
    for (size_t i = 0; i < json_array_size(originals); ++i) {
        json_t* before = jat(originals, i);
        json_t* after = jat(redacted, i);
        auto before_keys = keys_of_json(before);
        auto after_keys = keys_of_json(after);
        CHECK(before_keys == after_keys);
        for (const char* key : {"name", "expires", "secure", "http_only", "same_site",
                                "session_only", "host_only", "host_only_basis",
                                "context", "applicability"})
            CHECK_JSON_EQ(jget(before, key), jget(after, key));
        for (const char* key : {"value", "path", "origin_attributes", "partition"})
            CHECK_EQ(jfield(after, key), std::string("[redacted]"));
    }
}

TEST(ux, unique_and_ambiguous_profile_defaults) {
    UxFixture f;
    f.registry({true});
    CHECK_EQ(json_array_size(parse_json(f.run_cli({"tabs", "--json"}).out).get()),
             static_cast<size_t>(1));
    f.registry({false, false});
    RunResult result = f.run_cli({"tabs", "--json"}, 2);
    CHECK_CONTAINS(result.err, "--profile");
    CHECK_EQ(json_array_size(
                 parse_json(f.run_cli({"tabs", "--profile", "Profile1", "--json"}).out).get()),
             static_cast<size_t>(1));
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"sessions", "--json"},
          std::vector<std::string>{"storage", "--json"}}) {
        RunResult ambiguous = f.run_cli(args, 2);
        CHECK_EQ(ambiguous.out, std::string());
        CHECK_CONTAINS(ambiguous.err, "ambiguous");
        CHECK_CONTAINS(ambiguous.err, "--profile");
        CHECK_NOT_CONTAINS(ambiguous.err, "--pick requires TTY");
    }
}

TEST(ux, urls_order_duplicates_machine_and_redaction) {
    UxFixture f;
    std::vector<std::string> urls = {
        kUrl, "https://other.test/日本語?x=" + std::string(3000, 'a'), kUrl};
    f.session_file(urls);
    CHECK(split_lines(f.command("urls", {"--color", "always"}).out) == urls);
    Json machine = parse_json(f.command("urls", {"--json"}).out);
    CHECK_EQ(json_array_size(machine.get()), urls.size());
    std::string ndjson = f.command("urls", {"--format", "ndjson"}).out;
    CHECK_EQ(split_lines(ndjson).size(), static_cast<size_t>(1));
    Json ndjson_value = parse_json(ndjson);
    CHECK_EQ(json_array_size(ndjson_value.get()), urls.size());
    auto redacted = split_lines(f.command("urls", {"--redact"}).out);
    CHECK_EQ(redacted.size(), urls.size());
    for (const auto& line : redacted) CHECK_CONTAINS(line, "redact");
    CHECK_NOT_CONTAINS(join_lines(redacted), "example.test");
}

TEST(ux, firefox_alias_default_preference_differs_from_legacy_unspecified) {
    UxFixture f;
    f.registry({false, false});
    fs::path registry = f.root / ".mozilla/firefox/profiles.ini";
    append_file(registry, "[Profile7]\nName=preferred\nIsRelative=0\nPath=" +
                              f.profile.string() + "\nDefault=1\n");
    Json profiles = parse_json(f.run_cli({"profiles", "--json"}).out);
    std::vector<std::string> ids;
    std::vector<bool> defaults;
    for (size_t i = 0; i < json_array_size(profiles.get()); ++i) {
        ids.push_back(jfield(jat(profiles.get(), i), "id"));
        defaults.push_back(jbool(jget(jat(profiles.get(), i), "default")));
    }
    CHECK(ids == (std::vector<std::string>{"Profile0", "Profile1", "Profile7"}));
    CHECK(defaults == (std::vector<bool>{false, false, true}));
    for (const std::string& command : {"tabs", "session"}) {
        std::vector<std::string> base = {command};
        if (command == "session") base.push_back(kUrl);
        std::vector<std::string> automatic_args = base;
        automatic_args.push_back("--json");
        std::vector<std::string> explicit_args = base;
        explicit_args.insert(explicit_args.end(), {"--profile", "preferred", "--json"});
        Json automatic = parse_json(f.run_cli(automatic_args).out);
        Json explicit_value = parse_json(f.run_cli(explicit_args).out);
        if (command == "tabs") CHECK_JSON_EQ(automatic.get(), explicit_value.get());
        else CHECK_JSON_EQ(jget(automatic.get(), "sessions"),
                           jget(explicit_value.get(), "sessions"));
    }
    RunResult error =
        f.run_cli({"extract", "-b", "firefox", "--url", kUrl, "-ac"}, 2);
    CHECK_CONTAINS(error.err, "Firefox profile selection is ambiguous");
    CHECK_EQ(jint(jget(parse_json(f.run_cli(
                     {"extract", "-b", "firefox", "--url", kUrl, "-ac", "--profile",
                      "Profile7", "--json"}).out).get(), "count")),
             static_cast<int64_t>(4));
}

TEST(ux, firefox_explicit_directory_bypasses_malformed_registry) {
    UxFixture f;
    f.registry({true});
    write_file(f.root / ".mozilla/firefox/profiles.ini", std::string(8192, 'x') + "\n");
    f.command("tabs", {"--json"});
    RunResult error = f.run_cli({"tabs", "--json"}, 3);
    CHECK_CONTAINS(error.err, "Invalid Firefox profile registry");
    RunResult missing =
        f.run_cli({"tabs", "--profile", (f.root / "missing").string()}, 3);
    CHECK_CONTAINS(missing.err, "Cannot access profile directory");
    CHECK_NOT_CONTAINS(missing.err, "registry");
}

TEST(ux, metadata_commands_do_not_open_cookie_database) {
    UxFixture f;
    f.db.close();
    unlink_path(f.profile / "cookies.sqlite");
    mkfifo_path(f.profile / "cookies.sqlite", 0600);
    f.registry({true});
    for (const std::string& command : {"profiles", "tabs", "urls"})
        f.run_cli({command, "--json"});
}

TEST(ux, short_refs_formal_ids_and_private_cache) {
    UxFixture f;
    Json tabs = parse_json(f.command("tabs", {"--json"}).out);
    json_t* tab = jat(tabs.get(), 0);
    CHECK_REGEX(jfield(tab, "ref"), "^[1-9][0-9]*:[1-9][0-9]*$");
    CHECK_NE(jfield(tab, "id"), jfield(tab, "ref"));
    for (const std::string& ref : {jfield(tab, "ref"), jfield(tab, "id")}) {
        CHECK_EQ(jint(jget(parse_json(
                         f.command("session", {"--tab", ref, "--json"}).out).get(), "count")),
                 static_cast<int64_t>(3));
        CHECK_EQ(trim(f.command("urls", {"--tab", ref}).out), jfield(tab, "url"));
    }
    f.command("session", {"--tab", jfield(tab, "id"), "--url", kUrl + "/wrong"}, 3);
    for (const auto& path : list_dir(f.cache.parent_path())) {
        CHECK_EQ(file_mode(path), static_cast<mode_t>(0600));
        std::string text = read_file(path);
        for (const std::string& private_value :
             {f.profile.string(), std::string("https://"), std::string("example.test"),
              std::string("Fixture"), std::string("TEST-SESSION-ONLY"),
              std::string("TEST-CSRF-ONLY"), std::string("TEST-AUTH-ONLY"),
              std::string("TEST-PREFERENCE"), std::string("TEST-OTHER-SITE")})
            CHECK_NOT_CONTAINS(text, private_value);
    }
    CHECK_EQ(file_mode(f.cache.parent_path()), static_cast<mode_t>(0700));
}

TEST(ux, short_ref_missing_expired_profile_context_and_stale) {
    UxFixture f;
    f.command("session", {"--tab", "1:1"}, 3);
    Json tabs = parse_json(f.command("tabs", {"--json"}).out);
    std::string ref = jfield(jat(tabs.get(), 0), "ref");
    Json cache = parse_json(read_file(f.cache));
    for (int64_t created : {unix_time() - 3600, unix_time() + 3600}) {
        Json changed = parse_json(read_file(f.cache));
        json_object_set_new(changed.get(), "created", json_integer(created));
        write_file(f.cache, dump_json(changed.get()));
        RunResult result = f.command("session", {"--tab", ref}, 3);
        CHECK_CONTAINS(result.err, "tabs");
    }
    write_file(f.cache, dump_json(cache.get()));
    fs::path other = f.root / "other";
    Sqlite other_db = firefox_fixture(other);
    other_db.close();
    f.run_cli({"session", "--profile", other.string(), "--tab", ref}, 3);
    f.command("session", {"--tab", ref, "--context", "0"}, 3);
    f.session_file({kUrl + "/changed"});
    f.command("session", {"--tab", ref}, 3);
}

TEST(ux, context_refs_and_unsafe_cache_fail_closed) {
    UxFixture f;
    f.command("tabs");
    CHECK_EQ(json_array_size(
                 parse_json(f.command("tabs", {"--context", "2", "--json"}).out).get()),
             static_cast<size_t>(0));
    f.command("cookies", {"--tab", "1:1"}, 3);
    CHECK_EQ(json_array_size(jget(parse_json(read_file(f.cache)).get(), "entries")),
             static_cast<size_t>(0));
    fs::path empty_profile = f.root / "empty-profile";
    mkdir_path(empty_profile, 0700);
    fs::path backup = empty_profile / "sessionstore-backups";
    mkdir_path(backup, 0700);
    write_file(backup / "recovery.jsonlz4", mozlz4("{\"windows\":[]}"));
    f.command("tabs");
    CHECK_EQ(json_array_size(parse_json(f.run_cli(
                 {"tabs", "--profile", empty_profile.string(), "--json"}).out).get()),
             static_cast<size_t>(0));
    f.command("cookies", {"--tab", "1:1"}, 3);
    f.command("tabs", {"--context", "0"});
    CHECK_EQ(jint(jget(parse_json(
                     f.command("session", {"--tab", "1:1", "--context", "0", "--json"}).out).get(),
                 "count")),
             static_cast<int64_t>(3));
    f.command("session", {"--tab", "1:1"}, 3);
    f.command("session", {"--tab", "1:1", "--context", "2"}, 3);
    chmod_path(f.cache, 0644);
    f.command("session", {"--tab", "1:1", "--context", "0"}, 3);
    chmod_path(f.cache, 0600);
    fs::path target = f.cache.parent_path() / "synthetic-ref-target.json";
    std::error_code error;
    fs::rename(f.cache, target, error);
    CHECK(!error);
    symlink_path(target, f.cache);
    f.command("session", {"--tab", "1:1", "--context", "0"}, 3);
}

TEST(ux, cache_requires_complete_ordered_entries_and_exact_types) {
    UxFixture f;
    f.session_file({kUrl, "https://second.test/", "https://third.test/"});
    Json tabs = parse_json(f.command("tabs", {"--json"}).out);
    std::string ref = jfield(jat(tabs.get(), 0), "ref");
    Json original = parse_json(read_file(f.cache));
    std::vector<std::pair<std::string, std::function<void(json_t*)>>> mutations;
    for (const char* field : {"version", "created", "profile", "context", "entries"})
        mutations.push_back({std::string("missing ") + field,
                             [field](json_t* value) { json_object_del(value, field); }});
    std::vector<std::pair<const char*, Json>> replacements;
    replacements.emplace_back("version", Json(json_string("1")));
    replacements.emplace_back("created", Json(json_false()));
    replacements.emplace_back("profile", Json(json_null()));
    replacements.emplace_back("context", Json(json_integer(0)));
    replacements.emplace_back("entries", Json(json_object()));
    for (const auto& [field, replacement] : replacements)
        mutations.push_back(
            {std::string("type/scope ") + field,
             [field, replacement](json_t* value) {
                 json_object_set_new(value, field, json_deep_copy(replacement.get()));
             }});
    for (const char* field : {"ref", "id", "context", "generation"}) {
        mutations.push_back({std::string("entry ") + field,
                             [field](json_t* value) {
                                 json_t* entries = json_object_get(value, "entries");
                                 json_t* entry = json_array_get(entries, 1);
                                 json_object_set_new(entry, field, json_integer(0));
                             }});
        mutations.push_back({std::string("entry missing ") + field,
                             [field](json_t* value) {
                                 json_t* entries = json_object_get(value, "entries");
                                 json_t* entry = json_array_get(entries, 1);
                                 json_object_del(entry, field);
                             }});
    }
    mutations.push_back({"entry extra key", [](json_t* value) {
                             json_t* entry =
                                 json_array_get(json_object_get(value, "entries"), 1);
                             json_object_set_new(entry, "extra", json_string("synthetic"));
                         }});
    for (const auto& [label, change] :
         std::vector<std::pair<std::string, std::function<void(json_t*)>>>{
             {"remove", [](json_t* value) {
                  json_t* entries = json_object_get(value, "entries");
                  json_array_remove(entries, json_array_size(entries) - 1);
              }},
             {"add", [](json_t* value) {
                  json_t* entries = json_object_get(value, "entries");
                  json_array_append_new(entries, json_deep_copy(json_array_get(entries, 2)));
              }},
             {"reorder", [](json_t* value) {
                  json_t* entries = json_object_get(value, "entries");
                  json_t* first = json_deep_copy(json_array_get(entries, 1));
                  json_t* second = json_deep_copy(json_array_get(entries, 2));
                  json_array_set_new(entries, 1, second);
                  json_array_set_new(entries, 2, first);
              }}}) {
        mutations.push_back({label, change});
    }
    for (const auto& [label, change] : mutations) {
        Json changed = parse_json(read_file(f.cache));
        change(changed.get());
        write_file(f.cache, dump_json(changed.get()));
        f.command("cookies", {"--tab", ref}, 3);
    }
    write_file(f.cache, dump_json(original.get()));
    CHECK_EQ(jint(jget(parse_json(
                     f.command("cookies", {"--tab", ref, "--json"}).out).get(), "count")),
             static_cast<int64_t>(4));
}

TEST(ux, cache_context_is_literal_and_formal_id_has_no_ttl) {
    UxFixture f;
    Json tabs = parse_json(f.command("tabs", {"--context", "0", "--json"}).out);
    json_t* tab = jat(tabs.get(), 0);
    f.command("cookies", {"--tab", jfield(tab, "ref"), "--context", "00"}, 3);
    Json cache = parse_json(read_file(f.cache));
    Json changed = parse_json(read_file(f.cache));
    json_object_set_new(changed.get(), "created", json_integer(unix_time() - 3600));
    write_file(f.cache, dump_json(changed.get()));
    f.command("cookies", {"--tab", jfield(tab, "ref"), "--context", "0"}, 3);
    CHECK_EQ(jint(jget(parse_json(f.command("cookies", {"--tab", jfield(tab, "id"),
                                                         "--context", "0", "--json"}).out).get(),
                 "count")),
             static_cast<int64_t>(4));
    unlink_path(f.cache);
    f.command("urls", {"--tab", jfield(tab, "id")});
}

TEST(ux, stale_cache_ref_is_refused) {
    UxFixture f;
    Json tab = parse_json(f.command("tabs", {"--json"}).out);
    std::string ref = jfield(jat(tab.get(), 0), "ref");
    Json cache = parse_json(read_file(f.cache));
    json_object_set_new(cache.get(), "created", json_integer(unix_time() - 3600));
    write_file(f.cache, dump_json(cache.get()));
    f.command("urls", {"--tab", ref}, 3);
}

TEST(ux, picker_checks_exact_scope_before_cookie_acquisition) {
    UxFixture f;
    f.db.close();
    unlink_path(f.profile / "cookies.sqlite");
    mkfifo_path(f.profile / "cookies.sqlite", 0600);
    for (const auto& [label, url, context] :
         std::vector<std::tuple<std::string, std::string, int>>{
             {"fragment", kUrl + "#changed", 0}, {"query", kUrl + "?changed=1", 0},
             {"context", kUrl, 2}, {"generation", kUrl, 0}}) {
        f.session_file();
        auto result = f.terminal(
            {"cookies", "--profile", f.profile.string(), "--pick", "--json"},
            {{[&]() { f.session_file({url}, "Synthetic 日本語 🦊", context); }, "1\n"}});
        CHECK_EQ(result.code, 3);
        CHECK_EQ(result.out, std::string());
        for (const auto& secret : kSecrets) CHECK_NOT_CONTAINS(result.terminal, secret);
    }
}

TEST(ux, human_headings_and_control_escaping) {
    UxFixture f;
    f.session_file({}, "日本語 🦊\x1b]0;INJECTED\x07\nFAKE\r\t\u0085");
    std::string text = f.command("tabs", {"--color", "never"}).out;
    CHECK_CONTAINS(text, "日本語");
    CHECK_CONTAINS(text, "1:1");
    std::string lower = text;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    CHECK_CONTAINS(lower, "context");
    CHECK_NOT_CONTAINS(text, "\x1b");
    CHECK_NOT_CONTAINS(text, "\x07");
    CHECK_NOT_CONTAINS(text, "\u0085");
    CHECK_NOT_CONTAINS(text, "\nFAKE");
    CHECK_NOT_CONTAINS(text, "\"timings_ms\"");
    f.session_file({}, "");
    CHECK_CONTAINS(f.command("tabs").out, "Title:");
    f.db.exec_bind("UPDATE moz_cookies SET value=? WHERE name='sessionid'",
                   {std::string("TEST-ESC\x1b]0;BAD\x07\nFORGED")});
    std::string cookies = f.command("cookies", {kUrl, "--color", "never"}).out;
    for (const char* label : {"Name", "Value", "Domain", "Path", "Expiry"})
        CHECK_CONTAINS(cookies, label);
    CHECK_NOT_CONTAINS(cookies, "\x1b");
    CHECK_NOT_CONTAINS(cookies, "\nFORGED");
    std::string session = f.command("session", {kUrl}).out;
    std::string session_lower = session;
    std::transform(session_lower.begin(), session_lower.end(), session_lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    CHECK_CONTAINS(session_lower, "candidate");
    CHECK_NOT_CONTAINS(session_lower, "logged in");
    CHECK_NOT_CONTAINS(session, "\"timings_ms\"");
}

TEST(ux, url_controls_do_not_forge_lines) {
    UxFixture f;
    f.session_file({kUrl + "\nhttps://forged.test/\x1b]0;BAD\x07"});
    std::string text = f.command("urls").out;
    CHECK_EQ(split_lines(text).size(), static_cast<size_t>(1));
    CHECK_NOT_CONTAINS(text, "\x1b");
    CHECK_NOT_CONTAINS(text, "\x07");
}

TEST(ux, color_tty_environment_and_explicit_overrides) {
    UxFixture f;
    std::vector<std::string> args = {"tabs", "--profile", f.profile.string()};
    struct Case {
        std::string mode;
        Env changes;
        bool colored;
    };
    std::vector<Case> cases = {
        {"auto", {}, true}, {"auto", {{"NO_COLOR", "1"}}, false},
        {"auto", {{"NO_COLOR", ""}}, true}, {"auto", {{"TERM", "dumb"}}, false},
        {"always", {{"NO_COLOR", "1"}, {"TERM", "dumb"}}, true},
        {"never", {}, false}};
    for (const auto& item : cases) {
        Env env = f.env;
        for (const auto& [key, value] : item.changes) env[key] = value;
        std::vector<std::string> full = args;
        full.insert(full.end(), {"--color", item.mode});
        auto result = f.terminal(full, {}, &env, true);
        CHECK_EQ(result.code, 0);
        CHECK_EQ(std::regex_search(result.terminal, kAnsi), item.colored);
    }
    CHECK_NOT_CONTAINS(f.run_cli(args).out, "\x1b");
    std::vector<std::string> colored_args = args;
    colored_args.insert(colored_args.end(), {"--color", "always"});
    CHECK(std::regex_search(f.run_cli(colored_args).out, kAnsi));
}

TEST(ux, machine_and_output_files_are_always_ansi_free) {
    UxFixture f;
    for (const auto& [command, target] :
         std::vector<std::pair<std::string, std::vector<std::string>>>{
             {"tabs", {}}, {"urls", {}}, {"cookies", {kUrl}}, {"session", {kUrl}}}) {
        for (const std::string format : {"json", "ndjson"}) {
            std::vector<std::string> format_args = target;
            format_args.insert(format_args.end(),
                               {"--color", "always", "--format", format});
            std::string text = f.command(command, format_args).out;
            CHECK_NOT_CONTAINS(text, "\x1b");
            parse_json(text);
        }
        std::vector<std::string> full = {command, "--profile", f.profile.string()};
        full.insert(full.end(), target.begin(), target.end());
        full.insert(full.end(), {"--json", "--color", "always"});
        auto result = f.terminal(full, {}, nullptr, true);
        CHECK_EQ(result.code, 0);
        CHECK_NOT_CONTAINS(result.terminal, "\x1b");
        parse_json(result.terminal);
        fs::path output = f.root / (command + ".txt");
        std::vector<std::string> output_args = target;
        output_args.insert(output_args.end(),
                           {"--color", "always", "--output", output.string()});
        f.command(command, output_args);
        CHECK_NOT_CONTAINS(read_file(output), "\x1b");
        CHECK_EQ(file_mode(output), static_cast<mode_t>(0600));
    }
    std::string text = f.command("session", {kUrl, "--json", "--redact"}).out;
    for (const std::string& secret :
         {std::string("TEST-SESSION-ONLY"), std::string("TEST-AUTH-ONLY"),
          std::string("TEST-CSRF-ONLY"), f.profile.string(), kUrl})
        CHECK_NOT_CONTAINS(text, secret);
}

TEST(ux, picker_success_cancel_eof_and_non_tty) {
    UxFixture f;
    std::vector<std::string> args = {"session", "--profile", f.profile.string(),
                                     "--pick", "--json"};
    auto result = f.terminal(args, {{nullptr, "1\n"}});
    CHECK_EQ(result.code, 0);
    CHECK_EQ(jint(jget(parse_json(result.out).get(), "count")), static_cast<int64_t>(3));
    for (const auto& secret : kSecrets) CHECK_NOT_CONTAINS(result.terminal, secret);
    for (const std::string choice : {"q\n", "\n", "\x04", "999\n"}) {
        result = f.terminal(args, {{nullptr, choice}});
        CHECK_NE(result.code, 0);
        CHECK_EQ(result.out, std::string());
        for (const auto& secret : kSecrets) CHECK_NOT_CONTAINS(result.terminal, secret);
    }
    RunResult non_tty = f.run_cli(args, 2);
    CHECK_CONTAINS(non_tty.err, "TTY");
}

TEST(ux, picker_cancel_reads_only_metadata) {
    UxFixture f;
    f.db.close();
    unlink_path(f.profile / "cookies.sqlite");
    mkfifo_path(f.profile / "cookies.sqlite", 0600);
    auto result = f.terminal(
        {"cookies", "--profile", f.profile.string(), "--pick"}, {{nullptr, "q\n"}});
    CHECK_NE(result.code, 0);
    CHECK_EQ(result.out, std::string());
    std::string lower = result.terminal;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    CHECK_CONTAINS(lower, "metadata");
}

TEST(ux, picker_profile_selection_and_snapshot_revalidation) {
    UxFixture f;
    f.registry({false, false});
    auto result = f.terminal({"cookies", "--pick", "--json"},
                             {{nullptr, "1\n"}, {nullptr, "1\n"}});
    CHECK_EQ(result.code, 0);
    CHECK_EQ(jint(jget(parse_json(result.out).get(), "count")), static_cast<int64_t>(4));
    std::string lower = result.terminal;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    CHECK_CONTAINS(lower, "profile");
    CHECK_CONTAINS(lower, "tab");
    result = f.terminal(
        {"session", "--profile", f.profile.string(), "--pick", "--json"},
        {{[&]() { f.session_file({kUrl + "/replaced"}); }, "1\n"}});
    CHECK_EQ(result.code, 3);
    CHECK_EQ(result.out, std::string());
    for (const auto& secret : kSecrets) CHECK_NOT_CONTAINS(result.terminal, secret);
}

int main(int argc, char** argv) { return test_main(argc, argv); }
