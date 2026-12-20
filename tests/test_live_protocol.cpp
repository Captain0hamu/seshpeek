// Synthetic loopback protocol/lifecycle tests; never starts an actual browser.
#include "harness.hpp"
#include <netinet/tcp.h>

using namespace bs_test;

namespace {

constexpr uint64_t kLimit = 64ULL * 1024 * 1024;
const std::string kPrivate = "SYNTHETIC-PRIVATE-MARKER";
const std::string kUrl = "http://127.0.0.1/synthetic";
const std::string kInstance = std::string(32, 'a');

std::string process_identity(pid_t pid) {
    try {
        std::string text = read_file(fs::path("/proc") / std::to_string(pid) / "stat");
        auto end = text.rfind(") ");
        if (end == std::string::npos) return {};
        auto fields = split_string(text.substr(end + 2), ' ');
        if (fields.empty() || fields[0] == "Z" || fields[0] == "X") return {};
        if (fields.size() <= 19) return {};
        return fields[19];
    } catch (...) {
        return {};
    }
}

void quick_ack(int connection) {
#ifdef TCP_QUICKACK
    int yes = 1;
    ::setsockopt(connection, IPPROTO_TCP, TCP_QUICKACK, &yes, sizeof yes);
#else
    (void)connection;
#endif
}

struct EofError : std::exception {
    const char* what() const noexcept override { return "EOF"; }
};

std::string read_exact(int connection, size_t size) {
    std::string result;
    result.reserve(size);
    while (result.size() < size) {
        quick_ack(connection);
        char buffer[65536];
        ssize_t got = ::recv(connection, buffer,
                             std::min<size_t>(sizeof buffer, size - result.size()), 0);
        if (got <= 0) throw EofError();
        result.append(buffer, static_cast<size_t>(got));
    }
    return result;
}

std::pair<unsigned char, std::string> read_frame(int connection) {
    std::string header = read_exact(connection, 2);
    unsigned char first = static_cast<unsigned char>(header[0]);
    unsigned char second = static_cast<unsigned char>(header[1]);
    uint64_t size = second & 127;
    if (size == 126) {
        auto ext = read_exact(connection, 2);
        size = (static_cast<unsigned char>(ext[0]) << 8) |
               static_cast<unsigned char>(ext[1]);
    } else if (size == 127) {
        auto ext = read_exact(connection, 8);
        size = 0;
        for (unsigned char c : ext) size = (size << 8) | c;
    }
    if (size > 1024 * 1024) throw std::runtime_error("Oversized fixture request");
    if (!(second & 128)) throw std::runtime_error("Unmasked client frame");
    auto mask = read_exact(connection, 4);
    auto payload = read_exact(connection, static_cast<size_t>(size));
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] ^= mask[i % 4];
    return {static_cast<unsigned char>(first & 15), payload};
}

std::string frame(unsigned char opcode, const std::string& payload, bool final = true) {
    std::string header;
    header.push_back(static_cast<char>((final ? 128 : 0) | opcode));
    size_t size = payload.size();
    if (size < 126) {
        header.push_back(static_cast<char>(size));
    } else if (size <= 65535) {
        header.push_back(static_cast<char>(126));
        header.push_back(static_cast<char>((size >> 8) & 0xFF));
        header.push_back(static_cast<char>(size & 0xFF));
    } else {
        header.push_back(static_cast<char>(127));
        for (int i = 7; i >= 0; --i)
            header.push_back(static_cast<char>((size >> (8 * i)) & 0xFF));
    }
    return header + payload;
}

void send_all(int connection, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t written = ::send(connection, data.data() + sent, data.size() - sent, 0);
        if (written <= 0) throw std::runtime_error("send failed");
        sent += static_cast<size_t>(written);
    }
}

struct WebSocketFixture {
    std::string mode = "normal";
    Json records;
    bool has_records = false;
    Json partition;
    bool has_partition = false;
    Json tab_snapshots;
    bool has_tab_snapshots = false;
    size_t tab_reads = 0;
    int listener = -1;
    std::string url;
    int wake[2] = {-1, -1};
    std::atomic<bool> stop{false};
    std::atomic<bool> request_seen{false};
    int connections = 0;
    std::vector<std::string> methods;
    std::vector<Json> requests;
    int pongs = 0;
    std::vector<std::string> errors;
    int active = -1;
    std::thread worker;

