// Synthetic Firefox end-to-end PTY tests (Linux and Darwin stdlib only).
#include "harness.hpp"

using namespace bs_test;

namespace {

const std::vector<std::string> kSecrets = {
    "TEST-SESSION-ONLY", "TEST-CSRF-ONLY", "TEST-AUTH-ONLY", "TEST-PREFERENCE",
    "TEST-OTHER-SITE"};
const std::string kFrame = "\x1b[H\x1b[2J";
const std::regex kAnsi("\x1b(?:\\[[0-?]*[ -/]*[@-~]|\\][^\x07]*(?:\x07|\x1b\\\\))");
const std::regex kSgr("\x1b\\[[0-9;]*m");

termios terminal_attributes(int descriptor) {
    int pending = 0;
    ::ioctl(descriptor, FIONREAD, &pending);
    if (::fcntl(descriptor, F_GETFL) < 0)
        throw Failure(__FILE__, __LINE__,
                      "terminal fd invalid after FIONREAD: " +
                          std::to_string(descriptor) + " errno=" +
                          std::to_string(errno));
    return get_termios(descriptor);
}

struct SplitTrace {
    std::vector<std::vector<double>> waits_ms;
    std::vector<double> writes_ms;
    std::vector<int> pending_bytes;
    double interval_ms = 0;
};

class Terminal {
public:
    PtyProcess process;
    int slave = -1;
    termios saved {};
    std::string raw;
    size_t total = 0;
    bool eof = false;
    bool has_split_trace = false;
    SplitTrace split_trace;

    Terminal(const std::vector<std::string>& command, const Env& env, int rows = 100,
             int columns = 180) {
        PtyProcess::write_hook = nullptr;
        process = PtyProcess::spawn(command, &env, rows, columns, "", true);
        slave = process.slave_fd();
        if (slave < 0)
            throw Failure(__FILE__, __LINE__, "PTY slave fd missing after spawn");
        if (::fcntl(process.master_fd(), F_GETFL) < 0 ||
            ::fcntl(slave, F_GETFL) < 0)
            throw Failure(__FILE__, __LINE__, "PTY fds invalid after spawn");
        int attributes_fd = ::open(process.slave_path().c_str(), O_RDWR | O_NOCTTY);
        if (attributes_fd < 0)
            throw Failure(__FILE__, __LINE__, "cannot reopen PTY slave");
        saved = terminal_attributes(attributes_fd);
        ::close(attributes_fd);
        resize(rows, columns, false);
    }

    ~Terminal() { close(); }

    void resize(int rows, int columns, bool notify = true) {
        struct winsize size {};
        size.ws_row = static_cast<unsigned short>(rows);
        size.ws_col = static_cast<unsigned short>(columns);
        ::ioctl(slave, TIOCSWINSZ, &size);
        if (notify) process.send_signal(SIGWINCH);
    }

    void read(double timeout) {
        if (eof) return;
        double requested = std::max(0.0, timeout);
        int64_t started = monotonic_ms();
        struct pollfd entry {process.master_fd(), POLLIN, 0};
        int ready = ::poll(&entry, 1, static_cast<int>(std::max(0.0, requested * 1000)));
        int64_t selected = monotonic_ms();
        if (has_split_trace && split_trace.waits_ms.size() < 32)
            split_trace.waits_ms.push_back({
                requested * 1000, static_cast<double>(selected - started),
                static_cast<double>(ready > 0), 0, 0});
        if (ready <= 0) return;
        char buffer[65536];
        ssize_t got = ::read(process.master_fd(), buffer, sizeof buffer);
        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            if (errno == EIO) got = 0;
            else throw Failure(__FILE__, __LINE__, "PTY read failed");
        }
        if (has_split_trace && !split_trace.waits_ms.empty())
            split_trace.waits_ms.back()[3] = static_cast<double>(monotonic_ms() - selected),
            split_trace.waits_ms.back()[4] = static_cast<double>(got);
        if (got == 0) {
            eof = true;
            return;
        }
        total += static_cast<size_t>(got);
        if (total > 1024 * 1024)
            throw Failure(__FILE__, __LINE__, "PTY output exceeded the 1 MiB test bound");
        raw.append(buffer, static_cast<size_t>(got));
    }

    std::string screen() const {
        auto position = raw.rfind(kFrame);
        std::string frame = position == std::string::npos ? raw : raw.substr(position + kFrame.size());
        frame = std::regex_replace(frame, std::regex("\x1b\\[[0-9]+;[0-9]+H"), "\n");
        frame = std::regex_replace(frame, kAnsi, "");
        return frame;
    }

    std::string expect(const std::function<bool(const std::string&)>& predicate,
                       const std::string& description, double timeout = 8.0) {
        int64_t deadline = monotonic_ms() + static_cast<int64_t>(timeout * 1000);
        for (;;) {
            std::string current = screen();
            if (predicate(current)) return current;
            int64_t remaining = deadline - monotonic_ms();
            if (remaining <= 0 || eof)
                throw Failure(__FILE__, __LINE__, "Timed out waiting for " + description);
            read(static_cast<double>(remaining) / 1000.0);
        }
    }

    std::string ready(const std::string& text) {
        return expect(
            [&](const std::string& current) {
                return current.find(text) != std::string::npos &&
                       current.find("[idle]") != std::string::npos &&
                       current.find("Candidates only; extraction is not authentication.") !=
                           std::string::npos;
            },
            "idle " + text);
    }

    void send(const std::string& keys) {
        has_split_trace = false;
        raw.clear();
        write(keys);
    }

    void write(const std::string& keys, double timeout = 8.0) {
        int64_t deadline = monotonic_ms() + static_cast<int64_t>(timeout * 1000);
        size_t sent = 0;
        while (sent < keys.size()) {
            int64_t remaining = deadline - monotonic_ms();
            if (remaining <= 0 || eof)
                throw Failure(__FILE__, __LINE__, "PTY send incomplete");
            struct pollfd fds[2] = {{process.master_fd(), POLLIN, 0},
                                    {process.master_fd(), POLLOUT, 0}};
            int ready = ::poll(fds, 2, static_cast<int>(std::min<int64_t>(remaining, 100)));
            if (ready < 0 && errno == EINTR) continue;
            if (fds[0].revents & POLLIN) read(0);
            if ((fds[1].revents & POLLOUT) && !eof) {
                ssize_t count;
                if (PtyProcess::write_hook)
                    count = PtyProcess::write_hook(process.master_fd(), keys.data() + sent,
                                                   keys.size() - sent);
                else
                    count = ::write(process.master_fd(), keys.data() + sent,
                                    keys.size() - sent);
                if (count < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
                    throw Failure(__FILE__, __LINE__, "PTY send failed");
                }
                if (count == 0)
                    throw Failure(__FILE__, __LINE__, "PTY send made no progress");
                sent += static_cast<size_t>(count);
            }
        }
    }

    void split_arrow(const std::string& final_byte, double interval = 0.015,
                     const std::string& prefix = "[") {
        raw.clear();
        has_split_trace = true;
        split_trace = SplitTrace();
        split_trace.interval_ms = interval * 1000;
        int64_t started = monotonic_ms();
        auto write_fragment = [&](const std::string& fragment) {
            write(fragment);
            split_trace.writes_ms.push_back(static_cast<double>(monotonic_ms() - started));
            int pending = 0;
            ::ioctl(slave, FIONREAD, &pending);
            split_trace.pending_bytes.push_back(pending);
        };
        write_fragment("\x1b");
        for (const std::string& fragment : {prefix, final_byte}) {
            int64_t deadline = monotonic_ms() + static_cast<int64_t>(interval * 1000);
            while (monotonic_ms() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            write_fragment(fragment);
        }
        read(0);
    }

    void finish(int code) {
        int64_t deadline = monotonic_ms() + 5000;
        while (!process.exited() && monotonic_ms() < deadline)
            read(0.1);
        if (!process.exited())
            throw Failure(__FILE__, __LINE__, "TUI did not terminate within five seconds");
        struct pollfd entry {process.master_fd(), POLLIN, 0};
        while (::poll(&entry, 1, 0) > 0 && !eof) read(0);
        if (process.exit_code() != code)
            throw Failure(__FILE__, __LINE__,
                          "Unexpected TUI exit status: " + std::to_string(process.exit_code()));
        int attributes_fd = ::open(process.slave_path().c_str(), O_RDWR | O_NOCTTY);
        if (attributes_fd < 0)
            throw Failure(__FILE__, __LINE__, "cannot reopen PTY slave at finish");
        termios restored = terminal_attributes(attributes_fd);
        ::close(attributes_fd);
        if (!termios_equal(restored, saved))
            throw Failure(__FILE__, __LINE__,
                          "TUI did not restore the original terminal attributes");
    }

    void close() {
        process.terminate();
        slave = -1;
    }
};


std::string base64_decode(const std::string& text) {
    static const std::string alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    unsigned value = 0;
    int bits = 0;
    for (char c : text) {
        if (c == '=') break;
        auto position = alphabet.find(c);
        if (position == std::string::npos)
            throw Failure(__FILE__, __LINE__, "Invalid base64 in OSC 52 payload");
        value = (value << 6) | static_cast<unsigned>(position);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((value >> bits) & 0xff));
        }
    }
    return out;
}

