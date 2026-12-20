// Header-only C++17 test harness for the native runtime suites.
// The product stays C17; tests share these synthetic-only helpers.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <cctype>
#include <ctime>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>
#elif defined(__linux__)
#include <pty.h>
#endif

#include <jansson.h>
#include <lz4.h>
#include <openssl/evp.h>
#include <sqlite3.h>

extern char** environ;

namespace bs_test {

namespace fs = std::filesystem;
using Env = std::map<std::string, std::string>;

struct Failure : std::runtime_error {
    std::string file;
    int line;
    Failure(std::string f, int l, const std::string& message)
        : std::runtime_error(message), file(std::move(f)), line(l) {}
};

inline std::string show(const std::string& value) { return "\"" + value + "\""; }
inline std::string show(std::string_view value) { return show(std::string(value)); }
inline std::string show(const char* value) { return value ? show(std::string(value)) : "null"; }
inline std::string show(bool value) { return value ? "true" : "false"; }
inline std::string show(const fs::path& value) { return show(value.string()); }
template <class T>
std::string show(const T& value) {
    std::ostringstream stream;
    stream << value;
    return stream.str();
}

struct TestCase {
    std::string name;
    void (*function)();
};

inline std::vector<TestCase>& tests() {
    static std::vector<TestCase> value;
    return value;
}

struct Registrar {
    Registrar(const char* name, void (*function)()) {
        tests().push_back({name, function});
    }
};

#define TEST(suite, name)                                                      \
    static void suite##_##name();                                              \
    static ::bs_test::Registrar suite##_##name##_registrar(#suite "." #name,   \
                                                           suite##_##name);    \
    static void suite##_##name()

#define CHECK(...)                                                             \
    do {                                                                       \
        if (!(__VA_ARGS__))                                                    \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     "CHECK failed: " #__VA_ARGS__);           \
    } while (0)

#define CHECK_MSG(condition, message)                                          \
    do {                                                                       \
        if (!(condition))                                                      \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     std::string(message) + ": " #condition);  \
    } while (0)

#define FAIL(message)                                                          \
    throw ::bs_test::Failure(__FILE__, __LINE__, (message))

template <class A, class B>
inline void check_eq(const A& actual, const B& expected, const char* left,
                     const char* right, const char* file, int line) {
    if (!(actual == expected)) {
        throw Failure(file, line,
                      std::string("CHECK_EQ failed: ") + left + " == " + right +
                          "\n  actual:   " + show(actual) +
                          "\n  expected: " + show(expected));
    }
}

template <class A, class B>
inline void check_ne(const A& actual, const B& expected, const char* left,
                     const char* right, const char* file, int line) {
    if (actual == expected) {
        throw Failure(file, line,
                      std::string("CHECK_NE failed: ") + left + " != " + right +
                          "\n  both: " + show(actual));
    }
}

#define CHECK_EQ(actual, expected)                                             \
    ::bs_test::check_eq((actual), (expected), #actual, #expected, __FILE__,    \
                        __LINE__)
#define CHECK_NE(actual, expected)                                             \
    ::bs_test::check_ne((actual), (expected), #actual, #expected, __FILE__,    \
                        __LINE__)
#define CHECK_LT(a, b)                                                         \
    do {                                                                       \
        if (!((a) < (b)))                                                      \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     "CHECK_LT failed: " #a " < " #b);         \
    } while (0)
#define CHECK_LE(a, b)                                                         \
    do {                                                                       \
        if (!((a) <= (b)))                                                     \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     "CHECK_LE failed: " #a " <= " #b);        \
    } while (0)
#define CHECK_GT(a, b)                                                         \
    do {                                                                       \
        if (!((a) > (b)))                                                      \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     "CHECK_GT failed: " #a " > " #b);         \
    } while (0)
#define CHECK_GE(a, b)                                                         \
    do {                                                                       \
        if (!((a) >= (b)))                                                     \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     "CHECK_GE failed: " #a " >= " #b);        \
    } while (0)

#define CHECK_CONTAINS(haystack, needle)                                       \
    do {                                                                       \
        const std::string& h_ = (haystack);                                    \
        const std::string n_ = (needle);                                       \
        if (h_.find(n_) == std::string::npos)                                  \
            throw ::bs_test::Failure(                                          \
                __FILE__, __LINE__,                                            \
                "CHECK_CONTAINS failed: missing " + ::bs_test::show(n_) +      \
                    " in " + ::bs_test::show(h_));                             \
    } while (0)

#define CHECK_NOT_CONTAINS(haystack, needle)                                   \
    do {                                                                       \
        const std::string& h_ = (haystack);                                    \
        const std::string n_ = (needle);                                       \
        if (h_.find(n_) != std::string::npos)                                  \
            throw ::bs_test::Failure(                                          \
                __FILE__, __LINE__,                                            \
                "CHECK_NOT_CONTAINS failed: found " + ::bs_test::show(n_) +    \
                    " in " + ::bs_test::show(h_));                             \
    } while (0)

#define CHECK_STARTS_WITH(text, prefix)                                        \
    do {                                                                       \
        const std::string t_ = (text);                                         \
        const std::string p_ = (prefix);                                       \
        if (t_.rfind(p_, 0) != 0)                                              \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     "CHECK_STARTS_WITH failed: " +            \
                                         ::bs_test::show(t_) + " vs " +        \
                                         ::bs_test::show(p_));                 \
    } while (0)

#define CHECK_REGEX(text, pattern)                                             \
    do {                                                                       \
        const std::string t_ = (text);                                         \
        if (!std::regex_search(t_, std::regex(pattern)))                       \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     "CHECK_REGEX failed: " +                  \
                                         ::bs_test::show(t_) + " !~ " +        \
                                         ::bs_test::show(std::string(pattern))); \
    } while (0)

#define CHECK_NOT_REGEX(text, pattern)                                         \
    do {                                                                       \
        const std::string t_ = (text);                                         \
        if (std::regex_search(t_, std::regex(pattern)))                        \
            throw ::bs_test::Failure(__FILE__, __LINE__,                       \
                                     "CHECK_NOT_REGEX failed: " +             \
                                         ::bs_test::show(t_) + " ~ " +         \
                                         ::bs_test::show(std::string(pattern))); \
    } while (0)

inline int run_all(const std::string& filter = "") {
    int ran = 0;
    int failed = 0;
    for (const auto& test : tests()) {
        if (!filter.empty() && test.name.find(filter) == std::string::npos)
            continue;
        ++ran;
        try {
            test.function();
            std::cout << test.name << " ... ok\n" << std::flush;
        } catch (const Failure& error) {
            ++failed;
            std::cout << test.name << " ... FAILED\n"
                      << error.file << ":" << error.line << ": " << error.what()
                      << "\n" << std::flush;
        } catch (const std::exception& error) {
            ++failed;
            std::cout << test.name << " ... FAILED\n  exception: "
                      << error.what() << "\n" << std::flush;
        }
    }
    if (ran == 0) {
        std::cout << "No tests matched: " << filter << "\n";
        return 1;
    }
    std::cout << "Ran " << ran << " tests\n";
    if (failed) {
        std::cout << "FAILED (failures=" << failed << ")\n";
        return 1;
    }
    std::cout << "OK\n";
    return 0;
}

inline std::string& binary_path() {
    static std::string value;
    return value;
}

inline std::string absolute_path(const fs::path& path) {
    std::error_code error;
    auto absolute = fs::absolute(path, error);
    if (error) return path.string();
    return absolute.lexically_normal().string();
}

// ---------------------------------------------------------------------------
// Filesystem helpers

inline fs::path temp_base() {
    { struct stat info {}; if (::stat("/tmp/opencode", &info) == 0 && S_ISDIR(info.st_mode)) return "/tmp/opencode"; }
    const char* tmp = std::getenv("TMPDIR");
    if (tmp && *tmp) return tmp;
    return "/tmp";
}