    WebSocketFixture(std::string fixture_mode = "normal", const std::string* records_json = nullptr,
                     const std::string* partition_json = nullptr,
                     const std::string* snapshots_json = nullptr)
        : mode(std::move(fixture_mode)) {
        if (records_json) {
            records = parse_json(*records_json);
            has_records = true;
        }
        if (partition_json) {
            partition = parse_json(*partition_json);
            has_partition = true;
        } else {
            partition = parse_json("{\"userContext\":\"default\"}");
            has_partition = true;
        }
        if (snapshots_json) {
            tab_snapshots = parse_json(*snapshots_json);
            has_tab_snapshots = true;
        }
        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener < 0) throw Failure(__FILE__, __LINE__, "socket failed");
        int yes = 1;
        ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
            ::listen(listener, 4) != 0)
            throw Failure(__FILE__, __LINE__, "bind/listen failed");
        socklen_t length = sizeof address;
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
        url = "ws://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/" + kPrivate;
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, wake) != 0)
            throw Failure(__FILE__, __LINE__, "socketpair failed");
    }

    ~WebSocketFixture() {
        try {
            shutdown();
        } catch (...) {
        }
    }

    void configure(const std::string* new_mode = nullptr, const std::string* records_json = nullptr,
                   const std::string* partition_json = nullptr,
                   const std::string* snapshots_json = nullptr, bool reset_partition = false) {
        if (new_mode) mode = *new_mode;
        if (records_json) {
            records = parse_json(*records_json);
            has_records = true;
        }
        if (partition_json) {
            partition = parse_json(*partition_json);
            has_partition = true;
        } else if (reset_partition) {
            partition = parse_json("{\"userContext\":\"default\"}");
            has_partition = true;
        }
        if (snapshots_json) {
            tab_snapshots = parse_json(*snapshots_json);
            has_tab_snapshots = true;
        }
        tab_reads = 0;
        request_seen = false;
        connections = 0;
        methods.clear();
        requests.clear();
        pongs = 0;
    }

    void start() { worker = std::thread([this]() { serve(); }); }

    void shutdown() {
        if (listener < 0) return;
        stop = true;
        char byte = 'x';
        ssize_t ignored = ::send(wake[1], &byte, 1, 0);
        (void)ignored;
        if (active >= 0) ::shutdown(active, SHUT_RDWR);
        if (worker.joinable()) worker.join();
        ::close(listener);
        ::close(wake[0]);
        ::close(wake[1]);
        listener = wake[0] = wake[1] = -1;
        if (!errors.empty())
            throw Failure(__FILE__, __LINE__,
                          "Synthetic WebSocket fixture failed: " + errors.front());
    }

    void handshake(int connection) {
        std::string header;
        while (header.size() < 4 ||
               header.compare(header.size() - 4, 4, "\r\n\r\n") != 0) {
            if (header.size() >= 16384)
                throw std::runtime_error("Oversized fixture handshake");
            header += read_exact(connection, 1);
        }
        std::string key;
        for (const auto& line : split_string(header, '\n')) {
            auto lower = line;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            if (starts_with(lower, "sec-websocket-key:")) {
                auto colon = line.find(':');
                key = trim(line.substr(colon + 1));
                if (!key.empty() && key.back() == '\r') key.pop_back();
                break;
            }
        }
        std::string digest = sha1_digest(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
        std::string accept = base64_encode(digest);
        if (mode == "bad-handshake") accept = "not-the-expected-accept";
        send_all(connection,
                 "HTTP/1.1 101 Switching Protocols\r\n"
                 "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: " + accept + "\r\n\r\n");
    }

    void serve() {
        while (!stop) {
            struct pollfd fds[2] = {{listener, POLLIN, 0}, {wake[0], POLLIN, 0}};
            int ready = ::poll(fds, 2, -1);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) break;
            if (fds[1].revents & POLLIN) {
                char buffer[64];
                ssize_t got = ::recv(wake[0], buffer, sizeof buffer, 0);
                (void)got;
                if (stop) break;
            }
            if (!(fds[0].revents & POLLIN)) continue;
            int connection = ::accept(listener, nullptr, nullptr);
            if (connection < 0) break;
            if (stop) {
                ::close(connection);
                break;
            }
            ++connections;
            active = connection;
            int yes = 1;
            ::setsockopt(connection, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
            struct timeval timeout {2, 0};
            ::setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
            try {
                handshake(connection);
                while (!stop) {
                    auto [opcode, payload] = read_frame(connection);
                    if (opcode == 8) break;
                    if (opcode == 10) {
                        ++pongs;
                        continue;
                    }
                    if (opcode != 1) throw std::runtime_error("Unexpected fixture request opcode");
                    Json request = parse_json(payload);
                    methods.push_back(jfield(request.get(), "method"));
                    requests.push_back(request);
                    request_seen = true;
                    if (mode == "hold") {
                        std::this_thread::sleep_for(std::chrono::milliseconds(200));
                        break;
                    }
                    respond(connection, request.get());
                }
            } catch (const EofError&) {
            } catch (const std::exception& error) {
                std::string message = error.what();
                if (!stop && message != "send failed")
                    errors.push_back(std::string("fixture-error: ") + message);
            }
            ::close(connection);
            active = -1;
        }
    }

    std::string context_for(const std::string& context_id = "synthetic-tab",
                            const std::string& url_value = kUrl,
                            const std::string& user_context = "default",
                            const std::string& title = "Synthetic fixture") {
        Json object = parse_json(
            "{\"context\":\"synthetic-tab\",\"url\":\"http://127.0.0.1/synthetic\","
            "\"userContext\":\"default\",\"title\":\"Synthetic fixture\"}");
        json_object_set_new(object.get(), "context", json_string(context_id.c_str()));
        json_object_set_new(object.get(), "url", json_string(url_value.c_str()));
        json_object_set_new(object.get(), "userContext", json_string(user_context.c_str()));
        json_object_set_new(object.get(), "title", json_string(title.c_str()));
        return dump_json(object.get());
    }

    void respond(int connection, json_t* request) {
        std::string method = jfield(request, "method");
        Json context = parse_json(
            "{\"context\":\"synthetic-tab\",\"url\":\"http://127.0.0.1/synthetic\","
            "\"userContext\":\"default\",\"title\":\"Synthetic fixture\"}");
        if (mode == "partial" || mode == "fragmented")
            json_object_set_new(context.get(), "title",
                                json_string(("Synthetic " + std::string(48000, 'x')).c_str()));
        Json contexts = parse_json("[" + dump_json(context.get()) + "]");
        if (method == "browsingContext.getTree" || method == "Target.getTargets") {
            if (has_tab_snapshots) {
                size_t index = std::min(tab_reads, json_array_size(tab_snapshots.get()) - 1);
                json_t* snapshot = jat(tab_snapshots.get(), index);
                contexts = parse_json(dump_json(snapshot));
            }
            ++tab_reads;
        }
        Json result;
        if (method == "Browser.getVersion") {
            result = parse_json(mode == "wrong-browser"
                                    ? "{\"product\":\"Chromium/999\","
                                      "\"protocolVersion\":\"synthetic\","
                                      "\"userAgent\":\"Synthetic\"}"
                                    : "{\"product\":\"Chrome/999\","
                                      "\"protocolVersion\":\"synthetic\","
                                      "\"userAgent\":\"Synthetic\"}");
        } else if (method == "browsingContext.getTree") {
            result = parse_json("{}");
            json_object_set_new(result.get(), "contexts",
                                json_deep_copy(contexts.get()));
        } else if (method == "Target.getTargets") {
            result = parse_json("{}");
            json_t* infos = json_array();
            for (size_t i = 0; i < json_array_size(contexts.get()); ++i) {
                json_t* tab = jat(contexts.get(), i);
                Json info = parse_json("{}");
                json_object_set_new(info.get(), "targetId",
                                    json_deep_copy(jget(tab, "context")));
                json_object_set_new(info.get(), "type", json_string("page"));
                for (const char* key : {"url", "title", "browserContextId"})
                    if (jhas(tab, key))
                        json_object_set_new(info.get(), key, json_deep_copy(jget(tab, key)));
                json_array_append_new(infos, info.release());
            }
            json_object_set_new(result.get(), "targetInfos", infos);
        } else if (method == "Target.attachToTarget") {
            result = parse_json("{\"sessionId\":\"synthetic-session\"}");
        } else if (method == "Runtime.evaluate" || method == "script.evaluate") {
            json_t* params = jget(request, "params");
            if (!json_is_true(jget(params, "awaitPromise")))
                throw std::runtime_error("Live storage evaluation must await async results");
            std::string payload =
                "{\"local_storage\":[[\"session\",\"SYNTHETIC-STORAGE-VALUE\"],"
                "[\"preference\",\"synthetic\"]],"
                "\"indexeddb\":[{\"name\":\"synthetic-db\",\"version\":1,"
                "\"stores\":{\"items\":[{\"id\":1,\"value\":\"synthetic\"}]}}]}";
            result = parse_json("{\"result\":{\"type\":\"string\",\"value\":" +
                                json_string_value_escaped(payload) + "}}");
        } else if (method == "Network.getCookies") {
            Json params = parse_json(dump_json(jget(request, "params")));
            json_t* urls = jget(params.get(), "urls");
            if (!json_is_array(urls) || json_array_size(urls) != 1 ||
                jstr(jat(urls, 0)) != kUrl)
                throw std::runtime_error("CDP cookie retrieval must be URL-scoped");
            result = parse_json("{}");
            json_object_set_new(result.get(), "cookies",
                                has_records ? json_deep_copy(records.get())
                                            : json_deep_copy(parse_json("[]").get()));
        } else if (method == "browsingContext.navigate") {
            result = parse_json("{\"navigation\":null}");
            json_object_set_new(result.get(), "url",
                                json_deep_copy(jget(jget(request, "params"), "url")));
        } else if (method == "storage.getCookies") {
            json_t* filter = jget(jget(request, "params"), "filter");
            if (!json_is_object(filter) || json_object_size(filter) != 2 ||
                !jhas(filter, "domain") || !jhas(filter, "path"))
                throw std::runtime_error("Unscoped cookie retrieval must never be requested");
            std::string records_text;
            if (has_records) {
                records_text = dump_json(records.get());
            } else {
                records_text =
                    "[{\"name\":\"sessionid\",\"value\":{\"type\":\"string\","
                    "\"value\":\"" + kPrivate + "\"},\"domain\":\"127.0.0.1\","
                    "\"path\":\"/\",\"secure\":false,\"httpOnly\":true,"
                    "\"sameSite\":\"lax\"}]";
            }
            Json filtered = parse_json("[]");
            Json source = parse_json(records_text);
            for (size_t i = 0; i < json_array_size(source.get()); ++i) {
                json_t* record = jat(source.get(), i);
                bool match = true;
                const char* keys[] = {"domain", "path"};
                for (const char* key : keys) {
                    json_t* expected = jget(filter, key);
                    json_t* actual = jget(record, key);
                    if (json_is_string(expected) && json_is_string(actual) &&
                        jstr(actual) != jstr(expected))
                        match = false;
                }
                if (match) json_array_append_new(filtered.get(), json_deep_copy(record));
            }
            result = parse_json("{}");
            json_object_set_new(result.get(), "cookies", filtered.release());
            json_object_set_new(result.get(), "partitionKey",
                                json_deep_copy(partition.get()));
        } else {
            throw std::runtime_error("Unexpected fixture method");
        }
        Json reply;
        if (mode == "protocol-error") {
            reply = parse_json("{\"id\":" + std::to_string(jint(jget(request, "id"))) +
                               ",\"type\":\"error\",\"error\":\"unknown error\","
                               "\"message\":" + json_string_value_escaped(kPrivate) +
                               "}");
        } else {
            reply = parse_json("{\"id\":" + std::to_string(jint(jget(request, "id"))) +
                               ",\"type\":\"success\",\"result\":{}}");
            json_object_set_new(reply.get(), "result", json_deep_copy(result.get()));
        }
        std::string payload = dump_json(reply.get());
        if (mode == "malformed") {
            send_all(connection, frame(1, "{\"private\":\"" + kPrivate));
        } else if (mode == "duplicate-keys") {
            send_all(connection, frame(1, "{\"id\":1,\"id\":1,\"result\":{}}"));
        } else if (mode == "oversized") {
            std::string header = "\x81\x7f";
            for (int i = 7; i >= 0; --i)
                header.push_back(static_cast<char>((kLimit + 1) >> (8 * i) & 0xFF));
            header.push_back('x');
            send_all(connection, header);
        } else if (mode == "binary") {
            send_all(connection, frame(2, payload));
        } else if (mode == "close") {
            send_all(connection, frame(8, std::string("\x03\xe8", 2)));
        } else if (mode == "fragmented") {
            std::string event =
                "{\"type\":\"event\",\"method\":\"synthetic.event\",\"params\":{}}";
            std::string unrelated =
                "{\"id\":999,\"type\":\"success\",\"result\":{}}";
            send_all(connection, frame(1, event) + frame(1, unrelated));
            size_t part = payload.size() / 3;
            send_all(connection, frame(1, payload.substr(0, part), false));
            send_all(connection, frame(9, "synthetic-ping"));
            send_all(connection, frame(0, payload.substr(part, part), false));
            send_all(connection, frame(0, payload.substr(part * 2)));
        } else if (mode == "partial") {
            std::string encoded = frame(1, payload);
            for (size_t offset = 0; offset < encoded.size(); offset += 997) {
                send_all(connection, encoded.substr(offset, 997));
                if (offset < 5000) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } else {
            send_all(connection, frame(1, payload));
        }
    }
};

struct LiveFixture {
    TempDir temp{"bsess-live-protocol-"};
    fs::path home = temp.path();
    fs::path runtime = home / "runtime";
    fs::path root = runtime / "bsess";
    fs::path directory = root / kInstance;
    fs::path profile = directory / "profile";
    fs::path manifest = root / (kInstance + ".json");
    Env env;
    Json state;
    pid_t sentinel = -1;
    std::string start;

    LiveFixture() {
        mkdir_path(runtime, 0700);
        mkdir_path(root, 0700);
        mkdir_path(directory, 0700);
        mkdir_path(profile, 0700);
        env = env_current();
        env["HOME"] = home.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CACHE_HOME"] = (home / "cache").string();
        sentinel = ::fork();
        if (sentinel == 0) {
            ::setsid();
            int null_fd = ::open("/dev/null", O_RDWR);
            if (null_fd >= 0) {
                ::dup2(null_fd, STDIN_FILENO);
                ::dup2(null_fd, STDOUT_FILENO);
                ::dup2(null_fd, STDERR_FILENO);
                if (null_fd > STDERR_FILENO) ::close(null_fd);
            }
            for (;;) ::pause();
        }
        start = process_identity(sentinel);
        if (start.empty())
            throw Failure(__FILE__, __LINE__, "Cannot identify owned synthetic subprocess");
        state = parse_json(
            "{\"id\":\"" + kInstance + "\",\"instance\":\"" + kInstance +
            "\",\"browser\":\"firefox\",\"uid\":" + std::to_string(::getuid()) +
            ",\"pid\":" + std::to_string(sentinel) +
            ",\"owner_pid\":" + std::to_string(sentinel) +
            ",\"owner_start\":\"" + start + "\",\"process_start\":\"" + start +
            "\",\"websocket\":\"ws://127.0.0.1:1/synthetic\"}");
        write_state();
    }

    ~LiveFixture() {
        if (sentinel > 0) {
            ::kill(sentinel, SIGTERM);
            int status = 0;
            ::waitpid(sentinel, &status, 0);
        }
    }

    void write_state() {
        write_file(manifest, dump_json(state.get()), 0600);
    }

    void set_state(const std::string& key, json_t* value) {
        json_object_set_new(state.get(), key.c_str(), value);
        write_state();
    }

    void set_state(const std::string& key, const std::string& value) {
        set_state(key, json_string(value.c_str()));
    }

    RunResult command(const std::vector<std::string>& args, int code = 0,
                      const Env* env_override = nullptr) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        argv.insert(argv.end(), {"--format", "json"});
        RunResult result = run(argv, env_override ? *env_override : env, 5000);
        CHECK_NOT_CONTAINS(result.err, kPrivate);
        if (result.code != code)
            throw Failure(__FILE__, __LINE__,
                          "unexpected CLI status " + std::to_string(result.code) +
                              " expected " + std::to_string(code) + " err=" + result.err +
                              " out=" + result.out.substr(0, 200));
        if (code) CHECK_EQ(result.out, std::string());
        return result;
    }

    RunResult tabs(const std::vector<std::string>& args = {}, int code = 0) {
        bool has_timeout = false;
        for (const auto& arg : args)
            if (arg == "--timeout-ms") has_timeout = true;
        std::vector<std::string> full = {"tabs", "-b", "firefox", "--instance", kInstance};
        if (!has_timeout) full.insert(full.end(), {"--timeout-ms", "1000"});
        full.insert(full.end(), args.begin(), args.end());
        return command(full, code);
    }

    Json decoded(const RunResult& result) { return parse_json(result.out); }

    static std::string binding(const std::string* context = nullptr,
                               const std::string* url = nullptr,
                               const std::string* title = nullptr,
                               const std::string* user_context = nullptr,
                               bool omit_title = false, bool omit_user_context = false) {
        Json object = parse_json(
            "{\"context\":\"synthetic-tab\",\"url\":\"http://127.0.0.1/synthetic\","
            "\"title\":\"Synthetic fixture\",\"userContext\":\"default\"}");
        if (context) json_object_set_new(object.get(), "context", json_string(context->c_str()));
        if (url) json_object_set_new(object.get(), "url", json_string(url->c_str()));
        if (title) json_object_set_new(object.get(), "title", json_string(title->c_str()));
        if (user_context)
            json_object_set_new(object.get(), "userContext", json_string(user_context->c_str()));
        if (omit_title) json_object_del(object.get(), "title");
        if (omit_user_context) json_object_del(object.get(), "userContext");
        return dump_json(object.get());
    }

    static std::vector<std::string> cookie_methods(WebSocketFixture& fixture) {
        std::vector<std::string> result;
        for (const auto& method : fixture.methods)
            if (method == "storage.getCookies" || method == "Network.getCookies")
                result.push_back(method);
        return result;
    }

    Env fake_driver_environment(const std::string& mode, const std::string& websocket) {
        Env result = env;
        result["BSESS_GECKODRIVER_BINARY"] = self_path();
        result["BSESS_FAKE_DRIVER"] = "1";
        result["BSESS_FIREFOX_BINARY"] = self_path();
        result["BSESS_TEST_HTTP_MODE"] = mode;
        result["BSESS_TEST_WEBSOCKET"] = websocket;
        return result;
    }
};

