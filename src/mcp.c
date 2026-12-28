/* Local stdio MCP server: JSON-RPC 2.0 messages, one per line, stdin/stdout
 * only. Every tool result is produced by re-reading the existing CLI JSON
 * contract through this same executable, so scope resolution, redaction and
 * browser backends are never duplicated here. Nothing in this file opens a
 * listener, launches a browser, or sends an HTTP request. Tool results are
 * candidates, never proof that a server accepted them. */
#include "bsess_mcp.h"
#include "bsess_platform.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Request lines are bounded before parsing; child output is bounded while it
 * is captured. */
#define MCP_REQUEST_LIMIT (1024u * 1024u)
#define MCP_RESPONSE_LIMIT (1024u * 1024u)
#define MCP_ERROR_DIAGNOSTIC_LIMIT 4096u
#define MCP_CHILD_DIAGNOSTIC_LIMIT (16u * 1024u)
#define MCP_DEFAULT_CHILD_TIMEOUT_MS 10000L
#define MCP_CHILD_GRACE_MS 1000L
#define MCP_MAX_ARGUMENTS 8
#define MCP_MAX_ARGUMENT_BYTES (64u * 1024u)
#define MCP_MAX_ARGUMENTS_BYTES (4u * 64u * 1024u)

#define MCP_PROTOCOL_VERSION "2025-06-18"

static const char server_instructions[] =
    "Local read-only browser data for agents, extracted from persisted profiles or an "
    "already-running managed browser instance on this machine. Tools never launch a "
    "browser, send HTTP requests, or prove that a server accepted a session: cookie "
    "values are candidates only and may be stale or missing memory-only state. Cookie "
    "values are [redacted] unless the call passes reveal=true and the server was not "
    "started with --redact. There is no server authentication.";

static const char cookies_tool_schema[] =
    "{\"type\":\"object\","
    "\"additionalProperties\":false,"
    "\"properties\":{"
    "\"url\":{\"type\":\"string\",\"description\":\"Target http(s) URL whose host, path, "
    "scheme and default port scope the cookie query\"},"
    "\"profile\":{\"type\":\"string\",\"description\":\"Profile ID or directory path; "
    "omitted selects the default Firefox profile or requires a unique Chrome profile\"},"
    "\"browser\":{\"type\":\"string\",\"enum\":[\"firefox\",\"chrome\"],\"default\":"
    "\"firefox\",\"description\":\"Browser adapter; auto-detection is never performed\"},"
    "\"backend\":{\"type\":\"string\",\"enum\":[\"auto\",\"offline\",\"live\"],\"default\":"
    "\"auto\",\"description\":\"live needs an explicit instance and uses an already-running "
    "managed browser; no browser is launched\"},"
    "\"instance\":{\"type\":\"string\",\"description\":\"Managed browser instance ID for "
    "the live backend\"},"
    "\"context\":{\"type\":\"string\",\"description\":\"Browser context/container ID; "
    "omitted selects 0 for offline Firefox and default for offline Chrome\"},"
    "\"include_expired\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Include "
    "persisted expired cookies\"},"
    "\"reveal\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Explicitly return "
    "cookie values instead of [redacted]; still redacted when the server runs with --redact\"}"
    "},"
    "\"required\":[\"url\"]}";

static const char tabs_tool_schema[] =
    "{\"type\":\"object\","
    "\"additionalProperties\":false,"
    "\"properties\":{"
    "\"profile\":{\"type\":\"string\",\"description\":\"Profile ID or directory path; "
    "omitted selects the default Firefox profile or requires a unique Chrome profile\"},"
    "\"browser\":{\"type\":\"string\",\"enum\":[\"firefox\",\"chrome\"],\"default\":"
    "\"firefox\",\"description\":\"Browser adapter; saved tabs exist only for offline Firefox "
    "and the live backend\"},"
    "\"backend\":{\"type\":\"string\",\"enum\":[\"auto\",\"offline\",\"live\"],\"default\":"
    "\"auto\",\"description\":\"live needs an explicit instance and uses an already-running "
    "managed browser; no browser is launched\"},"
    "\"instance\":{\"type\":\"string\",\"description\":\"Managed browser instance ID for "
    "the live backend\"},"
    "\"context\":{\"type\":\"string\",\"description\":\"Browser context/container ID filter\"},"
    "\"reveal\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Must be false or "
    "omitted; tabs return metadata only and never include URLs, titles or secret values\"}"
    "}}";

/* ------------------------------------------------------------------------ */
/* Bounded dynamic buffers */

typedef struct {
    char *data;
    size_t size, cap;
} mcp_bytes;

static bool bytes_reserve(mcp_bytes *b, size_t extra)
{
    if (extra > SIZE_MAX - b->size - 1)
        return false;
    size_t needed = b->size + extra + 1;
    if (needed <= b->cap)
        return true;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < needed) {
        if (cap > SIZE_MAX / 2) {
            cap = needed;
            break;
        }
        cap *= 2;
    }
    char *grown = realloc(b->data, cap);
    if (!grown)
        return false;
    b->data = grown;
    b->cap = cap;
    return true;
}

static bool bytes_append(mcp_bytes *b, const char *data, size_t size)
{
    if (!bytes_reserve(b, size))
        return false;
    if (size)
        memcpy(b->data + b->size, data, size);
    b->size += size;
    b->data[b->size] = 0;
    return true;
}

static bool bytes_text(mcp_bytes *b, const char *text) { return bytes_append(b, text, strlen(text)); }

static void bytes_clear(mcp_bytes *b)
{
    if (b->data)
        OPENSSL_cleanse(b->data, b->size);
    free(b->data);
    *b = (mcp_bytes){0};
}

/* ------------------------------------------------------------------------ */
/* Helpers */

static double monotonic_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static void log_line(const char *text)
{
    if (!text || !*text)
        return;
    fprintf(stderr, BS_APP_NAME ": mcp: %s\n", text);
    fflush(stderr);
}

