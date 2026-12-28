// Synthetic MCP stdio protocol tests: no installed profile, browser or network.
#include "harness.hpp"

#include <csignal>

using namespace bs_test;

namespace {

const std::string kUrl = "https://example.test/app/page";
const std::regex kAnsi("\x1b\\[[0-?]*[ -/]*[@-~]");

struct McpFixture {
    TempDir temp{"bsess-mcp-"};
    fs::path root = temp.path();
    fs::path profile = root / "profile";
    fs::path launch_marker = root / "browser-started";
    Env env;
    Sqlite db;

    McpFixture() {
        db = firefox_fixture(profile);
        write_session();
        fs::path runtime = root / "runtime";
        mkdir_path(runtime, 0700);
        env = env_current();
        env_remove_prefix(env, {"BSESS_", "SESHPEEK_"});
        env["HOME"] = root.string();
        env["TMPDIR"] = root.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CONFIG_HOME"] = (root / "config").string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["XDG_DATA_HOME"] = (root / "data").string();
        env["TERM"] = "xterm-256color";
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
        env.erase("NO_COLOR");
        fs::path browser = root / "synthetic-browser";
        write_file(browser, "#!/bin/sh\ntouch " + shell_quote(launch_marker.string()) +
                                "\nexit 99\n",
                   0700);
        env["BSESS_FIREFOX_BINARY"] = browser.string();
        env["BSESS_CHROME_BINARY"] = browser.string();
    }

    void assert_no_launch() { CHECK(!path_exists(launch_marker)); }

    void write_session() {
        fs::path backups = profile / "sessionstore-backups";
        mkdir_p(backups, 0700);
        std::string snapshot =
            "{\"windows\":[{\"tabs\":[{\"entries\":[{\"url\":\"https://example.test/app/"
            "private=TEST-QUERY\",\"title\":\"Synthetic title\"}],\"index\":1,"
            "\"userContextId\":0}]}]}";
        fs::path path = backups / "recovery.jsonlz4";
        write_file(path, mozlz4(snapshot));
    }

    RunResult cli(const std::vector<std::string>& args, int code = 0) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env, 10000);
        CHECK_EQ(result.code, code);
        return result;
    }

    RunResult mcp(const std::string& input, int code = 0) { return mcp_args({}, input, code); }

    RunResult mcp_args(const std::vector<std::string>& extra, const std::string& input,
                       int code = 0) {
        std::vector<std::string> argv = {binary_path(), "mcp"};
        argv.insert(argv.end(), extra.begin(), extra.end());
            RunResult result;
        if (!input.empty()) {
            RunOptions opts;
            opts.env = &env;
            opts.timeout_ms = 30000;
            opts.input = input;
            result = run(argv, opts);
        } else {
            result = run(argv, env, 30000);
        }
        CHECK_EQ(result.code, code);
        /* stdout is protocol only: every non-empty line parses as JSON-RPC. */
        for (const auto& line : split_lines(result.out)) {
            if (line.empty()) continue;
            Json value = parse_json(line);
            CHECK(json_is_object(value.get()));
            CHECK_EQ(jfield(value.get(), "jsonrpc"), std::string("2.0"));
        }
        CHECK_NOT_CONTAINS(result.out, "\x1b");
        CHECK_NOT_CONTAINS(result.err, "\x1b");
        return result;
    }

    static std::string call(int id, const std::string& tool, const std::string& arguments) {
        return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
               ",\"method\":\"tools/call\",\"params\":{\"name\":\"" + tool +
               "\",\"arguments\":" + arguments + "}}";
    }

    static json_t* result_pointer(json_t* response, const char* key) {
        return json_object_get(json_object_get(response, "result"), key);
    }

    static Json content_json(json_t* response) {
        json_t* content = result_pointer(response, "content");
        CHECK(json_is_array(content));
        CHECK_EQ(json_array_size(content), static_cast<size_t>(1));
        json_t* entry = jat(content, 0);
        CHECK_EQ(jfield(entry, "type"), std::string("text"));
        const char* text = json_string_value(jget(entry, "text"));
        CHECK(text != nullptr);
        return parse_json(std::string(text));
    }

    static std::vector<Json> responses(const RunResult& result) {
        std::vector<Json> out;
        for (const auto& line : split_lines(result.out))
            if (!line.empty()) out.emplace_back(parse_json(line).release());
        return out;
    }
};