int run_fake_driver(int argc, char** argv) {
    std::string mode = env_get(env_current(), "BSESS_TEST_HTTP_MODE", "normal");
    int port = 0;
    for (int i = 2; i + 1 < argc; ++i)
        if (std::string(argv[i]) == "--port") port = std::atoi(argv[i + 1]);
    std::string websocket = env_get(env_current(), "BSESS_TEST_WEBSOCKET");
    auto handler = [&](const HttpRequest& request) -> HttpResponse {
        HttpResponse response;
        if (request.method == "GET") {
            response.body = "{\"value\":{\"ready\":true}}";
            return response;
        }
        Json body = parse_json(request.body);
        json_t* expected = jget(jget(body.get(), "capabilities"), "alwaysMatch");
        if (!json_is_true(jget(expected, "webSocketUrl"))) {
            response.status = 400;
            response.body = "{\"value\":{\"error\":\"invalid argument\"}}";
            return response;
        }
        if (mode == "malformed") {
            response.body = "{\"private\":\"SYNTHETIC-PRIVATE-MARKER";
        } else if (mode == "error") {
            response.status = 500;
            response.body =
                "{\"value\":{\"error\":\"session not created\","
                "\"message\":\"SYNTHETIC-PRIVATE-MARKER\"}}";
        } else {
            Json caps = parse_json(
                "{\"browserName\":\"firefox\",\"browserVersion\":\"synthetic\","
                "\"moz:processID\":" + std::to_string(::getpid()) +
                ",\"webSocketUrl\":" + json_string_value_escaped(websocket) +
                ",\"padding\":\"" + std::string(24000, 'x') + "\"}");
            Json value = parse_json(
                "{\"sessionId\":\"synthetic-driver-session\",\"capabilities\":{}}");
            json_object_set_new(value.get(), "capabilities", caps.release());
            Json response_value = parse_json("{}");
            json_object_set_new(response_value.get(), "value", value.release());
            response.body = dump_json(response_value.get());
        }
        return response;
    };
    HttpServer* server = new HttpServer(handler, port);
    (void)server;
    // Wait forever until killed; HttpServer destructor only on exit.
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(60));
    return 0;
}

}  // namespace