std::vector<std::string> osc52_payloads(const std::string& raw) {
    std::vector<std::string> decoded;
    const std::string prefix("\x1b]52;c;");
    size_t start = 0;
    while ((start = raw.find(prefix, start)) != std::string::npos) {
        start += prefix.size();
        size_t end = raw.find('\a', start);
        if (end == std::string::npos)
            throw Failure(__FILE__, __LINE__, "Unterminated OSC 52 sequence");
        std::string payload = raw.substr(start, end - start);
        if (payload.find('\x1b') != std::string::npos ||
            payload.find('\x07') != std::string::npos)
            throw Failure(__FILE__, __LINE__, "Terminal control inside OSC 52 data");
        decoded.push_back(base64_decode(payload));
        start = end + 1;
    }
    return decoded;
}

struct TuiFixture {
    TempDir temp{"seshpeek-tui-"};
    fs::path root = temp.path();
    fs::path profile = root / "profile";
    fs::path snapshot = profile / "sessionstore-backups/recovery.jsonlz4";
    Env env;

    TuiFixture() {
        Sqlite db = firefox_fixture(profile);
        db.close();
        snapshot = profile / "sessionstore-backups/recovery.jsonlz4";
        write_file(snapshot, mozlz4(session_json()));
        env = env_current();
        env_remove_prefix(env, {"BSESS_", "SESHPEEK_"});
        env["HOME"] = root.string();
        env["TMPDIR"] = root.string();
        env["TERM"] = "xterm-256color";
        env["XDG_CONFIG_HOME"] = (root / "config").string();
        env["XDG_DATA_HOME"] = (root / "data").string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
        env.erase("XDG_RUNTIME_DIR");
        env.erase("NO_COLOR");
    }

    static std::string session_json() {
        return "{\"windows\":[{\"tabs\":[{\"entries\":[{\"url\":"
               "\"https://example.test/app/page?private=TEST-QUERY\","
               "\"title\":\"Fixture\\u001b[2J\"}],\"index\":1,\"userContextId\":0},"
               "{\"entries\":[{\"url\":\"https://other.test/second\","
               "\"title\":\"Second fixture\"}],\"index\":1,\"userContextId\":0}]}]}";
    }

    std::unique_ptr<Terminal> start(const std::vector<std::string>& args = {},
                                    const Env* env_override = nullptr,
                                    const std::string& binary = "",
                                    bool explicit_profile = true, bool direct = false) {
        std::vector<std::string> command = {
            binary.empty() ? binary_path() : binary};
        if (!direct) command.push_back("tui");
        if (explicit_profile)
            command.insert(command.end(), {"--profile", profile.string()});
        command.insert(command.end(), args.begin(), args.end());
        auto terminal = std::make_unique<Terminal>(command,
                                                   env_override ? *env_override : env);
        return terminal;
    }

    void assert_hidden(const Terminal& terminal) {
        for (const auto& secret : kSecrets)
            CHECK_NOT_CONTAINS(terminal.raw, secret);
    }

    void scroll_to(Terminal& terminal, const std::string& text,
                   const std::vector<std::string>& forbidden = {"TEST-OTHER-SITE"}) {
        for (int i = 0; i < 80; ++i) {
            for (const auto& value : forbidden)
                CHECK_NOT_CONTAINS(terminal.raw, value);
            if (terminal.screen().find(text) != std::string::npos) return;
            terminal.send("jjjj");
            terminal.ready("Result [VALUES VISIBLE]");
        }
        throw Failure(__FILE__, __LINE__, "Expected synthetic value was absent after scrolling");
    }

    void expand_cookie(Terminal& terminal, const std::string& name,
                       const std::string& heading = "Result [VALUES VISIBLE]") {
        for (int i = 0; i < 256; ++i) {
            std::string current = terminal.ready(heading);
            if (current.find("> { \"name\": \"" + name + "\"") != std::string::npos) {
                terminal.send("l");
                terminal.ready(heading);
                return;
            }
            terminal.send("j");
            terminal.ready(heading);
        }
        throw Failure(__FILE__, __LINE__, "Cookie entry was not selectable: " + name);
    }

    void tabs(Terminal& terminal) {
        terminal.ready("Tabs:");
        terminal.expect(
            [](const std::string& screen) {
                return screen.find("Fixture\\x1b[2J") != std::string::npos &&
                       screen.find("Second fixture") != std::string::npos;
            },
            "synthetic tab metadata");
        assert_hidden(terminal);
    }

    std::vector<fs::path> discovery_roots() {
        return {root / ".mozilla/firefox",
                root / "Library/Application Support/Firefox"};
    }

    void install_discovery() {
        for (const auto& root_dir : discovery_roots()) {
            mkdir_p(root_dir, 0700);
            write_file(root_dir / "profiles.ini",
                       "[Profile0]\nName=Synthetic PTY\nIsRelative=0\nPath=" +
                           profile.string() + "\nDefault=1\n");
        }
    }

    void actions(Terminal& terminal) {
        terminal.ready("Choose extraction item");
        terminal.expect(
            [](const std::string& screen) {
                for (const char* item : {"Tab details", "Session candidates", "Cookies"})
                    if (screen.find(item) == std::string::npos) return false;
                return true;
            },
            "extraction choices");
        assert_hidden(terminal);
    }

    void back_to_tabs(Terminal& terminal) {
        terminal.send("h");
        actions(terminal);
        terminal.send("h");
        tabs(terminal);
    }

    std::vector<pid_t> backend_pids(Terminal& terminal) {
        RunResult result = run({"ps", "-axo", "pid=,ppid="}, env, 2000);
        CHECK_EQ(result.code, 0);
        std::vector<pid_t> children;
        for (const auto& line : split_lines(result.out)) {
            std::istringstream stream(line);
            pid_t pid = 0;
            pid_t ppid = 0;
            if (stream >> pid >> ppid && ppid == terminal.process.pid())
                children.push_back(pid);
        }
        return children;
    }

    pid_t backend_pid(Terminal& terminal) {
        auto children = backend_pids(terminal);
        CHECK_EQ(children.size(), static_cast<size_t>(1));
        return children[0];
    }

    void assert_reaped(pid_t pid) {
        if (::kill(pid, 0) == 0 && errno != ESRCH)
            throw Failure(__FILE__, __LINE__,
                          "Owned backend child still exists after cancellation or exit");
    }

    struct BlockDiscovery {
        std::vector<int> descriptors;
        ~BlockDiscovery() {
            for (int fd : descriptors) ::close(fd);
        }
    };

    std::unique_ptr<BlockDiscovery> block_discovery() {
        auto guard = std::make_unique<BlockDiscovery>();
        for (const auto& root_dir : discovery_roots()) {
            mkdir_p(root_dir, 0700);
            fs::path path = root_dir / "profiles.ini";
            mkfifo_path(path, 0600);
            int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK);
            if (fd >= 0) guard->descriptors.push_back(fd);
        }
        return guard;
    }
};

}  // namespace

TEST(tui, hjkl_enter_arrows_help_and_metadata_only_details) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    for (const auto& entry :
         std::vector<std::pair<std::string, std::string>>{
             {"j", "k"}, {"\x1b[B", "\x1b[A"}}) {
        const std::string& down = entry.first;
        const std::string& up = entry.second;
        t->send(down);
        t->expect([](const std::string& s) {
            return std::regex_search(s, std::regex("> [^\\r\\n]*Second fixture"));
        }, "second tab selected");
        t->send(up);
        t->expect([](const std::string& s) {
            return std::regex_search(s, std::regex("> [^\\r\\n]*Fixture\\\\x1b"));
        }, "first tab selected");
    }
    t->split_arrow("B");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Second fixture"));
    }, "split Down arrow");
    t->split_arrow("A");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Fixture\\\\x1b"));
    }, "split Up arrow");
    t->send("?");
    t->ready("Help / key bindings");
    t->send("?");
    f.tabs(*t);
    for (const auto& entry :
         std::vector<std::pair<std::string, std::string>>{
             {"l", "h"}, {"\r", "\x1b[D"}, {"\x1b[C", "h"}}) {
        const std::string& select_key = entry.first;
        const std::string& back_key = entry.second;
        t->send(select_key);
        f.actions(*t);
        t->send(select_key);
        t->ready("Result [REDACTED]");
        t->expect([](const std::string& s) {
            return s.find("\"title\"") != std::string::npos &&
                   s.find("\"url\"") != std::string::npos;
        }, "selected tab metadata JSON");
        f.assert_hidden(*t);
        t->send("v");
        t->expect([](const std::string& s) {
            return s.find("Use s or c before revealing values") != std::string::npos;
        }, "metadata details cannot reveal secrets");
        f.assert_hidden(*t);
        t->send(back_key);
        f.actions(*t);
        t->send(back_key);
        f.tabs(*t);
    }
    t->send("q");
    t->finish(0);
}