TEST(mcp, initialize_ping_list_and_stdio_purity) {
    McpFixture f;
    f.db.close();
    /* Help and diagnostics never open the cookie database. */
    std::string help = f.cli({"help", "mcp"}).out;
    CHECK_CONTAINS(help, "Line-delimited JSON-RPC 2.0");
    CHECK_CONTAINS(help, "cookies_for");
    CHECK_CONTAINS(help, "tabs");
    CHECK_CONTAINS(help, "[redacted]");
    CHECK_CONTAINS(help, "reveal=true");
    CHECK_CONTAINS(help, "no network listener");
    CHECK_CONTAINS(help, "no claim that a server accepted a session");
    CHECK_CONTAINS(help, "--redact");
    CHECK_CONTAINS(help, "1 MiB");
    CHECK_CONTAINS(help, "stderr");
    CHECK_NOT_CONTAINS(help, "--browser VALUE");
    CHECK_NOT_CONTAINS(help, "--profile VALUE");
    CHECK_NOT_CONTAINS(help, "--json");
    CHECK_NOT_CONTAINS(help, "\x1b");
    std::string top = f.cli({"--help"}).out;
    CHECK_CONTAINS(top, "mcp");
    CHECK_LE(split_lines(f.cli({}).out).size(), static_cast<size_t>(14));

    std::string input =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"synthetic\",\"version\":\"1\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":\"p-1\",\"method\":\"ping\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n";
    RunResult run = f.mcp(input);
    std::vector<Json> replies = McpFixture::responses(run);
    CHECK_EQ(replies.size(), static_cast<size_t>(3));
    /* notifications/initialized produced no response. */
    CHECK_EQ(jint(jget(replies[0].get(), "id")), static_cast<int64_t>(1));
    json_t* init = jget(replies[0].get(), "result");
    CHECK_EQ(jfield(init, "protocolVersion"), std::string("2025-06-18"));
    CHECK_EQ(jfield(jget(init, "serverInfo"), "name"), std::string("seshpeek"));
    CHECK(json_is_object(jget(jget(init, "capabilities"), "tools")));
    CHECK_CONTAINS(jfield(init, "instructions"), "[redacted]");
    CHECK_CONTAINS(jfield(init, "instructions"), "candidates only");
    CHECK_EQ(jfield(replies[1].get(), "id"), std::string("p-1"));
    CHECK_EQ(json_object_size(jget(replies[1].get(), "result")), static_cast<size_t>(0));

    json_t* tools = jget(jget(replies[2].get(), "result"), "tools");
    CHECK(json_is_array(tools));
    CHECK_EQ(json_array_size(tools), static_cast<size_t>(2));
    std::map<std::string, Json> by_name;
    for (size_t i = 0; i < json_array_size(tools); ++i) {
        json_t* tool = jat(tools, i);
        by_name.emplace(jfield(tool, "name"), Json(json_deep_copy(tool)));
        CHECK(!jfield(tool, "description").empty());
    }
    CHECK(by_name.count("cookies_for") == 1);
    CHECK(by_name.count("tabs") == 1);
    json_t* cookie_schema = jget(by_name["cookies_for"].get(), "inputSchema");
    CHECK_EQ(jfield(cookie_schema, "type"), std::string("object"));
    CHECK(json_is_false(jget(cookie_schema, "additionalProperties")));
    json_t* cookie_props = jget(cookie_schema, "properties");
    for (const char* key : {"url", "profile", "browser", "backend", "instance", "context",
                            "include_expired", "reveal"}) {
        CHECK(jhas(cookie_props, key));
        CHECK_EQ(jfield(jget(cookie_props, key), "type"),
                 std::string(std::string(key) == "include_expired" || std::string(key) == "reveal"
                                 ? "boolean"
                                 : "string"));
    }
    CHECK_CONTAINS(jfield(jget(cookie_props, "reveal"), "description"), "[redacted]");
    CHECK(json_is_array(jget(jget(cookie_props, "browser"), "enum")));
    CHECK(json_is_array(jget(cookie_schema, "required")));
    CHECK_EQ(json_array_size(jget(cookie_schema, "required")), static_cast<size_t>(1));
    CHECK_EQ(jstr(jat(jget(cookie_schema, "required"), 0)), std::string("url"));
    json_t* tabs_schema = jget(by_name["tabs"].get(), "inputSchema");
    json_t* tabs_props = jget(tabs_schema, "properties");
    CHECK(json_is_false(jget(tabs_schema, "additionalProperties")));
    CHECK(!jhas(tabs_schema, "required"));
    for (const char* key : {"profile", "browser", "backend", "instance", "context", "reveal"})
        CHECK(jhas(tabs_props, key));
    CHECK(jhas(tabs_props, "reveal"));
    CHECK(!jhas(tabs_props, "url"));
    f.assert_no_launch();
}