inline void mkdir_path(const fs::path& path, mode_t mode = 0700) {
    if (::mkdir(path.c_str(), mode) != 0 && errno != EEXIST)
        throw Failure(__FILE__, __LINE__,
                      "mkdir failed: " + path.string() + ": " + std::strerror(errno));
}

inline void mkdir_p(const fs::path& path, mode_t mode = 0700) {
    if (path.empty()) return;
    std::error_code error;
    if (fs::is_directory(path, error)) return;
    if (path.has_parent_path() && path.parent_path() != path)
        mkdir_p(path.parent_path(), mode);
    mkdir_path(path, mode);
}

class TempDir {
public:
    explicit TempDir(const std::string& prefix = "bs-test-") {
        std::string pattern = (temp_base() / (prefix + "XXXXXX")).string();
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        char* made = ::mkdtemp(buffer.data());
        if (!made)
            throw Failure(__FILE__, __LINE__,
                          std::string("mkdtemp failed: ") + std::strerror(errno));
        path_ = made;
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() {
        if (!path_.empty()) {
            std::error_code error;
            fs::remove_all(path_, error);
        }
    }
    const fs::path& path() const { return path_; }
    fs::path operator/(const std::string& name) const { return path_ / name; }

private:
    fs::path path_;
};

inline void write_file(const fs::path& path, const std::string& data,
                       mode_t mode = 0600) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        throw Failure(__FILE__, __LINE__, "cannot write: " + path.string());
    stream.write(data.data(), static_cast<std::streamsize>(data.size()));
    stream.close();
    if (::chmod(path.c_str(), mode) != 0)
        throw Failure(__FILE__, __LINE__,
                      "chmod failed: " + path.string() + ": " + std::strerror(errno));
}

inline void append_file(const fs::path& path, const std::string& data) {
    std::ofstream stream(path, std::ios::binary | std::ios::app);
    if (!stream)
        throw Failure(__FILE__, __LINE__, "cannot append: " + path.string());
    stream.write(data.data(), static_cast<std::streamsize>(data.size()));
}

inline std::string read_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        throw Failure(__FILE__, __LINE__, "cannot read: " + path.string());
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

inline void chmod_path(const fs::path& path, mode_t mode) {
    if (::chmod(path.c_str(), mode) != 0)
        throw Failure(__FILE__, __LINE__,
                      "chmod failed: " + path.string() + ": " + std::strerror(errno));
}

inline void mkfifo_path(const fs::path& path, mode_t mode = 0600) {
    if (::mkfifo(path.c_str(), mode) != 0)
        throw Failure(__FILE__, __LINE__,
                      "mkfifo failed: " + path.string() + ": " + std::strerror(errno));
    ::chmod(path.c_str(), mode);
}

inline void symlink_path(const fs::path& target, const fs::path& link) {
    if (::symlink(target.c_str(), link.c_str()) != 0)
        throw Failure(__FILE__, __LINE__,
                      "symlink failed: " + link.string() + ": " + std::strerror(errno));
}

inline void unlink_path(const fs::path& path) {
    if (::unlink(path.c_str()) != 0 && errno != ENOENT)
        throw Failure(__FILE__, __LINE__,
                      "unlink failed: " + path.string() + ": " + std::strerror(errno));
}

inline void remove_path(const fs::path& path) {
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) return;
    if (S_ISDIR(info.st_mode)) {
        std::error_code error;
        fs::remove_all(path, error);
    } else {
        ::unlink(path.c_str());
    }
}

inline bool path_exists(const fs::path& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0;
}

inline bool lexists(const fs::path& path) {
    struct stat info {};
    return ::lstat(path.c_str(), &info) == 0;
}

inline bool path_is_symlink(const fs::path& path) {
    struct stat info {};
    return ::lstat(path.c_str(), &info) == 0 && S_ISLNK(info.st_mode);
}

inline bool path_is_file(const fs::path& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

inline bool path_is_dir(const fs::path& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

inline bool path_is_fifo(const fs::path& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISFIFO(info.st_mode);
}

inline mode_t file_mode(const fs::path& path) {
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0)
        throw Failure(__FILE__, __LINE__, "stat failed: " + path.string());
    return info.st_mode & 07777;
}

inline uintmax_t path_file_size(const fs::path& path) {
    std::error_code error;
    auto size = fs::file_size(path, error);
    if (error)
        throw Failure(__FILE__, __LINE__, "file_size failed: " + path.string());
    return size;
}

inline int64_t mtime_ns(const fs::path& path) {
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0)
        throw Failure(__FILE__, __LINE__, "stat failed: " + path.string());
#if defined(__APPLE__)
    return static_cast<int64_t>(info.st_mtimespec.tv_sec) * 1000000000LL +
           info.st_mtimespec.tv_nsec;
#else
    return static_cast<int64_t>(info.st_mtim.tv_sec) * 1000000000LL +
           info.st_mtim.tv_nsec;
#endif
}

inline void set_mtime_ns(const fs::path& path, int64_t stamp) {
    struct timespec times[2];
    times[0].tv_sec = static_cast<time_t>(stamp / 1000000000LL);
    times[0].tv_nsec = static_cast<long>(stamp % 1000000000LL);
    times[1] = times[0];
    if (::utimensat(AT_FDCWD, path.c_str(), times, 0) != 0)
        throw Failure(__FILE__, __LINE__, "utimensat failed: " + path.string());
}

inline std::vector<fs::path> list_dir(const fs::path& path) {
    std::vector<fs::path> result;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(path, error)) {
        if (error) break;
        result.push_back(entry.path());
    }
    if (error)
        throw Failure(__FILE__, __LINE__, "directory failed: " + path.string());
    std::sort(result.begin(), result.end());
    return result;
}

inline std::string sha256_hex(std::string_view data) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (!context || EVP_DigestInit_ex(context, EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(context, data.data(), data.size()) != 1 ||
        EVP_DigestFinal_ex(context, digest, &length) != 1) {
        if (context) EVP_MD_CTX_free(context);
        throw Failure(__FILE__, __LINE__, "SHA-256 failed");
    }
    EVP_MD_CTX_free(context);
    static const char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(length * 2);
    for (unsigned int i = 0; i < length; ++i) {
        result.push_back(hex[digest[i] >> 4]);
        result.push_back(hex[digest[i] & 15]);
    }
    return result;
}

inline std::string sha256_file(const fs::path& path) {
    return sha256_hex(read_file(path));
}

// ---------------------------------------------------------------------------
// Environment and process helpers

inline Env env_current() {
    Env value;
    for (char** entry = ::environ; entry && *entry; ++entry) {
        std::string text(*entry);
        auto split = text.find('=');
        if (split != std::string::npos)
            value[text.substr(0, split)] = text.substr(split + 1);
    }
    return value;
}

inline void env_set(Env& env, const std::string& key, const std::string& value) {
    env[key] = value;
}

inline void env_unset(Env& env, const std::string& key) { env.erase(key); }

inline void env_remove_prefix(Env& env, const std::vector<std::string>& prefixes) {
    for (auto it = env.begin(); it != env.end();) {
        bool match = false;
        for (const auto& prefix : prefixes) {
            if (it->first.rfind(prefix, 0) == 0) {
                match = true;
                break;
            }
        }
        if (match)
            it = env.erase(it);
        else
            ++it;
    }
}

inline std::string env_get(const Env& env, const std::string& key,
                           const std::string& fallback = "") {
    auto found = env.find(key);
    return found == env.end() ? fallback : found->second;
}

struct PreparedEnv {
    std::vector<std::string> storage;
    std::vector<char*> pointers;
};