TEST(tui, split_ss3_arrows_and_page_navigation_controller) {
    TuiFixture f;
    auto t = f.start({}, nullptr, "", false);
    t->ready("Choose a browser");
    t->split_arrow("B", 0.015, "O");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Google Chrome"));
    }, "split SS3 Down arrow");
    t->split_arrow("A", 0.015, "O");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Firefox"));
    }, "split SS3 Up arrow");
    t->send("\x1b[6~");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Google Chrome"));
    }, "Page Down controller");
    t->send("\x1b[5~");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Firefox"));
    }, "Page Up controller");
    t->send("?");
    t->ready("Help / key bindings");
    t->send("\x1b[6~?");
    t->ready("Choose a browser");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Firefox"));
    }, "help blocks page navigation");
    t->send("q");
    t->finish(0);
}

TEST(tui, termios_round_trip_settles_kernel_pending_input) {
    TuiFixture f;
    PtyPair pair = open_pty(24, 32, false);
    termios saved = terminal_attributes(pair.slave);
    termios raw = saved;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= ~(IXON | ICRNL);
    raw.c_cc[VMIN] = raw.c_cc[VTIME] = 0;
    set_termios(pair.slave, raw);
    set_termios(pair.slave, saved);
    CHECK(termios_equal(terminal_attributes(pair.slave), saved));
    ::close(pair.master);
    ::close(pair.slave);
}

TEST(tui, metadata_details_do_not_require_cookie_database) {
    TuiFixture f;
    std::error_code error;
    fs::rename(f.profile / "cookies.sqlite", f.profile / "cookies.unavailable", error);
    CHECK(!error);
    auto t = f.start();
    f.tabs(*t);
    t->send("l");
    f.actions(*t);
    t->send("l");
    t->ready("Result [REDACTED]");
    t->expect([](const std::string& s) {
        return s.find("\"title\"") != std::string::npos &&
               s.find("\"url\"") != std::string::npos;
    }, "metadata without cookie database");
    t->send("v");
    t->expect([](const std::string& s) {
        return s.find("Use s or c before revealing values") != std::string::npos;
    }, "metadata reveal refusal without cookie database");
    f.assert_hidden(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, session_cookies_explicit_reveal_and_scope_reset) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    t->send("v");
    t->ready("Tabs:");
    f.assert_hidden(*t);
    for (const auto& item :
         std::vector<std::pair<std::string, std::string>>{
             {"s", "\"sessions\""}, {"c", "\"cookies\""}}) {
        const std::string& key = item.first;
        const std::string& field = item.second;
        t->send(key);
        t->ready("Result [REDACTED]");
        t->expect([&](const std::string& s) { return s.find(field) != std::string::npos; },
                  "real extraction result envelope");
        f.assert_hidden(*t);
        t->send("v");
        t->ready("Result [VALUES VISIBLE]");
        if (key == "c")
            f.expand_cookie(*t, "sessionid");
        f.scroll_to(*t, "TEST-SESSION-ONLY");
        CHECK_NOT_CONTAINS(t->raw, "TEST-OTHER-SITE");
        t->send("v");
        t->ready("Result [REDACTED]");
        f.assert_hidden(*t);
        f.back_to_tabs(*t);
    }
    t->send("r");
    f.tabs(*t);
    t->send("s");
    t->ready("Result [REDACTED]");
    f.assert_hidden(*t);
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    f.scroll_to(*t, "TEST-SESSION-ONLY");
    t->send("r");
    f.tabs(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, discovered_profile_enter_and_l) {
    TuiFixture f;
    f.install_discovery();
    for (const std::string key : {"\r", "l"}) {
        auto t = f.start({"--browser", "firefox"}, nullptr, "", false);
        t->ready("Profiles / managed instances");
        t->expect([](const std::string& s) { return s.find("Synthetic PTY") != std::string::npos; },
                  "private discovered Firefox profile");
        f.assert_hidden(*t);
        t->send(key);
        f.tabs(*t);
        t->send("h");
        t->ready("Profiles / managed instances");
        f.assert_hidden(*t);
        t->send("q");
        t->finish(0);
    }
}

TEST(tui, stale_generation_blocks_extraction) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    std::string changed = TuiFixture::session_json();
    changed = replace_all(changed, "https://example.test/app/page?private=TEST-QUERY",
                          "https://other.test/changed");
    write_file(f.snapshot, mozlz4(changed));
    t->send("c");
    t->expect([](const std::string& s) {
        return s.find("[idle]") != std::string::npos &&
               std::regex_search(s, std::regex("stale|changed|refresh|snapshot",
                                               std::regex::icase)) &&
               std::regex_search(s, std::regex("error|failed|stale|changed",
                                               std::regex::icase));
    }, "stale-scope rejection");
    f.assert_hidden(*t);
    t->send("v");
    t->expect([](const std::string& s) { return s.find("[idle]") != std::string::npos; },
              "safe reveal after failed extraction");
    f.assert_hidden(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, selected_known_context_is_forwarded_without_context_option) {
    TuiFixture f;
    std::string session = replace_all(TuiFixture::session_json(),
                                      "\"userContextId\":0", "\"userContextId\":2");
    write_file(f.snapshot, mozlz4(session));
    auto t = f.start();
    f.tabs(*t);
    t->send("c");
    t->ready("Result [REDACTED]");
    f.assert_hidden(*t);
    CHECK_NOT_CONTAINS(t->raw, "TEST-OTHER-CONTAINER");
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    f.expand_cookie(*t, "sid");
    f.scroll_to(*t, "TEST-OTHER-CONTAINER", kSecrets);
    t->send("q");
    t->finish(0);
}

TEST(tui, explicit_url_target_does_not_bind_stale_real_tab) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    std::string session = replace_all(TuiFixture::session_json(),
                                      "https://example.test/app/page?private=TEST-QUERY",
                                      "https://other.test/changed");
    write_file(f.snapshot, mozlz4(session));
    t->send("u");
    t->ready("Enter URL scope");
    t->send("https://example.test/app/page\r");
    t->ready("Explicit URL scope");
    t->send("ll");
    t->ready("Result [REDACTED]");
    t->expect([](const std::string& s) {
        return s.find("\"url\"") != std::string::npos &&
               s.find("Explicit URL scope") != std::string::npos;
    }, "explicit URL metadata");
    CHECK_NOT_CONTAINS(t->screen(), "\"generation\"");
    t->send("c");
    t->ready("Result [REDACTED]");
    f.assert_hidden(*t);
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    f.expand_cookie(*t, "sessionid");
    f.scroll_to(*t, "TEST-SESSION-ONLY");
    t->send("q");
    t->finish(0);
}

TEST(tui, url_editor_validation_editing_arrows_cancel_and_scope) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    t->send("u");
    t->ready("Enter URL scope");
    for (const std::string invalid :
         {"", "not-a-url", "file:///synthetic", "https://user:pass@example.test/"}) {
        t->send("\x15" + invalid + "\r");
        t->ready("Invalid URL");
        CHECK(f.backend_pids(*t).empty());
    }
    t->send("\x15https://example.test/app/qhb");
    auto url_frame = [](const std::string& s, const std::string& suffix) {
        return s.find("\nURL> https://example.test/app/" + suffix + "\n") != std::string::npos &&
               s.find("Candidates only; extraction is not authentication.") != std::string::npos;
    };
    t->expect([&](const std::string& s) { return url_frame(s, "qhb"); },
              "literal command characters");
    t->send("\x1b[A\x1b[B\x1b[C\x1b[D\x1bOA\x1bOB\x1bOC\x1bOD\x1b[5~\x1b[6~Z");
    t->expect([&](const std::string& s) { return url_frame(s, "qhbZ"); },
              "arrows do not become URL characters");
    t->send("\x7f");
    t->expect([&](const std::string& s) { return url_frame(s, "qhb"); },
              "remove arrow acknowledgement sentinel");
    t->send("界");
    t->expect([&](const std::string& s) { return url_frame(s, "qhb界"); },
              "UTF-8 URL input");
    t->send("\x7f");
    t->expect([&](const std::string& s) { return url_frame(s, "qhb"); },
              "Backspace deletes a UTF-8 unit");
    t->send("\x15https://example.test/app/page\r");
    t->ready("Explicit URL scope");
    t->send("s");
    t->ready("Result [REDACTED]");
    f.assert_hidden(*t);
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    f.scroll_to(*t, "TEST-SESSION-ONLY");
    t->send("u");
    t->ready("Enter URL scope");
    f.assert_hidden(*t);
    t->send("\x15https://other.test/edited\x1b");
    t->ready("URL entry canceled");
    t->expect([](const std::string& s) {
        return s.find("https://example.test/app/page") != std::string::npos &&
               s.find("other.test/edited") == std::string::npos;
    }, "cancel preserves committed scope");
    t->send("b");
    t->ready("Choose a browser");
    f.assert_hidden(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, url_editor_bound_and_control_exit_restore_terminal) {
    TuiFixture f;
    for (const auto& entry :
         std::vector<std::pair<int, int>>{{3, 130}, {4, 0}, {-SIGTERM, 143}}) {
        const int control = entry.first;
        const int code = entry.second;
        auto t = f.start();
        f.tabs(*t);
        t->send("u");
        t->ready("Enter URL scope");
        t->send(std::string(4097, 'x'));
        t->ready("URL input limit is 4096 bytes");
        t->send("\x15https://example.test/\r");
        t->ready("Explicit URL scope");
        t->send("u");
        t->ready("Enter URL scope");
        t->resize(12, 35);
        t->expect([](const std::string& s) { return s.find("Ctrl-C quit") != std::string::npos; },
                  "URL editor narrow-terminal notice");
        if (control < 0) t->process.send_signal(-control);
        else t->send(std::string(1, static_cast<char>(control)));
        t->finish(code);
    }
}