static json_t *parse_json_line(const char *line, size_t length)
{
    json_error_t error;
    /* Reject duplicate object keys so a conflicting "id" or "params" cannot
     * be resolved by map iteration order. */
    return json_loadb(line, length, JSON_REJECT_DUPLICATES, &error);
}

/* ------------------------------------------------------------------------ */
/* Child job: same executable, canonical CLI dispatch, bounded capture */

typedef struct {
    pid_t pid;
    int output, diagnostic; /* read ends, O_NONBLOCK */
    int status;
    char *data, *errors;
    size_t data_size, error_size;
    bool exited, fired_overflow;
    double deadline;
} mcp_job;

static void job_init(mcp_job *job) { *job = (mcp_job){.pid = -1, .output = -1, .diagnostic = -1}; }

static void job_wipe(mcp_job *job)
{
    if (job->output >= 0)
        close(job->output);
    if (job->diagnostic >= 0)
        close(job->diagnostic);
    if (job->data) {
        OPENSSL_cleanse(job->data, job->data_size ? job->data_size : 1);
        free(job->data);
    }
    if (job->errors) {
        OPENSSL_cleanse(job->errors, job->error_size ? job->error_size : 1);
        free(job->errors);
    }
    job_init(job);
}

/* Only this direct unreaped child owns the PID. Never signal a reaped PID. */
static bool job_pending(mcp_job *job)
{
    pid_t result;
    do {
        result = waitpid(job->pid, NULL, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == 0)
        return true;
    job->pid = -1;
    return false;
}

/* TERM, bounded wait, then KILL for this job's direct child; never a group. */
static void job_cancel(mcp_job *job)
{
    if (job->pid > 0 && job_pending(job)) {
        kill(job->pid, SIGTERM);
        double deadline = monotonic_seconds() + 0.2;
        while (monotonic_seconds() < deadline) {
            pid_t result = waitpid(job->pid, NULL, WNOHANG);
            if (result == job->pid || (result < 0 && errno == ECHILD)) {
                job->pid = -1;
                break;
            }
            if (result < 0 && errno != EINTR) {
                job->pid = -1;
                break;
            }
            (void)poll(NULL, 0, 10);
        }
        if (job->pid > 0 && job_pending(job)) {
            kill(job->pid, SIGKILL);
            while (waitpid(job->pid, NULL, 0) < 0 && errno == EINTR) {
            }
            job->pid = -1;
        }
    }
    job_wipe(job);
}

static bool capture_pipe_open(int fds[2])
{
    if (pipe(fds))
        return false;
    for (int i = 0; i < 2; ++i) {
        int flags = fcntl(fds[i], F_GETFD);
        if (flags < 0 || fcntl(fds[i], F_SETFD, flags | FD_CLOEXEC) < 0) {
            close(fds[0]);
            close(fds[1]);
            return false;
        }
    }
    int flags = fcntl(fds[0], F_GETFL);
    if (flags < 0 || fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    return true;
}

/* The child receives /dev/null on stdin so it can never consume the MCP
 * request stream. Its stdout/stderr never touch this process's stdout. */
static bool job_start(mcp_job *job, const char *executable, char *const argv[], long timeout_ms)
{
    int output[2], diagnostic[2];
    if (!capture_pipe_open(output))
        return false;
    if (!capture_pipe_open(diagnostic)) {
        close(output[0]);
        close(output[1]);
        return false;
    }
    pid_t child = fork();
    if (child == 0) {
        struct sigaction action = {.sa_handler = SIG_DFL};
        sigemptyset(&action.sa_mask);
        const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGPIPE, SIGCHLD};
        for (size_t i = 0; i < sizeof signals / sizeof signals[0]; ++i)
            sigaction(signals[i], &action, NULL);
        close(output[0]);
        close(diagnostic[0]);
        int input = open("/dev/null", O_RDONLY);
        if (input < 0 || dup2(input, STDIN_FILENO) < 0 || dup2(output[1], STDOUT_FILENO) < 0 ||
            dup2(diagnostic[1], STDERR_FILENO) < 0)
            _exit(126);
        if (input > STDERR_FILENO)
            close(input);
        if (output[1] > STDERR_FILENO)
            close(output[1]);
        if (diagnostic[1] > STDERR_FILENO)
            close(diagnostic[1]);
        execv(executable, argv);
        _exit(127);
    }
    close(output[1]);
    close(diagnostic[1]);
    if (child < 0) {
        close(output[0]);
        close(diagnostic[0]);
        return false;
    }
    *job = (mcp_job){.pid = child,
                     .output = output[0],
                     .diagnostic = diagnostic[0],
                     .deadline = monotonic_seconds() + (double)timeout_ms / 1000.0 +
                                 (double)MCP_CHILD_GRACE_MS / 1000.0};
    return true;
}

/* Returns false when a strict output overflow or allocation failure occurred;
 * diagnostic bytes beyond the limit are discarded silently. */
static bool job_read(mcp_job *job, int *descriptor, bool output)
{
    char buffer[8192];
    for (;;) {
        ssize_t size = read(*descriptor, buffer, sizeof buffer);
        if (size < 0) {
            if (errno == EINTR)
                continue;
            return errno == EAGAIN || errno == EWOULDBLOCK;
        }
        if (!size) {
            close(*descriptor);
            *descriptor = -1;
            return true;
        }
        size_t length = (size_t)size;
        if (output) {
            if (length > MCP_RESPONSE_LIMIT - job->data_size) {
                OPENSSL_cleanse(buffer, (size_t)size);
                job->fired_overflow = true;
                return false;
            }
            mcp_bytes view = {.data = job->data, .size = job->data_size,
                              .cap = job->data_size + 1};
            if (!bytes_append(&view, buffer, length)) {
                OPENSSL_cleanse(buffer, (size_t)size);
                return false;
            }
            job->data = view.data;
            job->data_size = view.size;
        } else {
            if (job->error_size < MCP_CHILD_DIAGNOSTIC_LIMIT) {
                size_t kept = length;
                if (kept > MCP_CHILD_DIAGNOSTIC_LIMIT - job->error_size)
                    kept = MCP_CHILD_DIAGNOSTIC_LIMIT - job->error_size;
                mcp_bytes view = {.data = job->errors, .size = job->error_size,
                                  .cap = job->error_size + 1};
                if (!bytes_append(&view, buffer, kept)) {
                    OPENSSL_cleanse(buffer, (size_t)size);
                    return false;
                }
                job->errors = view.data;
                job->error_size = view.size;
            }
        }
        OPENSSL_cleanse(buffer, (size_t)size);
    }
}

typedef enum { JOB_DONE, JOB_TIMEOUT, JOB_OVERSIZE, JOB_FAILED } mcp_job_outcome;

/* Poll both pipes until EOF and reap; cancel and wipe on any failure. The
 * deadline covers acquisition, pipe EOF and child exit. */
static mcp_job_outcome job_finish(mcp_job *job)
{
    mcp_job_outcome outcome = JOB_DONE;
    for (;;) {
        struct pollfd fds[2];
        nfds_t count = 0;
        if (job->output >= 0)
            fds[count++] = (struct pollfd){.fd = job->output, .events = POLLIN};
        if (job->diagnostic >= 0)
            fds[count++] = (struct pollfd){.fd = job->diagnostic, .events = POLLIN};
        if (count) {
            double left = job->deadline - monotonic_seconds();
            if (left <= 0) {
                outcome = JOB_TIMEOUT;
                break;
            }
            int wait_ms = (int)(left * 1000.0);
            if (wait_ms > 50)
                wait_ms = 50;
            int ready = poll(fds, count, wait_ms);
            if (ready < 0) {
                if (errno == EINTR)
                    continue;
                outcome = JOB_FAILED;
                break;
            }
            bool failed = false;
            for (nfds_t i = 0; ready > 0 && i < count; ++i) {
                if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
                    continue;
                bool output = fds[i].fd == job->output;
                if (!job_read(job, output ? &job->output : &job->diagnostic, output)) {
                    if (job->fired_overflow) {
                        outcome = JOB_OVERSIZE;
                    } else {
                        outcome = JOB_FAILED;
                    }
                    failed = true;
                    break;
                }
            }
            if (failed)
                break;
        }
        if (job->pid > 0) {
            pid_t result = waitpid(job->pid, &job->status, WNOHANG);
            if (result == job->pid) {
                job->pid = -1;
                job->exited = true;
            } else if (result < 0 && errno != EINTR) {
                job->pid = -1;
                outcome = JOB_FAILED;
                break;
            }
        }
        if (job->exited && job->output < 0 && job->diagnostic < 0)
            return JOB_DONE;
        /* Pipes closed but the child lingers: still bounded by the deadline. */
        if (monotonic_seconds() >= job->deadline) {
            outcome = JOB_TIMEOUT;
            break;
        }
    }
    job_cancel(job);
    return outcome;
}

/* ------------------------------------------------------------------------ */
/* Tool argument validation */

typedef struct {
    const char *url, *profile, *browser, *backend, *instance, *context;
    bool include_expired, reveal;
} mcp_tool_args;

static bool json_bool_field(json_t *params, const char *key, bool *out, bs_error *e)
{
    json_t *value = json_object_get(params, key);
    if (!value)
        return true;
    if (!json_is_boolean(value)) {
        bs_fail(e, BS_USAGE, "Tool argument \"%s\" must be a boolean", key);
        return false;
    }
    *out = json_is_true(value);
    return true;
}

static bool json_string_field(json_t *params, const char *key, const char **out, bs_error *e)
{
    json_t *value = json_object_get(params, key);
    if (!value)
        return true;
    if (!json_is_string(value)) {
        bs_fail(e, BS_USAGE, "Tool argument \"%s\" must be a string", key);
        return false;
    }
    const char *text = json_string_value(value);
    size_t length = json_string_length(value);
    if (!text || length == 0 || length > 4096 || memchr(text, '\0', length)) {
        bs_fail(e, BS_USAGE, "Tool argument \"%s\" must be a non-empty bounded string", key);
        return false;
    }
    *out = text;
    return true;
}

static bool validate_arguments(const char *tool, json_t *arguments, mcp_tool_args *out,
                               bs_error *e)
{
    memset(out, 0, sizeof *out);
    if (arguments && !json_is_object(arguments)) {
        bs_fail(e, BS_USAGE, "Tool arguments must be a JSON object");
        return false;
    }
    if (!arguments)
        arguments = json_object();
    bool cookie_tool = !strcmp(tool, "cookies_for");
    const char *const *keys =
        cookie_tool ? (const char *const[]){"url", "profile", "browser", "backend", "instance",
                                            "context", "include_expired", "reveal"}
                    : (const char *const[]){"profile", "browser", "backend", "instance", "context",
                                            "reveal"};
    size_t allowed = cookie_tool ? 8 : 6;
    {
        const char *key;
        json_t *value;
        json_object_foreach(arguments, key, value)
        {
            bool known = false;
            for (size_t i = 0; i < allowed; ++i)
                if (!strcmp(keys[i], key))
                    known = true;
            if (!known) {
                char message[256];
                snprintf(message, sizeof message, "Unknown argument \"%.120s\"", key);
                bs_fail(e, BS_USAGE, "%s", message);
                return false;
            }
        }
    }
    if (cookie_tool && !json_is_string(json_object_get(arguments, "url"))) {
        bs_fail(e, BS_USAGE, "Tool argument \"url\" is required and must be a string");
        return false;
    }
    if (!json_string_field(arguments, "url", &out->url, e) ||
        !json_string_field(arguments, "profile", &out->profile, e) ||
        !json_string_field(arguments, "browser", &out->browser, e) ||
        !json_string_field(arguments, "backend", &out->backend, e) ||
        !json_string_field(arguments, "instance", &out->instance, e) ||
        !json_string_field(arguments, "context", &out->context, e) ||
        !json_bool_field(arguments, "include_expired", &out->include_expired, e) ||
        !json_bool_field(arguments, "reveal", &out->reveal, e))
        return false;
    if (out->browser && strcmp(out->browser, "firefox") && strcmp(out->browser, "chrome")) {
        bs_fail(e, BS_USAGE, "Tool argument \"browser\" must be firefox or chrome");
        return false;
    }
    if (out->backend && strcmp(out->backend, "auto") && strcmp(out->backend, "offline") &&
        strcmp(out->backend, "live")) {
        bs_fail(e, BS_USAGE, "Tool argument \"backend\" must be auto, offline or live");
        return false;
    }
    if (out->instance && out->backend && !strcmp(out->backend, "offline")) {
        bs_fail(e, BS_USAGE, "Tool arguments \"instance\" and backend=offline conflict");
        return false;
    }
    if (out->backend && !strcmp(out->backend, "live") && !out->instance) {
        bs_fail(e, BS_USAGE, "backend=live requires an explicit \"instance\"");
        return false;
    }
    if (!cookie_tool && out->reveal) {
        bs_fail(e, BS_USAGE, "tabs returns metadata only; \"reveal\" must be false or omitted");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------ */
/* Building child arguments and running the self-exec CLI */

typedef struct {
    const char *items[2 * MCP_MAX_ARGUMENTS + 8];
    size_t count, bytes;
} mcp_argv;

static bool argv_add(mcp_argv *argv, const char *value)
{
    if (argv->count + 2 > sizeof argv->items / sizeof argv->items[0])
        return false;
    size_t length = strlen(value);
    if (length > MCP_MAX_ARGUMENT_BYTES || argv->bytes + length > MCP_MAX_ARGUMENTS_BYTES)
        return false;
    argv->bytes += length;
    argv->items[argv->count++] = value;
    return true;
}

static bool argv_option(mcp_argv *argv, const char *name, const char *value)
{
    if (!value)
        return true;
    return argv_add(argv, name) && argv_add(argv, value);
}

typedef struct {
    bool reaped, timeout, oversize;
    int exit_status, signal_number;
    mcp_bytes out, err;
} mcp_run_result;

static void run_result_clear(mcp_run_result *result)
{
    bytes_clear(&result->out);
    bytes_clear(&result->err);
    *result = (mcp_run_result){0};
}

/* Run this executable through the CLI parse/execute path and return its raw
 * JSON envelope. argv[0] is the application name so the child always enters
 * canonical CLI dispatch even if this executable was invoked under another
 * entry name. */
static mcp_run_result run_cli(const char *executable, const mcp_argv *argv, long timeout_ms)
{
    mcp_run_result result = {0};
    mcp_job job;
    job_init(&job);
    mcp_argv full = {{0}, 0, 0};
    argv_add(&full, BS_APP_NAME);
    for (size_t i = 0; i < argv->count; ++i)
        argv_add(&full, argv->items[i]);
    full.items[full.count] = NULL;
    if (!job_start(&job, executable, (char *const *)full.items, timeout_ms)) {
        result.reaped = true;
        bytes_text(&result.err, "Cannot start the internal CLI extraction process");
        return result;
    }
    mcp_job_outcome outcome = job_finish(&job);
    if (outcome == JOB_DONE) {
        result.reaped = true;
        if (WIFEXITED(job.status))
            result.exit_status = WEXITSTATUS(job.status);
        else if (WIFSIGNALED(job.status))
            result.signal_number = WTERMSIG(job.status);
        result.out = (mcp_bytes){.data = job.data, .size = job.data_size,
                                 .cap = job.data_size + 1};
        result.err = (mcp_bytes){.data = job.errors,
                                 .size = job.error_size,
                                 .cap = job.error_size + 1};
        job_init(&job);
    } else {
        /* Cancellation already wiped captures; nothing from the child leaks. */
        result.reaped = true;
        result.timeout = outcome == JOB_TIMEOUT;
        result.oversize = outcome == JOB_OVERSIZE;
        if (result.timeout) {
            char message[128];
            snprintf(message, sizeof message,
                     "Extraction exceeded the %ld ms timeout and was cancelled", timeout_ms);
            bytes_text(&result.err, message);
        } else if (result.oversize) {
            bytes_text(&result.err,
                       "Extraction output exceeded the 1 MiB MCP response limit and was discarded");
        } else {
            bytes_text(&result.err, "Extraction process could not be reaped");
        }
    }
    return result;
}

/* Copy bounded, control-free child diagnostics for stderr and error text. */
static void sanitize_diagnostic(const mcp_bytes *source, mcp_bytes *out, size_t limit)
{
    size_t used = 0;
    for (size_t i = 0; i < source->size && used < limit; ++i) {
        unsigned char c = (unsigned char)source->data[i];
        if (c == '\n' || c == '\r' || c == '\t') {
            if (out->size && out->data[out->size - 1] == ' ')
                continue;
            if (!bytes_text(out, " "))
                break;
            ++used;
        } else if (c < 0x20 || c == 0x7f) {
            continue;
        } else if (bytes_append(out, (const char *)&c, 1)) {
            ++used;
        } else {
            break;
        }
    }
    while (out->size && out->data[out->size - 1] == ' ') {
        out->data[--out->size] = 0;
    }
}

/* ------------------------------------------------------------------------ */
/* JSON-RPC response construction (stdout carries only these messages) */

static bool send_json(json_t *message)
{
    char *text = json_dumps(message, JSON_COMPACT | JSON_ENSURE_ASCII);
    if (!text)
        return false;
    size_t length = strlen(text);
    /* Leave headroom for the 1 MiB limit measured on the complete line. */
    bool ok = length + 1 <= MCP_RESPONSE_LIMIT &&
              fwrite(text, 1, length, stdout) == length &&
              fputc('\n', stdout) != EOF && fflush(stdout) == 0;
    OPENSSL_cleanse(text, length);
    free(text);
    return ok;
}

static bool send_error(json_t *id, int code, const char *message, bool *core)
{
    json_t *response = json_pack("{s:s,s:O,s:{s:i,s:s}}", "jsonrpc", "2.0", "id",
                                 id ? id : json_null(), "error", "code", code, "message", message);
    bool ok = response && send_json(response);
    json_decref(response);
    if (!ok)
        *core = false;
    return ok;
}

/* Tool failures use isError=true with a JSON content payload. */
/* Build one tools/call result content block explicitly instead of relying on
 * nested json_pack keys, whose behavior varies across Jansson versions. */
static bool send_tool_text(json_t *id, const char *text, bool is_error)
{
    json_t *response = json_object();
    json_t *result = json_object();
    json_t *content = json_array();
    json_t *entry = json_object();
    bool ok = response && result && content && entry;
    ok = ok && !json_object_set_new(response, "jsonrpc", json_string("2.0"));
    ok = ok && !json_object_set(response, "id", id ? id : json_null());
    ok = ok && !json_object_set_new(entry, "type", json_string("text"));
    ok = ok && !json_object_set_new(entry, "text", json_string(text));
    ok = ok && !json_array_append_new(content, entry);
    if (ok) {
        entry = NULL; /* ownership transferred to content */
        ok = !json_object_set_new(result, "content", content) &&
             !json_object_set_new(result, "isError", json_boolean(is_error)) &&
             !json_object_set_new(response, "result", result);
        if (ok)
            result = NULL; /* ownership transferred to response */
    }
    ok = ok && send_json(response);
    json_decref(entry);
    json_decref(content);
    json_decref(result);
    json_decref(response);
    return ok;
}

/* Tool failures use isError=true with a JSON content payload. */
static bool send_tool_error(json_t *id, const char *text)
{
    return send_tool_text(id, text, true);
}

static bool send_tool_success(json_t *id, const char *text)
{
    return send_tool_text(id, text, false);
}

static bool send_tool_json(json_t *id, json_t *envelope)
{
    char *text = json_dumps(envelope, JSON_COMPACT | JSON_ENSURE_ASCII);
    if (!text)
        return false;
    bool ok = send_tool_success(id, text);
    OPENSSL_cleanse(text, strlen(text));
    free(text);
    return ok;
}

/* ------------------------------------------------------------------------ */
/* Tool execution */

/* Keep only tab metadata identifiers; URLs and titles never enter the MCP
 * tabs result. Unknown extra fields are not forwarded. */
static json_t *metadata_tabs(json_t *envelope)
{
    json_t *source = json_object_get(envelope, "tabs");
    if (!json_is_array(source))
        return NULL;
    json_t *tabs = json_array();
    if (!tabs)
        return NULL;
    static const char *const fields[] = {"id", "context", "generation", "ref", "source"};
    size_t i;
    json_t *item;
    json_array_foreach(source, i, item)
    {
        if (!json_is_object(item))
            continue;
        json_t *tab = json_object();
        if (!tab)
            break;
        bool ok = true;
        for (size_t f = 0; ok && f < sizeof fields / sizeof fields[0]; ++f) {
            json_t *value = json_object_get(item, fields[f]);
            if (value && json_object_set(tab, fields[f], value)) {
                ok = false;
                break;
            }
        }
        if (!ok || json_array_append_new(tabs, tab)) {
            json_decref(tab);
            json_decref(tabs);
            return NULL;
        }
    }
    return tabs;
}

/* The CLI's own --redact converts sensitive keys to the literal "[redacted]".
 * A hidden lock (server --redact) is enforced again here, fail-closed, for
 * every nested "value" field before the envelope leaves the server. */
static void force_redact_values(json_t *node)
{
    if (json_is_array(node)) {
        size_t i;
        json_t *item;
        json_array_foreach(node, i, item) force_redact_values(item);
        return;
    }
    if (!json_is_object(node))
        return;
    const char *key;
    json_t *value;
    json_object_foreach(node, key, value)
    {
        if (!strcmp(key, "value") && !json_is_null(value))
            json_object_set_new(node, key, json_string("[redacted]"));
        else
            force_redact_values(value);
    }
}

/* Build the CLI argv for one validated tool call. The URL is passed as the
 * positional argument after "--" so it can never be parsed as an option. */
static bool build_arguments(const char *tool, const mcp_tool_args *args, const bs_options *options,
                            mcp_argv *argv, char timeout_buffer[32])
{
    snprintf(timeout_buffer, 32, "%ld", options->timeout_ms);
    bool cookie_tool = !strcmp(tool, "cookies_for");
    memset(argv, 0, sizeof *argv);
    bool ok = argv_add(argv, cookie_tool ? "cookies" : "tabs");
    if (ok && cookie_tool)
        ok = argv_add(argv, args->url);
    ok = ok && argv_add(argv, "--json") &&
              argv_add(argv, "--color=never") &&
              argv_option(argv, "--backend", args->backend) &&
              argv_option(argv, "--browser", args->browser) &&
              argv_option(argv, "--profile", args->profile) &&
              argv_option(argv, "--instance", args->instance) &&
              argv_option(argv, "--context", args->context) &&
              argv_add(argv, "--timeout-ms") && argv_add(argv, timeout_buffer);
    if (cookie_tool) {
        /* The positional URL stays before options; a leading dash URL is
         * rejected by the CLI URL parser as a usage error rather than being
         * accepted as an option. */
        if (args->include_expired)
            ok = ok && argv_add(argv, "--include-expired");
        /* Values stay redacted unless the call explicitly reveals them AND
         * the server was not started with --redact. */
        if (!args->reveal || options->redact)
            ok = ok && argv_add(argv, "--redact");
    }
    return ok;
}

static json_t *call_tool(const char *executable, const char *tool, const mcp_tool_args *args,
                         const bs_options *options, mcp_bytes *diagnostic, bool *internal,
                         bool *is_error)
{
    *internal = false;
    *is_error = false;
    long timeout_ms = options->timeout_ms > 0 ? options->timeout_ms : MCP_DEFAULT_CHILD_TIMEOUT_MS;
    if (timeout_ms > 120000)
        timeout_ms = 120000;
    bs_options child = *options;
    child.timeout_ms = timeout_ms;
    /* Clear options that do not apply to the child; only scope plus --redact
     * and timeout are forwarded. */
    child.color = "never";
    mcp_argv argv;
    char timeout_buffer[32];
    if (!build_arguments(tool, args, &child, &argv, timeout_buffer)) {
        bytes_text(diagnostic, "Tool arguments exceed the internal MCP limits");
        *internal = true;
        return NULL;
    }
    mcp_run_result run = run_cli(executable, &argv, timeout_ms);
    if (run.timeout || run.oversize || !run.reaped) {
        sanitize_diagnostic(&run.err, diagnostic, MCP_ERROR_DIAGNOSTIC_LIMIT);
        log_line(diagnostic->data ? diagnostic->data : "Extraction failed");
        run_result_clear(&run);
        return NULL;
    }
    if (run.signal_number) {
        bytes_text(diagnostic, "Extraction process terminated unexpectedly");
        log_line(diagnostic->data);
        *internal = true;
        run_result_clear(&run);
        return NULL;
    }
    if (run.exit_status != 0) {
        sanitize_diagnostic(&run.err, diagnostic, MCP_ERROR_DIAGNOSTIC_LIMIT);
        if (!diagnostic->size)
            bytes_text(diagnostic, "Extraction failed for the requested scope");
        log_line(diagnostic->data);
        *is_error = true;
        /* Error content carries the CLI exit code, never a success envelope. */
        json_t *error = json_pack("{s:i,s:s,s:i}", "exit_code", run.exit_status, "message",
                                  diagnostic->data ? diagnostic->data : "Extraction failed",
                                  "error", run.exit_status);
        run_result_clear(&run);
        return error;
    }
    sanitize_diagnostic(&run.err, diagnostic, MCP_ERROR_DIAGNOSTIC_LIMIT);
    if (diagnostic->size)
        log_line(diagnostic->data);
    json_t *envelope = parse_json_line(run.out.data ? run.out.data : "", run.out.size);
    run_result_clear(&run);
    if (!envelope || (!json_is_object(envelope) && !json_is_array(envelope))) {
        json_decref(envelope);
        bytes_text(diagnostic, "Extraction returned invalid JSON");
        log_line(diagnostic->data);
        *internal = true;
        return NULL;
    }
    bool cookie_tool = !strcmp(tool, "cookies_for");
    if (cookie_tool) {
        if (!json_is_array(json_object_get(envelope, "cookies"))) {
            json_decref(envelope);
            bytes_text(diagnostic, "Extraction returned an invalid cookie envelope");
            log_line(diagnostic->data);
            *internal = true;
            return NULL;
        }
        json_object_set_new(
            envelope, "validation",
            json_string("not-tested; candidates only; no HTTP request was sent and server "
                        "acceptance is not proven"));
        if (options->redact)
            force_redact_values(envelope);
    } else {
        /* The CLI `tabs --json` contract is a bare JSON array of tab records;
         * other envelopes are not silently accepted. */
        if (!json_is_array(envelope)) {
            json_decref(envelope);
            bytes_text(diagnostic, "Extraction returned invalid tab metadata");
            log_line(diagnostic->data);
            *internal = true;
            return NULL;
        }
        json_t *wrapped = json_pack("{s:O}", "tabs", envelope);
        if (!wrapped) {
            json_decref(envelope);
            bytes_text(diagnostic, "Out of memory");
            log_line(diagnostic->data);
            *internal = true;
            return NULL;
        }
        json_decref(envelope);
        envelope = wrapped;
        json_t *tabs = metadata_tabs(envelope);
        if (!tabs) {
            json_decref(envelope);
            bytes_text(diagnostic, "Extraction returned invalid tab metadata");
            log_line(diagnostic->data);
            *internal = true;
            return NULL;
        }
        /* Replace full CLI tabs (which include URLs/titles) with metadata-only
         * records sharing the same IDs/contexts/refs. */
        json_object_set_new(envelope, "tabs", tabs);
    }
    return envelope;
}

/* ------------------------------------------------------------------------ */
/* Request dispatch */

typedef struct {
    const char *executable;
    const bs_options *options;
} mcp_server;

static bool send_initialize(json_t *id, bool *core)
{
    /* Build with explicit ownership: json_pack with nested arrays/objects
     * leaves partial allocations behind on allocation failure. */
    json_t *response = json_object();
    json_t *result = json_object();
    json_t *info = json_object();
    json_t *caps = json_object();
    json_t *tools = json_object();
    bool ok = response && result && info && caps && tools;
    ok = ok && !json_object_set_new(response, "jsonrpc", json_string("2.0"));
    ok = ok && !json_object_set(response, "id", id ? id : json_null());
    ok = ok && !json_object_set_new(result, "protocolVersion", json_string(MCP_PROTOCOL_VERSION));
    ok = ok && !json_object_set_new(info, "name", json_string(BS_APP_NAME));
    ok = ok && !json_object_set_new(info, "version", json_string(BSESS_VERSION));
    ok = ok && !json_object_set_new(result, "serverInfo", info);
    if (ok)
        info = NULL;
    ok = ok && !json_object_set_new(tools, "listChanged", json_false());
    ok = ok && !json_object_set_new(caps, "tools", tools);
    if (ok)
        tools = NULL;
    ok = ok && !json_object_set_new(result, "capabilities", caps);
    if (ok)
        caps = NULL;
    ok = ok && !json_object_set_new(result, "instructions", json_string(server_instructions));
    ok = ok && !json_object_set_new(response, "result", result);
    if (ok)
        result = NULL;
    ok = ok && send_json(response);
    json_decref(info);
    json_decref(tools);
    json_decref(caps);
    json_decref(result);
    json_decref(response);
    if (!ok)
        *core = false;
    return ok;
}

static bool send_tools_list(json_t *id, bool *core)
{
    char *payload = NULL;
    size_t size = 0;
    FILE *stream = open_memstream(&payload, &size);
    if (!stream) {
        *core = false;
        return false;
    }
    fprintf(stream,
            "{\"tools\":["
            "{\"name\":\"cookies_for\",\"title\":\"Cookies for URL\","
            "\"description\":\"Extract cookies applicable to one URL from a local persisted "
            "profile or an already-running managed browser instance, using the same RFC 6265 "
            "scope checks as the CLI. Values are [redacted] by default; reveal=true returns "
            "values only when the server was not started with --redact. Results are candidates "
            "only; no HTTP request is sent and server acceptance is not tested.\","
            "\"inputSchema\":%s},"
            "{\"name\":\"tabs\",\"title\":\"Saved or live tabs\","
            "\"description\":\"List saved Firefox tabs or tabs of an already-running managed "
            "browser instance as metadata only (IDs, context, generation, ref, source). URLs, "
            "titles and secret values are never returned. No browser is launched.\","
            "\"inputSchema\":%s}]}",
            cookies_tool_schema, tabs_tool_schema);
    if (fclose(stream) || !payload) {
        free(payload);
        *core = false;
        return false;
    }
    /* Parse and re-serialize the complete tools payload directly into the
     * response; ownership stays in two flat objects with no nested s:O. */
    json_t *parsed = parse_json_line(payload, size);
    free(payload);
    if (!parsed) {
        *core = false;
        return false;
    }
    json_t *response = json_object();
    json_t *result = json_object();
    bool ok = response && result;
    ok = ok && !json_object_set_new(response, "jsonrpc", json_string("2.0"));
    ok = ok && !json_object_set(response, "id", id ? id : json_null());
    ok = ok && !json_object_set(result, "tools", json_object_get(parsed, "tools"));
    ok = ok && !json_object_set_new(response, "result", result);
    if (ok)
        result = NULL; /* ownership transferred to response */
    ok = ok && send_json(response);
    json_decref(result);
    json_decref(response);
    json_decref(parsed);
    if (!ok)
        *core = false;
    return ok;
}

static bool send_ping(json_t *id, bool *core)
{
    json_t *response = json_pack("{s:s,s:O,s:{}}", "jsonrpc", "2.0", "id", id ? id : json_null(),
                                 "result");
    bool ok = response && send_json(response);
    json_decref(response);
    if (!ok)
        *core = false;
    return ok;
}

/* Returns the JSON-RPC error code when a validation failure is known; the
 * caller falls back to -32602 for validation and -32603 for internal. */
static bool call_tool_response(mcp_server *server, json_t *id, const char *tool,
                               json_t *arguments, bool *core)
{
    bs_error e = {0};
    mcp_tool_args args;
    if (!validate_arguments(tool, arguments, &args, &e)) {
        /* Invalid params is a JSON-RPC error, not an isError tool result. */
        return send_error(id, -32602, e.message, core);
    }
    mcp_bytes diagnostic = {0};
    bool internal = false, is_error = false;
    json_t *payload =
        call_tool(server->executable, tool, &args, server->options, &diagnostic, &internal,
                  &is_error);
    bool written = false;
    if (!payload) {
        const char *message = diagnostic.data ? diagnostic.data : "Extraction failed";
        json_t *body = json_pack("{s:i,s:s}", "error", internal ? -32603 : 3, "message", message);
        char *text = body ? json_dumps(body, JSON_COMPACT | JSON_ENSURE_ASCII) : NULL;
        json_decref(body);
        if (text) {
            written = send_tool_error(id, text);
            OPENSSL_cleanse(text, strlen(text));
            free(text);
        }
        if (!written)
            *core = false;
    } else if (is_error) {
        /* CLI failure envelope: the child exited non-zero and stdout was empty.
         * Propagate as an isError tool result carrying the CLI exit code. */
        json_t *body = json_pack("{s:i,s:i,s:s}", "error",
                                 (int)json_integer_value(json_object_get(payload, "error")),
                                 "exit_code",
                                 (int)json_integer_value(json_object_get(payload, "exit_code")),
                                 "message",
                                 json_string_value(json_object_get(payload, "message"))
                                     ? json_string_value(json_object_get(payload, "message"))
                                     : "Extraction failed");
        char *text = body ? json_dumps(body, JSON_COMPACT | JSON_ENSURE_ASCII) : NULL;
        json_decref(body);
        if (text) {
            written = send_tool_error(id, text);
            OPENSSL_cleanse(text, strlen(text));
            free(text);
        }
        if (!written)
            *core = false;
    } else {
        written = send_tool_json(id, payload);
        if (!written)
            *core = false;
    }
    json_decref(payload);
    bytes_clear(&diagnostic);
    return written;
}

static bool dispatch_message(mcp_server *server, json_t *message, bool *core)
{
    if (!json_is_object(message))
        return send_error(json_null(), -32600, "Request must be a JSON object", core);
    if (json_object_size(message) == 0)
        return send_error(json_null(), -32600, "Request must not be empty", core);
    json_t *version_value = json_object_get(message, "jsonrpc");
    const char *version = json_string_value(version_value);
    json_t *id = json_object_get(message, "id");
    const char *id_kind = !id ? "absent"
                               : json_is_string(id) ? "string"
                               : json_is_integer(id) ? "integer"
                               : json_is_null(id) ? "null"
                                                   : "invalid";
    if (!version_value) {
        return send_error(json_string_value(id) || json_is_integer(id) || json_is_null(id)
                              ? id
                              : json_null(),
                          -32600, "jsonrpc must be \"2.0\"", core);
    }
    if (!version || strcmp(version, "2.0")) {
        return send_error(json_is_string(id) || json_is_integer(id) ? id : json_null(), -32600,
                          "Unsupported jsonrpc version", core);
    }
    if (strcmp(id_kind, "absent") && strcmp(id_kind, "string") && strcmp(id_kind, "integer") &&
        strcmp(id_kind, "null"))
        return send_error(json_null(), -32600, "id must be a string, integer or null", core);
    bool has_id = strcmp(id_kind, "absent") != 0;
    json_t *use_id = has_id ? id : json_null();
    json_t *method_value = json_object_get(message, "method");
    if (!json_is_string(method_value)) {
        /* A notification (no id) is never answered, even when malformed. */
        if (!has_id)
            return true;
        return send_error(use_id, -32600, "method must be a string", core);
    }
    const char *method = json_string_value(method_value);
    json_t *params = json_object_get(message, "params");
    if (!strcmp(method, "notifications/initialized")) {
        /* MCP sends this notification without an id; ignore any stray id and
         * emit nothing so stdout only carries request responses. */
        return true;
    }
    if (!strcmp(method, "notifications/cancelled") ||
        !strcmp(method, "notifications/roots/list_changed"))
        return true;
    if (!has_id) {
        /* Unknown notifications are silently ignored per JSON-RPC. */
        return true;
    }
    if (params && !json_is_null(params) && !json_is_object(params))
        return send_error(use_id, -32602, "params must be an object", core);
    if (!strcmp(method, "initialize"))
        return send_initialize(use_id, core);
    if (!strcmp(method, "ping"))
        return send_ping(use_id, core);
    if (!strcmp(method, "tools/list"))
        return send_tools_list(use_id, core);
    if (!strcmp(method, "tools/call")) {
        json_t *name = params ? json_object_get(params, "name") : NULL;
        if (!json_is_string(name))
            return send_error(use_id, -32602, "tools/call params must include a string name",
                              core);
        const char *tool = json_string_value(name);
        if (strcmp(tool, "cookies_for") && strcmp(tool, "tabs")) {
            char text[256];
            snprintf(text, sizeof text, "Unknown tool: %.120s", tool);
            return send_error(use_id, -32602, text, core);
        }
        return call_tool_response(server, use_id, tool, params ? json_object_get(params, "arguments")
                                                               : NULL,
                                  core);
    }
    /* Known MCP methods not implemented by this minimum server are invalid
     * requests, not silently accepted. */
    return send_error(use_id, -32601, "Method not found", core);
}

static bool send_oversized(bool *core)
{
    return send_error(json_null(), -32600, "Request line exceeds the 1 MiB MCP limit", core);
}

static bool handle_line(mcp_server *server, const char *line, size_t length, bool *core)
{
    json_t *message = parse_json_line(line, length);
    if (!message)
        return send_error(json_null(), -32700, "Parse error", core);
    /* A single message object is the transport contract. Arrays are not a
     * supported batch; report them as an invalid request. */
    if (json_is_array(message)) {
        bool ok = send_error(json_null(), -32600, "Batch requests are not supported", core);
        json_decref(message);
        return ok;
    }
    bool ok = dispatch_message(server, message, core);
    json_decref(message);
    return ok;
}

int bs_mcp_run(const bs_options *options, bs_error *error)
{
    char executable[PATH_MAX];
    if (bs_executable_path(executable, sizeof executable) < 0) {
        bs_fail(error, BS_IO, "Cannot resolve the running executable for MCP extraction");
        return error->code;
    }
    mcp_server server = {.executable = executable, .options = options};
    bool core = true;
    mcp_bytes line = {0};
    bool discarding = false;
    for (;;) {
        char buffer[65536];
        /* Poll before reading: a pipe may deliver a full line and EOF
         * together, and the line must be dispatched before EOF ends the loop. */
        struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
        int ready = poll(&input, 1, -1);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            core = false;
            break;
        }
        ssize_t size = read(STDIN_FILENO, buffer, sizeof buffer);
        if (size < 0) {
            if (errno == EINTR)
                continue;
            core = false;
            break;
        }
        if (!size)
            break;
        for (ssize_t i = 0; i < size; ++i) {
            char c = buffer[i];
            if (discarding) {
                if (c == '\n')
                    discarding = false;
                continue;
            }
            if (c == '\n') {
                size_t length = line.size;
                if (length && line.data[length - 1] == '\r')
                    --length;
                if (length == 0) {
                    line.size = 0;
                    continue;
                }
                if (!handle_line(&server, line.data, length, &core))
                    goto done;
                line.size = 0;
                if (line.data)
                    line.data[0] = 0;
                continue;
            }
            if (line.size + 1 > MCP_REQUEST_LIMIT) {
                /* One error per oversized line; the rest is discarded through
                 * the next newline so the stream stays aligned. */
                line.size = 0;
                discarding = true;
                if (!send_oversized(&core))
                    goto done;
                continue;
            }
            if (!bytes_reserve(&line, 1)) {
                core = false;
                goto done;
            }
            line.data[line.size++] = c;
            line.data[line.size] = 0;
        }
    }
    /* An unterminated trailing line is still processed when not oversized. */
    if (!discarding && line.size) {
        size_t length = line.size;
        if (length && line.data[length - 1] == '\r')
            --length;
        if (length && !handle_line(&server, line.data, length, &core))
            core = false;
    } else if (discarding) {
        send_oversized(&core);
    }
done:
    bytes_clear(&line);
    if (fflush(stdout) || ferror(stdout))
        core = false;
    if (!core) {
        log_line("Transport failed; exiting");
        if (error && !error->code)
            bs_fail(error, BS_IO, "MCP transport failed");
        return error && error->code ? error->code : BS_IO;
    }
    return 0;
}