inline PreparedEnv prepare_env(const Env* env) {
    PreparedEnv result;
    if (!env) {
        for (char** entry = ::environ; entry && *entry; ++entry)
            result.pointers.push_back(*entry);
        result.pointers.push_back(nullptr);
        return result;
    }
    result.storage.reserve(env->size());
    for (const auto& [key, value] : *env)
        result.storage.push_back(key + "=" + value);
    result.pointers.reserve(result.storage.size() + 1);
    for (auto& item : result.storage) result.pointers.push_back(item.data());
    result.pointers.push_back(nullptr);
    return result;
}

inline std::string find_executable(const std::string& name, const Env* env) {
    if (name.find('/') != std::string::npos) {
        return ::access(name.c_str(), X_OK) == 0 ? name : std::string();
    }
    std::string path;
    if (env) {
        auto found = env->find("PATH");
        path = found == env->end() ? "/usr/bin:/bin" : found->second;
    } else {
        const char* value = std::getenv("PATH");
        path = value ? value : "/usr/bin:/bin";
    }
    std::string::size_type start = 0;
    while (start <= path.size()) {
        auto end = path.find(':', start);
        if (end == std::string::npos) end = path.size();
        std::string directory = path.substr(start, end - start);
        if (directory.empty()) directory = ".";
        std::string candidate = directory + "/" + name;
        if (::access(candidate.c_str(), X_OK) == 0) return candidate;
        if (end == path.size()) break;
        start = end + 1;
    }
    return {};
}

inline std::optional<std::string> which(const std::string& name,
                                        const Env* env = nullptr) {
    auto found = find_executable(name, env);
    if (found.empty()) return std::nullopt;
    return found;
}

struct RunResult {
    int code = -1;
    std::string out;
    std::string err;
    bool timed_out = false;
};

struct RunOptions {
    const Env* env = nullptr;
    std::string cwd;
    int timeout_ms = 30000;
    std::string input;
    bool new_group = true;
};

inline int64_t monotonic_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
        .count();
}

class Process {
public:
    Process() = default;
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    Process(Process&& other) noexcept { *this = std::move(other); }
    Process& operator=(Process&& other) noexcept {
        if (this != &other) {
            pid_ = other.pid_;
            in_fd_ = other.in_fd_;
            out_fd_ = other.out_fd_;
            err_fd_ = other.err_fd_;
            other.pid_ = -1;
            other.in_fd_ = other.out_fd_ = other.err_fd_ = -1;
        }
        return *this;
    }
    ~Process() { close_fds(); }

    static Process spawn(const std::vector<std::string>& argv, const Env* env,
                         const std::string& cwd = "", bool new_group = false,
                         bool new_session = false) {
        if (argv.empty())
            throw Failure(__FILE__, __LINE__, "empty command");
        Process process;
        int stdin_pipe[2], stdout_pipe[2], stderr_pipe[2];
        if (::pipe(stdin_pipe) || ::pipe(stdout_pipe) || ::pipe(stderr_pipe))
            throw Failure(__FILE__, __LINE__, "pipe failed");
        std::string executable = find_executable(argv[0], env);
        if (executable.empty()) {
            ::close(stdin_pipe[0]); ::close(stdin_pipe[1]);
            ::close(stdout_pipe[0]); ::close(stdout_pipe[1]);
            ::close(stderr_pipe[0]); ::close(stderr_pipe[1]);
            process.pid_ = -1;
            process.spawn_error_ = "executable not found: " + argv[0];
            return process;
        }
        PreparedEnv prepared = prepare_env(env);
        std::vector<std::string> args = argv;
        std::vector<char*> arg_pointers;
        for (auto& arg : args) arg_pointers.push_back(arg.data());
        arg_pointers.push_back(nullptr);
        pid_t pid = ::fork();
        if (pid < 0)
            throw Failure(__FILE__, __LINE__,
                          std::string("fork failed: ") + std::strerror(errno));
        if (pid == 0) {
            ::signal(SIGPIPE, SIG_DFL);
            if (new_session)
                ::setsid();
            else if (new_group)
                ::setpgid(0, 0);
            ::dup2(stdin_pipe[0], STDIN_FILENO);
            ::dup2(stdout_pipe[1], STDOUT_FILENO);
            ::dup2(stderr_pipe[1], STDERR_FILENO);
            ::close(stdin_pipe[0]); ::close(stdin_pipe[1]);
            ::close(stdout_pipe[0]); ::close(stdout_pipe[1]);
            ::close(stderr_pipe[0]); ::close(stderr_pipe[1]);
            if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(127);
            ::execve(executable.c_str(), arg_pointers.data(), prepared.pointers.data());
            ::_exit(127);
        }
        process.pid_ = pid;
        process.in_fd_ = stdin_pipe[1];
        process.out_fd_ = stdout_pipe[0];
        process.err_fd_ = stderr_pipe[0];
        ::close(stdin_pipe[0]);
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[1]);
        for (int fd : {process.in_fd_, process.out_fd_, process.err_fd_}) {
            int flags = ::fcntl(fd, F_GETFL, 0);
            if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        return process;
    }

    pid_t pid() const { return pid_; }
    int in_fd() const { return in_fd_; }
    int out_fd() const { return out_fd_; }
    int err_fd() const { return err_fd_; }
    const std::string& spawn_error() const { return spawn_error_; }

    bool exited() {
        if (pid_ <= 0) return true;
        if (status_ready_) return true;
        int status = 0;
        pid_t result = ::waitpid(pid_, &status, WNOHANG);
        if (result == pid_) {
            status_ready_ = true;
            status_ = status;
            return true;
        }
        if (result < 0 && errno == ECHILD) {
            status_ready_ = true;
            status_ = 0;
            return true;
        }
        return false;
    }

    int wait_exit(int timeout_ms = -1) {
        if (pid_ <= 0) return -1;
        if (status_ready_) return exit_code();
        if (timeout_ms < 0) {
            int status = 0;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
            status_ready_ = true;
            status_ = status;
            return exit_code();
        }
        int64_t deadline = monotonic_ms() + timeout_ms;
        while (!exited()) {
            if (monotonic_ms() >= deadline) return kTimeout;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return exit_code();
    }

    int exit_code() const {
        if (!status_ready_) return kNotExited;
        if (WIFEXITED(status_)) return WEXITSTATUS(status_);
        if (WIFSIGNALED(status_)) return -WTERMSIG(status_);
        return -1;
    }

    void send_signal(int signal_number) {
        if (pid_ > 0) ::kill(pid_, signal_number);
    }

    void kill_group(int signal_number = SIGKILL) {
        if (pid_ > 0) {
            if (::kill(-pid_, signal_number) != 0) ::kill(pid_, signal_number);
        }
    }

    void close_fds() {
        for (int* fd : {&in_fd_, &out_fd_, &err_fd_}) {
            if (*fd >= 0) {
                ::close(*fd);
                *fd = -1;
            }
        }
    }

    void close_stdin() {
        if (in_fd_ >= 0) {
            ::close(in_fd_);
            in_fd_ = -1;
        }
    }

    bool write_input(std::string_view data, size_t& sent) {
        if (in_fd_ < 0) return sent >= data.size();
        while (sent < data.size()) {
            ssize_t written = ::write(in_fd_, data.data() + sent, data.size() - sent);
            if (written > 0) {
                sent += static_cast<size_t>(written);
            } else if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return true;
            } else if (written < 0 && errno == EINTR) {
                continue;
            } else if (written < 0 && errno == EPIPE) {
                close_stdin();
                return true;
            } else {
                return false;
            }
        }
        close_stdin();
        return true;
    }

    bool read_fd(int fd, std::string& output) {
        char buffer[65536];
        for (;;) {
            ssize_t got = ::read(fd, buffer, sizeof buffer);
            if (got > 0) {
                output.append(buffer, static_cast<size_t>(got));
            } else if (got == 0) {
                return false;  // EOF
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            } else {
                return false;
            }
        }
    }