TEST(tui, terminal_send_partial_writes_and_duplex_backpressure) {
    TuiFixture f;
    // Child helper implemented by this test binary when BSESS_PTY_HELPER is set.
    Env env = f.env;
    env["BSESS_PTY_HELPER"] = "1";
    auto t = std::make_unique<Terminal>(
        std::vector<std::string>{self_path()}, env);
    t->expect([](const std::string& s) { return s.find("SYNTHETIC-READY") != std::string::npos; },
              "synthetic helper ready");
    CHECK(!::fcntl(t->process.master_fd(), F_GETFL) ||
          (::fcntl(t->process.master_fd(), F_GETFL) & O_NONBLOCK));
    CHECK(!(::fcntl(t->process.slave_fd(), F_GETFL) & O_NONBLOCK));
    static Terminal* hook_terminal = nullptr;
    static int calls = 0;
    static size_t accepted = 0;
    hook_terminal = t.get();
    calls = 0;
    accepted = 0;
    PtyProcess::write_hook = [](int fd, const void* data, size_t size) -> ssize_t {
        (void)fd;
        ++calls;
        if (calls == 1) { errno = EINTR; return -1; }
        if (calls == 2) { errno = EAGAIN; return -1; }
        size_t count = std::min<size_t>(127, size);
        ssize_t written = ::write(hook_terminal->process.master_fd(), data, count);
        if (written > 0) accepted += static_cast<size_t>(written);
        return written;
    };
    t->raw += "SYNTHETIC-STALE";
    size_t before = t->total;
    t->send(std::string(65536, 'x'));
    PtyProcess::write_hook = nullptr;
    CHECK_EQ(accepted, static_cast<size_t>(65536));
    CHECK_GT(calls, 2);
    CHECK_GT(t->total, before);
    CHECK_NOT_CONTAINS(t->raw, "SYNTHETIC-STALE");
    t->expect([](const std::string& s) { return s.find("SYNTHETIC-ACK") != std::string::npos; },
              "all synthetic helper bytes acknowledged");
    t->finish(0);
}

TEST(tui, chrome_discovery_url_metadata_fifo_and_explicit_url) {
    TuiFixture f;
    fs::path config_root = f.root / "chrome-config";
#ifdef __APPLE__
    fs::path root = config_root / "Chrome";
#else
    fs::path root = config_root / "google-chrome";
#endif
    fs::path profile = root / "Default";
    mkdir_p(profile, 0700);
    write_file(root / "Local State",
               "{\"profile\":{\"info_cache\":{\"Default\":"
               "{\"name\":\"Synthetic Chrome PTY\"}}}}");
    write_file(profile / "Preferences",
               "{\"profile\":{\"name\":\"Synthetic Chrome PTY\"}}");
    mkdir_path(profile / "Network", 0700);
    mkfifo_path(profile / "Network/Cookies", 0600);
    Env env = f.env;
    env["PATH"] = "/no-browser-or-http-executable";
    env["CHROME_CONFIG_HOME"] = config_root.string();
    auto t = f.start({}, &env, "", false);
    t->ready("Choose a browser");
    t->send("j\r");
    t->ready("Profiles / managed instances");
    t->expect([](const std::string& s) { return s.find("Synthetic Chrome PTY") != std::string::npos; },
              "Chrome local profile discovery");
    t->send("\r");
    t->ready("Enter URL scope");
    t->send("\x1b");
    t->ready("URL entry canceled");
    t->send("\r");
    t->ready("Enter URL scope");
    t->send("https://example.test/app/page\r");
    t->ready("Explicit URL scope");
    t->send("\r");
    f.actions(*t);
    t->send("\r");
    t->ready("Result [REDACTED]");
    t->expect([](const std::string& s) {
        return s.find("\"url\"") != std::string::npos &&
               s.find("Explicit URL scope") != std::string::npos;
    }, "Chrome metadata with FIFO cookie store");
    f.assert_hidden(*t);
    unlink_path(profile / "Network/Cookies");
    {
        Sqlite db(profile / "Network/Cookies");
        db.exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);"
                "INSERT INTO meta VALUES('version','24');"
                "CREATE TABLE cookies(name TEXT, value TEXT, host_key TEXT, path TEXT,"
                "expires_utc INTEGER, is_secure INTEGER, is_httponly INTEGER,"
                "has_expires INTEGER, is_persistent INTEGER, samesite INTEGER,"
                "top_frame_site_key TEXT, has_cross_site_ancestor INTEGER,"
                "encrypted_value BLOB);");
        db.exec_bind("INSERT INTO cookies VALUES(?,?,?,?,0,1,1,0,0,1,'',0,X'')",
                     {std::string("sessionid"), std::string("TEST-SESSION-ONLY"),
                      std::string("example.test"), std::string("/app")});
        db.exec_bind("INSERT INTO cookies VALUES(?,?,?,?,0,1,1,0,0,1,'',0,X'')",
                     {std::string("sessionid"), std::string("TEST-OTHER-SITE"),
                      std::string("other.test"), std::string("/")});
    }
    for (const auto& item :
         std::vector<std::pair<std::string, std::string>>{
             {"s", "\"sessions\""}, {"c", "\"cookies\""}}) {
        const std::string& key = item.first;
        const std::string& field = item.second;
        t->send(key);
        t->ready("Result [REDACTED]");
        t->expect([&](const std::string& s) { return s.find(field) != std::string::npos; },
                  "Chrome scoped extraction without OS key");
        f.assert_hidden(*t);
        t->send("v");
        t->ready("Result [VALUES VISIBLE]");
        if (key == "c")
            f.expand_cookie(*t, "sessionid");
        f.scroll_to(*t, "TEST-SESSION-ONLY");
        t->send("e");
        f.actions(*t);
        f.assert_hidden(*t);
    }
    t->send("hh");
    t->ready("Profiles / managed instances");
    t->send("\r");
    t->ready("Enter URL scope");
    t->expect([](const std::string& s) {
        return s.find("URL> ") != std::string::npos &&
               s.find("https://example.test/app/page") == std::string::npos;
    }, "profile back discards typed URL");
    t->send("\x04");
    t->finish(0);
    auto second = f.start({"--browser", "chrome", "--profile", profile.string(),
                           "--backend", "offline", "--url",
                           "https://example.test/app/page"}, &env, "", false);
    second->ready("Explicit URL scope");
    second->send("\r\r");
    second->ready("Result [REDACTED]");
    second->send("u");
    second->ready("Enter URL scope");
    second->send("\x15https://other.test/edited\r");
    second->ready("Explicit URL scope");
    second->send("h");
    second->ready("Profiles / managed instances");
    second->send("\r");
    second->ready("Explicit URL scope");
    second->expect([](const std::string& s) {
        return s.find("https://example.test/app/page") != std::string::npos &&
               s.find("other.test/edited") == std::string::npos;
    }, "profile back discards owned URL, not argv URL");
    second->send("q");
    second->finish(0);
}