TEST(live_protocol, browser_and_profile_scope) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    for (const std::string& selection : {kInstance, f.profile.string()}) {
        CHECK_EQ(json_array_size(f.decoded(f.tabs({"--profile", selection})).get()),
                 static_cast<size_t>(1));
    }
    int accepted = fixture.connections;
    for (const std::string& selection :
         {std::string("unrelated-id"), (f.home / "unrelated-profile").string()}) {
        f.tabs({"--profile", selection}, 2);
    }
    f.command({"tabs", "-b", "chrome", "--instance", kInstance}, 2);
    CHECK_EQ(fixture.connections, accepted);
}

TEST(live_protocol, private_paths_and_manifest_identity) {
    LiveFixture f;
    for (const auto& [field, value, code] :
         std::vector<std::tuple<std::string, std::string, int>>{
             {"instance", std::string(32, 'b'), 5},
             {"browser", std::string("not-a-browser"), 5},
             {"uid", std::to_string(::getuid() + 1), 5}}) {
        Json old = parse_json(dump_json(jget(f.state.get(), field.c_str())));
        f.set_state(field, field == "uid" ? json_integer(std::stoll(value)) : json_string(value.c_str()));
        f.tabs({}, code);
        f.set_state(field, old.release());
    }
    chmod_path(f.manifest, 0644);
    f.tabs({}, 5);
    chmod_path(f.manifest, 0600);
    chmod_path(f.directory, 0755);
    f.tabs({}, 3);
    chmod_path(f.directory, 0700);
    chmod_path(f.runtime, 0755);
    f.tabs({}, 5);
    chmod_path(f.runtime, 0700);
}

TEST(live_protocol, symlink_manifest_is_not_followed) {
    LiveFixture f;
    fs::path target = f.home / "synthetic-state.json";
    std::error_code error;
    fs::rename(f.manifest, target, error);
    CHECK(!error);
    symlink_path(target, f.manifest);
    f.tabs({}, 5);
    CHECK(path_is_file(target));
}

TEST(live_protocol, arbitrary_endpoints_are_refused) {
    LiveFixture f;
    for (const std::string endpoint :
         {"ws://192.0.2.1:9/synthetic", "wss://127.0.0.1:9/synthetic",
          "ws://localhost:9/synthetic", "ws://user@127.0.0.1:9/synthetic",
          "http://127.0.0.1:9/synthetic"}) {
        f.set_state("websocket", endpoint);
        f.tabs({}, 5);
    }
    f.command({"tabs", "-b", "firefox", "--backend", "live", "--instance",
               "ws://127.0.0.1:9/synthetic"}, 2);
}

TEST(live_protocol, invalid_ownership_refuses_stop_without_cleanup) {
    LiveFixture f;
    fs::path marker = f.profile / "synthetic-file";
    write_file(marker, "synthetic only");
    for (const std::string key : {"owner_start", "process_start"}) {
        Json original = parse_json(dump_json(jget(f.state.get(), key.c_str())));
        f.set_state(key, std::string("0"));
        f.command({"browser", "stop", "--instance", kInstance}, 3);
        CHECK(path_is_file(marker));
        CHECK(process_identity(f.sentinel) == f.start);
        f.set_state(key, original.release());
    }
}

TEST(live_protocol, protocol_errors_do_not_echo_server_data) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    for (const std::string mode :
         {"protocol-error", "malformed", "duplicate-keys", "binary", "close", "oversized"}) {
        fixture.configure(&mode);
        f.tabs({}, 8);
    }
}

TEST(live_protocol, bad_websocket_handshake_is_refused) {
    LiveFixture f;
    WebSocketFixture fixture("bad-handshake");
    f.set_state("websocket", fixture.url);
    fixture.start();
    f.tabs({}, 8);
    CHECK(fixture.methods.empty());
}

TEST(live_protocol, chrome_version_handshake_refuses_wrong_browser) {
    LiveFixture f;
    WebSocketFixture fixture("wrong-browser");
    f.set_state("browser", std::string("chrome"));
    f.set_state("websocket", fixture.url);
    fixture.start();
    f.command({"tabs", "-b", "chrome", "--instance", kInstance}, 4);
    CHECK(fixture.methods == (std::vector<std::string>{"Browser.getVersion"}));
}

TEST(live_protocol, large_response_partial_io) {
    LiveFixture f;
    WebSocketFixture fixture("partial");
    f.set_state("websocket", fixture.url);
    fixture.start();
    Json tabs = f.decoded(f.tabs());
    CHECK_EQ(json_array_size(tabs.get()), static_cast<size_t>(1));
    CHECK_GT(jfield(jat(tabs.get(), 0), "title").size(), static_cast<size_t>(16384));
    CHECK_EQ(jfield(jat(tabs.get(), 0), "context"), std::string("default"));
}

TEST(live_protocol, fragmented_text_ping_and_events) {
    LiveFixture f;
    WebSocketFixture fixture("fragmented");
    f.set_state("websocket", fixture.url);
    fixture.start();
    Json tabs = f.decoded(f.tabs());
    CHECK_GT(jfield(jat(tabs.get(), 0), "title").size(), static_cast<size_t>(16384));
    CHECK_GE(fixture.pongs, 1);
}

TEST(live_protocol, timeout_is_bounded) {
    LiveFixture f;
    WebSocketFixture fixture("hold");
    f.set_state("websocket", fixture.url);
    fixture.start();
    int64_t before = monotonic_ms();
    f.tabs({"--timeout-ms", "60"}, 6);
    CHECK_LT(monotonic_ms() - before, static_cast<int64_t>(2000));
}

TEST(live_protocol, interrupt_is_bounded) {
    LiveFixture f;
    WebSocketFixture fixture("hold");
    f.set_state("websocket", fixture.url);
    fixture.start();
    Process process = Process::spawn(
        {binary_path(), "tabs", "-b", "firefox", "--instance", kInstance, "--format",
         "json", "--timeout-ms", "3000"},
        &f.env, "", true);
    wait_until([&]() { return fixture.request_seen.load(); }, 2000, "fixture request");
    process.send_signal(SIGINT);
    RunResult result = process.communicate("", 2000);
    CHECK_EQ(result.code, 6);
    CHECK_EQ(result.out, std::string());
    CHECK_NOT_CONTAINS(result.err, kPrivate);
}

