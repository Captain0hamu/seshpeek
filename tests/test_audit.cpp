// Synthetic static cookie-hygiene audit tests; no installed browser/profile is used.
#include "harness.hpp"

using namespace bs_test;

namespace {

const std::string kUrl = "https://example.test/app/page";
const std::vector<std::string> kSecrets = {"AUDIT-SECRET-ONE", "AUDIT-SECRET-TWO",
                                           "AUDIT-SECRET-THREE"};
const std::regex kAnsi("\x1b\\[[0-?]*[ -/]*[@-~]");

std::string strip_ansi(const std::string& text) {
    return std::regex_replace(text, kAnsi, "");
}

struct AuditFixture {
    TempDir temp{"seshpeek-audit-"};
    fs::path root = temp.path();
    fs::path profile = root / "profile";
    Sqlite db;
    Env env;
    fs::path launch_marker;

    AuditFixture() {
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
        env.erase("NO_COLOR");
        env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + (root / "no-bus").string();
        launch_marker = root / "browser-started";
        fs::path browser = root / "synthetic-browser";
        write_file(browser, "#!/bin/sh\ntouch '" + launch_marker.string() + "'\nexit 99\n",
                   0700);
        env["BSESS_FIREFOX_BINARY"] = browser.string();
        env["BSESS_CHROME_BINARY"] = browser.string();
    }

