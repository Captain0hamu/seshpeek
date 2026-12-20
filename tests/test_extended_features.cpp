// Synthetic P1-P3 feature tests: storage, restore, passwords, artifacts, verify, diff.
#include "harness.hpp"

using namespace bs_test;

namespace {

const std::string kUrl = "https://example.test/app/page";

uint32_t crc32c(const std::string& data) {
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char byte : data) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
    return ~crc;
}

uint32_t mask(uint32_t crc) { return ((crc >> 15) | (crc << 17)) + 0xA282EAD8u; }

std::string varint(uint64_t value) {
    std::string out;
    for (;;) {
        unsigned char byte = static_cast<unsigned char>(value & 0x7F);
        value >>= 7;
        if (value)
            out.push_back(static_cast<char>(byte | 0x80));
        else {
            out.push_back(static_cast<char>(byte));
            return out;
        }
    }
}

void append_le32(std::string& out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
}
void append_le64(std::string& out, uint64_t value) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
}
void append_le16(std::string& out, uint16_t value) {
    out.push_back(static_cast<char>(value & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
}

std::string put_record(const std::string& key, const std::string& value) {
    return std::string("\x01") + varint(key.size()) + key + varint(value.size()) + value;
}

std::string log_record(const std::string& batch, uint64_t sequence = 1, uint32_t count = 1,
                       unsigned char record_type = 1) {
    std::string payload;
    append_le64(payload, sequence);
    append_le32(payload, count);
    payload += batch;
    std::string checked(1, static_cast<char>(record_type));
    checked += payload;
    uint32_t checksum = mask(crc32c(checked));
    std::string out;
    append_le32(out, checksum);
    append_le16(out, static_cast<uint16_t>(payload.size()));
    out.push_back(static_cast<char>(record_type));
    out += payload;
    return out;
}

std::string block_bytes(const std::vector<std::pair<std::string, std::string>>& entries,
                        bool compressed = false) {
    std::string body;
    std::string previous;
    for (const auto& [key, value] : entries) {
        size_t shared = 0;
        while (shared < std::min(previous.size(), key.size()) &&
               previous[shared] == key[shared])
            ++shared;
        body += varint(shared) + varint(key.size() - shared) + varint(value.size());
        body += key.substr(shared);
        body += value;
        previous = key;
    }
    append_le32(body, 0);
    append_le32(body, 1);
    std::string contents;
    unsigned char compression = 0;
    if (compressed) {
        std::string snappy;
        if (body.size() <= 60) {
            snappy = varint(body.size());
            snappy.push_back(static_cast<char>((body.size() - 1) << 2));
            snappy += body;
        } else {
            size_t length = body.size() - 1;
            size_t count = length >= 60 ? 2 : 1;
            uint64_t value = body.size() - 1;
            std::string encoded;
            for (size_t i = 0; i < count; ++i) {
                encoded.push_back(static_cast<char>(value & 0xFF));
                value >>= 8;
            }
            snappy = varint(body.size());
            snappy.push_back(static_cast<char>((59 + count) << 2));
            snappy += encoded;
            snappy += body;
        }
        contents = snappy;
        compression = 1;
    } else {
        contents = body;
    }
    std::string raw = contents;
    raw.push_back(static_cast<char>(compression));
    uint32_t checksum = mask(crc32c(raw));
    append_le32(raw, checksum);
    return raw;
}

std::string sstable(const std::vector<std::pair<std::string, std::string>>& entries,
                    bool compressed = false) {
    std::vector<std::pair<std::string, std::string>> internal;
    for (const auto& [key, value] : entries) {
        std::string internal_key = key;
        append_le64(internal_key, (5ULL << 8) | 1);
        internal.push_back({internal_key, value});
    }
    std::string data_block = block_bytes(internal, compressed);
    std::string handle = varint(0) + varint(data_block.size());
    std::string index_key = "zz";
    append_le64(index_key, 1);
    std::string index_block = block_bytes({{index_key, handle}});
    size_t index_offset = data_block.size();
    std::string footer = varint(0) + varint(0) + varint(index_offset) +
                         varint(index_block.size());
    while (footer.size() < 40) footer.push_back('\0');
    append_le64(footer, 0xDB4775248B80FB57ULL);
    return data_block + index_block + footer;
}

std::string b64url(const std::string& data) {
    std::string encoded = base64_encode(data);
    for (char& c : encoded) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    while (!encoded.empty() && encoded.back() == '=') encoded.pop_back();
    return encoded;
}

std::string jwt(const std::string& claims) {
    std::string header = b64url("{\"alg\":\"HS256\",\"typ\":\"JWT\"}");
    std::string payload = b64url(claims);
    return header + "." + payload + ".synthetic-signature";
}

std::string pstr(const std::string& text) {
    std::string out;
    append_le32(out, static_cast<uint32_t>(text.size()));
    out += text;
    while (out.size() % 4) out.push_back('\0');
    return out;
}

std::string pstr16(const std::string& text) {
    std::string raw;
    for (unsigned char c : text) {
        raw.push_back(static_cast<char>(c));
        raw.push_back('\0');
    }
    std::string out;
    append_le32(out, static_cast<uint32_t>(raw.size() / 2));
    out += raw;
    while (out.size() % 4) out.push_back('\0');
    return out;
}

std::string i32(int32_t value) {
    std::string out;
    append_le32(out, static_cast<uint32_t>(value));
    return out;
}

struct ExtendedFixture {
    TempDir temp{"seshpeek-extended-"};
    fs::path root = temp.path();
    fs::path home = root / "home";
    fs::path runtime = root / "runtime";
    Env env;

    ExtendedFixture() {
        mkdir_path(home, 0700);
        mkdir_path(runtime, 0700);
        env = env_current();
        env["HOME"] = home.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CACHE_HOME"] = (root / "cache").string();
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
    }

    RunResult command(const std::vector<std::string>& args, int code = 0,
                      const Env* env_override = nullptr, const fs::path* cwd = nullptr) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunOptions options;
        options.env = env_override ? env_override : &env;
        options.timeout_ms = 30000;
        if (cwd) options.cwd = cwd->string();
        RunResult result = run(argv, options);
        CHECK_EQ(result.code, code);
        return result;
    }
};

}  // namespace