TEST(live_protocol, scoped_cookies_and_diagnostic_privacy) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    std::string caps = "{\"browserName\":\"firefox\",\"browserVersion\":\"synthetic\","
                       "\"webSocketUrl\":" + json_string_value_escaped(fixture.url) +
                       ",\"moz:profile\":" + json_string_value_escaped(f.profile.string()) +
                       "}";
    f.set_state("capabilities", parse_json(caps).release());
    fixture.start();
    std::vector<std::string> flags = {"-b", "firefox", "--instance", kInstance, "--url",
                                      kUrl, "--context", "default", "-ac"};
    Json report = f.decoded(f.command(flags));
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    json_t* cookie = jat(jget(report.get(), "cookies"), 0);
    CHECK_EQ(jfield(cookie, "value"), kPrivate);
    CHECK_EQ(jfield(cookie, "context"), std::string("default"));
    CHECK(jbool(jget(cookie, "http_only")));
    CHECK(jbool(jget(cookie, "session_only")));
    std::vector<std::string> redact_args = flags;
    redact_args.push_back("--redact");
    RunResult redacted = f.command(redact_args);
    CHECK_NOT_CONTAINS(redacted.out, kPrivate);
    RunResult doctor = f.command({"doctor", "-b", "firefox", "--instance", kInstance});
    CHECK_NOT_CONTAINS(doctor.out, kPrivate);
    CHECK_NOT_CONTAINS(doctor.out, f.profile.string());
}

TEST(live_protocol, ux_live_metadata_commands_do_not_request_cookies) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    Json tabs = f.decoded(f.command({"tabs", "--instance", kInstance}));
    CHECK_EQ(jfield(jat(tabs.get(), 0), "id"), std::string("synthetic-tab"));
    Json urls = f.decoded(f.command({"urls", "--instance", kInstance}));
    CHECK_EQ(json_array_size(urls.get()), static_cast<size_t>(1));
    CHECK_EQ(jstr(jat(urls.get(), 0)), kUrl);
    Json selected = f.decoded(
        f.command({"urls", "--instance", kInstance, "--tab", "synthetic-tab"}));
    CHECK_EQ(jstr(jat(selected.get(), 0)), kUrl);
    std::set<std::string> methods(fixture.methods.begin(), fixture.methods.end());
    CHECK(methods == (std::set<std::string>{"browsingContext.getTree"}));
}

TEST(live_protocol, live_opaque_colon_ids_are_not_offline_short_refs) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    for (const std::string identifier : {"1:1", "opaque:tab:7", "0:00"}) {
        std::string context = identifier;
        std::string snapshots = "[[{" + LiveFixture::binding(&context) + "}]]";
        // binding returns object; wrap properly
        snapshots = "[[" + LiveFixture::binding(&context) + "]]";
        fixture.configure(nullptr, nullptr, nullptr, &snapshots, true);
        Json tabs = f.decoded(f.tabs());
        CHECK_EQ(jfield(jat(tabs.get(), 0), "id"), identifier);
        CHECK_EQ(jfield(jat(tabs.get(), 0), "generation"), kInstance);
        Json urls = f.decoded(f.command({"urls", "--instance", kInstance, "--tab", identifier}));
        CHECK_EQ(jstr(jat(urls.get(), 0)), kUrl);
        Json report = f.decoded(
            f.command({"cookies", "--instance", kInstance, "--tab", identifier}));
        CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
        CHECK_EQ(jfield(jget(report.get(), "source"), "tab"), identifier);
        CHECK(!LiveFixture::cookie_methods(fixture).empty());
    }
}

TEST(live_protocol, formal_id_duplicates_are_ambiguous_before_url_filter) {
    LiveFixture f;
    std::string other_url = kUrl + "?other=1";
    std::string snapshots =
        "[[" + LiveFixture::binding() + "," + LiveFixture::binding(nullptr, &other_url) + "]]";
    WebSocketFixture fixture("normal", nullptr, nullptr, &snapshots);
    f.set_state("websocket", fixture.url);
    fixture.start();
    f.command(std::vector<std::string>{"cookies", "--instance", kInstance, "--tab",
                                       "synthetic-tab", "--url", kUrl}, 3);
    CHECK(LiveFixture::cookie_methods(fixture).empty());
}

TEST(live_protocol, pre_cookie_scope_changes_make_no_cookie_rpc) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    std::string fragment = kUrl + "#fragment";
    std::string query = kUrl + "?query=1";
    std::string other_context = "other";
    std::vector<std::pair<const char*, const char*>> changes = {
        {"url", fragment.c_str()}, {"url", query.c_str()},
        {"userContext", other_context.c_str()}};
    for (const auto& [key, raw_value] : changes) {
        std::string value = raw_value;
        std::string snapshots;
        if (std::string(key) == "url")
            snapshots = "[[" + LiveFixture::binding() + "],[" +
                        LiveFixture::binding(nullptr, &value) + "]]";
        else
            snapshots = "[[" + LiveFixture::binding() + "],[" +
                        LiveFixture::binding(nullptr, nullptr, nullptr, &value) + "]]";
        fixture.configure(nullptr, nullptr, nullptr, &snapshots, true);
        f.command({"cookies", "--instance", kInstance, "--tab", "synthetic-tab"}, 3);
        CHECK(LiveFixture::cookie_methods(fixture).empty());
        CHECK_EQ(fixture.tab_reads, static_cast<size_t>(2));
    }
}

TEST(live_protocol, pre_cookie_duplicate_ids_make_no_cookie_rpc) {
    LiveFixture f;
    std::string other_url = kUrl + "?other=1";
    std::string snapshots =
        "[[" + LiveFixture::binding() + "],[" +
        LiveFixture::binding(nullptr, &other_url) + "," + LiveFixture::binding() + "]]";
    WebSocketFixture fixture("normal", nullptr, nullptr, &snapshots);
    f.set_state("websocket", fixture.url);
    fixture.start();
    f.command({"cookies", "--instance", kInstance, "--tab", "synthetic-tab"}, 2);
    CHECK(LiveFixture::cookie_methods(fixture).empty());
}

TEST(live_protocol, post_cookie_changes_or_duplicates_discard_all_values) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    struct Case {
        std::string label;
        std::string after;
    };
    std::string changed_fragment = kUrl + "#changed";
    std::string changed_query = kUrl + "?changed=1";
    std::string changed_context = "other";
    std::string other_url = kUrl + "/other";
    std::vector<Case> cases = {
        {"fragment", "[" + LiveFixture::binding(nullptr, &changed_fragment) + "]"},
        {"query", "[" + LiveFixture::binding(nullptr, &changed_query) + "]"},
        {"context", "[" + LiveFixture::binding(nullptr, nullptr, nullptr, &changed_context) + "]"},
        {"removed", "[]"},
        {"duplicate", "[" + LiveFixture::binding() + "," + LiveFixture::binding() + "]"},
        {"duplicate with different URL",
         "[" + LiveFixture::binding() + "," + LiveFixture::binding(nullptr, &other_url) + "]"}};
    for (const auto& item : cases) {
        std::string snapshots =
            "[[" + LiveFixture::binding() + "],[" + LiveFixture::binding() + "]," +
            item.after + "]";
        fixture.configure(nullptr, nullptr, nullptr, &snapshots, true);
        f.command({"cookies", "--instance", kInstance, "--tab", "synthetic-tab"}, 6);
        CHECK(!LiveFixture::cookie_methods(fixture).empty());
        CHECK_EQ(fixture.tab_reads, static_cast<size_t>(3));
    }
}