    RunResult communicate(const std::string& input = "", int timeout_ms = 30000) {
        RunResult result;
        if (pid_ <= 0) {
            result.code = 127;
            result.err = spawn_error_.empty() ? "spawn failed" : spawn_error_;
            return result;
        }
        size_t sent = 0;
        if (input.empty()) close_stdin();
        bool out_open = out_fd_ >= 0;
        bool err_open = err_fd_ >= 0;
        bool in_open = in_fd_ >= 0;
        int64_t deadline = monotonic_ms() + timeout_ms;
        while (out_open || err_open || in_open || !exited()) {
            if (monotonic_ms() >= deadline) {
                result.timed_out = true;
                if (::kill(-pid_, SIGKILL) != 0) ::kill(pid_, SIGKILL);
                wait_exit(-1);
                break;
            }
            std::vector<struct pollfd> fds;
            if (out_open) fds.push_back({out_fd_, POLLIN, 0});
            if (err_open) fds.push_back({err_fd_, POLLIN, 0});
            if (in_open && sent < input.size()) fds.push_back({in_fd_, POLLOUT, 0});
            int wait = 20;
            int ready = fds.empty() ? 0 : ::poll(fds.data(), fds.size(), wait);
            if (ready > 0) {
                for (const auto& entry : fds) {
                    if (entry.revents == 0) continue;
                    if (entry.fd == out_fd_ && (entry.revents & (POLLIN | POLLHUP))) {
                        if (!read_fd(out_fd_, result.out)) out_open = false;
                    } else if (entry.fd == err_fd_ && (entry.revents & (POLLIN | POLLHUP))) {
                        if (!read_fd(err_fd_, result.err)) err_open = false;
                    } else if (entry.fd == in_fd_ && (entry.revents & (POLLOUT | POLLERR | POLLHUP))) {
                        if (!write_input(input, sent)) in_open = false;
                    }
                }
            }
            if (in_open && sent >= input.size() && in_fd_ >= 0) close_stdin();
            if (in_fd_ < 0) in_open = false;
            exited();
        }
        if (out_fd_ >= 0) { read_fd(out_fd_, result.out); close_fd(out_fd_); }
        if (err_fd_ >= 0) { read_fd(err_fd_, result.err); close_fd(err_fd_); }
        close_stdin();
        if (!status_ready_) wait_exit(result.timed_out ? 1000 : -1);
        result.code = result.timed_out ? -9 : exit_code();
        return result;
    }

    static constexpr int kTimeout = -9999;
    static constexpr int kNotExited = -9998;

private:
    void close_fd(int& fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
    pid_t pid_ = -1;
    int in_fd_ = -1;
    int out_fd_ = -1;
    int err_fd_ = -1;
    bool status_ready_ = false;
    int status_ = 0;
    std::string spawn_error_;
};

inline RunResult run(const std::vector<std::string>& argv,
                     const RunOptions& options = {}) {
    Process process = Process::spawn(argv, options.env, options.cwd,
                                     options.new_group);
    return process.communicate(options.input, options.timeout_ms);
}

inline RunResult run(const std::vector<std::string>& argv, const Env& env,
                     int timeout_ms = 30000, const std::string& cwd = "") {
    RunOptions options;
    options.env = &env;
    options.timeout_ms = timeout_ms;
    options.cwd = cwd;
    return run(argv, options);
}

// ---------------------------------------------------------------------------
// JSON helpers (Jansson)

struct Json {
    json_t* value = nullptr;
    Json() = default;
    explicit Json(json_t* pointer) : value(pointer) {}
    Json(const Json& other) : value(other.value ? json_deep_copy(other.value) : nullptr) {}
    Json& operator=(const Json& other) {
        if (this != &other) {
            if (value) json_decref(value);
            value = other.value ? json_deep_copy(other.value) : nullptr;
        }
        return *this;
    }
    Json(Json&& other) noexcept : value(other.value) { other.value = nullptr; }
    Json& operator=(Json&& other) noexcept {
        if (this != &other) {
            if (value) json_decref(value);
            value = other.value;
            other.value = nullptr;
        }
        return *this;
    }
    ~Json() { if (value) json_decref(value); }
    json_t* get() const { return value; }
    json_t* release() {
        json_t* result = value;
        value = nullptr;
        return result;
    }
    explicit operator bool() const { return value != nullptr; }
};

inline Json parse_json(const std::string& text, int flags = JSON_DECODE_ANY) {
    json_error_t error {};
    json_t* value = json_loads(text.c_str(), flags, &error);
    if (!value)
        throw Failure(__FILE__, __LINE__,
                      std::string("JSON parse failed: ") + error.text);
    return Json(value);
}

inline std::string dump_json(json_t* value, int flags = JSON_COMPACT | JSON_ENCODE_ANY) {
    char* text = json_dumps(value, flags);
    if (!text) throw Failure(__FILE__, __LINE__, "JSON dump failed");
    std::string result(text);
    std::free(text);
    return result;
}

inline json_t* jget(json_t* value, const char* key) {
    return json_object_get(value, key);
}
inline json_t* jat(json_t* value, size_t index) {
    return json_array_get(value, index);
}
inline std::string jstr(json_t* value) {
    const char* text = json_string_value(value);
    return text ? std::string(text) : std::string();
}
inline std::string jfield(json_t* value, const char* key) {
    return jstr(json_object_get(value, key));
}
inline bool jhas(json_t* value, const char* key) {
    return json_object_get(value, key) != nullptr;
}
inline std::vector<std::string> keys_of_json(json_t* object) {
    std::vector<std::string> keys;
    if (!json_is_object(object)) return keys;
    void* iter = json_object_iter(object);
    while (iter) {
        keys.emplace_back(json_object_iter_key(iter));
        iter = json_object_iter_next(object, iter);
    }
    return keys;
}
inline int64_t jint(json_t* value) { return json_integer_value(value); }
inline double jdouble(json_t* value) { return json_number_value(value); }
inline bool jbool(json_t* value) { return json_is_true(value); }

// ---------------------------------------------------------------------------
// SQLite helper

using SqlValue = std::variant<std::nullptr_t, int64_t, double, std::string,
                              std::vector<unsigned char>>;

class Sqlite {
public:
    Sqlite() = default;
    explicit Sqlite(const fs::path& path,
                     int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) {
        open(path, flags);
    }
    Sqlite(const Sqlite&) = delete;
    Sqlite& operator=(const Sqlite&) = delete;
    Sqlite(Sqlite&& other) noexcept : db_(other.db_) { other.db_ = nullptr; }
    Sqlite& operator=(Sqlite&& other) noexcept {
        if (this != &other) {
            close();
            db_ = other.db_;
            other.db_ = nullptr;
        }
        return *this;
    }
    ~Sqlite() { close(); }

    void open(const fs::path& path,
              int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) {
        close();
        if (sqlite3_open_v2(path.c_str(), &db_, flags, nullptr) != SQLITE_OK) {
            std::string message = db_ ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
            close();
            throw Failure(__FILE__, __LINE__, message);
        }
    }
    void close() {
        if (db_) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
    }
    sqlite3* get() const { return db_; }

    void exec(const std::string& sql) {
        char* error = nullptr;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
            std::string message = error ? error : sqlite3_errmsg(db_);
            if (error) sqlite3_free(error);
            throw Failure(__FILE__, __LINE__, "SQL failed: " + message);
        }
    }