TEST(tui, browser_scope_item_flow_and_nested_back) {
    TuiFixture f;
    f.install_discovery();
    auto t = f.start({}, nullptr, "", false);
    t->ready("Choose a browser");
    t->expect([](const std::string& s) {
        return s.find("Firefox") != std::string::npos &&
               s.find("Google Chrome") != std::string::npos;
    }, "browser choices");
    CHECK(f.backend_pids(*t).empty());
    t->send("j");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Google Chrome"));
    }, "Chrome choice selected");
    t->send("k");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Firefox"));
    }, "Firefox choice selected");
    t->send("\r");
    t->ready("Profiles / managed instances");
    t->expect([](const std::string& s) { return s.find("Synthetic PTY") != std::string::npos; },
              "selected browser's synthetic profile");
    f.assert_hidden(*t);
    t->send("l");
    f.tabs(*t);
    t->send("\r");
    f.actions(*t);
    t->send("l");
    t->ready("Result [REDACTED]");
    t->expect([](const std::string& s) {
        return s.find("\"title\"") != std::string::npos &&
               s.find("\"url\"") != std::string::npos;
    }, "metadata item result");
    f.back_to_tabs(*t);
    t->send("h");
    t->ready("Profiles / managed instances");
    t->send("h");
    t->ready("Choose a browser");
    f.assert_hidden(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, action_menu_preserves_second_tab_scope_and_clears_values) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    t->send("j");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Second fixture"));
    }, "second tab scope");
    t->send("l");
    f.actions(*t);
    t->send("l");
    t->ready("Result [REDACTED]");
    t->expect([](const std::string& s) {
        return s.find("\"title\"") != std::string::npos &&
               s.find("Second fixture") != std::string::npos &&
               s.find("https://other.test/second") != std::string::npos;
    }, "second tab metadata item");
    f.assert_hidden(*t);
    std::vector<std::string> forbidden = {"TEST-SESSION-ONLY", "TEST-CSRF-ONLY",
                                          "TEST-AUTH-ONLY", "TEST-PREFERENCE"};
    for (const auto& item :
         std::vector<std::tuple<std::string, std::string, std::string>>{
             {"j", "Session candidates", "\"sessions\""},
             {"\x1b[B\x1b[B", "Cookies", "\"cookies\""}}) {
        const std::string& movement = std::get<0>(item);
        const std::string& choice = std::get<1>(item);
        const std::string& field = std::get<2>(item);
        t->send("h");
        f.actions(*t);
        t->send(movement);
        t->expect([&](const std::string& s) {
            return std::regex_search(s, std::regex("> [^\\r\\n]*" + choice));
        }, "selected extraction item");
        t->send("\r");
        t->ready("Result [REDACTED]");
        t->expect([&](const std::string& s) { return s.find(field) != std::string::npos; },
                  "chosen extraction JSON envelope");
        f.assert_hidden(*t);
        t->send("v");
        t->ready("Result [VALUES VISIBLE]");
        if (field == "\"cookies\"")
            f.expand_cookie(*t, "sid");
        f.scroll_to(*t, "TEST-OTHER-SITE", forbidden);
    }
    f.back_to_tabs(*t);
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Second fixture"));
    }, "back preserves chosen tab");
    t->send("k");
    t->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Fixture\\\\x1b"));
    }, "first tab scope restored");
    t->send("e");
    f.actions(*t);
    t->send("jl");
    t->ready("Result [REDACTED]");
    f.assert_hidden(*t);
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    f.scroll_to(*t, "TEST-SESSION-ONLY");
    t->send("e");
    f.actions(*t);
    t->send("jl");
    t->ready("Result [REDACTED]");
    f.assert_hidden(*t);
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    f.scroll_to(*t, "TEST-SESSION-ONLY");
    t->send("b");
    t->ready("Choose a browser");
    f.assert_hidden(*t);
    t->send("v");
    t->ready("Use s or c before revealing values");
    f.assert_hidden(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, browser_choice_defers_fifo_discovery_and_b_cancels) {
    TuiFixture f;
    auto guard = f.block_discovery();
    auto t = f.start({"--timeout-ms", "5000"}, nullptr, "", false);
    t->ready("Choose a browser");
    CHECK(f.backend_pids(*t).empty());
    t->send("l");
    t->expect([](const std::string& s) {
        return s.find("[working...]") != std::string::npos &&
               s.find("Loading metadata") != std::string::npos;
    }, "discovery starts only after browser selection");
    pid_t child = f.backend_pid(*t);
    t->send("b");
    t->ready("Choose a browser");
    f.assert_reaped(child);
    f.assert_hidden(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, direct_seshui_alias_menu_extraction_and_completion) {
    TuiFixture f;
    fs::path alias = fs::path(binary_path()).parent_path() / "seshui";
    CHECK(path_exists(alias));
    RunResult result = run({alias.string(), "__complete", "--pro"}, f.env, 8000);
    CHECK_EQ(result.code, 0);
    CHECK_CONTAINS(result.out, "--profile");
    CHECK_NOT_CONTAINS(result.out, "--json");
    CHECK_NOT_CONTAINS(result.out + result.err, "\x1b");
    f.install_discovery();
    auto t = f.start({}, nullptr, alias.string(), false, true);
    t->ready("Choose a browser");
    CHECK(f.backend_pids(*t).empty());
    t->send("l");
    t->ready("Profiles / managed instances");
    t->expect([](const std::string& s) { return s.find("Synthetic PTY") != std::string::npos; },
              "direct-entry backend profile discovery");
    t->send("l");
    f.tabs(*t);
    t->send("l");
    f.actions(*t);
    t->send("jl");
    t->ready("Result [REDACTED]");
    t->expect([](const std::string& s) { return s.find("\"sessions\"") != std::string::npos; },
              "direct-entry backend extraction JSON");
    f.assert_hidden(*t);
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    f.scroll_to(*t, "TEST-SESSION-ONLY");
    t->send("q");
    t->finish(0);
}

TEST(tui, private_elf_named_seshui_does_not_recurse_into_tui) {
    TuiFixture f;
    fs::path executable = f.root / "seshui";
    write_file(executable, read_file(binary_path()), 0700);
    f.install_discovery();
    auto t = f.start({}, nullptr, executable.string(), false, true);
    t->ready("Choose a browser");
    t->send("l");
    t->ready("Profiles / managed instances");
    t->expect([](const std::string& s) { return s.find("Synthetic PTY") != std::string::npos; },
              "private ELF seshui backend discovery");
    t->send("q");
    t->finish(0);
}

TEST(tui, installed_symlink_entrypoints_preserve_invocation_directory) {
    TuiFixture f;
    fs::path prefix = f.root / "synthetic-install";
    fs::path payload = prefix / "share/seshpeek/synthetic-version/seshpeek";
    mkdir_p(payload.parent_path(), 0700);
    write_file(payload, read_file(binary_path()), 0700);
    fs::path bindir = prefix / "bin";
    mkdir_path(bindir, 0700);
    for (const char* name : {"seshpeek", "seshui"})
        symlink_path(payload, bindir / name);
    fs::path invoked = bindir / "seshpeek";
    f.install_discovery();
    RunResult completion = run({(bindir / "seshui").string(), "__complete", "--pro"}, f.env, 8000);
    CHECK_EQ(completion.code, 0);
    CHECK_CONTAINS(completion.out, "--profile");
    CHECK_NOT_CONTAINS(completion.out, "--json");
    auto t = f.start({}, nullptr, (bindir / "seshui").string(), false, true);
    t->ready("Choose a browser");
    t->send("l");
    t->ready("Profiles / managed instances");
    t->expect([](const std::string& s) { return s.find("Synthetic PTY") != std::string::npos; },
              "installed symlink direct entry");
    t->send("q");
    t->finish(0);
}

TEST(tui, redact_option_locks_value_reveal) {
    TuiFixture f;
    auto t = f.start({"--redact"});
    f.tabs(*t);
    for (const std::string key : {"s", "c"}) {
        t->send(key);
        t->ready("Result [REDACTED]");
        t->expect([&](const std::string& s) {
            return s.find(key == "s" ? "\"sessions\"" : "\"cookies\"") != std::string::npos;
        }, "locked-redaction extraction JSON");
        f.assert_hidden(*t);
        t->send("v");
        t->ready("Value reveal is disabled by --redact.");
        CHECK_CONTAINS(t->screen(), "Result [REDACTED]");
        f.assert_hidden(*t);
        f.back_to_tabs(*t);
    }
    t->send("q");
    t->finish(0);
}

TEST(tui, cookie_results_collapse_and_expand_selected_entry) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    t->send("c");
    t->ready("Result [REDACTED]");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"auth_token\", \"domain\": \"example.test\", "
                      "\"path\": \"[redacted]\" }") != std::string::npos &&
               s.find("{ \"name\": \"sessionid\"") != std::string::npos &&
               s.find("{ \"name\": \"csrftoken\"") != std::string::npos &&
               s.find("{ \"name\": \"theme\"") != std::string::npos &&
               s.find("\"secure\"") == std::string::npos &&
               s.find("\"value\"") == std::string::npos &&
               s.find("\"cookies\": [") != std::string::npos;
    }, "all cookies collapsed by default");
    f.assert_hidden(*t);
    t->send("j");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"sessionid\"") != std::string::npos &&
               s.find("\"value\"") == std::string::npos &&
               s.find("  { \"name\": \"auth_token\"") != std::string::npos;
    }, "selected cookie moves without expanding");
    t->send("l");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"sessionid\"") != std::string::npos &&
               s.find("\"value\": \"[redacted]\"") != std::string::npos &&
               s.find("\"http_only\": true") != std::string::npos &&
               s.find("\"name\": \"theme\"") != std::string::npos &&
               s.find("  { \"name\": \"auth_token\"") != std::string::npos;
    }, "selected cookie expands its object contents");
    t->expect([](const std::string& s) {
        return s.find("Cookie expanded (redacted)") != std::string::npos;
    }, "expanded cookie status");
    t->send("j");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"csrftoken\"") != std::string::npos &&
               s.find("\"value\"") == std::string::npos &&
               s.find("Cookie folded.") != std::string::npos;
    }, "moving while expanded folds the cookie");
    t->send("k");
    t->ready("Result [REDACTED]");
    t->send("l");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"sessionid\"") != std::string::npos &&
               s.find("\"value\": \"[redacted]\"") != std::string::npos;
    }, "expanded cookie can be reopened after moving");
    t->send("j");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"csrftoken\"") != std::string::npos &&
               s.find("\"value\"") == std::string::npos;
    }, "move again for fold regression");
    t->send("k");
    t->ready("Result [REDACTED]");
    t->send("l");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"sessionid\"") != std::string::npos &&
               s.find("\"value\": \"[redacted]\"") != std::string::npos;
    }, "reopen sessionid for fold regression");
    t->send("l");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"sessionid\"") != std::string::npos &&
               s.find("\"value\"") == std::string::npos &&
               s.find("Cookie folded.") != std::string::npos;
    }, "second select folds the cookie");
    f.assert_hidden(*t);
    t->send("l");
    t->ready("Result [REDACTED]");
    t->send("j");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"csrftoken\"") != std::string::npos &&
               s.find("sessionid") != std::string::npos &&
               s.find("\"value\"") == std::string::npos;
    }, "moving selection folds the previously expanded cookie");
    t->send("\r");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"csrftoken\"") != std::string::npos &&
               s.find("\"value\": \"[redacted]\"") != std::string::npos &&
               s.find("\"name\": \"sessionid\"") != std::string::npos;
    }, "Enter expands the selected cookie");
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"auth_token\"") != std::string::npos &&
               s.find("\"value\"") == std::string::npos &&
               s.find("TEST-AUTH-ONLY") == std::string::npos;
    }, "reveal resets to collapsed entries");
    t->expect([](const std::string& s) {
        return s.find("VALUES VISIBLE. v redacts again; h discards this result.") !=
               std::string::npos;
    }, "reveal status after cookie reset");
    t->send("l");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"auth_token\"") != std::string::npos &&
               s.find("\"value\": \"TEST-AUTH-ONLY\"") != std::string::npos &&
               s.find("TEST-SESSION-ONLY") == std::string::npos &&
               s.find("TEST-CSRF-ONLY") == std::string::npos &&
               s.find("Cookie expanded (values visible)") != std::string::npos;
    }, "revealed expanded cookie shows only selected value");
    t->send("j");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"sessionid\"") != std::string::npos &&
               s.find("\"value\"") == std::string::npos &&
               s.find("Cookie folded.") != std::string::npos &&
               s.find("TEST-AUTH-ONLY") == std::string::npos;
    }, "moving after reveal folds the cookie");
    t->send("l");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"sessionid\"") != std::string::npos &&
               s.find("\"value\": \"TEST-SESSION-ONLY\"") != std::string::npos &&
               s.find("TEST-AUTH-ONLY") == std::string::npos;
    }, "revealed sessionid can be expanded");
    t->send("h");
    f.actions(*t);
    f.assert_hidden(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, cookie_curl_copy_redaction_selection_and_terminal_restore) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    t->send("y");
    t->ready("Curl copy is available only on a cookie result.");
    CHECK(osc52_payloads(t->raw).empty());

    t->send("c");
    t->ready("Result [REDACTED]");
    t->send("y");
    t->ready("Copied redacted curl");
    f.assert_hidden(*t);
    t->raw.clear();
    t->send("y");
    t->ready("Copied redacted curl");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"auth_token\"") != std::string::npos &&
               s.find("Copied redacted curl") != std::string::npos &&
               s.find("Candidates only; extraction is not authentication.") != std::string::npos;
    }, "redacted cookie result redrawn after clipboard copy");
    auto redacted = osc52_payloads(t->raw);
    CHECK_EQ(redacted.size(), static_cast<size_t>(1));
    CHECK_CONTAINS(redacted[0], "curl -b 'auth_token=[redacted]'");
    /* The CLI redacts the envelope URL under --redact; the direct cookie keeps
     * only that marker, while the revealed command uses the scope URL. */
    CHECK_CONTAINS(redacted[0], "'[redacted]'");
    CHECK_NOT_CONTAINS(redacted[0], "TEST-QUERY");
    for (const auto& secret : kSecrets) CHECK_NOT_CONTAINS(redacted[0], secret);
    CHECK_NOT_CONTAINS(redacted[0], "TEST-QUERY");
    f.assert_hidden(*t);

    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    t->send("jj");
    t->expect([](const std::string& s) {
        return s.find("> { \"name\": \"csrftoken\"") != std::string::npos;
    }, "known cookie selected before visible copy");
    f.assert_hidden(*t);
    t->send("y");
    t->ready("Copied curl");
    t->expect([](const std::string& s) {
        return s.find("Copied curl") != std::string::npos &&
               s.find("VALUES VISIBLE") != std::string::npos &&
               s.find("> { \"name\": \"csrftoken\"") != std::string::npos &&
               s.find("Candidates only; extraction is not authentication.") != std::string::npos;
    }, "visible copy status and intact redraw");
    auto visible = osc52_payloads(t->raw);
    CHECK_EQ(visible.size(), static_cast<size_t>(1));
    CHECK_EQ(visible[0], "curl -b 'csrftoken=TEST-CSRF-ONLY' "
                         "'https://example.test/app/page?private=TEST-QUERY'\n");
    CHECK_CONTAINS(visible[0], "TEST-CSRF-ONLY");
    CHECK_NOT_CONTAINS(visible[0], "TEST-SESSION-ONLY");
    CHECK_NOT_CONTAINS(visible[0], "TEST-AUTH-ONLY");
    t->send("q");
    t->finish(0);

    auto locked = f.start({"--redact"});
    f.tabs(*locked);
    locked->send("c");
    locked->ready("Result [REDACTED]");
    locked->send("v");
    locked->ready("Value reveal is disabled by --redact.");
    CHECK_CONTAINS(locked->screen(), "Result [REDACTED]");
    locked->send("y");
    locked->ready("Copied redacted curl");
    auto locked_copy = osc52_payloads(locked->raw);
    CHECK_EQ(locked_copy.size(), static_cast<size_t>(1));
    CHECK_CONTAINS(locked_copy[0], "auth_token=[redacted]");
    for (const auto& secret : kSecrets) CHECK_NOT_CONTAINS(locked_copy[0], secret);
    CHECK_NOT_CONTAINS(locked->raw, "TEST-AUTH-ONLY");
    locked->send("q");
    locked->finish(0);

    auto session = f.start();
    f.tabs(*session);
    session->send("s");
    session->ready("Result [REDACTED]");
    session->send("v");
    session->ready("Result [VALUES VISIBLE]");
    session->send("y");
    session->ready("Curl copy is available only on a cookie result.");
    CHECK_CONTAINS(session->screen(), "Result [VALUES VISIBLE]");
    CHECK(osc52_payloads(session->raw).empty());
    session->send("q");
    session->finish(0);

    Sqlite db(f.profile / "cookies.sqlite");
    db.exec_bind("UPDATE moz_cookies SET value=? WHERE name='sessionid'",
                 {std::string("TEST-ESC\\x1b]52;c;INJECT\\x07")});
    auto odd = f.start();
    f.tabs(*odd);
    odd->send("c");
    odd->ready("Result [REDACTED]");
    odd->raw.clear();
    odd->send("v");
    odd->ready("Result [VALUES VISIBLE]");
    odd->send("j");
    odd->ready("Result [VALUES VISIBLE]");
    odd->raw.clear();
    odd->send("y");
    odd->ready("Copied curl");
    auto odd_copy = osc52_payloads(odd->raw);
    CHECK_EQ(odd_copy.size(), static_cast<size_t>(1));
    CHECK_CONTAINS(odd_copy[0], "TEST-ESC");
    CHECK_EQ(odd->raw.find("\x1b]52;c;INJECT\x07"), std::string::npos);
    size_t first = odd->raw.find("\x1b]52;c;");
    CHECK(std::string::npos != first);
    CHECK(std::string::npos != odd->raw.find("\033[?25l\033[?7l", first));
    odd->send("q");
    odd->finish(0);

    Env plain = f.env;
    plain["NO_COLOR"] = "1";
    auto mono = f.start({}, &plain);
    f.tabs(*mono);
    mono->send("c");
    mono->ready("Result [REDACTED]");
    CHECK(!std::regex_search(mono->raw, kSgr));
    mono->send("y");
    mono->ready("Copied redacted curl");
    CHECK_EQ(osc52_payloads(mono->raw).size(), static_cast<size_t>(1));
    CHECK(!std::regex_search(mono->raw, kSgr));
    mono->send("q");
    mono->finish(0);
}