TEST(live_protocol, title_only_change_preserves_binding_and_wire_cookie_metadata) {
    LiveFixture f;
    std::string records =
        "[{\"name\":\"sessionid\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"},"
        "\"expiry\":null}]";
    std::string partition =
        "{\"userContext\":\"default\",\"future\":{\"nested\":[null,false,3]}}";
    std::string reloaded = "Reloaded title";
    std::string another = "Another title";
    std::string snapshots =
        "[[" + LiveFixture::binding() + "],[" +
        LiveFixture::binding(nullptr, nullptr, &reloaded) + "],[" +
        LiveFixture::binding(nullptr, nullptr, &another) + "]]";
    WebSocketFixture fixture("normal", &records, &partition, &snapshots);
    f.set_state("websocket", fixture.url);
    fixture.start();
    Json selected = f.decoded(
        f.command({"cookies", "--instance", kInstance, "--tab", "synthetic-tab"}));
    fixture.shutdown();
    WebSocketFixture explicit_fixture("normal", &records, &partition);
    f.set_state("websocket", explicit_fixture.url);
    explicit_fixture.start();
    Json explicit_report = f.decoded(
        f.command({"cookies", kUrl, "--instance", kInstance, "--context", "default"}));
    for (json_t* report : {selected.get(), explicit_report.get()}) {
        json_object_del(report, "timings_ms");
        json_object_del(report, "process_usage");
        json_object_del(jget(report, "source"), "timing_ms");
    }
    CHECK_JSON_EQ(selected.get(), explicit_report.get());
    auto selected_keys = keys_of_json(jat(jget(selected.get(), "cookies"), 0));
    auto explicit_keys = keys_of_json(jat(jget(explicit_report.get(), "cookies"), 0));
    CHECK(selected_keys == explicit_keys);
    CHECK_JSON_EQ(jget(jat(jget(selected.get(), "cookies"), 0), "partition"),
                  parse_json(partition).get());
    CHECK(json_is_null(jget(jat(jget(selected.get(), "cookies"), 0), "expires")));
}

TEST(live_protocol, live_metadata_listing_preserves_unknown_and_known_empty_fields) {
    LiveFixture f;
    std::string empty_first_url;
    std::string unknown = LiveFixture::binding(nullptr, &empty_first_url, nullptr, nullptr, true, true);
    std::string second_context = "second:opaque";
    std::string empty_title;
    std::string empty_context;
    std::string snapshots =
        "[[" + unknown + "," +
        LiveFixture::binding(&second_context, nullptr, &empty_title, &empty_context) +
        "]]";
    WebSocketFixture fixture("normal", nullptr, nullptr, &snapshots);
    f.set_state("websocket", fixture.url);
    fixture.start();
    Json tabs = f.decoded(f.tabs());
    CHECK_EQ(json_array_size(tabs.get()), static_cast<size_t>(2));
    json_t* first = jat(tabs.get(), 0);
    json_t* second = jat(tabs.get(), 1);
    CHECK_EQ(jfield(first, "id"), std::string("synthetic-tab"));
    CHECK_EQ(jfield(first, "url"), std::string(""));
    CHECK(json_is_null(jget(first, "title")));
    CHECK(json_is_null(jget(first, "context")));
    CHECK_EQ(jfield(second, "id"), second_context);
    CHECK_EQ(jfield(second, "url"), kUrl);
    CHECK_EQ(jfield(second, "title"), std::string(""));
    CHECK_EQ(jfield(second, "context"), std::string(""));
    auto keys = keys_of_json(first);
    std::vector<std::string> expected = {"id", "url", "generation", "title", "context"};
    CHECK(keys == expected);
    CHECK(LiveFixture::cookie_methods(fixture).empty());
}

TEST(live_protocol, cdp_pre_mismatch_and_post_duplicate_are_atomic) {
    LiveFixture f;
    std::string records =
        "[{\"name\":\"sessionid\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"value\":\"" + kPrivate + "\",\"session\":true,\"secure\":false}]";
    WebSocketFixture fixture("normal", &records);
    f.set_state("browser", std::string("chrome"));
    f.set_state("websocket", fixture.url);
    fixture.start();
    std::string changed_fragment = kUrl + "#changed";
    std::string changed_query = kUrl + "?changed=1";
    struct Case {
        std::string label;
        std::string snapshots;
        int code;
        bool acquired;
    };
    std::vector<Case> cases = {
        {"pre URL",
         "[[" + LiveFixture::binding() + "],[" +
             LiveFixture::binding(nullptr, &changed_fragment) + "]]",
         3, false},
        {"post URL",
         "[[" + LiveFixture::binding() + "],[" + LiveFixture::binding() + "],[" +
             LiveFixture::binding(nullptr, &changed_query) + "]]",
         6, true},
        {"post duplicate",
         "[[" + LiveFixture::binding() + "],[" + LiveFixture::binding() + "],[" +
             LiveFixture::binding() + "," + LiveFixture::binding() + "]]",
         6, true}};
    for (const auto& item : cases) {
        fixture.configure(nullptr, nullptr, nullptr, &item.snapshots, true);
        f.command({"cookies", "-b", "chrome", "--instance", kInstance, "--tab",
                   "synthetic-tab"}, item.code);
        auto methods = LiveFixture::cookie_methods(fixture);
        CHECK_EQ(!methods.empty(), item.acquired);
        for (const auto& method : methods)
            CHECK_EQ(method, std::string("Network.getCookies"));
        bool attached = std::find(fixture.methods.begin(), fixture.methods.end(),
                                  "Target.attachToTarget") != fixture.methods.end();
        CHECK_EQ(attached, item.acquired);
    }
}

TEST(live_protocol, unknown_context_and_known_empty_context_are_distinct) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    std::string unknown = LiveFixture::binding(nullptr, nullptr, nullptr, nullptr, false, true);
    std::string empty;
    std::string known_empty = LiveFixture::binding(nullptr, nullptr, nullptr, &empty);
    std::vector<std::pair<std::string, std::string>> pairs = {
        {unknown, known_empty}, {known_empty, unknown}};
    for (const auto& [before, after] : pairs) {
        std::string snapshots =
            "[[" + before + "],[" + before + "],[" + after + "]]";
        fixture.configure(nullptr, nullptr, nullptr, &snapshots, true);
        Json listing = f.decoded(f.tabs());
        Json expected = parse_json(before);
        CHECK_EQ(jfield(jat(listing.get(), 0), "context"),
                 jhas(expected.get(), "userContext") ? jstr(jget(expected.get(), "userContext"))
                                                    : std::string());
        fixture.tab_reads = 0;
        f.command({"cookies", "--instance", kInstance, "--tab", "synthetic-tab"}, 6);
        CHECK(!LiveFixture::cookie_methods(fixture).empty());
    }
}

TEST(live_protocol, pre_cookie_unknown_empty_context_change_is_not_a_wildcard) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    std::string null_value = "null";
    std::string empty;
    // Build explicit bindings with null and empty userContext.
    auto binding_null = []() {
        return R"({"context":"synthetic-tab","url":"http://127.0.0.1/synthetic","title":"Synthetic fixture","userContext":null})";
    };
    auto binding_empty = []() {
        return R"({"context":"synthetic-tab","url":"http://127.0.0.1/synthetic","title":"Synthetic fixture","userContext":""})";
    };
    for (const auto& [before, after] :
         std::vector<std::pair<std::string, std::string>>{
             {binding_null(), binding_empty()}, {binding_empty(), binding_null()}}) {
        std::string snapshots = "[[" + before + "],[" + after + "]]";
        fixture.configure(nullptr, nullptr, nullptr, &snapshots, true);
        f.command({"cookies", "--instance", kInstance, "--tab", "synthetic-tab"}, 3);
        CHECK(LiveFixture::cookie_methods(fixture).empty());
    }
}