TEST(extended, human_renderers_and_details) {
    ExtendedFixture f;
    fs::path profile = f.root / "ff-human";
    fs::path origin = profile / "storage/default/https+++example.test";
    mkdir_p(origin / "ls", 0700);
    {
        Sqlite db(origin / "ls/data.sqlite");
        db.exec("CREATE TABLE data (key TEXT PRIMARY KEY, value BLOB, utf16 INTEGER, compressed INTEGER)");
        db.exec_bind("INSERT INTO data VALUES (?,?,?,?)",
                     {std::string("token"), std::string("synthetic-value"),
                      static_cast<int64_t>(0), static_cast<int64_t>(0)});
    }
    Env env = f.env;
    env["TERM"] = "xterm";
    std::string def = f.command({"storage", "https://example.test/", "-b", "firefox",
                                 "--profile", profile.string(), "--color", "always"}, 0, &env).out;
    std::string plain = std::regex_replace(def, std::regex("\x1b\\[[0-9;]*m"), "");
    CHECK_CONTAINS(plain, "Storage (1)");
    CHECK_CONTAINS(plain, "Origin: https://example.test");
    CHECK_CONTAINS(plain, "Key: token  Value: synthetic-value");
    CHECK_CONTAINS(def, "\x1b[1;36mOrigin");
    CHECK_NOT_CONTAINS(plain, "Source: storage/");
    std::string details =
        f.command({"storage", "https://example.test/", "-b", "firefox", "--profile",
                   profile.string(), "--details", "--color", "never"}, 0, &env).out;
    CHECK_CONTAINS(details, "Source: storage/");
    CHECK_CONTAINS(details, "Profile:");

    fs::path cp = f.root / "chrome-human";
    mkdir_path(cp, 0700);
    {
        Sqlite db(cp / "Login Data");
        db.exec("CREATE TABLE logins (origin_url TEXT, username_value TEXT, password_value BLOB, signon_realm TEXT)");
        db.exec_bind("INSERT INTO logins VALUES (?,?,?,?)",
                     {std::string("https://example.test/"), std::string("alice"),
                      std::string("plain-password"), std::string("https://example.test/")});
    }
    std::string text = f.command({"passwords", "https://example.test/", "-b", "chrome",
                                  "--profile", cp.string(), "--color", "never"}, 0, &env).out;
    CHECK_CONTAINS(text, "Username: alice");
    CHECK_CONTAINS(text, "Password: plain-password");
    CHECK_CONTAINS(text, "Decryption: plaintext");
    std::string redacted = f.command({"passwords", "https://example.test/", "-b", "chrome",
                                      "--profile", cp.string(), "--redact", "--color",
                                      "never"}, 0, &env).out;
    for (const std::string& secret : {std::string("alice"), std::string("plain-password"),
                                      cp.string()})
        CHECK_NOT_CONTAINS(redacted, secret);

    fs::path work = f.root / "work-human";
    mkdir_path(work, 0700);
    std::string token_jwt = jwt("{\"exp\":4102444800,\"sub\":\"synthetic-user\"}");
    write_file(work / ".env", "JWT_TOKEN=\"" + token_jwt + "\"\n");
    std::string artifacts =
        f.command({"artifacts", "--color", "never"}, 0, &env, &work).out;
    CHECK_CONTAINS(artifacts, "Artifact candidates (1)");
    CHECK_CONTAINS(artifacts, "Format: jwt");
    CHECK_CONTAINS(artifacts, "Score:");
    CHECK_CONTAINS(artifacts, "JWT: decoded (signature not verified)");
    std::string artifact_details =
        f.command({"artifacts", "--details", "--color", "never"}, 0, &env, &work).out;
    CHECK_CONTAINS(artifact_details, "sub: synthetic-user");

    fs::path profile_sessions = f.root / "ff-sessions";
    fs::path backup = profile_sessions / "sessionstore-backups";
    mkdir_p(backup, 0700);
    write_file(backup / "recovery.jsonlz4",
               mozlz4_compressed(
                   "{\"windows\":[{\"tabs\":[{\"entries\":[{\"url\":"
                   "\"https://example.test/session\",\"title\":\"Synthetic\"}],"
                   "\"index\":1,\"userContextId\":0}]}]}"));
    std::string sessions =
        f.command({"sessions", "-b", "firefox", "--profile", profile_sessions.string(),
                   "--color", "never"}, 0, &env).out;
    CHECK_CONTAINS(sessions, "Sessions (1)");
    CHECK_CONTAINS(sessions, "URL: https://example.test/session");
    CHECK_CONTAINS(sessions, "(saved snapshot; may be stale)");
}