TEST(tui, empty_cookie_result_does_not_emit_clipboard_payload) {
    TuiFixture f;
    Sqlite db(f.profile / "cookies.sqlite");
    db.exec_bind("UPDATE moz_cookies SET host=? WHERE name='auth_token'", {"unrelated.test"});
    for (const auto& row :
         {std::pair<std::string, std::string>{"theme", "unrelated.test"},
          {"sessionid", "unrelated.test"}, {"csrftoken", "unrelated.test"}})
        db.exec_bind("UPDATE moz_cookies SET host=? WHERE name=?", {row.second, row.first});
    for (const auto& origin : {std::string("^userContextId=2"), std::string("^userContextId=3")})
        db.exec_bind("UPDATE moz_cookies SET originAttributes=? WHERE host='unrelated.test'",
                     {origin});
    auto t = f.start();
    f.tabs(*t);
    t->send("c");
    t->ready("Result [REDACTED]");
    t->expect([](const std::string& s) { return s.find("\"cookies\": []") != std::string::npos; },
              "empty cookie array result");
    t->send("y");
    t->ready("No cookie records to copy.");
    CHECK_CONTAINS(t->screen(), "Result [REDACTED]");
    CHECK_CONTAINS(t->screen(), "\"cookies\": []");
    CHECK(osc52_payloads(t->raw).empty());
    t->send("q");
    t->finish(0);
}

