// Native-path synthetic metadata tests; never open cookie stores or Keychain.
#include "harness.hpp"

using namespace bs_test;

namespace {

const std::vector<std::string> kChannels = {
    "Chrome", "Chrome Beta", "Chrome Dev", "Chrome Canary", "Chrome for Testing"};

struct DarwinChromeProfilesFixture {
    TempDir temp{"seshpeek-darwin-profiles-"};
    fs::path root = fs::path(temp.path()).lexically_normal();
    fs::path home = root / "home";
    fs::path base = home / "Library/Application Support/Google";
    fs::path runtime = root / "runtime";
    Env env;
    fs::path marker = root / "browser-launched";

    DarwinChromeProfilesFixture() {
        mkdir_path(home, 0700);
        mkdir_path(runtime, 0700);
        env = env_current();
        env_remove_prefix(env, {"BSESS_", "SESHPEEK_", "CHROME_"});
        env["HOME"] = home.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CONFIG_HOME"] = (root / "xdg-decoy").string();
        fs::path browser = root / "browser-must-not-run";
        write_file(browser, "#!/bin/sh\ntouch \"" + marker.string() + "\"\nexit 99\n", 0700);
        env["BSESS_CHROME_BINARY"] = browser.string();
        env["BSESS_FIREFOX_BINARY"] = browser.string();
    }

    fs::path fixture(const fs::path& root_dir, const std::string& leaf = "Default") {
        fs::path path = root_dir / leaf;
        mkdir_p(path, 0700);
        write_file(path / "Preferences", "{\"profile\":{\"name\":\"Synthetic\"}}");
        write_file(root_dir / "Local State",
                   "{\"profile\":{\"info_cache\":{\"" + leaf +
                       "\":{\"name\":\"Synthetic\"}}}}");
        return path;
    }

    Json profiles() {
        RunResult result = run(
            {binary_path(), "profiles", "-b", "chrome", "--json"}, env, 8000);
        CHECK_EQ(result.code, 0);
        CHECK(!path_exists(marker));
        return parse_json(result.out);
    }
};

}  // namespace

TEST(darwin_chrome_profiles, native_official_channels_exclude_chromium_and_linux_decoys) {
    DarwinChromeProfilesFixture f;
    std::set<std::string> expected;
    for (const auto& channel : kChannels)
        expected.insert(f.fixture(f.base / channel).string());
    f.fixture(f.base / "Chromium");
    f.fixture(fs::path(env_get(f.env, "XDG_CONFIG_HOME")) / "google-chrome");
    f.fixture(f.home / ".var/app/com.google.Chrome/config/google-chrome");
    Json listed = f.profiles();
    std::set<std::string> actual;
    for (size_t i = 0; i < json_array_size(listed.get()); ++i)
        actual.insert(jfield(jat(listed.get(), i), "path"));
    CHECK(actual == expected);
}

TEST(darwin_chrome_profiles, explicit_environment_precedence_and_paths_with_spaces) {
    DarwinChromeProfilesFixture f;
    f.fixture(f.base / "Chrome");
    fs::path alternate = f.root / "alternate config with spaces";
    fs::path wanted = f.fixture(alternate / "Chrome Beta");
    f.env["CHROME_CONFIG_HOME"] = alternate.string();
    Json listed = f.profiles();
    CHECK_EQ(json_array_size(listed.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(listed.get(), 0), "path"), wanted.string());
    fs::path explicit_dir = f.root / "explicit user data";
    fs::path explicit_path = f.fixture(explicit_dir);
    f.env["CHROME_USER_DATA_DIR"] = explicit_dir.string();
    listed = f.profiles();
    CHECK_EQ(json_array_size(listed.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(listed.get(), 0), "path"), explicit_path.string());
}

TEST(darwin_chrome_profiles, cookie_fifos_are_not_opened) {
    DarwinChromeProfilesFixture f;
    fs::path profile = f.fixture(f.base / "Chrome");
    mkdir_path(profile / "Network", 0700);
    mkfifo_path(profile / "Cookies", 0600);
    mkfifo_path(profile / "Network/Cookies", 0600);
    Json listed = f.profiles();
    CHECK_EQ(json_array_size(listed.get()), static_cast<size_t>(1));
    CHECK_EQ(jfield(jat(listed.get(), 0), "path"), profile.string());
}

TEST(darwin_chrome_profiles, registered_nonconventional_profile_name_and_stable_identity) {
    DarwinChromeProfilesFixture f;
    fs::path profile = f.fixture(f.base / "Chrome Dev", "Synthetic 日本語 profile");
    Json first = f.profiles();
    Json second = f.profiles();
    CHECK_JSON_EQ(first.get(), second.get());
    CHECK_EQ(jfield(jat(first.get(), 0), "path"), profile.string());
    CHECK_REGEX(jfield(jat(first.get(), 0), "id"), "^chrome-[0-9a-f]{64}$");
}

int main(int argc, char** argv) { return test_main(argc, argv); }