    void exec_bind(const std::string& sql, const std::vector<SqlValue>& values) {
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK)
            throw Failure(__FILE__, __LINE__,
                          std::string("prepare failed: ") + sqlite3_errmsg(db_));
        int index = 1;
        for (const auto& value : values) {
            int status = SQLITE_OK;
            if (std::holds_alternative<std::nullptr_t>(value)) {
                status = sqlite3_bind_null(statement, index);
            } else if (std::holds_alternative<int64_t>(value)) {
                status = sqlite3_bind_int64(statement, index,
                                            std::get<int64_t>(value));
            } else if (std::holds_alternative<double>(value)) {
                status = sqlite3_bind_double(statement, index,
                                             std::get<double>(value));
            } else if (std::holds_alternative<std::string>(value)) {
                const auto& text = std::get<std::string>(value);
                status = sqlite3_bind_text(statement, index, text.data(),
                                           static_cast<int>(text.size()),
                                           SQLITE_TRANSIENT);
            } else {
                const auto& blob = std::get<std::vector<unsigned char>>(value);
                if (blob.empty())
                    status = sqlite3_bind_zeroblob(statement, index, 0);
                else
                    status = sqlite3_bind_blob(statement, index, blob.data(),
                                               static_cast<int>(blob.size()),
                                               SQLITE_TRANSIENT);
            }
            if (status != SQLITE_OK) {
                std::string message = sqlite3_errmsg(db_);
                sqlite3_finalize(statement);
                throw Failure(__FILE__, __LINE__, "bind failed: " + message);
            }
            ++index;
        }
        int step = sqlite3_step(statement);
        if (step != SQLITE_DONE && step != SQLITE_ROW) {
            std::string message = sqlite3_errmsg(db_);
            sqlite3_finalize(statement);
            throw Failure(__FILE__, __LINE__, "step failed: " + message);
        }
        sqlite3_finalize(statement);
    }

private:
    sqlite3* db_ = nullptr;
};


inline std::string& self_path() {
    static std::string value;
    return value;
}

inline int test_main(int argc, char** argv, bool binary_argument = true) {
    self_path() = argv[0];
    int index = 1;
    if (binary_argument && argc > index) {
        binary_path() = absolute_path(argv[index]);
        ++index;
    }
    std::string filter = argc > index ? argv[index] : "";
    return run_all(filter);
}

inline std::string format_string(const std::string& pattern) { return pattern; }

inline std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::string current;
    for (char c : text) {
        if (c == '\n') {
            if (!current.empty() && current.back() == '\r') current.pop_back();
            lines.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) lines.push_back(current);
    return lines;
}

inline std::vector<std::string> split_string(const std::string& text, char sep) {
    std::vector<std::string> parts;
    std::string::size_type start = 0;
    for (;;) {
        auto end = text.find(sep, start);
        if (end == std::string::npos) {
            parts.push_back(text.substr(start));
            break;
        }
        parts.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return parts;
}

inline std::string join_lines(const std::vector<std::string>& lines,
                              const std::string& separator = "\n") {
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i) out += separator;
        out += lines[i];
    }
    return out;
}