TEST(tui, long_cookie_value_horizontal_scroll_and_reset) {
    TuiFixture f;
    std::string beginning = "LONG-SYNTHETIC-START-";
    std::string tail = "SYNTHETIC-END-MARKER";
    {
        Sqlite db(f.profile / "cookies.sqlite");
        db.exec_bind("UPDATE moz_cookies SET value=? WHERE name='sessionid'",
                     {beginning + std::string(400, 'x') + tail});
    }
    auto t = f.start();
    f.tabs(*t);
    t->raw.clear();
    t->resize(100, 80);
    f.tabs(*t);
    t->send("c");
    t->ready("Result [REDACTED]");
    CHECK_NOT_CONTAINS(t->raw, beginning);
    CHECK_NOT_CONTAINS(t->raw, tail);
    t->send("v");
    t->ready("Result [VALUES VISIBLE]");
    f.expand_cookie(*t, "sessionid");
    f.scroll_to(*t, beginning);
    CHECK_NOT_CONTAINS(t->screen(), tail);
    for (int i = 0; i < 12; ++i) {
        t->send("]]]]]");
        t->ready("Result [VALUES VISIBLE]");
        if (t->screen().find(tail) != std::string::npos) break;
        if (i == 11) throw Failure(__FILE__, __LINE__, "horizontal scroll did not expose tail");
    }
    t->send(std::string(80, '['));
    t->ready("Result [VALUES VISIBLE]");
    t->expect([&](const std::string& s) {
        return s.find(beginning) != std::string::npos &&
               s.find(tail) == std::string::npos &&
               s.find("Candidates only; extraction is not authentication.") != std::string::npos;
    }, "left scrolling restores the value beginning");
    t->send(std::string(40, ']'));
    t->expect([&](const std::string& s) {
        return s.find("Result [VALUES VISIBLE]") != std::string::npos &&
               s.find(beginning) == std::string::npos &&
               s.find(tail) != std::string::npos &&
               s.find("Candidates only; extraction is not authentication.") != std::string::npos;
    }, "right scrolling hides the value beginning");
    t->send("0");
    t->expect([&](const std::string& s) {
        return s.find(beginning) != std::string::npos &&
               s.find(tail) == std::string::npos &&
               s.find("Candidates only; extraction is not authentication.") != std::string::npos;
    }, "zero resets horizontal scrolling");
    t->send("h");
    f.actions(*t);
    CHECK_NOT_CONTAINS(t->raw, beginning);
    CHECK_NOT_CONTAINS(t->raw, tail);
    t->send("q");
    t->finish(0);
}

TEST(tui, semantic_color_palette_step_progress_and_never) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    CHECK_CONTAINS(t->raw, "\033[0;1;38;5;177m");
    CHECK_CONTAINS(t->raw, "\033[0;38;5;141m");
    CHECK_CONTAINS(t->raw, "\033[0;1;38;5;81m");
    CHECK_CONTAINS(t->raw, "\033[0;1;38;5;213m");
    CHECK_CONTAINS(t->raw, "\033[0;38;5;114m");
    CHECK_CONTAINS(t->raw, "\033[0;1;38;5;221m");
    CHECK_CONTAINS(t->screen(), "3/5 Tabs");
    t->send("l");
    f.actions(*t);
    CHECK_CONTAINS(t->screen(), "4/5 Item");
    t->send("l");
    t->ready("Result [REDACTED]");
    CHECK_CONTAINS(t->screen(), "5/5 Result");
    CHECK_CONTAINS(t->raw, "\033[0;1;38;5;221m");
    CHECK_CONTAINS(t->raw, "\033[0;38;5;240m");
    CHECK_CONTAINS(t->raw, "\033[0;1;38;5;81m\"title\"");
    CHECK_CONTAINS(t->raw, "\033[0;38;5;114m\"https://example.test/");
    t->send("q");
    t->finish(0);

    RunResult help = run({binary_path(), "help", "tui"}, f.env, 8000);
    CHECK_EQ(help.code, 0);
    CHECK_CONTAINS(help.out, "Step indicator and semantic colors");
    CHECK_CONTAINS(help.out, "NO_COLOR");
    CHECK_CONTAINS(help.out, "Cookie results start collapsed");

    auto plain = f.start({"--color", "never"});
    f.tabs(*plain);
    CHECK(!std::regex_search(plain->raw, kSgr));
    CHECK_CONTAINS(plain->screen(), "3/5 Tabs");
    plain->send("q");
    plain->finish(0);
}

TEST(tui, status_colors_help_scroll_resize_and_requested_tab) {
    TuiFixture f;
    auto t = f.start();
    f.tabs(*t);
    t->send("u");
    t->ready("Enter URL scope");
    CHECK_CONTAINS(t->raw, "\033[0;38;5;114mEnter an HTTP/HTTPS URL scope.");
    t->send("\x1b");
    t->ready("URL entry canceled");
    CHECK_CONTAINS(t->raw, "\033[0;1;38;5;221mURL entry canceled.");
    t->send("u");
    t->ready("Enter URL scope");
    t->send("https://example.test/app/page\r");
    t->ready("Explicit URL scope");
    t->send("q");
    t->finish(0);

    auto selected = f.start();
    f.tabs(*selected);
    selected->send("j");
    selected->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Second fixture"));
    }, "second tab selected before URL edit");
    selected->send("u");
    selected->ready("Enter URL scope");
    selected->expect([](const std::string& s) {
        return s.find("Scope: https://other.test/second") != std::string::npos;
    }, "URL editor preserves the selected tab scope");
    selected->send("\x1b");
    selected->ready("URL entry canceled");
    selected->expect([](const std::string& s) {
        return std::regex_search(s, std::regex("> [^\\r\\n]*Second fixture"));
    }, "URL cancel restores the selected tab");
    selected->send("q");
    selected->finish(0);

    auto missing = f.start({"--tab", "1:99"});
    f.tabs(*missing);
    CHECK_CONTAINS(missing->screen(), "Requested --tab not found");
    CHECK_CONTAINS(missing->raw, "\033[0;1;38;5;221mRequested --tab not found");
    missing->send("q");
    missing->finish(0);

    auto narrow = f.start();
    f.tabs(*narrow);
    narrow->send("?");
    narrow->ready("Help / key bindings");
    narrow->resize(16, 60);
    narrow->expect([](const std::string& s) {
        return s.find("h / Left") != std::string::npos &&
               s.find("r re~") != std::string::npos;
    }, "help at minimum size");
    narrow->send("\x1b[6~");
    narrow->expect([](const std::string& s) {
        return s.find("y copy curl") != std::string::npos;
    }, "scrolled help at minimum size");
    narrow->send("\x1b[5~");
    narrow->expect([](const std::string& s) {
        return s.find("h / Left") != std::string::npos;
    }, "page up help");
    narrow->send("q");
    narrow->finish(0);

    auto resized = f.start();
    f.tabs(*resized);
    resized->send("ll");
    resized->ready("Result [REDACTED]");
    resized->resize(16, 80);
    resized->expect([](const std::string& s) {
        return s.find("\"persisted_only\"") != std::string::npos &&
               s.find("\"url\"") == std::string::npos;
    }, "narrow result viewport");
    resized->send("\x1b[6~");
    resized->expect([](const std::string& s) {
        return s.find("\"ref\"") != std::string::npos &&
               s.find("\"title\"") != std::string::npos;
    }, "scrolled result at 16 rows");
    resized->resize(30, 100);
    resized->expect([](const std::string& s) {
        return s.find("\"context\"") != std::string::npos &&
               s.find("\"ref\"") != std::string::npos;
    }, "resize clamps result scroll to show the beginning");
    resized->send("q");
    resized->finish(0);
}