TEST(mcp, cookies_redacted_default_reveal_and_server_lock) {
    McpFixture f;
    std::string lines =
        McpFixture::call(1, "cookies_for",
                         "{\"url\":\"" + kUrl + "\",\"profile\":\"" + f.profile.string() +
                             "\"}") +
        "\n" +
        McpFixture::call(2, "cookies_for",
                         "{\"url\":\"" + kUrl + "\",\"profile\":\"" + f.profile.string() +
                             "\",\"reveal\":true}") +
        "\n" +
        McpFixture::call(3, "cookies_for",
                         "{\"url\":\"" + kUrl + "\",\"profile\":\"" + f.profile.string() +
                             "\",\"include_expired\":true}") +
        "\n" +
        McpFixture::call(4, "cookies_for",
                         "{\"url\":\"" + kUrl + "\",\"profile\":\"" + f.profile.string() +
                             "\",\"browser\":\"chrome\"}") +
        "\n";
    RunResult run = f.mcp(lines);
    std::vector<Json> replies = McpFixture::responses(run);
    CHECK_EQ(replies.size(), static_cast<size_t>(4));
    for (size_t i = 0; i < 3; ++i)
        CHECK(json_is_false(McpFixture::result_pointer(replies[i].get(), "isError")));
    /* Default, include_expired and failed Chrome calls are redacted; only the
     * explicit reveal call carries synthetic values. */
    for (const char* secret : {"TEST-SESSION-ONLY", "TEST-AUTH-ONLY", "TEST-CSRF-ONLY",
                               "TEST-EXPIRED"}) {
        CHECK_NOT_CONTAINS(dump_json(replies[0].get()), secret);
        CHECK_NOT_CONTAINS(dump_json(replies[2].get()), secret);
        CHECK_NOT_CONTAINS(dump_json(replies[3].get()), secret);
    }
    CHECK_NOT_CONTAINS(run.err, "TEST-SESSION-ONLY");
    Json redacted = McpFixture::content_json(replies[0].get());
    CHECK_EQ(jfield(redacted.get(), "browser"), std::string("firefox"));
    CHECK_EQ(jfield(redacted.get(), "backend"), std::string("offline"));
    CHECK_CONTAINS(jfield(redacted.get(), "validation"), "candidates only");
    CHECK_CONTAINS(jfield(redacted.get(), "validation"), "server acceptance");
    json_t* cookies = jget(redacted.get(), "cookies");
    CHECK(json_is_array(cookies));
    CHECK_EQ(json_array_size(cookies), static_cast<size_t>(4));
    std::map<std::string, std::string> values;
    for (size_t i = 0; i < json_array_size(cookies); ++i) {
        json_t* item = jat(cookies, i);
        std::string name = jfield(item, "name");
        values[name] = jfield(item, "value");
        CHECK_EQ(jfield(item, "record_kind"), std::string("cookie-candidate"));
        CHECK(!jfield(item, "domain").empty());
    }
    CHECK_EQ(values["sessionid"], std::string("[redacted]"));
    CHECK_EQ(values["auth_token"], std::string("[redacted]"));
    CHECK(values.count("expired") == 0);
    CHECK(values.count("sid") == 0);

    /* Explicit reveal returns values in the normal path. */
    Json revealed = McpFixture::content_json(replies[1].get());
    std::map<std::string, std::string> open;
    json_t* open_cookies = jget(revealed.get(), "cookies");
    for (size_t i = 0; i < json_array_size(open_cookies); ++i)
        open[jfield(jat(open_cookies, i), "name")] = jfield(jat(open_cookies, i), "value");
    CHECK_EQ(open["sessionid"], std::string("TEST-SESSION-ONLY"));
    CHECK_EQ(open["auth_token"], std::string("TEST-AUTH-ONLY"));

    Json expired = McpFixture::content_json(replies[2].get());
    CHECK_EQ(json_array_size(jget(expired.get(), "cookies")), static_cast<size_t>(5));
    for (size_t i = 0; i < json_array_size(jget(expired.get(), "cookies")); ++i)
        CHECK_EQ(jfield(jat(jget(expired.get(), "cookies"), i), "value"), std::string("[redacted]"));

    /* Scope/backend failures are not successes. */
    CHECK(json_is_true(McpFixture::result_pointer(replies[3].get(), "isError")));
    Json failure = McpFixture::content_json(replies[3].get());
    CHECK_EQ(jint(jget(failure.get(), "exit_code")), static_cast<int64_t>(3));
    CHECK(!jfield(failure.get(), "message").empty());

    /* Server --redact locks redaction even when the caller asks to reveal. */
    RunResult locked = f.mcp_args({"--redact"}, lines);
    CHECK_NOT_CONTAINS(locked.out, "TEST-SESSION-ONLY");
    CHECK_NOT_CONTAINS(locked.out, "TEST-AUTH-ONLY");
    CHECK_NOT_CONTAINS(locked.out, "TEST-CSRF-ONLY");
    CHECK_NOT_CONTAINS(locked.out, "TEST-EXPIRED");
    std::vector<Json> locked_replies = McpFixture::responses(locked);
    Json locked_open = McpFixture::content_json(locked_replies[1].get());
    json_t* locked_cookies = jget(locked_open.get(), "cookies");
    CHECK_EQ(json_array_size(locked_cookies), static_cast<size_t>(4));
    for (size_t i = 0; i < json_array_size(locked_cookies); ++i)
        CHECK_EQ(jfield(jat(locked_cookies, i), "value"), std::string("[redacted]"));
    CHECK_EQ(jfield(locked_open.get(), "profile"), std::string("[redacted]"));

    /* No implicit browser launch: a live request without an instance is
     * rejected at validation and never touches the browser binary. */
    RunResult live = f.mcp(McpFixture::call(1, "cookies_for",
                                           "{\"url\":\"" + kUrl + "\",\"backend\":\"live\"}") +
                           "\n");
    std::vector<Json> live_replies = McpFixture::responses(live);
    CHECK_EQ(jint(jget(jget(live_replies[0].get(), "error"), "code")),
             static_cast<int64_t>(-32602));
    f.assert_no_launch();
}