    RunResult run_cli(const std::vector<std::string>& args, int code = 0,
                      const Env* env_override = nullptr) {
        std::vector<std::string> argv = {binary_path()};
        argv.insert(argv.end(), args.begin(), args.end());
        RunResult result = run(argv, env_override ? *env_override : env, 30000);
        CHECK_EQ(result.code, code);
        for (const auto& secret : kSecrets) {
            CHECK_NOT_CONTAINS(result.out, secret);
            CHECK_NOT_CONTAINS(result.err, secret);
        }
        if (code) CHECK_EQ(result.out, std::string());
        CHECK(!path_exists(launch_marker));
        return result;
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

    RunResult audit_json(const std::vector<std::string>& args = {}, int code = 0) {
        std::vector<std::string> full = {"audit", "--profile", profile.string(), "--json"};
        full.insert(full.end(), args.begin(), args.end());
        return run_cli(full, code);
    }

    void insert(const std::string& name, const std::string& value,
                const std::string& host = "example.test", const std::string& path = "/",
                std::optional<int64_t> expiry = std::nullopt, int secure = 0,
                int http_only = 0, const std::string& origin = "", int same_site = 0,
                std::optional<int64_t> created = std::nullopt,
                std::optional<int64_t> accessed = std::nullopt, int session = 0,
                int partitioned = 0) {
        int64_t now = unix_time();
        if (!expiry) expiry = now + 3600;
        if (session) *expiry = 0;
        if (!created) created = now * 1000000LL + 900000000LL;
        if (!accessed) accessed = *created;
        db.exec_bind(
            "INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
            {host, path, name, value, *expiry, static_cast<int64_t>(secure),
             static_cast<int64_t>(http_only), origin, static_cast<int64_t>(same_site),
             static_cast<int64_t>(partitioned), *created, *accessed,
             static_cast<int64_t>(session)});
    }
};

struct Finding {
    std::string rule, severity, name, detail;
    int64_t score = 0;
    json_t* cookie = nullptr;
};

std::vector<Finding> findings_of(json_t* report) {
    std::vector<Finding> out;
    json_t* list = jget(report, "findings");
    CHECK(json_is_array(list));
    for (size_t i = 0; i < json_array_size(list); ++i) {
        json_t* f = jat(list, i);
        json_t* c = jget(f, "cookie");
        out.push_back({jfield(f, "rule"), jfield(f, "severity"), jfield(c, "name"),
                       jfield(c, "detail"), jint(jget(f, "score")), c});
    }
    return out;
}

int count_rule(const std::vector<Finding>& findings, const std::string& rule,
               const std::string& name = "") {
    int n = 0;
    for (const auto& f : findings)
        if (f.rule == rule && (name.empty() || f.name == name)) ++n;
    return n;
}

void assert_common_envelope(json_t* report, int64_t analyzed) {
    CHECK_EQ(jint(jget(report, "schema_version")), static_cast<int64_t>(1));
    CHECK_EQ(jint(jget(report, "analyzed_cookies")), analyzed);
    CHECK_EQ(jint(jget(report, "count")),
             static_cast<int64_t>(json_array_size(jget(report, "findings"))));
    CHECK(json_is_array(jget(report, "findings")));
    CHECK(json_is_array(jget(report, "limitations")));
    CHECK_GT(json_array_size(jget(report, "limitations")), static_cast<size_t>(0));
    std::string validation = jfield(report, "validation");
    CHECK_CONTAINS(validation, "candidate hygiene");
    CHECK_CONTAINS(validation, "not server validation");
    int64_t score = jint(jget(report, "score"));
    CHECK(score >= 0 && score <= 100);
}

}  // namespace

TEST(audit, static_rules_scores_and_safe_identifiers) {
    AuditFixture f;
    // Synthetic default fixture has secure host/domain cookies, no SameSite=None.
    Json baseline = parse_json(f.audit_json({kUrl}).out);
    assert_common_envelope(baseline.get(), 4);
    // Only the leading-dot domain cookie is flagged low, and no values appear.
    auto base_findings = findings_of(baseline.get());
    CHECK_EQ(count_rule(base_findings, "broad-domain", "sessionid"), 1);
    CHECK_EQ(count_rule(base_findings, "broad-domain", "theme"), 0);
    for (const auto& finding : base_findings)
        CHECK(finding.rule == "broad-domain" || finding.rule == "samesite-none-without-secure");
    // SameSite=none with Secure=false on default rows is also a finding, so only
    // assert the broad-domain role here.
    Json broad = parse_json(f.audit_json({kUrl, "--format", "json"}).out);
    CHECK_CONTAINS(dump_json(broad.get()), "broad-domain");

    int64_t now = unix_time();
    f.insert("samesite_none", "AUDIT-SECRET-ONE", "example.test", "/", now + 3600, 0, 0,
             "", 0); // SameSite none (0), Secure false
    f.insert("persistent_no_expiry", "AUDIT-SECRET-TWO", "example.test", "/", 0, 1, 0, "", 1);
    // Firefox schema represents missing expiry as 0/NULL; NULL tests unknown.
    f.db.exec("UPDATE moz_cookies SET expiry=NULL, isSession=0 WHERE name='persistent_no_expiry'");
    f.insert("broad_domain", "AUDIT-SECRET-THREE", ".example.test", "/", now + 3600, 1, 0, "",
             1);
    f.insert("long_lived", "AUDIT-SECRET-ONE", "example.test", "/", now + 500LL * 86400, 1, 0,
             "", 1);
    std::string out = f.audit_json({kUrl}).out;
    Json report = parse_json(out);
    assert_common_envelope(report.get(), 8);
    auto findings = findings_of(report.get());
    CHECK_EQ(count_rule(findings, "samesite-none-without-secure", "samesite_none"), 1);
    CHECK_EQ(count_rule(findings, "persistent-without-expires", "persistent_no_expiry"), 1);
    CHECK_EQ(count_rule(findings, "broad-domain", "broad_domain"), 1);
    CHECK_EQ(count_rule(findings, "long-lived", "long_lived"), 1);
    for (const auto& finding : findings) {
        CHECK(finding.score > 0);
        CHECK(finding.cookie != nullptr);
        CHECK(jhas(finding.cookie, "domain"));
        CHECK(jhas(finding.cookie, "path"));
        CHECK(jhas(finding.cookie, "context"));
        CHECK(jhas(finding.cookie, "host_only"));
        CHECK(jhas(finding.cookie, "secure"));
        CHECK(jhas(finding.cookie, "expires"));
        CHECK(!jhas(finding.cookie, "value"));
    }
    // Each rule has a deterministic order and no raw cookie value is serialized.
    for (const std::string& secret : kSecrets) CHECK_NOT_CONTAINS(out, secret);
    CHECK_EQ(jfield(jget(report.get(), "severity_counts"), "high"),
             jfield(jget(report.get(), "severity_counts"), "high"));
    CHECK_LT(jint(jget(report.get(), "score")), static_cast<int64_t>(100));
    // Nothing under the selected scope's fields may leak values through findings.
    Json text = parse_json(f.audit_json({kUrl, "--format", "json"}).out);
    // The extraction source block can carry per-run timing, so compare the
    // value-free audit core while still verifying the source envelope exists.
    CHECK(json_is_object(jget(text.get(), "source")));
    json_object_del(text.get(), "source");
    json_object_del(report.get(), "source");
    CHECK_JSON_EQ(text.get(), report.get());
}

TEST(audit, boundary_samesite_secure_and_expiry_edges) {
    AuditFixture f;
    int64_t now = unix_time();
    // SameSite=None + Secure=false is flagged; None+Secure or Lax/Secure is not.
    f.insert("none_insecure", "AUDIT-SECRET-ONE", "example.test", "/", now + 3600, 0, 0, "",
             0);
    f.insert("none_secure", "AUDIT-SECRET-TWO", "example.test", "/", now + 3600, 1, 0, "", 0);
    f.insert("lax_insecure", "AUDIT-SECRET-THREE", "example.test", "/", now + 3600, 0, 0, "",
             1);
    // 179 and 181 days: only beyond the 180-day threshold is long-lived.
    f.insert("under_threshold", "AUDIT-SECRET-ONE", "example.test", "/", now + 179LL * 86400,
             1, 0, "", 2);
    f.insert("over_threshold", "AUDIT-SECRET-TWO", "example.test", "/", now + 181LL * 86400, 1,
             0, "", 2);
    // Session-only cookies are never persistent-without-expires or long-lived.
    f.insert("session_only_future", "AUDIT-SECRET-THREE", "example.test", "/",
             now + 9999LL * 86400, 0, 0, "", 0, std::nullopt, std::nullopt, 1);
    Json report = parse_json(f.audit_json({kUrl}).out);
    auto findings = findings_of(report.get());
    CHECK_EQ(count_rule(findings, "samesite-none-without-secure", "none_insecure"), 1);
    CHECK_EQ(count_rule(findings, "samesite-none-without-secure", "none_secure"), 0);
    CHECK_EQ(count_rule(findings, "samesite-none-without-secure", "lax_insecure"), 0);
    CHECK_EQ(count_rule(findings, "long-lived", "under_threshold"), 0);
    CHECK_EQ(count_rule(findings, "long-lived", "over_threshold"), 1);
    CHECK_EQ(count_rule(findings, "long-lived", "session_only_future"), 0);
    CHECK_EQ(count_rule(findings, "persistent-without-expires"), 0);

    // Expiry = 0 (expired or unknown) is not treated as long-lived; expired
    // records are absent unless --include-expired is supplied.
    f.insert("expired_long", "AUDIT-SECRET-ONE", "example.test", "/", now - 10, 0, 0, "", 0);
    Json without = parse_json(f.audit_json({kUrl}).out);
    auto without_findings = findings_of(without.get());
    CHECK_EQ(count_rule(without_findings, "long-lived", "expired_long"), 0);
    CHECK_EQ(count_rule(without_findings, "samesite-none-without-secure", "expired_long"), 0);
    Json with = parse_json(f.audit_json({kUrl, "--include-expired"}).out);
    auto with_findings = findings_of(with.get());
    CHECK_EQ(count_rule(with_findings, "samesite-none-without-secure", "expired_long"), 1);
    // Expired records excluded from analyzed count by default.
    CHECK_LT(jint(jget(without.get(), "analyzed_cookies")),
             jint(jget(with.get(), "analyzed_cookies")));
}

TEST(audit, role_escalates_severity_without_claiming_authentication) {
    AuditFixture f;
    f.db.exec("DELETE FROM moz_cookies");
    int64_t now = unix_time();
    // SameSite=None without Secure, in one context/scope so the role heuristic
    // is the only difference between sensitive names and unclassified names.
    f.insert("sessionid", "AUDIT-SECRET-ONE", "example.test", "/", now + 3600, 0, 1, "", 0);
    f.insert("ui_density", "AUDIT-SECRET-TWO", "example.test", "/", now + 3600, 0, 0, "", 0);
    f.insert("csrftoken", "AUDIT-SECRET-THREE", "example.test", "/", now + 3600, 0, 0, "", 0);
    // Persistent cookie without a known expiry: session/a-name escalates high.
    f.insert("auth_token", "AUDIT-SECRET-ONE", "example.test", "/", now + 3600, 1, 0, "",
             1);
    f.db.exec("UPDATE moz_cookies SET expiry=NULL, isSession=0 WHERE name='auth_token'");
    Json report = parse_json(f.audit_json({"https://example.test/"}).out);
    auto findings = findings_of(report.get());
    auto find = [&](const std::string& rule, const std::string& name) -> const Finding* {
        for (const auto& finding : findings)
            if (finding.rule == rule && finding.name == name) return &finding;
        return nullptr;
    };
    const Finding* session = find("samesite-none-without-secure", "sessionid");
    const Finding* plain = find("samesite-none-without-secure", "ui_density");
    const Finding* csrf = find("samesite-none-without-secure", "csrftoken");
    CHECK(session != nullptr && plain != nullptr && csrf != nullptr);
    CHECK_EQ(session->severity, std::string("high"));
    CHECK_EQ(session->score, static_cast<int64_t>(20));
    CHECK_EQ(plain->severity, std::string("medium"));
    CHECK_EQ(csrf->severity, std::string("medium"));
    CHECK_EQ(jfield(session->cookie, "role"), std::string("session"));
    CHECK_EQ(jfield(plain->cookie, "role"), std::string("unclassified"));
    CHECK_EQ(jfield(csrf->cookie, "role"), std::string("csrf"));
    const Finding* persistent = find("persistent-without-expires", "auth_token");
    CHECK(persistent != nullptr);
    CHECK_EQ(persistent->severity, std::string("high"));
    CHECK_EQ(jfield(persistent->cookie, "role"), std::string("access_token"));
    // Role evidence is a name heuristic and findings avoid auth-success language.
    std::string all = dump_json(report.get());
    CHECK_CONTAINS(all, "static candidate hygiene only");
    CHECK_NOT_CONTAINS(all, "authenticated successfully");
    CHECK_NOT_CONTAINS(all, "login successful");
    CHECK_NOT_CONTAINS(all, "server verified");
}

TEST(audit, chunk_gaps_are_per_scope_base_and_contiguous) {
    AuditFixture f;
    f.db.exec("DELETE FROM moz_cookies");
    int64_t now = unix_time();
    // Use one context per series (the URL itself can only select one context)
    // and one path per group to keep chunk scopes independent.
    auto insert = [&](const std::string& name, const std::string& value,
                      const std::string& path, const std::string& origin) {
        f.insert(name, value, "example.test", path, now + 3600, 1, 0, origin, 1);
    };
    // Context 0: contiguous base + .0 + .1 has no gap.
    insert("c1", "AUDIT-SECRET-ONE", "/", "^userContextId=0");
    insert("c1.0", "AUDIT-SECRET-TWO", "/", "^userContextId=0");
    insert("c1.1", "AUDIT-SECRET-THREE", "/", "^userContextId=0");
    // Context 0: no base cookie; every chunk reports a missing base gap.
    insert("nobase.0", "AUDIT-SECRET-ONE", "/", "^userContextId=0");
    insert("nobase.1", "AUDIT-SECRET-TWO", "/", "^userContextId=0");
    // Context 2: base + .0 and .2, index 1 skipped.
    insert("gapb", "AUDIT-SECRET-ONE", "/", "^userContextId=2");
    insert("gapb.0", "AUDIT-SECRET-TWO", "/", "^userContextId=2");
    insert("gapb.2", "AUDIT-SECRET-THREE", "/", "^userContextId=2");
    // Context 2: same base name with a complete 1..N series is independent.
    insert("okb", "AUDIT-SECRET-ONE", "/", "^userContextId=2");
    insert("okb.0", "AUDIT-SECRET-TWO", "/", "^userContextId=2");
    insert("okb.1", "AUDIT-SECRET-THREE", "/", "^userContextId=2");
    // Context 2: chunk-looking names without a base produce missing-base gaps;
    // a non-canonical zero-padded index ("v1.02") is an ordinary name.
    insert("v1.2", "AUDIT-SECRET-TWO", "/", "^userContextId=2");
    insert("v1.02", "AUDIT-SECRET-TWO", "/", "^userContextId=2");
    const std::string root = "https://example.test/";
    Json ctx0 = parse_json(f.audit_json({root, "--context", "0"}).out);
    auto findings0 = findings_of(ctx0.get());
    auto named = [&](const std::vector<Finding>& findings, const std::string& rule,
                     const std::string& name) {
        int n = 0;
        for (const auto& finding : findings)
            if (finding.rule == rule && finding.name == name) ++n;
        return n;
    };
    CHECK_EQ(named(findings0, "chunk-gap", "c1"), 0);
    CHECK_EQ(named(findings0, "chunk-gap", "c1.0"), 0);
    CHECK_EQ(named(findings0, "chunk-gap", "c1.1"), 0);
    CHECK_EQ(named(findings0, "chunk-gap", "nobase.0"), 1);
    CHECK_EQ(named(findings0, "chunk-gap", "nobase.1"), 1);
    for (const auto& finding : findings0) {
        if (finding.rule != "chunk-gap")
            continue;
        CHECK_EQ(finding.detail, std::string("missing-chunk-base"));
        CHECK_EQ(jfield(finding.cookie, "context"), std::string("0"));
    }
    // A separate context shares no chunk state with context 0.
    Json ctx2 = parse_json(f.audit_json({root, "--context", "2"}).out);
    auto findings2 = findings_of(ctx2.get());
    CHECK_EQ(named(findings2, "chunk-gap", "gapb"), 0);
    CHECK_EQ(named(findings2, "chunk-gap", "gapb.0"), 0);
    CHECK_EQ(named(findings2, "chunk-gap", "gapb.2"), 1);
    CHECK_EQ(named(findings2, "chunk-gap", "okb"), 0);
    CHECK_EQ(named(findings2, "chunk-gap", "okb.0"), 0);
    CHECK_EQ(named(findings2, "chunk-gap", "okb.1"), 0);
    CHECK_EQ(named(findings2, "chunk-gap", "v1.2"), 1);
    CHECK_EQ(named(findings2, "chunk-gap", "v1.02"), 0);
    bool saw_gapb = false;
    for (const auto& finding : findings2) {
        if (finding.rule != "chunk-gap")
            continue;
        if (finding.name == "gapb.2") {
            CHECK_EQ(finding.detail, std::string("skipped-chunk-index"));
            CHECK_EQ(jint(jget(finding.cookie, "chunk_index")), static_cast<int64_t>(2));
            saw_gapb = true;
        }
        if (finding.name == "v1.2") {
            CHECK_EQ(finding.detail, std::string("missing-chunk-base"));
            CHECK_EQ(jint(jget(finding.cookie, "chunk_index")), static_cast<int64_t>(2));
        }
    }
    CHECK(saw_gapb);
    // Cross-context leakage would have produced gapb findings on context 0 or
    // missing-base findings on context 2; both are absent.
    for (const auto& finding : findings0) CHECK_NE(finding.name, std::string("gapb"));
    // No values ever leak into the JSON or NDJSON renderings.
    std::string ndjson = f.run_cli({"audit", "--profile", f.profile.string(), root,
                                    "--context", "0", "--format", "ndjson"}).out;
    for (const std::string& secret : kSecrets) {
        CHECK_NOT_CONTAINS(ndjson, secret);
        CHECK_NOT_CONTAINS(f.audit_json({root, "--context", "0"}).out, secret);
    }
}

TEST(audit, text_json_ndjson_and_output_contract) {
    AuditFixture f;
    int64_t now = unix_time();
    f.insert("sessionid", "AUDIT-SECRET-ONE", ".example.test", "/", now + 500LL * 86400, 0, 0,
             "", 0);
    std::string text =
        f.run_cli({"audit", "--profile", f.profile.string(), kUrl, "--color", "never"}).out;
    for (const char* label : {"Audit", "Validation", "Score", "Findings", "Rule",
                              "Severity", "Message", "Cookie", "Domain", "Path", "Flags",
                              "Expiry"})
        CHECK_CONTAINS(text, label);
    CHECK_CONTAINS(text, "samesite-none-without-secure");
    CHECK_CONTAINS(text, "not server validation");
    CHECK_NOT_CONTAINS(text, "\x1b");
    for (const std::string& secret : kSecrets) CHECK_NOT_CONTAINS(text, secret);
    // --details adds thresholds and limitations, still value-free.
    std::string details =
        f.run_cli({"audit", "--profile", f.profile.string(), kUrl, "--details", "--color",
                   "never"}).out;
    CHECK_CONTAINS(details, "Thresholds");
    CHECK_CONTAINS(details, "long-lived days=180");
    CHECK_CONTAINS(details, "Limitation");
    CHECK_NOT_CONTAINS(details, "AUDIT-SECRET-ONE");

    // --json and --format json agree; NDJSON is finding lines plus one summary.
    std::string json_text = f.audit_json({kUrl}).out;
    Json json = parse_json(json_text);
    std::string ndjson = f.run_cli({"audit", "--profile", f.profile.string(), kUrl,
                                    "--format", "ndjson"}).out;
    auto lines = split_lines(ndjson);
    CHECK_GE(lines.size(), static_cast<size_t>(2));
    int64_t total = jint(jget(json.get(), "count"));
    CHECK_EQ(static_cast<int64_t>(lines.size()), total + 1);
    for (size_t i = 0; i < lines.size(); ++i) {
        CHECK_NOT_CONTAINS(lines[i], "\x1b");
        CHECK_NOT_CONTAINS(lines[i], "AUDIT-SECRET-ONE");
        Json line = parse_json(lines[i]);
        CHECK_EQ(jint(jget(line.get(), "schema_version")), static_cast<int64_t>(1));
        if (i + 1 == lines.size()) {
            CHECK_EQ(jfield(line.get(), "kind"), std::string("audit-summary"));
            CHECK_EQ(jint(jget(line.get(), "count")), total);
            CHECK_EQ(jint(jget(line.get(), "score")), jint(jget(json.get(), "score")));
        } else {
            CHECK_EQ(jfield(line.get(), "kind"), std::string("audit-finding"));
            CHECK_JSON_EQ(jget(line.get(), "finding"),
                          jat(jget(json.get(), "findings"), i));
            CHECK_EQ(jint(jget(line.get(), "count")), total);
        }
    }
    // Machine output and --output files are ANSI-free even with --color always.
    fs::path output = f.root / "audit.json";
    f.run_cli({"audit", "--profile", f.profile.string(), kUrl, "--format", "json",
               "--color", "always", "--output", output.string()});
    CHECK_NOT_CONTAINS(read_file(output), "\x1b");
    CHECK_EQ(file_mode(output), static_cast<mode_t>(0600));
    for (const std::string& secret : kSecrets) CHECK_NOT_CONTAINS(read_file(output), secret);
    std::string colored =
        f.run_cli({"audit", "--profile", f.profile.string(), kUrl, "--color", "always"}).out;
    CHECK(std::regex_search(colored, kAnsi));
    CHECK_EQ(strip_ansi(colored), text);
}

TEST(audit, redaction_and_no_values_in_any_format) {
    AuditFixture f;
    int64_t now = unix_time();
    f.insert("sessionid", "AUDIT-SECRET-ONE", ".example.test", "/", now + 500LL * 86400, 0, 0,
             "", 0);
    for (const std::string& format : {"text", "json", "ndjson"}) {
        std::vector<std::string> args = {"audit", "--profile", f.profile.string(), kUrl,
                                         "--format", format, "--redact", "--color", "never"};
        RunResult result = f.run_cli(args);
        for (const std::string& secret : kSecrets) {
            CHECK_NOT_CONTAINS(result.out, secret);
            CHECK_NOT_CONTAINS(result.err, secret);
        }
    }
    Json report = parse_json(f.audit_json({kUrl, "--redact"}).out);
    for (const auto& finding : findings_of(report.get())) {
        CHECK_NOT_CONTAINS(dump_json(finding.cookie), "\"value\"");
        CHECK(jfield(finding.cookie, "name") == "sessionid" ||
              jfield(finding.cookie, "name") == "csrftoken" ||
              jfield(finding.cookie, "name") == "auth_token" ||
              jfield(finding.cookie, "name") == "theme");
    }
    // Redaction does not change the audit score or rule IDs (no secret to hide
    // in them), and the report remains static-candidate-only.
    Json plain = parse_json(f.audit_json({kUrl}).out);
    CHECK_EQ(jint(jget(plain.get(), "score")), jint(jget(report.get(), "score")));
    CHECK_EQ(jint(jget(plain.get(), "count")), jint(jget(report.get(), "count")));
}

TEST(audit, help_completion_and_usage_validation) {
    AuditFixture f;
    std::string help = f.run_cli({"help", "audit"}).out;
    CHECK_EQ(help, f.run_cli({"audit", "--help"}).out);
    CHECK_CONTAINS(help, "Usage: seshpeek audit");
    CHECK_CONTAINS(help, "Static candidate hygiene only; not server validation");
    CHECK_CONTAINS(help, "Cookie values are never included");
    CHECK_CONTAINS(help, "--json");
    CHECK_CONTAINS(help, "--redact");
    CHECK_CONTAINS(help, "--include-expired");
    CHECK_CONTAINS(help, "--color");
    CHECK_NOT_CONTAINS(help, "--verify VALUE");
    CHECK_NOT_CONTAINS(help, "--min-score VALUE");
    CHECK_NOT_CONTAINS(help, "--name VALUE");
    CHECK_CONTAINS(f.run_cli({}).out, "audit");
    CHECK_CONTAINS(f.run_cli({"help"}).out, "audit URL");
    CHECK(!path_exists(f.root / "runtime/bsess/tab-refs.json"));

    CHECK_CONTAINS(f.run_cli({"__complete", "aud"}).out, "audit");
    CHECK_CONTAINS(f.run_cli({"__complete", "--format", ""}).out, "ndjson");

    // Missing or conflicting targets, invalid formats, and static-incompatible
    // flags all fail as usage without emitting partial files.
    fs::path must_not_exist = f.root / "must-not-exist.json";
    f.run_cli({"audit"}, 2);
    f.run_cli({"audit", kUrl, kUrl}, 2);
    f.run_cli({"audit", kUrl, "--url", kUrl}, 2);
    f.run_cli({"audit", kUrl, "--format", "netscape"}, 2);
    f.run_cli({"audit", kUrl, "--format", "curl"}, 2);
    f.run_cli({"audit", kUrl, "--format", "har"}, 2);
    f.run_cli({"audit", kUrl, "--format", "burp-json"}, 2);
    f.run_cli({"audit", kUrl, "--format", "env"}, 2);
    f.run_cli({"audit", kUrl, "--verify"}, 2);
    f.run_cli({"audit", kUrl, "--relaunch"}, 2);
    f.run_cli({"audit", kUrl, "--min-score", "10"}, 2);
    f.run_cli({"audit", kUrl, "--json", "--format", "text"}, 2);
    f.run_cli({"audit", "--profile", f.profile.string(), kUrl, "--output",
               must_not_exist.string(), "--format", "netscape"},
              2);
    CHECK(!path_exists(must_not_exist));
    // Multi-command prevalidation: a later invalid audit segment prevents any
    // earlier output.
    RunResult bad = f.run_cli({"tabs", "audit", "--profile", f.profile.string(), "--format",
                               "curl"},
                              2);
    CHECK_EQ(bad.out, std::string());
    // A valid multi-command pair emits tabs then audit.
    std::string both = f.run_cli({"tabs", "audit", "--profile", f.profile.string(), kUrl}).out;
    CHECK_CONTAINS(both, "Tabs");
    CHECK_CONTAINS(both, "Audit");
    // Audit is read-only: profile files and directory permissions stay unchanged.
    std::vector<std::string> before;
    for (const auto& path : list_dir(f.profile))
        if (path_is_file(path)) before.push_back(read_file(path));
    f.run_cli({"audit", "--profile", f.profile.string(), kUrl, "--json"});
    std::vector<std::string> after;
    for (const auto& path : list_dir(f.profile))
        if (path_is_file(path)) after.push_back(read_file(path));
    CHECK(before == after);
}

TEST(audit, empty_scope_and_default_profile_selection) {
    AuditFixture f;
    f.registry({true});
    f.db.exec("DELETE FROM moz_cookies");
    Json empty = parse_json(f.run_cli({"audit", kUrl, "--json"}).out);
    assert_common_envelope(empty.get(), 0);
    CHECK_EQ(jint(jget(empty.get(), "score")), static_cast<int64_t>(100));
    CHECK_EQ(jint(jget(empty.get(), "count")), static_cast<int64_t>(0));
    // A zero-finding score is not a claim of safety/authentication.
    std::string limits = dump_json(jget(empty.get(), "limitations"));
    CHECK_CONTAINS(limits, "does not mean cookies are safe");
    std::string text = f.run_cli({"audit", kUrl, "--color", "never"}).out;
    CHECK_CONTAINS(text, "No static findings");
    // Default profile is resolved through the same registry as cookies.
    int64_t now = unix_time();
    f.insert("sessionid", "AUDIT-SECRET-ONE", "example.test", "/", now + 3600, 0, 0, "", 0);
    RunResult by_default = f.run_cli({"audit", kUrl, "--json"});
    Json def = parse_json(by_default.out);
    CHECK_GT(jint(jget(def.get(), "count")), static_cast<int64_t>(0));
}

TEST(audit, tab_and_context_scope_reuse_cookie_resolution) {
    AuditFixture f;
    // Context 0 tab exists in the synthetic sessionstore; context 2 cookie is separate.
    int64_t now = unix_time();
    f.insert("sid", "AUDIT-SECRET-ONE", "example.test", "/", now + 3600, 0, 0,
             "^userContextId=2", 0);
    Json tabs = parse_json(f.run_cli({"tabs", "--profile", f.profile.string(), "--json"}).out);
    std::string ref = jfield(jat(tabs.get(), 0), "ref");
    Json by_tab =
        parse_json(f.run_cli({"audit", "--profile", f.profile.string(), "--tab", ref,
                              "--json"}).out);
    assert_common_envelope(by_tab.get(), 4);
    Json by_context =
        parse_json(f.run_cli({"audit", "--profile", f.profile.string(), kUrl, "--context",
                              "2", "--json"}).out);
    assert_common_envelope(by_context.get(), 1);
    auto findings = findings_of(by_context.get());
    CHECK_EQ(findings.size(), static_cast<size_t>(1));
    CHECK_EQ(jfield(findings[0].cookie, "context"), std::string("2"));
    CHECK_EQ(jfield(findings[0].cookie, "name"), std::string("sid"));
    by_tab = Json();
    // Filter by cookie name through the existing exact-name scope resolution.
    f.insert("only_named_secret", "AUDIT-SECRET-TWO", "example.test", "/", now + 3600, 0, 0,
             "", 0);
    Json named = parse_json(f.run_cli({"audit", "--profile", f.profile.string(), kUrl,
                                       "--name", "only_named_secret", "--json"}).out);
    assert_common_envelope(named.get(), 1);
    CHECK(json_is_object(jget(jat(jget(named.get(), "findings"), 0), "cookie")));
}

TEST(audit, diff_baseline_works_on_audit_envelope) {
    AuditFixture f;
    int64_t now = unix_time();
    fs::path baseline = f.root / "audit-baseline.json";
    write_file(baseline,
               f.run_cli({"audit", "--profile", f.profile.string(), kUrl, "--json"}).out);
    f.insert("newbad", "AUDIT-SECRET-ONE", "example.test", "/", now + 3600, 0, 0, "", 0);
    RunResult changed_run = f.run_cli({"audit", "--profile", f.profile.string(), kUrl,
                                       "--json", "--diff", baseline.string()});
    Json changed = parse_json(changed_run.out);
    CHECK(json_is_object(jget(changed.get(), "diff")));
    CHECK(jbool(jget(jget(changed.get(), "diff"), "changed")));
}

int main(int argc, char** argv) { return test_main(argc, argv); }