TEST(tui, no_color_resize_and_narrow_quit) {
    TuiFixture f;
    Env env = f.env;
    env["NO_COLOR"] = "1";
    auto t = f.start({}, &env);
    f.tabs(*t);
    CHECK(!std::regex_search(t->raw, kSgr));
    t->raw.clear();
    t->resize(12, 35);
    t->expect([](const std::string& s) {
        return s.find("too small") != std::string::npos ||
               s.find("Resize") != std::string::npos;
    }, "narrow-terminal notice");
    t->raw.clear();
    t->resize(30, 80);
    f.tabs(*t);
    CHECK(!std::regex_search(t->raw, kSgr));
    t->raw.clear();
    t->resize(12, 35);
    t->expect([](const std::string& s) {
        return s.find("too small") != std::string::npos ||
               s.find("Resize") != std::string::npos;
    }, "second narrow resize");
    t->send("q");
    t->finish(0);
}

TEST(tui, signals_and_ctrl_c_restore_terminal) {
    TuiFixture f;
    for (const auto& entry :
         std::vector<std::pair<int, int>>{{SIGINT, 130}, {SIGTERM, 143}, {SIGHUP, 129},
                                          {0, 130}}) {
        const int sig = entry.first;
        const int code = entry.second;
        auto t = f.start();
        f.tabs(*t);
        if (sig == 0) t->send("\x03");
        else t->process.send_signal(sig);
        t->finish(code);
    }
}

TEST(tui, reject_machine_output_and_dumb_before_ansi) {
    TuiFixture f;
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"--json"},
          std::vector<std::string>{"--format", "ndjson"},
          std::vector<std::string>{"--output", (f.root / "must-not-exist").string()}}) {
        auto t = f.start(args);
        t->finish(2);
        CHECK_NOT_CONTAINS(t->raw, "\x1b");
    }
    CHECK(!path_exists(f.root / "must-not-exist"));
    Env env = f.env;
    env["TERM"] = "dumb";
    auto t = f.start({}, &env);
    t->finish(4);
    CHECK_NOT_CONTAINS(t->raw, "\x1b");
}

TEST(tui, both_input_and_output_must_be_tty) {
    TuiFixture f;
    PtyPair pair = open_pty(24, 32, false);
    std::vector<std::string> command = {binary_path(), "tui", "--profile",
                                        f.profile.string()};
    PreparedEnv prepared = prepare_env(&f.env);
    std::vector<char*> pointers;
    for (auto& arg : command) pointers.push_back(arg.data());
    pointers.push_back(nullptr);
    for (int mode = 0; mode < 3; ++mode) {
        int output_pipe[2];
        ::pipe(output_pipe);
        pid_t pid = ::fork();
        if (pid == 0) {
            ::setsid();
            if (mode == 0) {
                int null_fd = ::open("/dev/null", O_RDONLY);
                ::dup2(null_fd, STDIN_FILENO);
                ::dup2(output_pipe[1], STDOUT_FILENO);
            } else if (mode == 1) {
                ::dup2(pair.slave, STDIN_FILENO);
                ::dup2(output_pipe[1], STDOUT_FILENO);
            } else {
                int null_fd = ::open("/dev/null", O_RDONLY);
                ::dup2(null_fd, STDIN_FILENO);
                ::dup2(pair.slave, STDOUT_FILENO);
            }
            ::dup2(pair.slave, STDERR_FILENO);
            ::close(output_pipe[0]);
            ::close(output_pipe[1]);
            ::close(pair.master);
            ::close(pair.slave);
            ::execve(binary_path().c_str(), pointers.data(), prepared.pointers.data());
            ::_exit(127);
        }
        ::close(output_pipe[1]);
        std::string output;
        char buffer[4096];
        for (;;) {
            ssize_t got = ::read(output_pipe[0], buffer, sizeof buffer);
            if (got <= 0) break;
            output.append(buffer, static_cast<size_t>(got));
        }
        ::close(output_pipe[0]);
        int status = 0;
        ::waitpid(pid, &status, 0);
        CHECK_EQ(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 2);
        CHECK_NOT_CONTAINS(output, "\x1b");
        std::string terminal_output;
        for (;;) {
            struct pollfd entry {pair.master, POLLIN, 0};
            if (::poll(&entry, 1, 0) <= 0) break;
            ssize_t got = ::read(pair.master, buffer, sizeof buffer);
            if (got <= 0) break;
            terminal_output.append(buffer, static_cast<size_t>(got));
        }
        CHECK_NOT_CONTAINS(terminal_output, "\x1b");
    }
    ::close(pair.master);
    ::close(pair.slave);
}

TEST(tui, child_exec_failure_is_recoverable) {
    TuiFixture f;
    fs::path copy = f.root / "private-seshpeek";
    write_file(copy, read_file(binary_path()), 0700);
    auto t = f.start({}, nullptr, copy.string());
    f.tabs(*t);
    fs::path moved = f.root / "moved-seshpeek";
    std::error_code error;
    fs::rename(copy, moved, error);
    CHECK(!error);
    t->send("c");
    t->expect([](const std::string& s) {
        return s.find("[idle]") != std::string::npos &&
               std::regex_search(s, std::regex("error|failed|execute|exit",
                                               std::regex::icase));
    }, "recoverable child exec failure");
    f.assert_hidden(*t);
    t->send("q");
    t->finish(0);
}

TEST(tui, busy_cancel_refresh_and_quit_reap_real_backend) {
    TuiFixture f;
    auto guard = f.block_discovery();
    for (const std::string cancel : {"h", "\x1b"}) {
        auto t = f.start({"--browser", "firefox", "--timeout-ms", "5000"}, nullptr, "",
                         false);
        t->expect([](const std::string& s) {
            return s.find("[working...]") != std::string::npos &&
                   s.find("Loading metadata") != std::string::npos;
        }, "blocked real metadata child");
        pid_t child = f.backend_pid(*t);
        t->send("jklscv?");
        t->expect([](const std::string& s) {
            return s.find("[working...]") != std::string::npos &&
                   s.find("Help / key bindings") != std::string::npos;
        }, "responsive help while backend is busy");
        f.assert_hidden(*t);
        t->send("?");
        t->expect([](const std::string& s) {
            return s.find("[working...]") != std::string::npos &&
                   s.find("Profiles / managed instances") != std::string::npos;
        }, "busy selection keys leave scope unchanged");
        t->send(cancel);
        t->ready("Canceled.");
        f.assert_reaped(child);
        f.assert_hidden(*t);
        t->send("r");
        t->expect([](const std::string& s) {
            return s.find("[working...]") != std::string::npos &&
                   s.find("Loading metadata") != std::string::npos;
        }, "refresh starts another real backend");
        child = f.backend_pid(*t);
        t->send("q");
        t->finish(0);
        f.assert_reaped(child);
    }
}

TEST(tui, backend_deadline_reaps_child_and_allows_refresh) {
    TuiFixture f;
    auto guard = f.block_discovery();
    auto t = f.start({"--browser", "firefox", "--timeout-ms", "10"}, nullptr, "", false);
    t->expect([](const std::string& s) {
        return s.find("[working...]") != std::string::npos &&
               s.find("Loading metadata") != std::string::npos;
    }, "real backend before deadline");
    pid_t child = f.backend_pid(*t);
    t->ready("Backend deadline exceeded");
    f.assert_reaped(child);
    f.assert_hidden(*t);
    t->send("r");
    t->expect([](const std::string& s) {
        return s.find("[working...]") != std::string::npos &&
               s.find("Loading metadata") != std::string::npos;
    }, "refresh after backend deadline");
    child = f.backend_pid(*t);
    t->send("q");
    t->finish(0);
    f.assert_reaped(child);
}

int main(int argc, char** argv) {
    if (std::getenv("BSESS_PTY_HELPER")) {
        termios saved = get_termios(STDIN_FILENO);
        termios raw = saved;
        ::cfmakeraw(&raw);
        set_termios(STDIN_FILENO, raw);
        auto output = [](const std::string& data) {
            size_t sent = 0;
            while (sent < data.size()) {
                ssize_t written = ::write(STDOUT_FILENO, data.data() + sent,
                                          data.size() - sent);
                if (written <= 0) break;
                sent += static_cast<size_t>(written);
            }
        };
        output("SYNTHETIC-READY");
        output(std::string(262144, 'z'));
        size_t remaining = 65536;
        char buffer[4096];
        bool ok = true;
        while (remaining > 0) {
            ssize_t got = ::read(STDIN_FILENO, buffer,
                                 std::min<size_t>(sizeof buffer, remaining));
            if (got <= 0) { ok = false; break; }
            for (ssize_t i = 0; i < got; ++i)
                if (buffer[i] != 'x') ok = false;
            remaining -= static_cast<size_t>(got);
        }
        set_termios(STDIN_FILENO, saved);
        output("SYNTHETIC-ACK");
        return ok ? 0 : 1;
    }
    return test_main(argc, argv);
}