TEST(live_protocol, picker_duplicate_revalidation_refuses_before_cookie_rpc) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    std::string other_url = kUrl + "/other";
    std::vector<std::string> refreshed = {
        "[" + LiveFixture::binding() + "," + LiveFixture::binding() + "]",
        "[" + LiveFixture::binding(nullptr, &other_url) + "," +
            LiveFixture::binding() + "]"};
    for (const auto& after : refreshed) {
        std::string snapshots = "[[" + LiveFixture::binding() + "]," + after + "]";
        fixture.configure(nullptr, nullptr, nullptr, &snapshots, true);
        PtyPair pair = open_pty(24, 32, false);
        std::string executable = binary_path();
        std::vector<std::string> argv = {
            executable, "cookies", "--instance", kInstance, "--pick", "--json"};
        PreparedEnv prepared = prepare_env(&f.env);
        std::vector<char*> pointers;
        for (auto& arg : argv) pointers.push_back(arg.data());
        pointers.push_back(nullptr);
        int output_pipe[2];
        ::pipe(output_pipe);
        pid_t pid = ::fork();
        if (pid == 0) {
            ::setsid();
            ::dup2(pair.slave, STDIN_FILENO);
            ::dup2(pair.slave, STDERR_FILENO);
            ::dup2(output_pipe[1], STDOUT_FILENO);
            ::close(output_pipe[0]);
            ::close(output_pipe[1]);
            ::close(pair.master);
            ::close(pair.slave);
            ::execve(executable.c_str(), pointers.data(), prepared.pointers.data());
            ::_exit(127);
        }
        ::close(output_pipe[1]);
        ::close(pair.slave);
        std::string terminal;
        int64_t deadline = monotonic_ms() + 5000;
        while (terminal.find("Number (") == std::string::npos && monotonic_ms() < deadline) {
            struct pollfd entry {pair.master, POLLIN, 0};
            if (::poll(&entry, 1, 20) > 0) {
                char buffer[4096];
                ssize_t got = ::read(pair.master, buffer, sizeof buffer);
                if (got > 0) terminal.append(buffer, static_cast<size_t>(got));
            }
        }
        ssize_t ignored = ::write(pair.master, "1\n", 2);
        (void)ignored;
        int status = 0;
        int64_t end = monotonic_ms() + 5000;
        while (monotonic_ms() < end) {
            pid_t result = ::waitpid(pid, &status, WNOHANG);
            if (result == pid) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        ::close(pair.master);
        std::string output;
        char buffer[4096];
        for (;;) {
            ssize_t got = ::read(output_pipe[0], buffer, sizeof buffer);
            if (got <= 0) break;
            output.append(buffer, static_cast<size_t>(got));
        }
        ::close(output_pipe[0]);
        CHECK_EQ(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 3);
        CHECK_EQ(output, std::string());
        CHECK_NOT_CONTAINS(terminal, kPrivate);
        CHECK(LiveFixture::cookie_methods(fixture).empty());
    }
}

TEST(live_protocol, bidi_expiry_unknown_encoding_and_literal_secure) {
    LiveFixture f;
    std::string records =
        "[{\"name\":\"absent\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"lax\","
        "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"}},"
        "{\"name\":\"null\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"lax\","
        "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"},\"expiry\":null},"
        "{\"name\":\"text\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"lax\","
        "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"},\"expiry\":\"unknown\"},"
        "{\"name\":\"fractional\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"lax\","
        "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"},\"expiry\":4102444800.25},"
        "{\"name\":\"expired\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"lax\","
        "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"},\"expiry\":1},"
        "{\"name\":\"secure_true\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\","
        "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"}},"
        "{\"name\":\"secure_integer\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":1,\"httpOnly\":true,\"sameSite\":\"lax\","
        "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"}},"
        "{\"name\":\"encoded\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"lax\","
        "\"value\":{\"type\":\"base64\",\"value\":\"U1lOVEhFVElD\"}}]";
    std::string partition =
        "{\"userContext\":\"default\",\"sourceOrigin\":\"https://top.test\","
        "\"future\":{\"nested\":[null,false,3]}}";
    WebSocketFixture fixture("normal", &records, &partition);
    f.set_state("websocket", fixture.url);
    fixture.start();
    Json report = f.decoded(f.command({"cookies", kUrl, "--instance", kInstance, "--json"}));
    std::map<std::string, json_t*> cookies;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(report.get(), "cookies"), i);
        cookies[jfield(cookie, "name")] = cookie;
    }
    std::set<std::string> names;
    for (const auto& [name, _] : cookies) names.insert(name);
    CHECK(names == (std::set<std::string>{"absent", "null", "text", "fractional",
                                          "secure_integer", "encoded"}));
    CHECK(jbool(jget(cookies["absent"], "session_only")));
    CHECK(json_is_null(jget(cookies["null"], "session_only")));
    CHECK(json_is_null(jget(cookies["text"], "session_only")));
    CHECK_EQ(jfield(cookies["text"], "expires"), std::string("unknown"));
    CHECK(!jbool(jget(cookies["fractional"], "session_only")));
    CHECK_EQ(jdouble(jget(cookies["fractional"], "expires")), 4102444800.25);
    CHECK_EQ(jint(jget(cookies["secure_integer"], "secure")), static_cast<int64_t>(1));
    json_t* encoded = cookies["encoded"];
    CHECK(json_is_null(jget(encoded, "value")));
    CHECK_JSON_EQ(jget(encoded, "protocol_value"),
                  jget(jat(parse_json(records).get(), 7), "value"));
    CHECK_EQ(jfield(encoded, "value_encoding"), std::string("base64"));
    CHECK_EQ(jfield(encoded, "value_status"),
             std::string("unsupported-encoding; raw protocol value retained"));
    for (const auto& [name, cookie] : cookies) {
        CHECK_JSON_EQ(jget(cookie, "partition"), parse_json(partition).get());
        CHECK_EQ(jfield(cookie, "context"), std::string("default"));
        CHECK(json_is_null(jget(cookie, "origin_attributes")));
        CHECK(jbool(jget(cookie, "host_only")));
    }
}

TEST(live_protocol, live_required_metadata_errors_are_atomic) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    for (const std::string field : {"name", "domain", "path"}) {
        for (const std::string invalid : {"null", "3"}) {
            Json record = parse_json(
                "{\"name\":\"sessionid\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
                "\"value\":{\"type\":\"string\",\"value\":\"" + kPrivate + "\"}}");
            json_object_set_new(record.get(), field.c_str(), parse_json(invalid).release());
            std::string records = "[" + dump_json(record.get()) + "]";
            fixture.configure(nullptr, &records, nullptr, nullptr, true);
            f.command({"cookies", kUrl, "--instance", kInstance}, 8);
        }
    }
}

TEST(live_protocol, cdp_literal_session_partition_and_unknown_expiry) {
    LiveFixture f;
    std::string records =
        "[{\"name\":\"session\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"Strict\","
        "\"value\":\"" + kPrivate + "\",\"session\":true,\"expires\":1},"
        "{\"name\":\"not_literal\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"Strict\","
        "\"value\":\"" + kPrivate + "\",\"session\":1,\"expires\":1},"
        "{\"name\":\"unknown\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"Strict\","
        "\"value\":\"" + kPrivate + "\",\"expires\":null},"
        "{\"name\":\"future\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"Strict\","
        "\"value\":\"" + kPrivate + "\",\"session\":false,\"expires\":4102444800.5,"
        "\"partitionKey\":{\"topLevelSite\":\"https://top.test\","
        "\"hasCrossSiteAncestor\":true},\"partitionKeyOpaque\":true},"
        "{\"name\":\"expired\",\"domain\":\"127.0.0.1\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":true,\"sameSite\":\"Strict\","
        "\"value\":\"" + kPrivate + "\",\"session\":false,\"expires\":1}]";
    WebSocketFixture fixture("normal", &records);
    f.set_state("browser", std::string("chrome"));
    f.set_state("websocket", fixture.url);
    fixture.start();
    Json report = f.decoded(
        f.command({"cookies", kUrl, "-b", "chrome", "--instance", kInstance, "--json"}));
    std::map<std::string, json_t*> cookies;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(report.get(), "cookies"), i);
        cookies[jfield(cookie, "name")] = cookie;
    }
    CHECK_EQ(cookies.size(), static_cast<size_t>(3));
    CHECK(cookies.count("session") && cookies.count("unknown") && cookies.count("future"));
    CHECK(jbool(jget(cookies["session"], "session_only")));
    CHECK(json_is_null(jget(cookies["session"], "expires")));
    CHECK(json_is_null(jget(cookies["unknown"], "session_only")));
    CHECK_EQ(jfield(cookies["future"], "same_site"), std::string("Strict"));
    CHECK_EQ(jdouble(jget(cookies["future"], "expires")), 4102444800.5);
    CHECK(jbool(jget(cookies["future"], "partition_key_opaque")));
}