TEST(extended, chrome_leveldb_storage_and_corruption) {
    ExtendedFixture f;
    fs::path profile = f.root / "chrome";
    fs::path store = profile / "Local Storage/leveldb";
    mkdir_p(store, 0700);
    std::string batch =
        put_record(std::string("_https://example.test") + '\0' + "session",
                   std::string("\x01synthetic-token")) +
        put_record(std::string("_https://example.test") + '\0' + "utf16",
                   std::string(1, '\0') + std::string("h\0e\0l\0l\0o\0", 10)) +
        put_record(std::string("_https://other.test") + '\0' + "other",
                   std::string("\x01other"));
    write_file(store / "000003.log", log_record(batch, 1, 3));
    Json report = parse_json(
        f.command({"storage", "https://example.test/", "-b", "chrome", "--profile",
                   profile.string(), "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(2));
    std::set<std::pair<std::string, std::string>> values;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "storage")); ++i) {
        json_t* item = jat(jget(report.get(), "storage"), i);
        values.insert({jfield(item, "key"), jfield(item, "value")});
    }
    CHECK(values == (std::set<std::pair<std::string, std::string>>{
                         {"session", "synthetic-token"}, {"utf16", "hello"}}));

    fs::path profile2 = f.root / "chrome2";
    fs::path idb = profile2 / "IndexedDB/https_example.test_0.indexeddb.leveldb";
    mkdir_p(idb, 0700);
    write_file(idb / "000005.ldb",
               sstable({{"record", "indexed-value"}}, true));
    report = parse_json(
        f.command({"storage", "https://example.test/", "-b", "chrome", "--profile",
                   profile2.string(), "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    json_t* item = jat(jget(report.get(), "storage"), 0);
    CHECK_EQ(jfield(item, "area"), std::string("indexeddb"));
    CHECK_EQ(jfield(item, "value"), std::string("indexed-value"));

    fs::path ext_profile = f.root / "chrome-ext";
    fs::path ext_dir = ext_profile / "Local Extension Settings/abcdefghijklmnop";
    mkdir_p(ext_dir, 0700);
    write_file(ext_dir / "000003.log",
               log_record(put_record("extension-key", std::string("\x01") + "extension-value")));
    report = parse_json(
        f.command({"storage", "-b", "chrome", "--profile", ext_profile.string(),
                   "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    item = jat(jget(report.get(), "storage"), 0);
    CHECK_EQ(jfield(item, "origin"),
             std::string("chrome-extension://abcdefghijklmnop"));
    CHECK_EQ(jfield(item, "area"), std::string("extension-storage"));
    CHECK_EQ(jfield(item, "value"), std::string("extension-value"));

    fs::path bad = f.root / "bad";
    mkdir_p(bad / "Local Storage/leveldb", 0700);
    std::string corrupted = log_record(
        put_record(std::string("_https://example.test") + '\0' + "secret",
                   std::string("\x01PRIVATE")));
    corrupted.back() ^= static_cast<char>(0xFF);
    write_file(bad / "Local Storage/leveldb/000003.log", corrupted);
    RunResult result = f.command({"storage", "https://example.test/", "-b", "chrome",
                                  "--profile", bad.string(), "--format", "json"}, 3);
    CHECK_NOT_CONTAINS(result.err + result.out, "PRIVATE");

    fs::path truncated = f.root / "truncated";
    mkdir_p(truncated / "Local Storage/leveldb", 0700);
    write_file(truncated / "Local Storage/leveldb/000003.log", std::string("\x0a", 1));
    f.command({"storage", "https://example.test/", "-b", "chrome", "--profile",
               truncated.string(), "--format", "json"}, 3);
}

TEST(extended, firefox_storage_and_recovery_with_raw_del) {
    ExtendedFixture f;
    fs::path profile = f.root / "ff";
    fs::path origin = profile / "storage/default/https+++example.test";
    mkdir_p(origin / "ls", 0700);
    {
        Sqlite db(origin / "ls/data.sqlite");
        db.exec("CREATE TABLE data (key TEXT PRIMARY KEY, value BLOB, utf16 INTEGER, compressed INTEGER)");
        db.exec_bind("INSERT INTO data VALUES (?,?,?,?)",
                     {std::string("token"), std::string("synthetic"),
                      static_cast<int64_t>(0), static_cast<int64_t>(0)});
        std::string greeting = utf16le("こんにちは");
        db.exec_bind("INSERT INTO data VALUES (?,?,?,?)",
                     {std::string("greeting"), greeting, static_cast<int64_t>(1),
                      static_cast<int64_t>(0)});
    }
    mkdir_path(origin / "idb", 0700);
    {
        Sqlite idb(origin / "idb/db.sqlite");
        idb.exec("CREATE TABLE object_data (key BLOB, data BLOB)");
        idb.exec_bind("INSERT INTO object_data VALUES (?,?)",
                      {std::string("key1"), std::string("{\"value\":1}")});
    }
    Json report = parse_json(
        f.command({"storage", "https://example.test/", "-b", "firefox", "--profile",
                   profile.string(), "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(3));
    std::set<std::tuple<std::string, std::string, std::string>> areas;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "storage")); ++i) {
        json_t* item = jat(jget(report.get(), "storage"), i);
        areas.insert({jfield(item, "area"), jfield(item, "key"), jfield(item, "value")});
    }
    CHECK(areas.count({"localStorage", "token", "synthetic"}));
    CHECK(areas.count({"localStorage", "greeting", "こんにちは"}));
    CHECK(areas.count({"indexeddb", "key1", "{\"value\":1}"}));

    fs::path backups = profile / "sessionstore-backups";
    mkdir_p(backups, 0700);
    std::string fresh =
        "{\"windows\":[{\"tabs\":[{\"entries\":[{\"url\":"
        "\"https://example.test/fresh\",\"title\":\"fresh\x7f\","
        "\"encoded\":\"\\u0000\",\"raw\":\"";
    fresh.push_back('\0');
    fresh += "\"}],\"index\":1,\"userContextId\":0}]}]}";
    std::string old = "{\"windows\":[{\"tabs\":[{\"entries\":[{\"url\":"
                      "\"https://example.test/stale\",\"title\":\"stale\"}],"
                      "\"index\":1,\"userContextId\":0}]}]}";
    write_file(backups / "recovery.jsonlz4", mozlz4_compressed(fresh));
    write_file(backups / "previous.jsonlz4", mozlz4_compressed(old));
    Json tabs = parse_json(
        f.command({"tabs", "-b", "firefox", "--profile", profile.string(),
                   "--format", "json"}).out);
    CHECK_EQ(jfield(jat(tabs.get(), 0), "url"),
             std::string("https://example.test/fresh"));
    CHECK_EQ(jfield(jat(tabs.get(), 0), "title"), std::string("fresh\x7f"));
    Json restored = parse_json(
        f.command({"sessions", "-b", "firefox", "--profile", profile.string(),
                   "--format", "json"}).out);
    CHECK_EQ(jint(jget(restored.get(), "count")), static_cast<int64_t>(1));
    CHECK_EQ(jfield(jat(jget(restored.get(), "sessions"), 0), "url"),
             std::string("https://example.test/fresh"));
}

TEST(extended, chrome_snss_session_restore) {
    ExtendedFixture f;
    fs::path profile = f.root / "chrome";
    fs::path sessions = profile / "Default/Sessions";
    mkdir_p(sessions, 0700);
    std::string nav = i32(7) + i32(0) + pstr("https://example.test/restored") +
                      pstr16("Restored") + pstr("") + i32(0);
    std::string pickle_data = i32(static_cast<int32_t>(nav.size())) + nav;
    std::string command;
    append_le16(command, static_cast<uint16_t>(pickle_data.size() + 1));
    command.push_back('\x06');
    command += pickle_data;
    write_file(sessions / "Session_1",
               std::string("SNSS") + i32(3) + command);
    Json report = parse_json(
        f.command({"sessions", "-b", "chrome", "--profile", profile.string(),
                   "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    CHECK_EQ(jfield(jat(jget(report.get(), "sessions"), 0), "url"),
             std::string("https://example.test/restored"));
    CHECK_EQ(jfield(jat(jget(report.get(), "sessions"), 0), "title"),
             std::string("Restored"));
    fs::path encrypted_profile = f.root / "chrome-encrypted";
    fs::path encrypted_sessions = encrypted_profile / "Default/Sessions";
    mkdir_p(encrypted_sessions, 0700);
    write_file(encrypted_sessions / "Session_2", std::string("SNSS") + i32(5));
    report = parse_json(
        f.command({"sessions", "-b", "chrome", "--profile",
                   encrypted_profile.string(), "--format", "json"}).out);
    CHECK(jbool(jget(jget(report.get(), "source"), "encrypted")));
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(0));
}

TEST(extended, saved_passwords_candidates_and_firefox) {
    ExtendedFixture f;
    fs::path profile = f.root / "chrome";
    mkdir_path(profile, 0700);
    {
        Sqlite db(profile / "Login Data");
        db.exec("CREATE TABLE logins (origin_url TEXT, username_value TEXT, password_value BLOB, signon_realm TEXT)");
        db.exec_bind("INSERT INTO logins VALUES (?,?,?,?)",
                     {std::string("https://example.test/"), std::string("plain-user"),
                      std::string("plain-password"), std::string("https://example.test/")});
    }
    Json report = parse_json(
        f.command({"passwords", "https://example.test/", "-b", "chrome", "--profile",
                   profile.string(), "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    json_t* record = jat(jget(report.get(), "passwords"), 0);
    CHECK_EQ(jfield(record, "password"), std::string("plain-password"));
    CHECK_EQ(jfield(record, "validation"), std::string("candidate-unverified"));

    fs::path ff = f.root / "ff";
    mkdir_path(ff, 0700);
    write_file(ff / "key4.db", "synthetic-not-a-database");
    write_file(ff / "logins.json",
               "{\"logins\":[{\"hostname\":\"https://example.test\",\"username\":"
               "\"alice\",\"password\":\"ff-secret\",\"usernameField\":\"user\","
               "\"passwordField\":\"pass\",\"encrypted\":\"\",\"guid\":\"{1}\"}]}");
    report = parse_json(
        f.command({"passwords", "https://example.test/", "-b", "firefox", "--profile",
                   ff.string(), "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    record = jat(jget(report.get(), "passwords"), 0);
    CHECK_EQ(jfield(record, "password"), std::string("ff-secret"));
    CHECK_EQ(jfield(record, "validation"), std::string("candidate-unverified"));
}

TEST(extended, chrome_peanuts_candidate_fallback) {
    ExtendedFixture f;
    std::string key = pbkdf2_sha1("peanuts", "saltysalt", 1, 16);
    std::string padded = "synthetic-peanuts-password";
    size_t pad = 16 - (padded.size() % 16);
    padded += std::string(pad, static_cast<char>(pad));
    std::string blob = "v10" + aes128_cbc(key, std::string(16, ' '), padded, true, false);
    fs::path profile = f.root / "chrome-peanuts";
    mkdir_path(profile, 0700);
    {
        Sqlite db(profile / "Login Data");
        db.exec("CREATE TABLE logins (origin_url TEXT, username_value TEXT, password_value BLOB, signon_realm TEXT)");
        db.exec_bind("INSERT INTO logins VALUES (?,?,?,?)",
                     {std::string("https://example.test/"), std::string("alice"),
                      blob, std::string("https://example.test/")});
    }
    Json report = parse_json(
        f.command({"passwords", "https://example.test/", "-b", "chrome", "--profile",
                   profile.string(), "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    json_t* record = jat(jget(report.get(), "passwords"), 0);
    CHECK_EQ(jfield(record, "password"), std::string("synthetic-peanuts-password"));
    CHECK_EQ(jfield(record, "decryption"), std::string("candidate-fallback-key"));
    CHECK_EQ(jfield(record, "key_source"), std::string("candidate-peanuts"));
    CHECK(!jbool(jget(record, "key_verified")));
    CHECK_EQ(jfield(record, "validation"), std::string("candidate-unverified"));
    CHECK(jbool(jget(jget(report.get(), "source"), "key_fallback_candidate")));
}

TEST(extended, firefox_missing_key4_keeps_candidate) {
    ExtendedFixture f;
    fs::path profile = f.root / "ff-nokey";
    mkdir_path(profile, 0700);
    write_file(profile / "logins.json",
               "{\"logins\":[{\"hostname\":\"https://example.test\",\"username\":"
               "\"bob\",\"password\":\"plain\",\"encrypted\":\"\","
               "\"usernameField\":\"user\",\"passwordField\":\"pass\"}]}");
    Json report = parse_json(
        f.command({"passwords", "https://example.test/", "-b", "firefox", "--profile",
                   profile.string(), "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    CHECK_EQ(jfield(jget(report.get(), "source"), "nss_status"),
             std::string("key4-missing"));
    CHECK_EQ(jfield(jat(jget(report.get(), "passwords"), 0), "validation"),
             std::string("candidate-unverified"));
}

TEST(extended, firefox_modern_encrypted_fields_keep_candidate) {
    ExtendedFixture f;
    fs::path profile = f.root / "ff-modern-nokey";
    mkdir_path(profile, 0700);
    write_file(profile / "logins.json",
               "{\"logins\":[{\"hostname\":\"https://example.test\",\"username\":\"\","
               "\"password\":\"\",\"encryptedUsername\":\"c3ludGhldGljLXVzZXI=\","
               "\"encryptedPassword\":\"c3ludGhldGljLXBhc3M=\","
               "\"usernameField\":\"user\",\"passwordField\":\"pass\","
               "\"guid\":\"{2}\"}]}");
    Json report = parse_json(
        f.command({"passwords", "https://example.test/", "-b", "firefox", "--profile",
                   profile.string(), "--format", "json"}).out);
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    CHECK_EQ(jfield(jget(report.get(), "source"), "nss_status"),
             std::string("key4-missing"));
    json_t* record = jat(jget(report.get(), "passwords"), 0);
    CHECK_EQ(jfield(record, "decryption"), std::string("key4-missing"));
    CHECK(!jbool(jget(record, "key_verified")));
    CHECK(json_is_null(jget(record, "password")));
    CHECK_EQ(jfield(record, "validation"), std::string("candidate-unverified"));
}

TEST(extended, artifacts_patterns_jwt_score_symlink_and_diff) {
    ExtendedFixture f;
    fs::path work = f.root / "work";
    mkdir_path(work, 0700);
    std::string token = "ghp_A1b2C3d4E5f6G7h8I9j0";
    std::string token_jwt =
        jwt("{\"exp\":4102444800,\"sub\":\"synthetic-user\",\"scope\":\"read write\"}");
    fs::path aws = f.home / ".aws";
    mkdir_path(aws, 0700);
    write_file(aws / "credentials",
               "[default]\naws_access_key_id=AKIAIOSFODNN7EXAMPLE\n"
               "aws_secret_access_key=wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY\n");
    fs::path gh = f.home / ".config/gh";
    mkdir_p(gh, 0700);
    write_file(gh / "hosts.yml", "github.com:\n  oauth_token: " + token + "\n");
    write_file(work / ".env",
               "JWT_TOKEN=\"" + token_jwt + "\"\n"
               "API_KEY=\"AbCdEfGhIjKlMnOpQrStUvWx\"\n");
    write_file(f.home / ".netrc",
               "machine example.test login alice password SyntheticNetrcPassword123\n");
    fs::path private_file = f.root / "outside-credentials";
    write_file(private_file, "https://user:OUTSIDESECRET@example.test\n");
    symlink_path(private_file, f.home / ".git-credentials");
    Json report = parse_json(
        f.command({"artifacts", "--format", "json", "--min-score", "30"}, 0, nullptr, &work).out);
    std::string text = dump_json(report.get());
    CHECK_NOT_CONTAINS(text, "OUTSIDESECRET");
    std::set<std::string> types;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "artifacts")); ++i) {
        json_t* artifact = jat(jget(report.get(), "artifacts"), i);
        types.insert(jfield(artifact, "format"));
        if (jfield(artifact, "artifact_type") == "netrc")
            CHECK_EQ(jfield(artifact, "value"), std::string("SyntheticNetrcPassword123"));
        if (jfield(artifact, "format") == "jwt") {
            json_t* decoded = jget(artifact, "jwt");
            CHECK(!jbool(jget(decoded, "signature_verified")));
            CHECK_EQ(jfield(jget(decoded, "claims"), "sub"), std::string("synthetic-user"));
            CHECK_EQ(jfield(jget(decoded, "claims"), "scope"), std::string("read write"));
            CHECK(!jbool(jget(jget(decoded, "claims"), "expired")));
        }
    }
    CHECK(types.count("aws-access-key"));
    CHECK(types.count("github-token"));
    CHECK(types.count("jwt"));
    Json high = parse_json(
        f.command({"artifacts", "--format", "json", "--min-score", "90"}, 0, nullptr, &work).out);
    for (size_t i = 0; i < json_array_size(jget(high.get(), "artifacts")); ++i)
        CHECK_GE(jint(jget(jat(jget(high.get(), "artifacts"), i), "score")),
                 static_cast<int64_t>(90));
    std::string redacted =
        f.command({"artifacts", "--format", "json", "--redact"}, 0, nullptr, &work).out;
    for (const std::string& secret :
         {token, token_jwt, std::string("AKIAIOSFODNN7EXAMPLE"),
          std::string("wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY")})
        CHECK_NOT_CONTAINS(redacted, secret);
    fs::path baseline = f.root / "old.ndjson";
    write_file(baseline, f.command({"artifacts", "--format", "ndjson"}, 0, nullptr, &work).out);
    write_file(work / ".env",
               "JWT_TOKEN=\"" + token_jwt + "\"\n"
               "API_KEY=\"ZzYyXxWwVvUuTtSsRrQqPpOo\"\n");
    Json changed = parse_json(
        f.command({"artifacts", "--format", "json", "--diff", baseline.string()}, 0,
                  nullptr, &work).out);
    CHECK_NE(jint(jget(jget(changed.get(), "diff"), "rotation_detected")),
             static_cast<int64_t>(0));
    CHECK(json_is_array(jget(jget(changed.get(), "diff"), "rotated")));
    f.command({"artifacts", "--min-score", "101"}, 2);
}

TEST(extended, cookie_verify_and_diff) {
    ExtendedFixture f;
    HttpServer server([](const HttpRequest& request) {
        auto cookie = request.headers.find("cookie");
        bool authenticated =
            cookie != request.headers.end() &&
            cookie->second.find("sessionid=GOOD") != std::string::npos;
        HttpResponse response;
        response.status = authenticated ? 200 : 403;
        response.content_type = "text/plain";
        response.body = authenticated ? "authenticated" : "login";
        return response;
    });
    fs::path profile = f.root / "ff";
    mkdir_path(profile, 0700);
    int64_t expiry = unix_time() + 3600;
    {
        Sqlite db(profile / "cookies.sqlite");
        db.exec("CREATE TABLE moz_cookies (host TEXT,path TEXT,name TEXT,value TEXT,"
                "expiry INTEGER,isSecure INTEGER,isHttpOnly INTEGER,originAttributes TEXT)");
        db.exec_bind("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?)",
                     {std::string("127.0.0.1"), std::string("/"), std::string("sessionid"),
                      std::string("GOOD"), expiry, static_cast<int64_t>(0),
                      static_cast<int64_t>(1), std::string()});
        db.exec_bind("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?)",
                     {std::string("127.0.0.1"), std::string("/"), std::string("weak"),
                      std::string("BAD"), expiry, static_cast<int64_t>(0),
                      static_cast<int64_t>(0), std::string()});
    }
    std::string url = server.url("/");
    Json report = parse_json(
        f.command({"cookies", url, "-b", "firefox", "--profile", profile.string(),
                   "--format", "json", "--verify"}).out);
    CHECK_EQ(jint(jget(jget(report.get(), "verification"), "validated")),
             static_cast<int64_t>(1));
    CHECK_EQ(jint(jget(jget(report.get(), "verification"), "not_validated")),
             static_cast<int64_t>(1));
    std::map<std::string, json_t*> cookies;
    for (size_t i = 0; i < json_array_size(jget(report.get(), "cookies")); ++i) {
        json_t* cookie = jat(jget(report.get(), "cookies"), i);
        cookies[jfield(cookie, "name")] = cookie;
    }
    CHECK_EQ(jfield(cookies["sessionid"], "record_kind"),
             std::string("cookie-validated-differential"));
    CHECK_EQ(jfield(cookies["weak"], "record_kind"), std::string("cookie-candidate"));
    CHECK_EQ(jfield(cookies["weak"], "validation"), std::string("candidate-unvalidated"));
    fs::path baseline = f.root / "old-cookies.ndjson";
    write_file(baseline,
               f.command({"cookies", url, "-b", "firefox", "--profile", profile.string(),
                          "--format", "ndjson"}).out);
    {
        Sqlite db(profile / "cookies.sqlite");
        db.exec("UPDATE moz_cookies SET value='ROTATED' WHERE name='sessionid'");
    }
    Json changed = parse_json(
        f.command({"cookies", url, "-b", "firefox", "--profile", profile.string(),
                   "--format", "json", "--diff", baseline.string()}).out);
    CHECK_NE(jint(jget(jget(changed.get(), "diff"), "rotation_detected")),
             static_cast<int64_t>(0));
    json_t* rotated = jat(jget(jget(changed.get(), "diff"), "rotated"), 0);
    CHECK_EQ(jfield(jget(rotated, "old"), "value"), std::string("GOOD"));
    CHECK_EQ(jfield(jget(rotated, "new"), "value"), std::string("ROTATED"));
    Json redacted = parse_json(
        f.command({"cookies", url, "-b", "firefox", "--profile", profile.string(),
                   "--format", "json", "--diff", baseline.string(), "--redact"}).out);
    CHECK_NOT_CONTAINS(dump_json(redacted.get()), "ROTATED");
}

int main(int argc, char** argv) { return test_main(argc, argv); }