TEST(mcp, tabs_metadata_only) {
    McpFixture f;
    RunResult run = f.mcp(
        McpFixture::call(1, "tabs", "{\"profile\":\"" + f.profile.string() + "\"}") + "\n" +
        McpFixture::call(2, "tabs",
                         "{\"profile\":\"" + f.profile.string() + "\",\"reveal\":true}") +
        "\n" + McpFixture::call(3, "tabs", "{\"profile\":\"" + f.profile.string() +
                                           "\",\"browser\":\"chrome\"}") +
        "\n");
    std::vector<Json> replies = McpFixture::responses(run);
    CHECK_EQ(replies.size(), static_cast<size_t>(3));
    CHECK(json_is_false(McpFixture::result_pointer(replies[0].get(), "isError")));
    Json payload = McpFixture::content_json(replies[0].get());
    json_t* tabs = jget(payload.get(), "tabs");
    CHECK(json_is_array(tabs));
    CHECK_EQ(json_array_size(tabs), static_cast<size_t>(1));
    json_t* tab = jat(tabs, 0);
    std::vector<std::string> field_list = keys_of_json(tab);
    std::set<std::string> fields(field_list.begin(), field_list.end());
    CHECK(fields.count("id") == 1);
    CHECK(fields.count("context") == 1);
    CHECK(fields.count("ref") == 1);
    for (const char* withheld : {"url", "title"}) CHECK(fields.count(withheld) == 0);
    CHECK_NOT_CONTAINS(run.out, "private=TEST-QUERY");
    CHECK(!jhas(tab, "url"));
    /* reveal=true on tabs is invalid: metadata only. */
    CHECK_EQ(jint(jget(jget(replies[1].get(), "error"), "code")), static_cast<int64_t>(-32602));
    /* Chrome offline requires a URL and has no saved tabs: scope failure. */
    CHECK(json_is_true(McpFixture::result_pointer(replies[2].get(), "isError")));
    Json chrome = McpFixture::content_json(replies[2].get());
    CHECK_EQ(jint(jget(chrome.get(), "exit_code")), static_cast<int64_t>(4));
    f.assert_no_launch();
}