TEST(live_protocol, ux_live_presets_exact_name_and_unknown_expiry) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    std::vector<std::string> common = {"--instance", kInstance, "--context", "default"};
    std::vector<std::string> args = {"cookies", kUrl, "--instance", kInstance,
                                     "--context", "default", "--name", "sessionid", "--json"};
    Json report = f.decoded(f.command(args));
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    json_t* cookie = jat(jget(report.get(), "cookies"), 0);
    CHECK(json_is_null(jget(cookie, "expires")));
    CHECK(jbool(jget(cookie, "session_only")));
    Json empty = f.decoded(f.command({"cookies", kUrl, "--instance", kInstance,
                                      "--context", "default", "--name", "session"}));
    CHECK_EQ(jint(jget(empty.get(), "count")), static_cast<int64_t>(0));
    CHECK_EQ(json_array_size(jget(empty.get(), "cookies")), static_cast<size_t>(0));
    Json session = f.decoded(f.command({"session", kUrl, "--instance", kInstance,
                                        "--context", "default"}));
    CHECK_EQ(jint(jget(session.get(), "count")), static_cast<int64_t>(1));
    CHECK(json_is_array(jget(session.get(), "sessions")));
    CHECK(!jhas(session.get(), "cookies"));
    RunResult redacted = f.command({"session", kUrl, "--instance", kInstance,
                                    "--context", "default", "--redact"});
    CHECK_NOT_CONTAINS(redacted.out, kPrivate);
}

TEST(live_protocol, live_storage_localstorage_and_indexeddb) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    Json report = f.decoded(f.command({"storage", kUrl, "--instance", kInstance,
                                       "--context", "default"}));
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(3));
    CHECK_EQ(jfield(jget(report.get(), "source"), "tab"),
             std::string("synthetic-tab"));
    CHECK_EQ(jfield(jget(report.get(), "source"), "websocket_transport"),
             std::string("builtin-rfc6455"));
    std::set<std::tuple<std::string, std::string, std::string>> values;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "storage")); ++i) {
        json_t* item = jat(jget(report.get(), "storage"), i);
        values.insert({jfield(item, "area"), jfield(item, "key"),
                       dump_json(jget(item, "value"))});
    }
    CHECK(values.count({"localStorage", "session", "\"SYNTHETIC-STORAGE-VALUE\""}));
    CHECK(values.count({"indexeddb", "items#0", "{\"id\":1,\"value\":\"synthetic\"}"}));
    RunResult redacted = f.command({"storage", kUrl, "--instance", kInstance,
                                    "--context", "default", "--redact"});
    CHECK_NOT_CONTAINS(redacted.out, "SYNTHETIC-STORAGE-VALUE");
    WebSocketFixture chrome_fixture;
    f.set_state("browser", std::string("chrome"));
    f.set_state("websocket", chrome_fixture.url);
    chrome_fixture.start();
    report = f.decoded(f.command({"storage", kUrl, "-b", "chrome", "--instance", kInstance}));
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(3));
    CHECK(std::find(chrome_fixture.methods.begin(), chrome_fixture.methods.end(),
                    "Runtime.evaluate") != chrome_fixture.methods.end());
    CHECK(std::find(chrome_fixture.methods.begin(), chrome_fixture.methods.end(),
                    "Target.attachToTarget") != chrome_fixture.methods.end());
}

TEST(live_protocol, ux_live_help_completion_and_conflicts_do_not_connect) {
    LiveFixture f;
    WebSocketFixture fixture;
    f.set_state("websocket", fixture.url);
    fixture.start();
    for (const std::string command : {"tabs", "urls", "session", "cookies"})
        f.command({command, "--instance", kInstance, "--help"});
    RunResult complete = run({binary_path(), "__complete", "session", "--js"}, f.env, 5000);
    CHECK_EQ(complete.code, 0);
    CHECK(split_lines(complete.out) == (std::vector<std::string>{"--json"}));
    f.command({"cookies", kUrl, "--instance", kInstance, "-ac"}, 2);
    f.command({"session", kUrl, "--instance", kInstance, "--pick"}, 2);
    f.command({"urls", "--instance", kInstance, "-b", "chrome"}, 2);
    CHECK_EQ(fixture.connections, 0);
}

TEST(live_protocol, http_errors_cleanup_failed_launch) {
    LiveFixture f;
    auto before_list = list_dir(f.root);
    std::set<fs::path> original(before_list.begin(), before_list.end());
    for (const std::string mode : {"malformed", "error"}) {
        Env env = f.fake_driver_environment(mode, "ws://127.0.0.1:1/synthetic");
        f.command({"browser", "launch", "firefox", "--headless", "--temporary",
                   "--timeout-ms", "1500"}, 8, &env);
        auto now = list_dir(f.root);
        std::set<fs::path> current(now.begin(), now.end());
        CHECK(original == current);
    }
}

TEST(live_protocol, http_partial_response_and_managed_cleanup) {
    LiveFixture f;
    WebSocketFixture fixture;
    fixture.start();
    Env env = f.fake_driver_environment("normal", fixture.url);
    Json launched = f.decoded(f.command(
        {"browser", "launch", "firefox", "--headless", "--temporary", "--timeout-ms",
         "2000"}, 0, &env));
    std::string ident = jfield(launched.get(), "id");
    fs::path directory = f.root / ident;
    fs::path manifest = f.root / (ident + ".json");
    bool stopped = false;
    try {
        CHECK_EQ(file_mode(directory), static_cast<mode_t>(0700));
        CHECK_EQ(file_mode(manifest), static_cast<mode_t>(0600));
        Json state = parse_json(read_file(manifest));
        pid_t child = static_cast<pid_t>(jint(jget(state.get(), "pid")));
        std::string identity = process_identity(child);
        CHECK_GT(static_cast<int64_t>(path_file_size(manifest)), static_cast<int64_t>(16384));
        fs::path outside = f.home / "outside";
        mkdir_path(outside, 0700);
        fs::path marker = outside / "synthetic-keep";
        write_file(marker, "synthetic only");
        symlink_path(outside, directory / "profile/synthetic-link");
        f.command({"browser", "stop", "--instance", ident});
        stopped = true;
        CHECK(!path_exists(directory));
        CHECK(!path_exists(manifest));
        CHECK(path_is_file(marker));
        CHECK(!identity.empty());
        CHECK_NE(process_identity(child), identity);
        CHECK(fixture.methods == (std::vector<std::string>{
                                      "browsingContext.getTree",
                                      "browsingContext.navigate"}));
    } catch (...) {
        if (!stopped && path_exists(manifest))
            f.command({"browser", "stop", "--instance", ident});
        throw;
    }
}

TEST(live_protocol, failed_launch_output_stops_owned_instance) {
    LiveFixture f;
    WebSocketFixture fixture;
    fixture.start();
    Env env = f.fake_driver_environment("normal", fixture.url);
    fs::path destination = f.home / "already-exists";
    write_file(destination, "SYNTHETIC-KEEP");
    auto before_list = list_dir(f.root);
    std::set<fs::path> original(before_list.begin(), before_list.end());
    f.command({"browser", "launch", "firefox", "--headless", "--temporary", "--timeout-ms",
               "2000", "--output", destination.string()}, 7, &env);
    CHECK_EQ(read_file(destination), std::string("SYNTHETIC-KEEP"));
    auto now = list_dir(f.root);
    std::set<fs::path> current(now.begin(), now.end());
    CHECK(original == current);
}

int main(int argc, char** argv) {
    if (std::getenv("BSESS_FAKE_DRIVER"))
        return run_fake_driver(argc, argv);
    return test_main(argc, argv);
}