inline std::string trim(const std::string& text) {
    size_t begin = 0, end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

inline std::string replace_all(std::string text, const std::string& from,
                               const std::string& to) {
    if (from.empty()) return text;
    size_t position = 0;
    while ((position = text.find(from, position)) != std::string::npos) {
        text.replace(position, from.size(), to);
        position += to.size();
    }
    return text;
}

inline bool ends_with(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline bool starts_with(const std::string& text, const std::string& prefix) {
    return text.rfind(prefix, 0) == 0;
}

inline bool glob_match(const std::string& pattern, const std::string& text) {
    size_t p = 0, t = 0, star = std::string::npos, match = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p; ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            match = t;
        } else if (star != std::string::npos) {
            p = star + 1;
            t = ++match;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

inline std::vector<fs::path> rglob(const fs::path& root, const std::string& pattern) {
    std::vector<fs::path> result;
    std::error_code error;
    if (!fs::is_directory(root, error)) return result;
    for (auto it = fs::recursive_directory_iterator(
             root, fs::directory_options::skip_permission_denied, error);
         !error && it != fs::recursive_directory_iterator(); it.increment(error)) {
        std::string name = it->path().filename().string();
        if (glob_match(pattern, name)) result.push_back(it->path());
    }
    std::sort(result.begin(), result.end());
    return result;
}

inline std::vector<fs::path> list_dir_sorted(const fs::path& path) {
    return list_dir(path);
}

inline void check_json_equal(json_t* actual, json_t* expected, const char* left,
                             const char* right, const char* file, int line) {
    if (!json_equal(actual, expected)) {
        throw Failure(file, line,
                      std::string("CHECK_JSON_EQ failed: ") + left + " == " + right +
                          "\n  actual:   " + (actual ? dump_json(actual) : "null") +
                          "\n  expected: " + (expected ? dump_json(expected) : "null"));
    }
}

#define CHECK_JSON_EQ(actual, expected)                                        \
    ::bs_test::check_json_equal((actual), (expected), #actual, #expected,      \
                                __FILE__, __LINE__)

inline fs::path source_root(const std::vector<std::string>& required = {}) {
    fs::path root;
    const char* value = std::getenv("SESHPEEK_SOURCE_DIR");
    if (value && *value) {
        root = fs::path(value);
    } else {
#ifdef BS_SOURCE_DIR
        root = fs::path(BS_SOURCE_DIR);
#else
        root = fs::current_path();
#endif
    }
    std::error_code error;
    root = fs::weakly_canonical(root, error);
    if (!path_exists(root / "release.json"))
        throw Failure(__FILE__, __LINE__,
                      "Application source is missing required input: release.json");
    for (const auto& name : required) {
        if (!path_exists(root / name))
            throw Failure(__FILE__, __LINE__,
                          "Application source is missing required input: " + name);
    }
    return root;
}

inline Json load_release_json(const fs::path& root = source_root()) {
    return parse_json(read_file(root / "release.json"));
}

inline void wait_until(const std::function<bool()>& predicate, int timeout_ms,
                       const std::string& message) {
    int64_t deadline = monotonic_ms() + timeout_ms;
    while (!predicate()) {
        if (monotonic_ms() >= deadline)
            throw Failure(__FILE__, __LINE__, "Timed out: " + message);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

inline std::string shell_quote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'')
            out += "'\\''";
        else
            out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

inline std::string json_string_value_escaped(const std::string& text) {
    Json value(json_string(text.c_str()));
    return dump_json(value.get());
}

// ---------------------------------------------------------------------------
// Synthetic Firefox fixture helpers

inline std::string mozlz4(const std::string& raw) {
    size_t size = raw.size();
    std::string out("mozLz40\0", 8);
    uint32_t length = static_cast<uint32_t>(size);
    out.push_back(static_cast<char>(length & 0xff));
    out.push_back(static_cast<char>((length >> 8) & 0xff));
    out.push_back(static_cast<char>((length >> 16) & 0xff));
    out.push_back(static_cast<char>((length >> 24) & 0xff));
    out.push_back(static_cast<char>(std::min<size_t>(size, 15) << 4));
    if (size >= 15) {
        size_t remaining = size - 15;
        while (remaining >= 255) {
            out.push_back(static_cast<char>(255));
            remaining -= 255;
        }
        out.push_back(static_cast<char>(remaining));
    }
    out += raw;
    return out;
}

inline std::string mozlz4_compressed(const std::string& raw) {
    int bound = LZ4_compressBound(static_cast<int>(raw.size()));
    if (bound <= 0) throw Failure(__FILE__, __LINE__, "LZ4 bound failed");
    std::string compressed(static_cast<size_t>(bound), '\0');
    int size = LZ4_compress_default(raw.data(), compressed.data(),
                                    static_cast<int>(raw.size()), bound);
    if (size <= 0) throw Failure(__FILE__, __LINE__, "LZ4 compress failed");
    compressed.resize(static_cast<size_t>(size));
    std::string out("mozLz40\0", 8);
    uint32_t length = static_cast<uint32_t>(raw.size());
    out.push_back(static_cast<char>(length & 0xff));
    out.push_back(static_cast<char>((length >> 8) & 0xff));
    out.push_back(static_cast<char>((length >> 16) & 0xff));
    out.push_back(static_cast<char>((length >> 24) & 0xff));
    out += compressed;
    return out;
}

inline int64_t unix_time() {
    return static_cast<int64_t>(std::time(nullptr));
}

inline Sqlite firefox_fixture(const fs::path& profile, bool optional = true) {
    mkdir_p(profile, 0700);
    fs::path backup = profile / "sessionstore-backups";
    mkdir_p(backup, 0700);
    json_t* session = json_pack(
        "{s:[{s:[{s:[{s:s,s:s},{s:s,s:s}],s:i,s:i}]}]}",
        "windows",
        "tabs", "entries",
        "url", "https://example.test/old", "title", "Old",
        "url", "https://example.test/app/page?private=TEST-QUERY",
        "title", "Fixture\x1b[2J",
        "index", 2, "userContextId", 0);
    if (!session) throw Failure(__FILE__, __LINE__, "json_pack failed");
    Json holder(session);
    write_file(backup / "recovery.jsonlz4", mozlz4(dump_json(session)));

    Sqlite db(profile / "cookies.sqlite");
    std::string extras = optional
        ? ", sameSite INTEGER, isPartitionedAttributeSet INTEGER, creationTime INTEGER, "
          "lastAccessed INTEGER, isSession INTEGER"
        : "";
    db.exec("CREATE TABLE moz_cookies (host TEXT,path TEXT,name TEXT,value TEXT,"
            "expiry INTEGER,isSecure INTEGER,isHttpOnly INTEGER,originAttributes TEXT" +
            extras + ")");
    int64_t now = unix_time();
    struct Row {
        const char* host;
        const char* path;
        const char* name;
        const char* value;
        int64_t expiry;
        int secure;
        int http_only;
        const char* origin;
    };
    const Row rows[] = {
        {".example.test", "/", "sessionid", "TEST-SESSION-ONLY", now + 3600, 1, 1, ""},
        {"example.test", "/", "csrftoken", "TEST-CSRF-ONLY", now + 3600, 1, 0, ""},
        {"example.test", "/app", "auth_token", "TEST-AUTH-ONLY", now + 3600, 1, 1, ""},
        {"example.test", "/", "theme", "TEST-PREFERENCE", now + 3600, 0, 0, ""},
        {"other.test", "/", "sid", "TEST-OTHER-SITE", now + 3600, 0, 0, ""},
        {"example.test", "/apple", "sid", "TEST-WRONG-PATH", now + 3600, 0, 0, ""},
        {"example.test", "/", "expired", "TEST-EXPIRED", now - 3600, 0, 0, ""},
        {"example.test", "/", "sid", "TEST-OTHER-CONTAINER", now + 3600, 0, 0,
         "^userContextId=2"},
    };
    int index = 0;
    for (const auto& row : rows) {
        if (optional) {
            int64_t stamp = (now + index) * 1000000LL;
            db.exec_bind("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
                         {row.host, row.path, row.name, row.value, row.expiry,
                          static_cast<int64_t>(row.secure),
                          static_cast<int64_t>(row.http_only), row.origin,
                          static_cast<int64_t>(0), static_cast<int64_t>(0), stamp,
                          stamp, static_cast<int64_t>(0)});
        } else {
            db.exec_bind("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?)",
                         {row.host, row.path, row.name, row.value, row.expiry,
                          static_cast<int64_t>(row.secure),
                          static_cast<int64_t>(row.http_only), row.origin});
        }
        ++index;
    }
    return db;
}

// ---------------------------------------------------------------------------
// Crypto helpers (OpenSSL)

inline std::string pbkdf2_sha1(const std::string& password,
                               const std::string& salt, int iterations,
                               int length) {
    std::string out(static_cast<size_t>(length), '\0');
    if (PKCS5_PBKDF2_HMAC_SHA1(password.data(), static_cast<int>(password.size()),
                               reinterpret_cast<const unsigned char*>(salt.data()),
                               static_cast<int>(salt.size()), iterations, length,
                               reinterpret_cast<unsigned char*>(out.data())) != 1)
        throw Failure(__FILE__, __LINE__, "PBKDF2 failed");
    return out;
}

inline std::string aes128_cbc(const std::string& key, const std::string& iv,
                              const std::string& input, bool encrypt,
                              bool pad = true) {
    EVP_CIPHER_CTX* context = EVP_CIPHER_CTX_new();
    if (!context) throw Failure(__FILE__, __LINE__, "EVP_CIPHER_CTX_new failed");
    std::string output(input.size() + 32, '\0');
    int first = 0;
    int second = 0;
    auto cleanup = [&]() { EVP_CIPHER_CTX_free(context); };
    if (EVP_CipherInit_ex(context, EVP_aes_128_cbc(), nullptr,
                          reinterpret_cast<const unsigned char*>(key.data()),
                          reinterpret_cast<const unsigned char*>(iv.data()),
                          encrypt ? 1 : 0) != 1) {
        cleanup();
        throw Failure(__FILE__, __LINE__, "EVP_CipherInit failed");
    }
    EVP_CIPHER_CTX_set_padding(context, pad ? 1 : 0);
    if (EVP_CipherUpdate(context,
                         reinterpret_cast<unsigned char*>(output.data()), &first,
                         reinterpret_cast<const unsigned char*>(input.data()),
                         static_cast<int>(input.size())) != 1) {
        cleanup();
        throw Failure(__FILE__, __LINE__, "EVP_CipherUpdate failed");
    }
    if (EVP_CipherFinal_ex(context,
                           reinterpret_cast<unsigned char*>(output.data()) + first,
                           &second) != 1) {
        cleanup();
        throw Failure(__FILE__, __LINE__, "EVP_CipherFinal failed");
    }
    cleanup();
    output.resize(static_cast<size_t>(first + second));
    return output;
}

inline std::string sha1_digest(const std::string& input) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (!context || EVP_DigestInit_ex(context, EVP_sha1(), nullptr) != 1 ||
        EVP_DigestUpdate(context, input.data(), input.size()) != 1 ||
        EVP_DigestFinal_ex(context, digest, &length) != 1) {
        if (context) EVP_MD_CTX_free(context);
        throw Failure(__FILE__, __LINE__, "SHA-1 failed");
    }
    EVP_MD_CTX_free(context);
    return std::string(reinterpret_cast<const char*>(digest), length);
}

inline std::string utf16le(const std::string& input) {
    std::string out;
    for (size_t i = 0; i < input.size();) {
        unsigned char first = static_cast<unsigned char>(input[i]);
        uint32_t codepoint = 0;
        size_t length = 1;
        if (first < 0x80) {
            codepoint = first;
        } else if ((first & 0xE0) == 0xC0 && i + 1 < input.size()) {
            codepoint = ((first & 0x1F) << 6) |
                        (static_cast<unsigned char>(input[i + 1]) & 0x3F);
            length = 2;
        } else if ((first & 0xF0) == 0xE0 && i + 2 < input.size()) {
            codepoint = ((first & 0x0F) << 12) |
                        ((static_cast<unsigned char>(input[i + 1]) & 0x3F) << 6) |
                        (static_cast<unsigned char>(input[i + 2]) & 0x3F);
            length = 3;
        } else if ((first & 0xF8) == 0xF0 && i + 3 < input.size()) {
            codepoint = ((first & 0x07) << 18) |
                        ((static_cast<unsigned char>(input[i + 1]) & 0x3F) << 12) |
                        ((static_cast<unsigned char>(input[i + 2]) & 0x3F) << 6) |
                        (static_cast<unsigned char>(input[i + 3]) & 0x3F);
            length = 4;
        } else {
            codepoint = first;
        }
        if (codepoint >= 0x10000) {
            codepoint -= 0x10000;
            uint16_t high = static_cast<uint16_t>(0xD800 + (codepoint >> 10));
            uint16_t low = static_cast<uint16_t>(0xDC00 + (codepoint & 0x3FF));
            out.push_back(static_cast<char>(high & 0xFF));
            out.push_back(static_cast<char>(high >> 8));
            out.push_back(static_cast<char>(low & 0xFF));
            out.push_back(static_cast<char>(low >> 8));
        } else {
            uint16_t unit = static_cast<uint16_t>(codepoint);
            out.push_back(static_cast<char>(unit & 0xFF));
            out.push_back(static_cast<char>(unit >> 8));
        }
        i += length;
    }
    return out;
}

inline std::string base64_encode(const std::string& input) {
    std::string output(((input.size() + 2) / 3) * 4, '\0');
    int written = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(output.data()),
        reinterpret_cast<const unsigned char*>(input.data()),
        static_cast<int>(input.size()));
    output.resize(static_cast<size_t>(written));
    return output;
}

// ---------------------------------------------------------------------------
// PTY helpers

inline termios get_termios(int fd) {
    termios value {};
    if (::tcgetattr(fd, &value) != 0) {
        struct stat info {};
        int stat_ok = ::fstat(fd, &info);
        char link[256] = {0};
        std::string target;
        if (stat_ok == 0 && S_ISCHR(info.st_mode)) {
            std::string proc = "/dev/fd/" + std::to_string(fd);
            ssize_t n = ::readlink(proc.c_str(), link, sizeof(link) - 1);
            if (n > 0) target.assign(link, static_cast<size_t>(n));
        }
        throw Failure(__FILE__, __LINE__,
                      "tcgetattr failed fd=" + std::to_string(fd) +
                          " errno=" + std::to_string(errno) +
                          " isatty=" + std::to_string(::isatty(fd)) +
                          " fstat=" + std::to_string(stat_ok) +
                          " mode=" + std::to_string(stat_ok == 0 ? (info.st_mode & S_IFMT) : 0) +
                          " tty=" + target);
    }
    return value;
}

inline void set_termios(int fd, const termios& value) {
    if (::tcsetattr(fd, TCSANOW, &value) != 0)
        throw Failure(__FILE__, __LINE__, "tcsetattr failed");
}

inline bool termios_equal(const termios& left, const termios& right) {
    if (left.c_iflag != right.c_iflag || left.c_oflag != right.c_oflag ||
        left.c_cflag != right.c_cflag || left.c_lflag != right.c_lflag ||
        std::memcmp(left.c_cc, right.c_cc, sizeof(left.c_cc)) != 0)
        return false;
#if defined(__GLIBC__) || defined(__APPLE__)
    return left.c_ispeed == right.c_ispeed && left.c_ospeed == right.c_ospeed;
#else
    return true;
#endif
}

struct PtyPair {
    int master = -1;
    int slave = -1;
    std::string slave_path;
};

inline PtyPair open_pty(int rows, int cols, bool nonblocking_master = true) {
    PtyPair pair;
    struct winsize size {};
    size.ws_row = static_cast<unsigned short>(rows);
    size.ws_col = static_cast<unsigned short>(cols);
#if defined(__APPLE__) || defined(__linux__)
    char name[256] = {0};
    if (::openpty(&pair.master, &pair.slave, name, nullptr, &size) != 0)
        throw Failure(__FILE__, __LINE__, "openpty failed");
    pair.slave_path = name;
#else
    pair.master = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (pair.master < 0)
        throw Failure(__FILE__, __LINE__, "posix_openpt failed");
    if (::grantpt(pair.master) != 0 || ::unlockpt(pair.master) != 0) {
        ::close(pair.master);
        throw Failure(__FILE__, __LINE__, "grantpt/unlockpt failed");
    }
    char name[256];
    if (::ptsname_r(pair.master, name, sizeof name) != 0) {
        ::close(pair.master);
        throw Failure(__FILE__, __LINE__, "ptsname_r failed");
    }
    pair.slave_path = name;
    pair.slave = ::open(pair.slave_path.c_str(), O_RDWR | O_NOCTTY);
    if (pair.slave < 0) {
        ::close(pair.master);
        throw Failure(__FILE__, __LINE__, "open slave failed");
    }
    ::ioctl(pair.slave, TIOCSWINSZ, &size);
#endif
    if (nonblocking_master) {
        int flags = ::fcntl(pair.master, F_GETFL, 0);
        if (flags >= 0) ::fcntl(pair.master, F_SETFL, flags | O_NONBLOCK);
    }
    return pair;
}

class PtyProcess {
public:
    PtyProcess() = default;
    PtyProcess(const PtyProcess&) = delete;
    PtyProcess& operator=(const PtyProcess&) = delete;
    PtyProcess(PtyProcess&& other) noexcept { *this = std::move(other); }
    PtyProcess& operator=(PtyProcess&& other) noexcept {
        if (this != &other) {
            terminate();
            pid_ = other.pid_;
            master_ = other.master_;
            slave_ = other.slave_;
            slave_path_ = std::move(other.slave_path_);
            status_ready_ = other.status_ready_;
            status_ = other.status_;
            other.pid_ = -1;
            other.master_ = other.slave_ = -1;
            other.status_ready_ = false;
        }
        return *this;
    }
    ~PtyProcess() { terminate(); }

    static PtyProcess spawn(const std::vector<std::string>& argv, const Env* env,
                            int rows, int cols, const std::string& cwd = "",
                            bool nonblocking_master = true) {
        if (argv.empty()) throw Failure(__FILE__, __LINE__, "empty command");
        PtyProcess process;
        PtyPair pair = open_pty(rows, cols, nonblocking_master);
        process.master_ = pair.master;
        process.slave_ = pair.slave;
        process.slave_path_ = pair.slave_path;
        std::string executable = find_executable(argv[0], env);
        if (executable.empty())
            throw Failure(__FILE__, __LINE__, "executable not found: " + argv[0]);
        PreparedEnv prepared = prepare_env(env);
        std::vector<std::string> args = argv;
        std::vector<char*> pointers;
        for (auto& arg : args) pointers.push_back(arg.data());
        pointers.push_back(nullptr);
        pid_t pid = ::fork();
        if (pid < 0) throw Failure(__FILE__, __LINE__, "fork failed");
        if (pid == 0) {
            ::signal(SIGPIPE, SIG_DFL);
            ::setsid();
            int slave = ::open(process.slave_path_.c_str(), O_RDWR | O_NOCTTY);
            if (slave < 0) ::_exit(127);
            ::ioctl(slave, TIOCSCTTY, 0);
            ::dup2(slave, STDIN_FILENO);
            ::dup2(slave, STDOUT_FILENO);
            ::dup2(slave, STDERR_FILENO);
            if (slave > STDERR_FILENO) ::close(slave);
            ::close(process.master_);
            if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(127);
            ::execve(executable.c_str(), pointers.data(), prepared.pointers.data());
            ::_exit(127);
        }
        process.pid_ = pid;
        return process;
    }

    static inline ssize_t (*write_hook)(int, const void*, size_t) = nullptr;

    pid_t pid() const { return pid_; }
    int master_fd() const { return master_; }
    int slave_fd() const { return slave_; }
    int master_fd_for_diag() const { return master_; }
    const std::string& slave_path() const { return slave_path_; }

    void resize(int rows, int cols, bool notify = true) {
        struct winsize size {};
        size.ws_row = static_cast<unsigned short>(rows);
        size.ws_col = static_cast<unsigned short>(cols);
        ::ioctl(slave_, TIOCSWINSZ, &size);
        if (notify && pid_ > 0) ::kill(pid_, SIGWINCH);
    }

    bool exited() {
        if (pid_ <= 0) return true;
        if (status_ready_) return true;
        int status = 0;
        pid_t result = ::waitpid(pid_, &status, WNOHANG);
        if (result == pid_) {
            status_ready_ = true;
            status_ = status;
            return true;
        }
        if (result < 0 && errno == ECHILD) {
            status_ready_ = true;
            status_ = 0;
            return true;
        }
        return false;
    }

    int exit_code() const {
        if (!status_ready_) return Process::kNotExited;
        if (WIFEXITED(status_)) return WEXITSTATUS(status_);
        if (WIFSIGNALED(status_)) return -WTERMSIG(status_);
        return -1;
    }

    int wait_exit(int timeout_ms) {
        if (pid_ <= 0) return -1;
        if (status_ready_) return exit_code();
        if (timeout_ms < 0) {
            int status = 0;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
            status_ready_ = true;
            status_ = status;
            return exit_code();
        }
        int64_t deadline = monotonic_ms() + timeout_ms;
        while (!exited()) {
            if (monotonic_ms() >= deadline) return Process::kTimeout;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return exit_code();
    }

    void send_signal(int signal_number) {
        if (pid_ > 0) ::kill(pid_, signal_number);
    }

    void kill_group(int signal_number = SIGKILL) {
        if (pid_ > 0) {
            if (::kill(-pid_, signal_number) != 0) ::kill(pid_, signal_number);
        }
    }

    void terminate() {
        if (pid_ > 0 && !exited()) {
            ::kill(pid_, SIGTERM);
            if (wait_exit(1000) == Process::kTimeout) {
                if (::kill(-pid_, SIGKILL) != 0) ::kill(pid_, SIGKILL);
                wait_exit(2000);
            }
        } else if (pid_ > 0) {
            exited();
        }
        if (master_ >= 0) { ::close(master_); master_ = -1; }
        if (slave_ >= 0) { ::close(slave_); slave_ = -1; }
        pid_ = -1;
    }

    void close_slave() {
        if (slave_ >= 0) { ::close(slave_); slave_ = -1; }
    }
    void close_master() {
        if (master_ >= 0) { ::close(master_); master_ = -1; }
    }

    bool read_chunk(std::string& out) {
        char buffer[65536];
        for (;;) {
            ssize_t got = ::read(master_, buffer, sizeof buffer);
            if (got > 0) {
                out.append(buffer, static_cast<size_t>(got));
            } else if (got == 0) {
                return false;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            } else if (errno == EIO) {
                return false;
            } else {
                return false;
            }
        }
    }

    bool write_all(std::string_view data, int timeout_ms = 8000) {
        size_t sent = 0;
        int64_t deadline = monotonic_ms() + timeout_ms;
        while (sent < data.size()) {
            int64_t remaining = deadline - monotonic_ms();
            if (remaining <= 0) return false;
            struct pollfd entry { master_, POLLOUT, 0 };
            int ready = ::poll(&entry, 1, static_cast<int>(std::min<int64_t>(remaining, 50)));
            if (ready > 0) {
                ssize_t written = ::write(master_, data.data() + sent,
                                          data.size() - sent);
                if (written > 0) {
                    sent += static_cast<size_t>(written);
                } else if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                           errno != EINTR) {
                    return false;
                }
            }
        }
        return true;
    }

private:
    pid_t pid_ = -1;
    int master_ = -1;
    int slave_ = -1;
    std::string slave_path_;
    bool status_ready_ = false;
    int status_ = 0;
};

// ---------------------------------------------------------------------------
// Minimal loopback HTTP server for synthetic fixtures

struct HttpRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;
    std::string body;
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "application/json";
    std::string body;
};

class HttpServer {
public:
    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    explicit HttpServer(Handler handler, int port = 0) : handler_(std::move(handler)) {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ < 0) throw Failure(__FILE__, __LINE__, "socket failed");
        int yes = 1;
        ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<uint16_t>(port));
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address),
                   sizeof address) != 0)
            throw Failure(__FILE__, __LINE__, "bind failed");
        socklen_t length = sizeof address;
        if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&address),
                          &length) != 0)
            throw Failure(__FILE__, __LINE__, "getsockname failed");
        port_ = ntohs(address.sin_port);
        if (::listen(listener_, 8) != 0)
            throw Failure(__FILE__, __LINE__, "listen failed");
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, wake_) != 0)
            throw Failure(__FILE__, __LINE__, "socketpair failed");
        worker_ = std::thread([this]() { serve(); });
    }
    ~HttpServer() {
        stop_ = true;
        char byte = 'x';
        ssize_t ignored = ::write(wake_[1], &byte, 1);
        (void)ignored;
        if (listener_ >= 0) ::shutdown(listener_, SHUT_RDWR);
        if (worker_.joinable()) worker_.join();
        if (listener_ >= 0) ::close(listener_);
        if (wake_[0] >= 0) ::close(wake_[0]);
        if (wake_[1] >= 0) ::close(wake_[1]);
    }
    int port() const { return port_; }
    std::string url(const std::string& path = "/") const {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }

private:
    void serve() {
        while (!stop_) {
            struct pollfd fds[2] = {{listener_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
            int ready = ::poll(fds, 2, -1);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) break;
            if (fds[1].revents & POLLIN) break;
            if (!(fds[0].revents & POLLIN)) continue;
            int connection = ::accept(listener_, nullptr, nullptr);
            if (connection < 0) continue;
            handle(connection);
            ::close(connection);
        }
    }
    void handle(int connection) {
        std::string data;
        char buffer[4096];
        size_t header_end = std::string::npos;
        while (header_end == std::string::npos) {
            ssize_t got = ::read(connection, buffer, sizeof buffer);
            if (got <= 0) return;
            data.append(buffer, static_cast<size_t>(got));
            header_end = data.find("\r\n\r\n");
            if (data.size() > 1024 * 1024) return;
        }
        std::string header = data.substr(0, header_end);
        std::string body = data.substr(header_end + 4);
        HttpRequest request;
        std::istringstream lines(header);
        std::string line;
        std::getline(lines, line);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto split = line.find(' ');
        if (split != std::string::npos) {
            request.method = line.substr(0, split);
            auto second = line.find(' ', split + 1);
            request.path = line.substr(split + 1, second == std::string::npos
                                                   ? std::string::npos
                                                   : second - split - 1);
        }
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string key = line.substr(0, colon);
            std::string value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                value.erase(value.begin());
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            request.headers[key] = value;
        }
        auto length = request.headers.find("content-length");
        size_t wanted = length == request.headers.end()
                            ? 0
                            : static_cast<size_t>(std::strtoull(length->second.c_str(), nullptr, 10));
        while (body.size() < wanted) {
            ssize_t got = ::read(connection, buffer, sizeof buffer);
            if (got <= 0) break;
            body.append(buffer, static_cast<size_t>(got));
        }
        request.body = body.substr(0, wanted);
        HttpResponse response = handler_(request);
        const char* reason = response.status == 200 ? "OK" :
                             response.status == 403 ? "Forbidden" : "Error";
        std::ostringstream out;
        out << "HTTP/1.1 " << response.status << " " << reason << "\r\n"
            << "Content-Type: " << response.content_type << "\r\n"
            << "Content-Length: " << response.body.size() << "\r\n"
            << "Connection: close\r\n\r\n";
        std::string head = out.str();
        std::string all = head + response.body;
        size_t sent = 0;
        while (sent < all.size()) {
            ssize_t written = ::write(connection, all.data() + sent, all.size() - sent);
            if (written <= 0) break;
            sent += static_cast<size_t>(written);
        }
    }

    Handler handler_;
    int listener_ = -1;
    int wake_[2] = {-1, -1};
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

}  // namespace bs_test