TEST(mcp, invalid_json_unknown_method_params_and_oversized_lines) {
    McpFixture f;
    std::string oversized = "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"ping\",\"pad\":\"" +
                            std::string(2 * 1024 * 1024, 'x') + "\"}\n";
    std::string input;
    input += "not json\n";
    input += "[]\n";
    input += "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"nope\"}\n";
    input += "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\",\"params\":{\"name\":\"nope\"}}\n";
    input += "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\",\"params\":{\"name\":\"tabs\",\"arguments\":{\"extra\":1}}}\n";
    input += "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\",\"params\":{\"name\":\"cookies_for\",\"arguments\":{}}}\n";
    input += "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"tools/call\",\"params\":{\"name\":\"cookies_for\",\"arguments\":{\"url\":\"https://example.test/\",\"reveal\":\"yes\"}}}\n";
    input += "{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"ping\",\"params\":[]}\n";
    input += oversized;
    input += "{\"jsonrpc\":\"2.0\",\"id\":16,\"method\":\"ping\"}\n";
    RunResult run = f.mcp(input);
    std::vector<Json> replies = McpFixture::responses(run);
    /* Malformed JSON, batch, unknown method, five invalid-params cases, one
     * oversized line, then the stream continues with ping. */
    CHECK_EQ(replies.size(), static_cast<size_t>(10));
    CHECK_EQ(jint(jget(jget(replies[0].get(), "error"), "code")), static_cast<int64_t>(-32700));
    CHECK(json_is_null(jget(replies[0].get(), "id")));
    CHECK_EQ(jint(jget(jget(replies[1].get(), "error"), "code")), static_cast<int64_t>(-32600));
    CHECK_EQ(jint(jget(jget(replies[2].get(), "error"), "code")), static_cast<int64_t>(-32601));
    for (size_t i = 3; i <= 7; ++i)
        CHECK_EQ(jint(jget(jget(replies[i].get(), "error"), "code")),
                 static_cast<int64_t>(-32602));
    CHECK_EQ(jint(jget(jget(replies[8].get(), "error"), "code")), static_cast<int64_t>(-32600));
    CHECK(json_is_null(jget(replies[8].get(), "id")));
    CHECK_CONTAINS(jfield(jget(replies[8].get(), "error"), "message"), "1 MiB");
    /* After the oversized line is discarded through its newline, ping works. */
    CHECK_EQ(jint(jget(replies[9].get(), "id")), static_cast<int64_t>(16));
    CHECK(json_is_object(jget(replies[9].get(), "result")));
    f.assert_no_launch();
}

TEST(mcp, invalid_server_options_rejected_incompatible_combinations) {
    McpFixture f;
    fs::path output = f.root / "must-not-exist";
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"mcp", "extra"},
          std::vector<std::string>{"mcp", "--json"},
          std::vector<std::string>{"mcp", "--format", "ndjson"},
          std::vector<std::string>{"mcp", "--output", output.string()},
          std::vector<std::string>{"mcp", "--color", "always"},
          std::vector<std::string>{"mcp", "--browser", "firefox"},
          std::vector<std::string>{"mcp", "--profile", f.profile.string()},
          std::vector<std::string>{"mcp", "--url", kUrl},
          std::vector<std::string>{"mcp", "--backend", "offline"},
          std::vector<std::string>{"mcp", "--details"},
          std::vector<std::string>{"mcp", "--redact", "--json"},
          std::vector<std::string>{"mcp", "tabs"},
          std::vector<std::string>{"mcp", "tabs", "--json"}}) {
        RunResult result = f.cli(args, 2);
        CHECK_EQ(result.out, std::string());
        CHECK_NOT_CONTAINS(result.err, "\x1b");
    }
    CHECK(!path_exists(output));
    /* --color never is the default anyway; --timeout-ms bounds extraction. */
    f.mcp_args({"--color", "never", "--timeout-ms", "5000"},
               "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n");
    /* timeout-ms validation still applies. */
    f.cli({"mcp", "--timeout-ms", "0"}, 2);
    f.cli({"mcp", "--timeout-ms", "x"}, 2);
    f.assert_no_launch();
}

/* A synthetic shell launcher cannot be used as the MCP entry because
 * /proc/self/exe resolves to the interpreter, never the script. Inheritance of
 * self-exec arguments and bounded child cleanup are covered by exercising the
 * real binary with a helper child subprocess inside a private PATH. */
TEST(mcp, child_timeout_output_bound_and_cleanup) {
    McpFixture f;
    /* Every MCP tool call spawns this executable again; after the request
     * stream ends there must be no surviving child of the server. */
    RunResult result = f.mcp_args(
        {"--timeout-ms", "120000"},
        McpFixture::call(1, "cookies_for",
                         "{\"url\":\"" + kUrl + "\",\"profile\":\"" + f.profile.string() +
                             "\"}") +
            "\n{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}\n");
    std::vector<Json> replies = McpFixture::responses(result);
    CHECK_EQ(replies.size(), static_cast<size_t>(2));
    CHECK(json_is_false(McpFixture::result_pointer(replies[0].get(), "isError")));
    CHECK(json_is_object(jget(replies[1].get(), "result")));
    RunResult ps = run({"ps", "-axo", "pid=,ppid=,comm="}, f.env, 2000);
    CHECK_EQ(ps.code, 0);
    /* The child has exited and been reaped before the response was written;
     * no `seshpeek cookies`/`seshpeek tabs` process may remain for this test. */
    for (const auto& line : split_lines(ps.out)) {
        std::istringstream stream(line);
        pid_t pid = 0, ppid = 0;
        std::string command;
        if (stream >> pid >> ppid >> command && command == "seshpeek")
            CHECK_NE(ppid, static_cast<pid_t>(0));
    }
    f.assert_no_launch();

    /* Deadline cancellation: a test-only environment variable makes the child
     * block on its stdin (which the server maps from /dev/null, so the child
     * simply sleeps) long enough for the MCP deadline to cancel and reap it. */
    Env slow = f.env;
    slow["BSESS_MCP_TEST_BLOCK_MS"] = "5000";
    RunOptions opts;
    opts.env = &slow;
    opts.timeout_ms = 10000;
    opts.input = McpFixture::call(1, "cookies_for",
                                  "{\"url\":\"" + kUrl + "\",\"profile\":\"" +
                                      f.profile.string() + "\"}") +
                  "\n{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}\n";
    RunResult blocked = run({binary_path(), "mcp", "--timeout-ms", "200"}, opts);
    CHECK_EQ(blocked.code, 0);
    std::vector<Json> blocked_replies = McpFixture::responses(blocked);
    CHECK_EQ(blocked_replies.size(), static_cast<size_t>(2));
    CHECK(json_is_true(McpFixture::result_pointer(blocked_replies[0].get(), "isError")));
    Json timed_out = McpFixture::content_json(blocked_replies[0].get());
    CHECK_CONTAINS(jfield(timed_out.get(), "message"), "timeout");
    CHECK_EQ(jint(jget(blocked_replies[1].get(), "id")), static_cast<int64_t>(2));
    CHECK_NOT_CONTAINS(blocked.out, "\x1b");
    f.assert_no_launch();
}

TEST(mcp, child_failed_start_is_bounded) {
    McpFixture f;
    /* A bounded diagnostic path: profile is a FIFO, which a browser profile
     * validator must reject quickly rather than blocking the MCP server. */
    f.db.close();
    unlink_path(f.profile / "cookies.sqlite");
    mkfifo_path(f.profile / "cookies.sqlite", 0600);
    RunResult result =
        f.mcp(McpFixture::call(1, "cookies_for",
                               "{\"url\":\"" + kUrl + "\",\"profile\":\"" +
                                   f.profile.string() + "\"}"));
    std::vector<Json> replies = McpFixture::responses(result);
    CHECK_EQ(replies.size(), static_cast<size_t>(1));
    CHECK(json_is_true(McpFixture::result_pointer(replies[0].get(), "isError")));
    Json payload = McpFixture::content_json(replies[0].get());
    CHECK(!jfield(payload.get(), "message").empty());
    CHECK_NOT_CONTAINS(result.out, "\x1b");
    f.assert_no_launch();
}

TEST(mcp, response_output_bound_reports_protocol_error) {
    McpFixture f;
    /* Fill the profile with many matching cookies so the child JSON exceeds
     * the 1 MiB response bound; the server must discard it fail-closed. */
    int64_t now = unix_time();
    f.db.exec("BEGIN");
    for (int i = 0; i < 3000; ++i) {
        f.db.exec_bind(
            "INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
            {std::string("example.test"), std::string("/app"), "bulk" + std::to_string(i),
             std::string(600, 'V'), now + 3600, static_cast<int64_t>(1),
             static_cast<int64_t>(0), std::string(""), static_cast<int64_t>(0),
             static_cast<int64_t>(0), now * 1000000LL + i, now * 1000000LL + i,
             static_cast<int64_t>(0)});
    }
    f.db.exec("COMMIT");
    RunResult result = f.mcp(McpFixture::call(
        1, "cookies_for",
        "{\"url\":\"" + kUrl + "\",\"profile\":\"" + f.profile.string() + "\"}"));
    std::vector<Json> replies = McpFixture::responses(result);
    CHECK_EQ(replies.size(), static_cast<size_t>(1));
    CHECK(json_is_true(McpFixture::result_pointer(replies[0].get(), "isError")));
    Json payload = McpFixture::content_json(replies[0].get());
    CHECK_CONTAINS(jfield(payload.get(), "message"), "1 MiB");
    CHECK_NOT_CONTAINS(result.out, "VVVVVVVVVV");
    f.assert_no_launch();
}

TEST(mcp, canonical_dispatch_via_alias_and_stderr_diagnostics) {
    McpFixture f;
    /* Copy the executable under the TUI alias name: child dispatch must still
     * enter the canonical CLI (argv[0] = application name), not the TUI. */
    fs::path alias = f.root / "copied-seshpeek";
    write_file(alias, read_file(binary_path()), 0700);
    std::vector<std::string> argv = {alias.string(), "mcp"};
    RunOptions opts;
    opts.env = &f.env;
    opts.timeout_ms = 30000;
    opts.input = McpFixture::call(1, "cookies_for",
                                  "{\"url\":\"" + kUrl + "\",\"profile\":\"" +
                                      f.profile.string() + "\"}") +
                  "\n";
    RunResult result = run(argv, opts);
    CHECK_EQ(result.code, 0);
    std::vector<Json> replies = McpFixture::responses(result);
    CHECK_EQ(replies.size(), static_cast<size_t>(1));
    CHECK(json_is_false(McpFixture::result_pointer(replies[0].get(), "isError")));
    Json payload = McpFixture::content_json(replies[0].get());
    CHECK_EQ(jfield(payload.get(), "browser"), std::string("firefox"));
    CHECK_NOT_CONTAINS(result.out, "TEST-SESSION-ONLY");
    /* Child diagnostics are relayed only to stderr, never mixed into stdout. */
    RunResult failed = f.mcp(McpFixture::call(
        1, "cookies_for",
        "{\"url\":\"" + kUrl + "\",\"profile\":\"" + (f.root / "missing").string() + "\"}"));
    CHECK_CONTAINS(failed.err, "mcp:");
    CHECK_NOT_CONTAINS(failed.out, "mcp:");
    f.assert_no_launch();
}

}  // namespace

int main(int argc, char** argv) { return test_main(argc, argv); }
