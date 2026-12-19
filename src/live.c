#include "bsess.h"
#include "bsess_process.h"
#include "bsess_ws.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Only private, locally launched instances are accepted. No attach-by-URL API. */
typedef struct {
    char *root, *dir, *manifest;
    json_t *meta;
} instance;

typedef struct {
    bs_ws socket;
    unsigned next_id;
} wire;
typedef struct {
    char *data;
    size_t size;
    bool overflow;
} buffer;
static volatile sig_atomic_t cancelled;
static volatile sig_atomic_t guardian_stop;

static char *chrome_endpoint(const char *profile);
static bool sleep_start(double deadline);
static bool google_chrome_binary(const char *binary, double deadline, bs_error *e);
static unsigned free_port(bs_error *e);

/* Unlike the public convenience helper, protocol fields distinguish absent
 * strings from empty strings. All required fields are checked before use. */
static const char *protocol_string(const json_t *o, const char *key)
{
    return json_string_value(json_object_get(o, key));
}

static void cancel_handler(int sig)
{
    (void)sig;
    cancelled = 1;
}
static void guardian_handler(int sig)
{
    (void)sig;
    guardian_stop = 1;
}

typedef struct {
    struct sigaction intr, term;
} signals;
static void signals_begin(signals *old)
{
    struct sigaction sa = {0};
    sa.sa_handler = cancel_handler;
    sigemptyset(&sa.sa_mask);
    cancelled = 0;
    sigaction(SIGINT, &sa, &old->intr);
    sigaction(SIGTERM, &sa, &old->term);
}
static void signals_end(signals *old)
{
    sigaction(SIGINT, &old->intr, NULL);
    sigaction(SIGTERM, &old->term, NULL);
}

static double deadline_for(const bs_options *o)
{
    return bs_now() + (double)(o->timeout_ms > 0 ? o->timeout_ms : 15000) / 1000.0;
}

static bool wait_fd(int fd, short events, double deadline, bs_error *e)
{
    while (!cancelled) {
        double left = deadline - bs_now();
        if (left <= 0) {
            bs_fail(e, BS_BUSY, "Live protocol operation timed out");
            return false;
        }
        int ms = left > 0.2 ? 200 : (int)(left * 1000.0) + 1;
        struct pollfd p = {.fd = fd, .events = events};
        int n = poll(&p, 1, ms);
        if (n > 0 && (p.revents & events))
            return true;
        if (n > 0 && (p.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            bs_fail(e, BS_PROTOCOL, "Live protocol connection closed");
            return false;
        }
        if (n < 0 && errno != EINTR)
            break;
    }
    bs_fail(e, cancelled ? BS_BUSY : BS_IO,
            cancelled ? "Live operation interrupted" : "Live socket polling failed");
    return false;
}

static char *join(const char *a, const char *b)
{
    char *p = NULL;
    if (asprintf(&p, "%s/%s", a, b) < 0)
        return NULL;
    return p;
}

static bool private_dir(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
           !(st.st_mode & 0077);
}

/* fd-relative removal never follows symlinks, including browser-created links. */
static void remove_contents(int fd)
{
    int copy = dup(fd);
    if (copy < 0)
        return;
    DIR *d = fdopendir(copy);
    if (!d) {
        close(copy);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        struct stat st;
        if (fstatat(fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW))
            continue;
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(fd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) {
                remove_contents(sub);
                close(sub);
            }
            unlinkat(fd, ent->d_name, AT_REMOVEDIR);
        } else
            unlinkat(fd, ent->d_name, 0);
    }
    closedir(d);
}

static void remove_instance(const char *dir)
{
    if (!private_dir(dir))
        return;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        remove_contents(fd);
        close(fd);
        rmdir(dir);
    }
    char *manifest = NULL;
    if (asprintf(&manifest, "%s.json", dir) >= 0) {
        unlink(manifest);
        free(manifest);
    }
}

static void instance_free(instance *i)
{
    free(i->root);
    free(i->dir);
    free(i->manifest);
    json_decref(i->meta);
    memset(i, 0, sizeof(*i));
}

static bool valid_id(const char *id)
{
    if (!id || strlen(id) != 32)
        return false;
    for (size_t n = 0; n < 32; ++n)
        if (!((id[n] >= '0' && id[n] <= '9') || (id[n] >= 'a' && id[n] <= 'f')))
            return false;
    return true;
}

static bool owned_process(json_t *m, const char *pid_key, const char *start_key, bool group_leader)
{
    json_int_t v = json_integer_value(json_object_get(m, pid_key));
    const char *start = protocol_string(m, start_key);
    if (v <= 1 || v > INT_MAX || !start || !*start)
        return false;
    return bs_process_matches((pid_t)v, strtoull(start, NULL, 10), group_leader);
}

static bool instance_load(const bs_options *o, instance *i, bs_error *e)
{
    memset(i, 0, sizeof(*i));
    if (!valid_id(o->instance)) {
        bs_fail(e, BS_USAGE, "An explicit managed --instance ID is required");
        return false;
    }
    i->root = bs_runtime_root(e);
    if (!i->root)
        return false;
    i->dir = join(i->root, o->instance);
    if (i->dir && asprintf(&i->manifest, "%s.json", i->dir) < 0)
        i->manifest = NULL;
    if (!i->manifest || !private_dir(i->dir)) {
        bs_fail(e, BS_SOURCE, "Managed instance is absent or not private");
        goto fail;
    }
    struct stat st;
    if (lstat(i->manifest, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 0077) || st.st_size > 65536) {
        bs_fail(e, BS_PERMISSION, "Managed instance manifest is not a private regular file");
        goto fail;
    }
    i->meta = bs_read_json(i->manifest, e);
    if (!i->meta)
        goto fail;
    const char *id = protocol_string(i->meta, "instance");
    const char *browser = protocol_string(i->meta, "browser");
    if (!id || strcmp(id, o->instance) || !browser ||
        (strcmp(browser, "chrome") && strcmp(browser, "firefox")) ||
        json_integer_value(json_object_get(i->meta, "uid")) != (json_int_t)getuid()) {
        bs_fail(e, BS_PERMISSION, "Managed manifest identity is invalid");
        goto fail;
    }
    if (o->browser && strcmp(o->browser, browser)) {
        bs_fail(e, BS_USAGE, "Browser does not match the managed instance");
        goto fail;
    }
    if (o->profile) {
        char *managed_profile = join(i->dir, "profile");
        if (!managed_profile) {
            bs_fail(e, BS_IO, "Cannot verify managed profile selection");
            goto fail;
        }
        bool match = !strcmp(o->profile, id) || !strcmp(o->profile, managed_profile);
        free(managed_profile);
        if (!match) {
            bs_fail(e, BS_USAGE,
                    "Profile does not match the explicit managed instance; use its ID or private "
                    "profile path");
            goto fail;
        }
    }
    if (!owned_process(i->meta, "owner_pid", "owner_start", true) ||
        !owned_process(i->meta, "pid", "process_start", false)) {
        bs_fail(e, BS_SOURCE, "Managed instance process identity is no longer live");
        goto fail;
    }
    return true;
fail:
    instance_free(i);
    return false;
}

char *bs_instance_browser(const bs_options *o, bs_error *e)
{
    instance i = {0};
    if (!instance_load(o, &i, e))
        return NULL;
    char *browser = strdup(bs_str(i.meta, "browser"));
    instance_free(&i);
    if (!browser)
        bs_fail(e, BS_IO, "Out of memory");
    return browser;
}

static size_t http_write(char *data, size_t a, size_t b, void *userdata)
{
    buffer *out = userdata;
    if (a && b > SIZE_MAX / a)
        return 0;
    size_t n = a * b;
    if (n > BS_LIMIT - out->size) {
        out->overflow = true;
        return 0;
    }
    char *p = realloc(out->data, out->size + n + 1);
    if (!p)
        return 0;
    out->data = p;
    memcpy(p + out->size, data, n);
    out->size += n;
    p[out->size] = '\0';
    return n;
}
static int http_progress(void *unused, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)unused;
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    return cancelled != 0;
}

static bool loopback_url(const char *url, bool websocket, unsigned *port, const char **path)
{
    const char *prefix = websocket ? "ws://127.0.0.1:" : "http://127.0.0.1:";
    if (!url || strncmp(url, prefix, strlen(prefix)))
        return false;
    const char *p = url + strlen(prefix);
    if (*p < '1' || *p > '9')
        return false;
    char *end;
    unsigned long n = strtoul(p, &end, 10);
    if (n > 65535 || *end != '/')
        return false;
    for (const char *s = end; *s; ++s)
        if ((unsigned char)*s <= 32 || *s == 127)
            return false;
    *port = (unsigned)n;
    *path = end;
    return true;
}

static json_t *http_json(const char *url, const char *method, json_t *body, double deadline,
                         bs_error *e)
{
    unsigned port;
    const char *path;
    if (!loopback_url(url, false, &port, &path)) {
        bs_fail(e, BS_PERMISSION, "Only managed IPv4 loopback HTTP endpoints are permitted");
        return NULL;
    }
    (void)port;
    (void)path;
    double left = deadline - bs_now();
    if (left <= 0 || cancelled) {
        bs_fail(e, BS_BUSY, "Live operation timed out or interrupted");
        return NULL;
    }
    CURL *c = curl_easy_init();
    if (!c) {
        bs_fail(e, BS_IO, "Cannot initialize libcurl");
        return NULL;
    }
    buffer out = {0};
    char *data = body ? json_dumps(body, JSON_COMPACT) : NULL;
    struct curl_slist *headers = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_PROXY, "");
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)(left * 1000.0) + 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, (long)(left * 1000.0) + 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, http_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, http_progress);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
    if (data)
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, data);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(c);
    curl_slist_free_all(headers);
    free(data);
    json_t *result = NULL;
    if (rc != CURLE_OK)
        bs_fail(e, cancelled ? BS_BUSY : BS_PROTOCOL,
                out.overflow ? "HTTP response exceeds BS_LIMIT" : "Managed HTTP request failed: %s",
                curl_easy_strerror(rc));
    else if (status < 200 || status >= 300)
        bs_fail(e, BS_PROTOCOL, "Managed HTTP endpoint returned status %ld", status);
    else {
        json_error_t je;
        result = json_loadb(out.data ? out.data : "", out.size, JSON_REJECT_DUPLICATES, &je);
        if (!json_is_object(result)) {
            json_decref(result);
            result = NULL;
            bs_fail(e, BS_PROTOCOL, "Managed HTTP endpoint returned invalid JSON");
        }
    }
    free(out.data);
    return result;
}

static void wire_close(wire *w)
{
    bs_ws_close(&w->socket);
    w->next_id = 0;
}

static bool wire_open(wire *w, const char *url, double deadline, bs_error *e)
{
    memset(w, 0, sizeof(*w));
    bs_ws_init(&w->socket);
    if (!bs_ws_connect(&w->socket, url, &cancelled, deadline, e)) {
        wire_close(w);
        return false;
    }
    return true;
}

static bool wire_send(wire *w, unsigned opcode, const void *data, size_t n, bs_error *e)
{
    return bs_ws_send(&w->socket, opcode, data, n, e);
}

static json_t *wire_read(wire *w, bs_error *e)
{
    return bs_ws_read_json(&w->socket, e);
}

static json_t *rpc(wire *w, const char *method, json_t *params, const char *session, bs_error *e)
{
    unsigned id = ++w->next_id;
    json_t *request = json_pack("{s:i,s:s,s:O}", "id", (int)id, "method", method, "params", params);
    if (session)
        json_object_set_new(request, "sessionId", json_string(session));
    char *text = json_dumps(request, JSON_COMPACT);
    json_decref(request);
    if (!text) {
        bs_fail(e, BS_IO, "Cannot encode protocol request");
        return NULL;
    }
    bool ok = wire_send(w, 1, text, strlen(text), e);
    free(text);
    if (!ok)
        return NULL;
    for (unsigned events = 0; events < 100000; ++events) {
        json_t *reply = wire_read(w, e);
        if (!reply)
            return NULL;
        if (json_integer_value(json_object_get(reply, "id")) != (json_int_t)id) {
            json_decref(reply);
            continue;
        }
        const char *type = protocol_string(reply, "type");
        if (json_object_get(reply, "error") || (type && !strcmp(type, "error"))) {
            /* Do not print server messages, which may embed URLs or cookie values. */
            bs_fail(e, BS_PROTOCOL, "Managed browser rejected protocol method %s", method);
            json_decref(reply);
            return NULL;
        }
        json_t *result = json_object_get(reply, "result");
        if (!json_is_object(result)) {
            bs_fail(e, BS_PROTOCOL, "Protocol method %s returned no result object", method);
            json_decref(reply);
            return NULL;
        }
        json_incref(result);
        json_decref(reply);
        return result;
    }
    bs_fail(e, BS_PROTOCOL, "Excessive protocol events");
    return NULL;
}

static json_t *call(wire *w, const char *method, json_t *params, const char *session, bs_error *e)
{
    json_t *result = rpc(w, method, params, session, e);
    json_decref(params);
    return result;
}

static bool open_instance(instance *i, wire *w, const bs_options *o, bs_error *e)
{
    if (!instance_load(o, i, e))
        return false;
    if (!wire_open(w, protocol_string(i->meta, "websocket"), deadline_for(o), e)) {
        instance_free(i);
        return false;
    }
    if (!strcmp(protocol_string(i->meta, "browser"), "chrome")) {
        json_t *v = call(w, "Browser.getVersion", json_object(), NULL, e);
        if (!v) {
            wire_close(w);
            instance_free(i);
            return false;
        }
        const char *product = protocol_string(v, "product");
        if (!product || strncmp(product, "Chrome/", 7)) {
            bs_fail(e, BS_UNSUPPORTED, "Managed endpoint is not actual Google Chrome");
            json_decref(v);
            wire_close(w);
            instance_free(i);
            return false;
        }
        json_object_set(i->meta, "runtime_version", v);
        json_decref(v);
    }
    return true;
}

static json_t *tabs_on(instance *i, wire *w, bs_error *e)
{
    bool chrome = !strcmp(protocol_string(i->meta, "browser"), "chrome");
    json_t *r = call(w, chrome ? "Target.getTargets" : "browsingContext.getTree",
                     chrome ? json_object() : json_pack("{s:i}", "maxDepth", 0), NULL, e);
    if (!r)
        return NULL;
    json_t *rows = json_object_get(r, chrome ? "targetInfos" : "contexts");
    if (!json_is_array(rows)) {
        bs_fail(e, BS_PROTOCOL, "Browser returned no tab array");
        json_decref(r);
        return NULL;
    }
    json_t *out = json_array(), *row;
    size_t index;
    json_array_foreach(rows, index, row)
    {
        if (chrome &&
            (!protocol_string(row, "type") || strcmp(protocol_string(row, "type"), "page")))
            continue;
        const char *id = protocol_string(row, chrome ? "targetId" : "context");
        const char *url = protocol_string(row, "url"), *title = protocol_string(row, "title");
        const char *context = protocol_string(row, chrome ? "browserContextId" : "userContext");
        if (!id || !url) {
            bs_fail(e, BS_PROTOCOL, "Browser returned an incomplete tab");
            json_decref(out);
            out = NULL;
            break;
        }
        /* CDP omits browserContextId for the managed default context. */
        if (chrome && !context)
            context = "default";
        json_t *tab = json_pack("{s:s,s:s,s:s}", "id", id, "url", url, "generation",
                                protocol_string(i->meta, "instance"));
        json_object_set_new(tab, "title", title ? json_string(title) : json_null());
        json_object_set_new(tab, "context", context ? json_string(context) : json_null());
        json_array_append_new(out, tab);
    }
    json_decref(r);
    return out;
}

json_t *bs_live_tabs(const bs_options *o, bs_error *e)
{
    signals sig;
    signals_begin(&sig);
    instance i = {0};
    wire w = {0};
    json_t *out = NULL;
    if (open_instance(&i, &w, o, e)) {
        out = tabs_on(&i, &w, e);
        if (out && o->context) {
            for (size_t n = json_array_size(out); n > 0; --n) {
                const char *c = protocol_string(json_array_get(out, n - 1), "context");
                if (!c || strcmp(c, o->context))
                    json_array_remove(out, n - 1);
            }
        }
        wire_close(&w);
        instance_free(&i);
    }
    signals_end(&sig);
    return out;
}

static void copy_field(json_t *out, const char *key, json_t *in, const char *from)
{
    json_t *v = json_object_get(in, from);
    json_object_set(out, key, v ? v : json_null());
}

static json_t *normalize_cookie(json_t *c, bool chrome, const char *context, json_t *partition)
{
    json_t *out = json_object();
    copy_field(out, "name", c, "name");
    copy_field(out, "domain", c, "domain");
    copy_field(out, "path", c, "path");
    copy_field(out, "secure", c, "secure");
    copy_field(out, "http_only", c, chrome ? "httpOnly" : "httpOnly");
    copy_field(out, "same_site", c, "sameSite");
    if (chrome)
        copy_field(out, "value", c, "value");
    else {
        json_t *value = json_object_get(c, "value");
        const char *kind = protocol_string(value, "type");
        if (kind && !strcmp(kind, "string"))
            copy_field(out, "value", value, "value");
        else
            json_object_set_new(out, "value", json_null());
        json_object_set(out, "protocol_value", value ? value : json_null());
        json_object_set_new(out, "value_encoding", kind ? json_string(kind) : json_null());
        json_object_set_new(out, "value_status",
                            json_string(kind && !strcmp(kind, "string")
                                            ? "available"
                                            : "unsupported-encoding; raw protocol value retained"));
    }
    const char *domain = protocol_string(c, "domain");
    /* Both CDP and BiDi use a leading dot to distinguish domain cookies. */
    json_object_set_new(out, "host_only", domain ? json_boolean(domain[0] != '.') : json_null());
    json_t *expiry = json_object_get(c, chrome ? "expires" : "expiry");
    if (chrome) {
        copy_field(out, "session_only", c, "session");
        json_object_set(out, "expires",
                        json_is_true(json_object_get(c, "session"))
                            ? json_null()
                            : (expiry ? expiry : json_null()));
    } else {
        json_object_set_new(out, "session_only",
                            expiry && !json_is_number(expiry) ? json_null()
                                                              : json_boolean(!expiry));
        json_object_set(out, "expires", expiry ? expiry : json_null());
    }
    json_object_set_new(out, "context", context ? json_string(context) : json_null());
    json_object_set_new(out, "origin_attributes", json_null());
    json_t *key = chrome ? json_object_get(c, "partitionKey") : partition;
    json_object_set(out, "partition", key ? key : json_null());
    copy_field(out, "partition_key_opaque", c, "partitionKeyOpaque");
    json_object_set_new(out, "applicability", json_string("unknown"));
    return out;
}

static json_t *source_for(instance *i)
{
    bool chrome = !strcmp(protocol_string(i->meta, "browser"), "chrome");
    json_t *s = json_pack("{s:s,s:s,s:s,s:b,s:b,s:s,s:s,s:s}", "backend", "live", "browser",
                          protocol_string(i->meta, "browser"), "protocol",
                          chrome ? "CDP" : "WebDriver BiDi", "live", 1, "stale", 0, "instance",
                          protocol_string(i->meta, "instance"), "websocket_transport", "builtin-rfc6455",
                          "validation", "not_performed");
    json_t *version = json_object_get(i->meta, chrome ? "runtime_version" : "capabilities");
    if (chrome) {
        json_t *public_version = json_object();
        const char *fields[] = {"protocolVersion", "product", "revision", "userAgent", "jsVersion"};
        for (size_t n = 0; n < sizeof(fields) / sizeof(*fields); n++)
            copy_field(public_version, fields[n], version, fields[n]);
        json_object_set_new(s, "runtime_version", public_version);
    } else {
        /* Do not disclose the bearer-like debugger URL or private profile path
         * merely to report a browser version/capability handshake. */
        json_t *public_version = json_object();
        static const char *const fields[] = {"browserName", "browserVersion", "platformName",
                                             "moz:geckodriverVersion"};
        for (size_t n = 0; n < sizeof(fields) / sizeof(fields[0]); ++n)
            copy_field(public_version, fields[n], version, fields[n]);
        json_object_set_new(s, "runtime_version", public_version);
    }
    json_object_set_new(s, "capabilities",
                        json_pack("{s:b,s:b,s:b,s:b,s:b}", "tabs", 1, "scoped_cookies", 1,
                                  "web_storage", 1, "offline_profiles", 0, "server_validation", 0));
    json_object_set_new(s, "excluded_sources",
                        json_pack("[s,s]", "DOM", "authorization_headers"));
    json_object_set_new(
        s, "limitations",
        json_pack(
            "[s,s,s]", "Cookie candidates do not establish authenticated server state",
            "SameSite and partition applicability are not inferred from URL alone",
            "Loopback TCP is not per-user authenticated; shared hosts need network isolation"));
    return s;
}

static bool add_scope_string(json_t *array, const char *s, size_t length)
{
    size_t i;
    json_t *entry;
    json_array_foreach(array, i,
                       entry) if (json_string_length(entry) == length &&
                                  !memcmp(json_string_value(entry), s, length)) return true;
    return json_array_append_new(array, json_stringn(s, length)) == 0;
}

static int count_json_bytes(const char *data, size_t size, void *opaque)
{
    (void)data;
    size_t *used = opaque;
    if (size > BS_LIMIT - *used)
        return -1;
    *used += size;
    return 0;
}

/* BiDi filters compare stored fields exactly, not URL applicability. Enumerate
 * only domain/path pairs that can apply, so unrelated values never cross RPC.
 * https://w3c.github.io/webdriver-bidi/#command-storage-getCookies */
static json_t *firefox_scoped_cookies(wire *w, const char *context, const bs_url *url, bs_error *e)
{
    json_t *domains = json_array(), *paths = json_array(),
           *aggregate = json_pack("{s:[]}", "cookies");
    json_t *answer = NULL;
    size_t result_bytes = 0;
    unsigned char address[16];
    bool ip =
        inet_pton(AF_INET, url->host, address) == 1 || inet_pton(AF_INET6, url->host, address) == 1;
    if (!add_scope_string(domains, url->host, strlen(url->host)) ||
        !add_scope_string(paths, "/", 1) || !add_scope_string(paths, url->path, strlen(url->path)))
        goto memory;
    if (!ip) {
        const char *suffix = url->host;
        while (suffix && *suffix) {
            char *dotted = NULL;
            if (asprintf(&dotted, ".%s", suffix) < 0)
                goto memory;
            bool ok = add_scope_string(domains, dotted, strlen(dotted));
            free(dotted);
            if (!ok)
                goto memory;
            const char *dot = strchr(suffix, '.');
            suffix = dot ? dot + 1 : NULL;
        }
    }
    for (size_t i = 1; url->path[i]; i++)
        if (url->path[i] == '/') {
            if (!add_scope_string(paths, url->path, i) ||
                !add_scope_string(paths, url->path, i + 1))
                goto memory;
            if (json_array_size(paths) > 128)
                break;
        }
    if (json_array_size(domains) > 128 || json_array_size(paths) > 128 ||
        json_array_size(domains) * json_array_size(paths) > 256) {
        bs_fail(e, BS_USAGE,
                "URL requires too many exact BiDi scope filters; select a shorter URL path");
        goto done;
    }
    size_t di, pi;
    json_t *domain, *path;
    json_array_foreach(domains, di, domain) json_array_foreach(paths, pi, path)
    {
        json_t *r = call(w, "storage.getCookies",
                         json_pack("{s:{s:s,s:s},s:{s:O,s:O}}", "partition", "type", "context",
                                   "context", context, "filter", "domain", domain, "path", path),
                         NULL, e);
        if (!r)
            goto done;
        json_t *cookies = json_object_get(r, "cookies"),
               *partition = json_object_get(r, "partitionKey");
        if (!json_is_array(cookies) || !json_is_object(partition)) {
            json_decref(r);
            bs_fail(e, BS_PROTOCOL, "BiDi returned incomplete scoped storage data");
            goto done;
        }
        json_t *prior = json_object_get(aggregate, "partitionKey");
        if (prior && !json_equal(prior, partition)) {
            json_decref(r);
            bs_fail(e, BS_BUSY, "BiDi partition changed during scoped retrieval");
            goto done;
        }
        json_object_set(aggregate, "partitionKey", partition);
        size_t ci;
        json_t *cookie;
        json_array_foreach(cookies, ci, cookie)
        {
            if (strcmp(bs_str(cookie, "domain"), json_string_value(domain)) ||
                strcmp(bs_str(cookie, "path"), json_string_value(path))) {
                json_decref(r);
                bs_fail(e, BS_PROTOCOL, "BiDi endpoint did not enforce exact cookie scope filters");
                goto done;
            }
            if (json_array_size(json_object_get(aggregate, "cookies")) >= 65536 ||
                json_dump_callback(cookie, count_json_bytes, &result_bytes, JSON_COMPACT) != 0) {
                json_decref(r);
                bs_fail(e, BS_PROTOCOL, "Aggregated scoped cookie result exceeds limits");
                goto done;
            }
            if (json_array_append(json_object_get(aggregate, "cookies"), cookie)) {
                json_decref(r);
                goto memory;
            }
        }
        json_decref(r);
    }
    answer = aggregate;
    aggregate = NULL;
    goto done;
memory:
    bs_fail(e, BS_IO, "Cannot allocate BiDi scope filters");
done:
    json_decref(domains);
    json_decref(paths);
    json_decref(aggregate);
    return answer;
}

json_t *bs_live_cookies(const bs_options *o, const char *url, json_t **source, bs_error *e)
{
    if (source)
        *source = NULL;
    if (!url && !o->tab) {
        bs_fail(e, BS_USAGE, "Live cookies require --tab or --url");
        return NULL;
    }
    signals sig;
    signals_begin(&sig);
    instance i = {0};
    wire w = {0};
    json_t *tabs = NULL, *out = NULL, *result = NULL;
    bs_tab_batch metadata = {0};
    char *session = NULL;
    bs_url parsed = {0};
    if (!open_instance(&i, &w, o, e))
        goto done;
    bool chrome = !strcmp(protocol_string(i.meta, "browser"), "chrome");
    tabs = tabs_on(&i, &w, e);
    if (!tabs)
        goto done;
    if (!bs_tab_batch_decode(tabs, &metadata, e)) {
        if (e->code == BS_SOURCE)
            e->code = BS_PROTOCOL;
        goto done;
    }
    bs_tab_selection selected = bs_tab_select(
        metadata.items, metadata.count,
        &(bs_tab_query){.id = o->tab, .url = url, .context = o->context});
    if (selected.status == BS_TAB_AMBIGUOUS) {
        bs_fail(e, BS_USAGE, "Live URL matches multiple tabs; specify --tab");
        goto done;
    }
    if (selected.status != BS_TAB_OK) {
        bs_fail(e, BS_SOURCE, "No live tab matches the requested tab, URL and context");
        goto done;
    }
    /* Keep tabs alive through post-cookie revalidation: binding borrows its
     * strings, including nullable context, from this original snapshot. */
    const bs_tab_metadata binding = metadata.items[selected.index];
    if (bs_tab_select(metadata.items, metadata.count,
                      &(bs_tab_query){.id = binding.id}).status != BS_TAB_OK) {
        bs_fail(e, BS_USAGE, "Live URL matches multiple tabs; specify --tab");
        goto done;
    }
    if (o->tab_binding && bs_tab_revalidate(o->tab_binding, metadata.items,
                                           metadata.count).status != BS_TAB_OK) {
        bs_fail(e, BS_SOURCE, "No live tab matches the requested tab, URL and context");
        goto done;
    }
    if (!bs_tab_binding_usable(&binding)) {
        bs_fail(e, BS_PROTOCOL, "Browser returned an incomplete tab");
        goto done;
    }
    const char *id = binding.id, *scope_url = binding.url, *context = binding.context;
    if (!bs_url_parse(scope_url, &parsed, e))
        goto done;
    if (chrome) {
        json_t *attach = call(&w, "Target.attachToTarget",
                              json_pack("{s:s,s:b}", "targetId", id, "flatten", 1), NULL, e);
        if (!attach)
            goto done;
        const char *sid = protocol_string(attach, "sessionId");
        session = sid ? strdup(sid) : NULL;
        json_decref(attach);
        if (!session) {
            bs_fail(e, BS_PROTOCOL, "CDP returned no target session");
            goto done;
        }
        result =
            call(&w, "Network.getCookies", json_pack("{s:[s]}", "urls", scope_url), session, e);
    } else {
        result = firefox_scoped_cookies(&w, id, &parsed, e);
    }
    if (!result)
        goto done;
    json_t *cookies = json_object_get(result, "cookies");
    if (!json_is_array(cookies)) {
        bs_fail(e, BS_PROTOCOL, "Browser returned no cookies array");
        goto done;
    }
    out = json_array();
    size_t n;
    json_t *c;
    json_array_foreach(cookies, n, c)
    {
        if (!protocol_string(c, "name") || !protocol_string(c, "domain") ||
            !protocol_string(c, "path")) {
            bs_fail(e, BS_PROTOCOL, "Browser returned an incomplete cookie");
            json_decref(out);
            out = NULL;
            goto done;
        }
        json_t *cookie =
            normalize_cookie(c, chrome, context, json_object_get(result, "partitionKey"));
        bs_cookie_metadata view = bs_cookie_decode(cookie);
        bs_cookie_query query = {&parsed, o->context, NULL, o->include_expired};
        if (bs_cookie_applies(&view, &query, (double)time(NULL)))
            json_array_append(out, cookie);
        json_decref(cookie);
    }
    /* Revalidate scope after retrieval: navigation must not silently change a tab. */
    json_t *after = tabs_on(&i, &w, e);
    bs_tab_batch fresh = {0};
    bool stable = after && bs_tab_batch_decode(after, &fresh, e) &&
                  bs_tab_revalidate(&binding, fresh.items, fresh.count).status == BS_TAB_OK;
    if (e->code == BS_SOURCE)
        e->code = BS_PROTOCOL;
    bs_tab_batch_free(&fresh);
    json_decref(after);
    if (!stable) {
        if (!e->code)
            bs_fail(e, BS_BUSY, "Live tab scope changed during cookie retrieval");
        json_decref(out);
        out = NULL;
        goto done;
    }
    if (source) {
        *source = source_for(&i);
        json_object_set_new(*source, "context", context ? json_string(context) : json_null());
        json_object_set_new(*source, "tab", json_string(id));
        json_object_set_new(*source, "url", json_string(scope_url));
    }
done:
    bs_url_free(&parsed);
    free(session);
    json_decref(result);
    bs_tab_batch_free(&metadata);
    json_decref(tabs);
    wire_close(&w);
    instance_free(&i);
    signals_end(&sig);
    return out;
}


static const char *live_storage_script =
    "(async () => {"
    "const out={local_storage:[],indexeddb:[],error:null};"
    "try{out.local_storage=Object.entries(localStorage);"
    "const dbs=await indexedDB.databases();"
    "for(const info of dbs){const name=info.name||'';"
    "const db=await new Promise((resolve,reject)=>{const r=indexedDB.open(name);"
    "r.onsuccess=()=>resolve(r.result);r.onerror=()=>reject(r.error||new Error('open'));});"
    "const stores={};"
    "for(const storeName of Array.from(db.objectStoreNames)){"
    "const tx=db.transaction(storeName,'readonly');"
    "const req=tx.objectStore(storeName).getAll();"
    "const values=await new Promise((resolve,reject)=>{req.onsuccess=()=>resolve(req.result);"
    "req.onerror=()=>reject(req.error||new Error('getAll'));});"
    "stores[storeName]=values;}"
    "out.indexeddb.push({name:name,version:db.version,stores:stores});db.close();}"
    "}catch(e){out.error=String(e);}"
    "return JSON.stringify(out);})()";

static bool add_live_storage_records(json_t *out, const char *context, const char *origin,
                                     const char *protocol, const char *tab,
                                     const json_t *payload, bs_error *e)
{
    json_t *local = json_object_get(payload, "local_storage");
    if (local && json_is_array(local)) {
        size_t i;
        json_t *entry;
        json_array_foreach(local, i, entry)
        {
            if (!json_is_array(entry) || json_array_size(entry) != 2 ||
                !json_is_string(json_array_get(entry, 0)) ||
                !json_is_string(json_array_get(entry, 1)))
                continue;
            json_t *record = json_pack(
                "{s:s,s:s,s:s,s:s,s:s,s:O,s:O,s:s,s:s,s:s}", "browser", "live-browser",
                "backend", "live", "origin", origin, "origin_scope", origin, "area",
                "localStorage", "key", json_array_get(entry, 0), "value",
                json_array_get(entry, 1), "context", context, "protocol", protocol, "tab", tab);
            if (!record)
                continue;
            json_object_set_new(record, "persisted_only", json_false());
            json_object_set_new(record, "source", json_string("live DOM localStorage"));
            if (json_array_append_new(out, record)) {
                json_decref(record);
                bs_fail(e, BS_IO, "Cannot retain live storage record");
                return false;
            }
        }
    }
    json_t *idb = json_object_get(payload, "indexeddb");
    if (idb && json_is_array(idb)) {
        size_t i;
        json_t *database;
        json_array_foreach(idb, i, database)
        {
            const char *database_name = bs_str(database, "name");
            json_t *stores = json_object_get(database, "stores");
            if (!json_is_object(stores))
                continue;
            const char *store_name;
            json_t *values;
            json_object_foreach(stores, store_name, values)
            {
                if (!json_is_array(values))
                    continue;
                size_t vi;
                json_t *value;
                json_array_foreach(values, vi, value)
                {
                    char key[256];
                    snprintf(key, sizeof key, "%s#%zu", store_name, vi);
                    json_t *record = json_pack(
                        "{s:s,s:s,s:s,s:s,s:s,s:s,s:O,s:s,s:s}", "backend", "live", "origin",
                        origin, "area", "indexeddb", "database", database_name, "store",
                        store_name, "key", key, "value", value, "context", context, "protocol",
                        protocol);
                    if (!record)
                        continue;
                    json_object_set_new(record, "tab", json_string(tab));
                    json_object_set_new(record, "persisted_only", json_false());
                    json_object_set_new(record, "source",
                                        json_string("live IndexedDB getAll (structured value preserved)"));
                    if (json_array_append_new(out, record)) {
                        json_decref(record);
                        bs_fail(e, BS_IO, "Cannot retain live IndexedDB record");
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

json_t *bs_live_storage(const bs_options *o, const char *url, json_t **source, bs_error *e)
{
    if (source)
        *source = NULL;
    signals sig;
    signals_begin(&sig);
    instance i = {0};
    wire w = {0};
    json_t *tabs = NULL, *out = NULL, *result = NULL;
    bs_tab_batch metadata = {0};
    char *session = NULL;
    bs_url parsed = {0};
    char *origin = NULL;
    char *saved_error = NULL;
    if (!open_instance(&i, &w, o, e))
        goto done;
    bool chrome = !strcmp(protocol_string(i.meta, "browser"), "chrome");
    tabs = tabs_on(&i, &w, e);
    if (!tabs)
        goto done;
    if (!bs_tab_batch_decode(tabs, &metadata, e)) {
        if (e->code == BS_SOURCE)
            e->code = BS_PROTOCOL;
        goto done;
    }
    bs_tab_selection selected = bs_tab_select(
        metadata.items, metadata.count,
        &(bs_tab_query){.id = o->tab, .url = url, .context = o->context});
    if (selected.status == BS_TAB_AMBIGUOUS) {
        bs_fail(e, BS_USAGE, "Live URL matches multiple tabs; specify --tab");
        goto done;
    }
    if (selected.status != BS_TAB_OK) {
        bs_fail(e, BS_SOURCE, "No live tab matches the requested tab, URL and context");
        goto done;
    }
    const bs_tab_metadata binding = metadata.items[selected.index];
    if (!bs_tab_binding_usable(&binding)) {
        bs_fail(e, BS_PROTOCOL, "Browser returned an incomplete tab");
        goto done;
    }
    const char *id = binding.id, *scope_url = binding.url, *context = binding.context;
    if (!bs_url_parse(scope_url, &parsed, e))
        goto done;
    {
        const char *marker = strstr(scope_url, "://");
        const char *authority = marker ? marker + 3 : NULL;
        const char *end = authority ? authority + strlen(authority) : NULL;
        if (authority) {
            const char *slash = strchr(authority, '/');
            const char *query = strchr(authority, '?');
            const char *fragment = strchr(authority, '#');
            if (slash && slash < end)
                end = slash;
            if (query && query < end)
                end = query;
            if (fragment && fragment < end)
                end = fragment;
        }
        const char *port = NULL;
        if (authority && end) {
            if (*authority == '[') {
                const char *bracket = memchr(authority, ']', (size_t)(end - authority));
                if (bracket && bracket + 1 < end && bracket[1] == ':')
                    port = bracket + 2;
            } else {
                const char *colon = memchr(authority, ':', (size_t)(end - authority));
                if (colon)
                    port = colon + 1;
            }
        }
        int length = 0;
        if (port && port < end && strspn(port, "0123456789") == (size_t)(end - port) &&
            strcmp(port, "0"))
            length = asprintf(&origin, "%s://%s:%.*s", parsed.scheme, parsed.host,
                              (int)(end - port), port);
        else
            length = asprintf(&origin, "%s://%s", parsed.scheme, parsed.host);
        if (length < 0) {
            bs_fail(e, BS_IO, "Out of memory");
            goto done;
        }
    }
    if (chrome) {
        json_t *attach = call(&w, "Target.attachToTarget",
                              json_pack("{s:s,s:b}", "targetId", id, "flatten", 1), NULL, e);
        if (!attach)
            goto done;
        const char *sid = protocol_string(attach, "sessionId");
        session = sid ? strdup(sid) : NULL;
        json_decref(attach);
        if (!session) {
            bs_fail(e, BS_PROTOCOL, "CDP returned no target session");
            goto done;
        }
        result = call(&w, "Runtime.evaluate",
                      json_pack("{s:s,s:b,s:b}", "expression", live_storage_script,
                                "awaitPromise", 1, "returnByValue", 1),
                      session, e);
    } else {
        result = call(&w, "script.evaluate",
                      json_pack("{s:s,s:{s:s},s:b,s:s}", "expression", live_storage_script,
                                "target", "context", id, "awaitPromise", 1, "resultOwnership",
                                "none"),
                      NULL, e);
    }
    if (!result)
        goto done;
    json_t *remote = json_object_get(result, "result");
    const char *payload_text = protocol_string(remote, "value");
    if (!payload_text || strcmp(protocol_string(remote, "type"), "string")) {
        bs_fail(e, BS_PROTOCOL, "Browser returned no live storage JSON payload");
        goto done;
    }
    json_error_t je;
    json_t *payload = json_loads(payload_text, JSON_REJECT_DUPLICATES, &je);
    if (!payload || !json_is_object(payload)) {
        json_decref(payload);
        bs_fail(e, BS_PROTOCOL, "Invalid live storage result payload");
        goto done;
    }
    const char *script_error = json_string_value(json_object_get(payload, "error"));
    saved_error = script_error && *script_error ? strdup(script_error) : NULL;
    out = json_array();
    if (!out ||
        !add_live_storage_records(out, context ? context : "", origin,
                                  chrome ? "CDP Runtime.evaluate" : "WebDriver BiDi script.evaluate",
                                  id, payload, e)) {
        json_decref(payload);
        json_decref(out);
        out = NULL;
        goto done;
    }
    json_decref(payload);
    /* Revalidate scope after evaluation: navigation must not silently swap tabs. */
    json_t *after = tabs_on(&i, &w, e);
    bs_tab_batch fresh = {0};
    bool stable = after && bs_tab_batch_decode(after, &fresh, e) &&
                  bs_tab_revalidate(&binding, fresh.items, fresh.count).status == BS_TAB_OK;
    if (e->code == BS_SOURCE)
        e->code = BS_PROTOCOL;
    bs_tab_batch_free(&fresh);
    json_decref(after);
    if (!stable) {
        if (!e->code)
            bs_fail(e, BS_BUSY, "Live tab scope changed during storage retrieval");
        json_decref(out);
        out = NULL;
        goto done;
    }
    if (source) {
        *source = source_for(&i);
        json_object_set_new(*source, "context", context ? json_string(context) : json_null());
        json_object_set_new(*source, "tab", json_string(id));
        json_object_set_new(*source, "url", json_string(scope_url));
        json_object_set_new(*source, "storage", json_string("localStorage/IndexedDB"));
        json_object_set_new(*source, "live", json_true());
        if (saved_error)
            json_object_set_new(*source, "storage_error", json_string(saved_error));
    }
done:
    free(saved_error);
    bs_url_free(&parsed);
    free(origin);
    free(session);
    json_decref(result);
    bs_tab_batch_free(&metadata);
    json_decref(tabs);
    wire_close(&w);
    instance_free(&i);
    signals_end(&sig);
    return out;
}

static bool copy_relaunch_file(const char *from, const char *to)
{
    int in = open(from, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (in < 0)
        return false;
    struct stat st, after;
    if (fstat(in, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > BS_LIMIT) {
        close(in);
        return false;
    }
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) {
        close(in);
        return false;
    }
    size_t expected = (size_t)st.st_size;
    char chunk[65536];
    bool ok = true;
    size_t total = 0;
    while (total < expected) {
        size_t want = expected - total < sizeof chunk ? expected - total : sizeof chunk;
        ssize_t n = read(in, chunk, want);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ok = false;
            break;
        }
        size_t sent = 0;
        while (sent < (size_t)n) {
            ssize_t written = write(out, chunk + sent, (size_t)n - sent);
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0) {
                ok = false;
                break;
            }
            sent += (size_t)written;
        }
        if (!ok)
            break;
        total += (size_t)n;
    }
    if (ok && (fstat(in, &after) || after.st_dev != st.st_dev || after.st_ino != st.st_ino ||
               after.st_size != st.st_size || after.st_mtime != st.st_mtime))
        ok = false;
    if (close(out) || !ok)
        ok = false;
    close(in);
    return ok;
}

static bool skip_relaunch_dir(const char *name)
{
    static const char *skip[] = {"Cache", "Code Cache", "GPUCache", "ShaderCache",
                                 "GrShaderCache", "Crashpad", "Service Worker", "CacheStorage",
                                 "DawnCache", "DawnGraphiteCache", "DawnWebGPUCache",
                                 "GPUPersistentCache", "GraphiteDawnCache", "Shared Dictionary",
                                 "Storage", "Sync Data", "Segmentation Platform",
                                 "shared_proto_db", "Extension Rules", "Extension Scripts",
                                 "Extension State", "component_crx_cache", "extensions_crx_cache",
                                 "OptimizationHints", "Safe Browsing", "AutofillStates",
                                 "blob_storage", "DevToolsActivePort", "SingletonLock",
                                 "SingletonCookie", "SingletonSocket"};
    for (size_t i = 0; i < sizeof skip / sizeof *skip; ++i)
        if (!strcmp(name, skip[i]))
            return true;
    return false;
}

static bool copy_profile_tree(const char *from, const char *to, int depth, size_t *bytes,
                              bs_error *e)
{
    if (depth > 6) {
        bs_fail(e, BS_SOURCE, "Profile copy depth limit exceeded");
        return false;
    }
    int directory_fd = open(from, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    DIR *dir = directory_fd >= 0 ? fdopendir(directory_fd) : NULL;
    if (!dir) {
        if (directory_fd >= 0)
            close(directory_fd);
        bs_fail(e, BS_SOURCE, "Cannot read profile directory for relaunch copy");
        return false;
    }
    if (mkdir(to, 0700) && errno != EEXIST) {
        closedir(dir);
        bs_fail(e, BS_IO, "Cannot create temp profile copy directory");
        return false;
    }
    struct dirent *ent;
    size_t count = 0;
    bool ok = true;
    while (ok && (ent = readdir(dir))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        if (++count > 10000) {
            bs_fail(e, BS_SOURCE, "Profile copy entry limit exceeded");
            ok = false;
            break;
        }
        if (skip_relaunch_dir(ent->d_name))
            continue;
        char *source = NULL, *target = NULL;
        if (asprintf(&source, "%s/%s", from, ent->d_name) < 0 ||
            asprintf(&target, "%s/%s", to, ent->d_name) < 0) {
            free(source);
            free(target);
            bs_fail(e, BS_IO, "Out of memory");
            ok = false;
            break;
        }
        struct stat st;
        if (lstat(source, &st)) {
            free(source);
            free(target);
            continue;
        }
        if (S_ISLNK(st.st_mode)) {
            free(source);
            free(target);
            continue;
        }
        if (S_ISDIR(st.st_mode))
            ok = copy_profile_tree(source, target, depth + 1, bytes, e);
        else if (S_ISREG(st.st_mode)) {
            if ((uintmax_t)st.st_size > 64u * 1024u * 1024u - *bytes) {
                bs_fail(e, BS_SOURCE, "Profile copy exceeds the 64 MiB safety limit");
                ok = false;
            } else {
                *bytes += (size_t)st.st_size;
                if (!copy_relaunch_file(source, target)) {
                    bs_fail(e, BS_IO, "Cannot copy profile file into temp profile");
                    ok = false;
                }
            }
        }
        free(source);
        free(target);
    }
    closedir(dir);
    if (!ok && depth == 0) {
        /* caller removes directory */
    }
    return ok;
}

static void remove_tree(const char *path)
{
    DIR *dir = opendir(path);
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir))) {
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
                continue;
            char *child = NULL;
            if (asprintf(&child, "%s/%s", path, ent->d_name) < 0)
                continue;
            struct stat st;
            if (!lstat(child, &st)) {
                if (S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
                    remove_tree(child);
                } else
                    unlink(child);
            }
            free(child);
        }
        closedir(dir);
        rmdir(path);
    } else
        unlink(path);
}


static bool copy_firefox_relaunch_profile(const char *source, const char *target, bs_error *e)
{
    if (mkdir(target, 0700) && errno != EEXIST) {
        bs_fail(e, BS_IO, "Cannot create temp Firefox profile directory");
        return false;
    }
    const char *files[] = {"cookies.sqlite", "cookies.sqlite-wal", "cookies.sqlite-shm",
                           "prefs.js", "user.js", "key4.db", "cert9.db", "pkcs11.txt",
                           "compatibility.ini", "handlers.json", "logins.json",
                           "logins-backup.json", "containers.json"};
    for (size_t i = 0; i < sizeof files / sizeof *files; ++i) {
        char *from = NULL, *to = NULL;
        if (asprintf(&from, "%s/%s", source, files[i]) < 0 ||
            asprintf(&to, "%s/%s", target, files[i]) < 0) {
            free(from);
            free(to);
            bs_fail(e, BS_IO, "Out of memory");
            return false;
        }
        struct stat st;
        if (!lstat(from, &st) && S_ISREG(st.st_mode) && st.st_size >= 0 &&
            (uintmax_t)st.st_size <= 64u * 1024u * 1024u)
            copy_relaunch_file(from, to);
        free(from);
        free(to);
    }
    return true;
}

static json_t *relaunch_firefox_cookies(const bs_options *o, const char *url, json_t **source,
                                        bs_error *e)
{
    char *source_profile = o->profile ? bs_ff_profile(o->profile, e) : bs_ff_default_profile(e);
    if (!source_profile)
        return NULL;
    const char *binary = o->binary && *o->binary ? o->binary : bs_env("FIREFOX_BINARY");
    if (!binary || !*binary)
        binary = bs_process_default_browser_binary(false);
    char *firefox_binary = bs_process_executable_path(binary);
    if (!firefox_binary)
        firefox_binary = strdup(binary);
    const char *driver = bs_env("GECKODRIVER_BINARY");
    if (!driver || !*driver)
        driver = bs_process_default_driver_binary();
    double deadline = deadline_for(o);
    signals sig;
    signals_begin(&sig);
    char *root = NULL, *workspace = NULL, *profile_copy = NULL, *endpoint = NULL;
    char *driver_base = NULL;
    pid_t child = -1;
    wire w = {0};
    json_t *out = NULL;
    unsigned port = free_port(e);
    if (!port || !firefox_binary)
        goto done;
    root = bs_runtime_root(e);
    if (!root)
        goto done;
    if (asprintf(&workspace, "%s/relaunch-ff-XXXXXX", root) < 0)
        goto done;
    if (!mkdtemp(workspace)) {
        bs_fail(e, BS_IO, "Cannot create private Firefox relaunch workspace");
        goto done;
    }
    if (asprintf(&profile_copy, "%s/profile", workspace) < 0)
        goto done;
    if (!copy_firefox_relaunch_profile(source_profile, profile_copy, e))
        goto done;
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%u", port);
    char *args[] = {(char *)driver, "--host", "127.0.0.1", "--port", portstr,
                    "--websocket-port", "0", "--log", "fatal", NULL};
    int nullfd = open("/dev/null", O_RDWR);
    child = fork();
    if (child == 0) {
        setpgid(0, 0);
        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            dup2(nullfd, STDOUT_FILENO);
            dup2(nullfd, STDERR_FILENO);
        }
        execvp(args[0], args);
        _exit(127);
    }
    if (nullfd >= 0)
        close(nullfd);
    if (child < 0) {
        bs_fail(e, BS_IO, "Cannot start geckodriver for relaunch extraction");
        goto done;
    }
    if (asprintf(&driver_base, "http://127.0.0.1:%u", port) < 0) {
        bs_fail(e, BS_IO, "Out of memory");
        goto done;
    }
    char *status_url = join(driver_base, "status");
    bool ready = false;
    while (!cancelled && bs_now() < deadline && status_url) {
        int status = 0;
        pid_t r = waitpid(child, &status, WNOHANG);
        if (r == child) {
            child = -1;
            break;
        }
        bs_error probe = {0};
        json_t *reply = http_json(status_url, "GET", NULL, deadline, &probe);
        if (reply) {
            ready = true;
            json_decref(reply);
            break;
        }
        sleep_start(deadline);
    }
    free(status_url);
    if (!ready) {
        bs_fail(e, cancelled ? BS_BUSY : BS_SOURCE,
                "geckodriver did not become ready for relaunch extraction");
        goto done;
    }
    json_t *options = json_object();
    json_object_set_new(options, "binary", json_string(firefox_binary));
    json_t *firefox_args = json_array();
    json_array_append_new(firefox_args, json_string("-profile"));
    json_array_append_new(firefox_args, json_string(profile_copy));
    json_array_append_new(firefox_args, json_string("-headless"));
    json_object_set_new(options, "args", firefox_args);
    json_object_set_new(options, "prefs",
                        json_pack("{s:i,s:b}", "browser.startup.page", 0,
                                  "browser.shell.checkDefaultBrowser", 0));
    json_t *always = json_object();
    json_object_set_new(always, "browserName", json_string("firefox"));
    json_object_set_new(always, "webSocketUrl", json_true());
    json_object_set_new(always, "moz:firefoxOptions", options);
    json_t *capabilities = json_object();
    json_object_set_new(capabilities, "alwaysMatch", always);
    json_t *request = json_object();
    json_object_set_new(request, "capabilities", capabilities);
    char *session_url = join(driver_base, "session");
    json_t *response = http_json(session_url, "POST", request, deadline, e);
    free(session_url);
    json_decref(request);
    if (!response)
        goto done;
    json_t *value = json_object_get(response, "value"),
           *caps = json_object_get(value, "capabilities");
    const char *ws = protocol_string(caps, "webSocketUrl");
    if (ws && !strncmp(ws, "ws://localhost:", 15)) {
        if (asprintf(&endpoint, "ws://127.0.0.1:%s", ws + 15) < 0)
            endpoint = NULL;
    } else
        endpoint = ws ? strdup(ws) : NULL;
    json_decref(response);
    if (!endpoint) {
        bs_fail(e, BS_UNSUPPORTED, "Firefox relaunch did not provide a BiDi WebSocket URL");
        goto done;
    }
    if (!wire_open(&w, endpoint, deadline, e))
        goto done;
    json_t *tree =
        call(&w, "browsingContext.getTree", json_pack("{s:i}", "maxDepth", 0), NULL, e);
    if (!tree)
        goto done;
    const char *context = protocol_string(json_array_get(json_object_get(tree, "contexts"), 0),
                                          "context");
    if (!context) {
        json_decref(tree);
        bs_fail(e, BS_PROTOCOL, "Firefox relaunch created no browsing context");
        goto done;
    }
    json_t *result = call(&w, "storage.getCookies",
                          json_pack("{s:{s:s,s:s}}", "partition", "type", "context", "context",
                                    context),
                          NULL, e);
    json_decref(tree);
    if (!result)
        goto done;
    json_t *cookies = json_object_get(result, "cookies");
    if (!json_is_array(cookies)) {
        json_decref(result);
        bs_fail(e, BS_PROTOCOL, "Firefox relaunch returned no cookies array");
        goto done;
    }
    bs_url parsed = {0};
    bool parsed_url = url ? bs_url_parse(url, &parsed, e) : true;
    if (parsed_url) {
        out = json_array();
        size_t n;
        json_t *c;
        json_array_foreach(cookies, n, c)
        {
            if (!protocol_string(c, "name") || !protocol_string(c, "domain") ||
                !protocol_string(c, "path")) {
                bs_fail(e, BS_PROTOCOL, "Firefox returned an incomplete cookie");
                json_decref(out);
                out = NULL;
                break;
            }
            json_t *cookie =
                normalize_cookie(c, false, "0", json_object_get(result, "partitionKey"));
            if (url) {
                bs_cookie_metadata view = bs_cookie_decode(cookie);
                bs_cookie_query query = {&parsed, o->context, NULL, o->include_expired};
                if (!bs_cookie_applies(&view, &query, (double)time(NULL))) {
                    json_decref(cookie);
                    continue;
                }
            }
            if (json_array_append_new(out, cookie)) {
                bs_fail(e, BS_IO, "Cannot retain relaunched cookie");
                json_decref(out);
                out = NULL;
                break;
            }
        }
        if (out && source) {
            *source = json_pack(
                "{s:s,s:s,s:s,s:s,s:b,s:b,s:b,s:s,s:s}", "backend", "live", "browser", "firefox",
                "protocol", "WebDriver BiDi", "websocket_transport", "builtin-rfc6455", "live", 1,
                "relaunch", 1, "profile_copy", 1, "profile", "private-temp-copy", "validation",
                "not_performed");
            if (!*source) {
                json_decref(out);
                out = NULL;
                bs_fail(e, BS_IO, "Out of memory");
            }
        }
    }
    bs_url_free(&parsed);
    json_decref(result);
done:
    wire_close(&w);
    if (child > 0) {
        kill(-child, SIGTERM);
        double until = bs_now() + 3;
        int status;
        for (;;) {
            pid_t r = waitpid(child, &status, WNOHANG);
            if (r == child || (r < 0 && errno == ECHILD))
                break;
            if (bs_now() >= until) {
                kill(-child, SIGKILL);
                while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
                }
                break;
            }
            struct timespec t = {.tv_nsec = 50000000};
            nanosleep(&t, NULL);
        }
    }
    (void)w;
    free(endpoint);
    free(driver_base);
    if (workspace) {
        remove_tree(workspace);
        free(workspace);
    }
    free(profile_copy);
    free(root);
    free(firefox_binary);
    free(source_profile);
    signals_end(&sig);
    return out;
}

static char *resolve_relaunch_profile_chrome(const bs_options *o, bs_error *e)
{
    if (o->profile)
        return bs_chrome_profile(o->profile, e);
    if (o->instance)
        return NULL;
    return bs_chrome_profile(NULL, e);
}

json_t *bs_live_relaunch_cookies(const bs_options *o, const char *url, json_t **source,
                                 bs_error *e)
{
    if (source)
        *source = NULL;
    if (o->browser && !strcmp(o->browser, "firefox"))
        return relaunch_firefox_cookies(o, url, source, e);
    if (!o->browser || strcmp(o->browser, "chrome")) {
        bs_fail(e, BS_USAGE, "Unknown browser for --relaunch");
        return NULL;
    }
    if (!url) {
        bs_fail(e, BS_USAGE, "--relaunch cookies requires --url or --tab");
        return NULL;
    }
    char *source_profile = resolve_relaunch_profile_chrome(o, e);
    if (!source_profile)
        return NULL;
    const char *binary = o->binary && *o->binary ? o->binary : bs_env("CHROME_BINARY");
    if (!binary || !*binary)
        binary = bs_process_default_browser_binary(true);
    double deadline = deadline_for(o);
    signals sig;
    signals_begin(&sig);
    char *root = NULL, *copy_root = NULL, *endpoint = NULL;
    pid_t child = -1;
    json_t *out = NULL;
    wire w = {0};
    double probe_until = bs_now() + 5;
    if (probe_until > deadline)
        probe_until = deadline;
    if (!google_chrome_binary(binary, probe_until, e))
        goto done;
    root = bs_runtime_root(e);
    if (!root)
        goto done;
    char *template_path = NULL;
    if (asprintf(&template_path, "%s/relaunch-XXXXXX", root) < 0)
        goto done;
    if (!mkdtemp(template_path)) {
        free(template_path);
        bs_fail(e, BS_IO, "Cannot create private relaunch workspace");
        goto done;
    }
    copy_root = template_path;
    char *profile_copy = join(copy_root, "profile");
    if (!profile_copy) {
        bs_fail(e, BS_IO, "Out of memory");
        goto done;
    }
    /* bs_chrome_profile() may return either a user-data root or a specific
     * profile directory (usually Default). Preserve Chrome's expected layout:
     * <temp>/profile/Local State and <temp>/profile/<profile-directory>. */
    char *user_root = NULL, *profile_source = NULL, *leaf = NULL;
    char *default_candidate = join(source_profile, "Default");
    char *local_state_probe = join(source_profile, "Local State");
    struct stat layout_st;
    bool root_layout = (default_candidate && !lstat(default_candidate, &layout_st) &&
                        S_ISDIR(layout_st.st_mode)) ||
                       (local_state_probe && !lstat(local_state_probe, &layout_st) &&
                        S_ISREG(layout_st.st_mode));
    if (root_layout) {
        user_root = strdup(source_profile);
        leaf = strdup("Default");
        if (default_candidate && !lstat(default_candidate, &layout_st) &&
            S_ISDIR(layout_st.st_mode))
            profile_source = strdup(default_candidate);
        else
            profile_source = strdup(source_profile);
    } else {
        char *slash = strrchr(source_profile, '/');
        if (!slash) {
            bs_fail(e, BS_SOURCE, "Cannot determine Chrome profile layout");
            free(default_candidate);
            free(local_state_probe);
            free(profile_copy);
            goto done;
        }
        size_t parent_len = (size_t)(slash - source_profile);
        if (parent_len == 0)
            parent_len = 1;
        user_root = strndup(source_profile, parent_len);
        leaf = strdup(slash + 1);
        profile_source = strdup(source_profile);
    }
    free(default_candidate);
    free(local_state_probe);
    if (!user_root || !leaf || !profile_source) {
        free(user_root);
        free(leaf);
        free(profile_source);
        free(profile_copy);
        bs_fail(e, BS_IO, "Out of memory");
        goto done;
    }
    size_t copied_bytes = 0;
    if (mkdir(copy_root, 0700) && errno != EEXIST) {
        bs_fail(e, BS_IO, "Cannot create relaunch workspace profile");
        free(user_root);
        free(leaf);
        free(profile_source);
        free(profile_copy);
        goto done;
    }
    if (mkdir(profile_copy, 0700) && errno != EEXIST) {
        bs_fail(e, BS_IO, "Cannot create temp Chrome profile directory");
        free(user_root);
        free(leaf);
        free(profile_source);
        free(profile_copy);
        goto done;
    }
    char *local_state_source = join(user_root, "Local State");
    char *local_state_target = join(profile_copy, "Local State");
    if (local_state_source && local_state_target &&
        !lstat(local_state_source, &layout_st) && S_ISREG(layout_st.st_mode) &&
        layout_st.st_size >= 0 && (uintmax_t)layout_st.st_size <= 64u * 1024u * 1024u) {
        copied_bytes += (size_t)layout_st.st_size;
        copy_relaunch_file(local_state_source, local_state_target);
    }
    free(local_state_source);
    free(local_state_target);
    char *leaf_target = join(profile_copy, leaf);
    bool copied = leaf_target && copy_profile_tree(profile_source, leaf_target, 0, &copied_bytes, e);
    free(leaf_target);
    free(user_root);
    free(profile_source);
    if (!copied) {
        free(leaf);
        free(profile_copy);
        goto done;
    }
    char *stale_devtools = join(profile_copy, "DevToolsActivePort");
    if (stale_devtools) {
        unlink(stale_devtools);
        free(stale_devtools);
    }
    char *profile_copy_leaf = join(profile_copy, leaf);
    if (profile_copy_leaf) {
        char *stale_leaf = join(profile_copy_leaf, "DevToolsActivePort");
        if (stale_leaf) {
            unlink(stale_leaf);
            free(stale_leaf);
        }
        free(profile_copy_leaf);
    }
    char *arg_profile = NULL;
    char *arg_directory = NULL;
    if (asprintf(&arg_profile, "--user-data-dir=%s", profile_copy) < 0 ||
        asprintf(&arg_directory, "--profile-directory=%s", leaf) < 0) {
        free(arg_profile);
        free(arg_directory);
        free(leaf);
        free(profile_copy);
        bs_fail(e, BS_IO, "Out of memory");
        goto done;
    }
    free(leaf);
    free(profile_copy);
    char *args[16];
    size_t argc = 0;
    args[argc++] = (char *)binary;
    args[argc++] = arg_profile;
    args[argc++] = arg_directory;
    args[argc++] = "--remote-debugging-address=127.0.0.1";
    args[argc++] = "--remote-debugging-port=0";
    args[argc++] = "--no-first-run";
    args[argc++] = "--no-default-browser-check";
    args[argc++] = "--headless=new";
    args[argc++] = "--disable-gpu";
    args[argc++] = "about:blank";
    args[argc] = NULL;
    int nullfd = open("/dev/null", O_RDWR);
    child = fork();
    if (child == 0) {
        setpgid(0, 0);
        int flags = 0;
        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            dup2(nullfd, STDOUT_FILENO);
            dup2(nullfd, STDERR_FILENO);
        }
        if (deadline > bs_now() && !(o->timeout_ms > 0)) {
            (void)flags;
        }
        execvp(args[0], args);
        _exit(127);
    }
    if (nullfd >= 0)
        close(nullfd);
    free(arg_profile);
    free(arg_directory);
    if (child < 0) {
        bs_fail(e, BS_IO, "Cannot start browser for relaunch extraction");
        goto done;
    }
    char *devtools_root = join(copy_root, "profile");
    while (!endpoint && !cancelled && bs_now() < deadline) {
        int status = 0;
        pid_t r = waitpid(child, &status, WNOHANG);
        if (r == child) {
            child = -1;
            break;
        }
        endpoint = chrome_endpoint(devtools_root);
        if (!endpoint)
            sleep_start(deadline);
    }
    free(devtools_root);
    if (!endpoint) {
        bs_fail(e, cancelled ? BS_BUSY : BS_SOURCE,
                "Relauched Google Chrome did not publish its private debugging endpoint");
        goto done;
    }
    if (!wire_open(&w, endpoint, deadline, e))
        goto done;
    json_t *version = call(&w, "Browser.getVersion", json_object(), NULL, e);
    if (!version)
        goto done;
    const char *product = protocol_string(version, "product");
    if (!product || strncmp(product, "Chrome/", 7)) {
        json_decref(version);
        bs_fail(e, BS_UNSUPPORTED, "Relaunched endpoint is not actual Google Chrome");
        goto done;
    }
    json_decref(version);
    json_t *result = call(&w, "Storage.getCookies", json_object(), NULL, e);
    if (result) {
        json_t *cookies = json_object_get(result, "cookies");
        if (!json_is_array(cookies)) {
            bs_fail(e, BS_PROTOCOL, "Relaunched browser returned no cookies array");
            json_decref(result);
        } else {
            bs_url parsed = {0};
            bool parsed_url = url ? bs_url_parse(url, &parsed, e) : false;
            if (!url || parsed_url) {
                out = json_array();
                size_t n;
                json_t *c;
                json_array_foreach(cookies, n, c)
                {
                    if (!protocol_string(c, "name") || !protocol_string(c, "domain") ||
                        !protocol_string(c, "path")) {
                        bs_fail(e, BS_PROTOCOL, "Browser returned an incomplete cookie");
                        json_decref(out);
                        out = NULL;
                        break;
                    }
                    json_t *cookie = normalize_cookie(c, true, "default", NULL);
                    if (url) {
                        bs_cookie_metadata view = bs_cookie_decode(cookie);
                        bs_cookie_query query = {&parsed, o->context, NULL, o->include_expired};
                        if (!bs_cookie_applies(&view, &query, (double)time(NULL))) {
                            json_decref(cookie);
                            continue;
                        }
                    }
                    if (json_array_append_new(out, cookie)) {
                        bs_fail(e, BS_IO, "Cannot retain relaunched cookie");
                        json_decref(out);
                        out = NULL;
                        break;
                    }
                }
                if (out && source) {
                    *source = json_pack(
                        "{s:s,s:s,s:s,s:s,s:b,s:b,s:b,s:s,s:s,s:i}", "backend", "live", "browser",
                        "chrome", "protocol", "CDP", "websocket_transport", "builtin-rfc6455",
                        "live", 1, "relaunch", 1, "profile_copy", 1, "profile", "private-temp-copy",
                        "validation", "not_performed", "copied_bytes", (int)copied_bytes);
                    if (!*source) {
                        json_decref(out);
                        out = NULL;
                        bs_fail(e, BS_IO, "Out of memory");
                    }
                }
            }
            bs_url_free(&parsed);
            json_decref(result);
        }
    }
    if (!out && !e->code)
        bs_fail(e, BS_IO, "Cannot parse relaunch cookie result");
done:
    wire_close(&w);
    if (child > 0) {
        kill(-child, SIGTERM);
        double until = bs_now() + 3;
        int status;
        for (;;) {
            pid_t r = waitpid(child, &status, WNOHANG);
            if (r == child || (r < 0 && errno == ECHILD))
                break;
            if (bs_now() >= until) {
                kill(-child, SIGKILL);
                while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
                }
                break;
            }
            struct timespec t = {.tv_nsec = 50000000};
            nanosleep(&t, NULL);
        }
    }
    free(endpoint);
    if (copy_root) {
        remove_tree(copy_root);
        free(copy_root);
    }
    free(root);
    free(source_profile);
    signals_end(&sig);
    return out;
}

json_t *bs_live_doctor(const bs_options *o, bs_error *e)
{
    if (!o->instance) {
        return json_pack(
            "{s:s,s:s,s:s,s:b,s:s,s:s}", "backend", "live", "status", "instance_required",
            "websocket_transport", "builtin-rfc6455", "managed_only", 1, "note",
            "Pass --instance from browser launch; existing profiles are never attached");
    }
    signals sig;
    signals_begin(&sig);
    instance i = {0};
    wire w = {0};
    json_t *out = NULL;
    if (open_instance(&i, &w, o, e)) {
        json_t *tabs = tabs_on(&i, &w, e);
        if (tabs) {
            out = source_for(&i);
            json_object_set_new(out, "status", json_string("connected"));
            json_object_set_new(out, "tab_count", json_integer((json_int_t)json_array_size(tabs)));
            json_decref(tabs);
        }
        wire_close(&w);
        instance_free(&i);
    }
    signals_end(&sig);
    return out;
}

static unsigned free_port(bs_error *e)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        goto fail;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = 0};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a))) {
        close(fd);
        goto fail;
    }
    socklen_t len = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &len)) {
        close(fd);
        goto fail;
    }
    close(fd);
    return ntohs(a.sin_port);
fail:
    bs_fail(e, BS_IO, "Cannot reserve a loopback driver port");
    return 0;
}

static void guardian(const char *dir, char *const argv[], int ready)
{
    guardian_stop = 0;
    struct sigaction sa = {0};
    sa.sa_handler = guardian_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    if (setsid() < 0)
        _exit(1);
    if (bs_process_enable_subreaper() < 0) {
        close(ready);
        remove_instance(dir);
        _exit(1);
    }
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd >= 0) {
        dup2(nullfd, STDIN_FILENO);
        dup2(nullfd, STDOUT_FILENO);
        dup2(nullfd, STDERR_FILENO);
        if (nullfd > 2)
            close(nullfd);
    }
    pid_t child = fork();
    if (child == 0) {
        close(ready);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        umask(0077);
        execvp(argv[0], argv);
        _exit(127);
    }
    if (child < 0) {
        close(ready);
        remove_instance(dir);
        _exit(1);
    }
    unsigned long long start = 0;
    for (int retry = 0; retry < 100 && !start; ++retry) {
        start = bs_process_start(child, NULL);
        if (!start) {
            struct timespec t = {.tv_nsec = 1000000};
            nanosleep(&t, NULL);
        }
    }
    struct {
        pid_t pid;
        unsigned long long start;
    } info = {child, start};
    ssize_t wrote = write(ready, &info, sizeof(info));
    close(ready);
    if (wrote != (ssize_t)sizeof(info))
        guardian_stop = 1;
    int status = 0;
    pid_t browser_pid = 0;
    unsigned long long browser_start = 0;
    char *manifest = NULL;
    if (asprintf(&manifest, "%s.json", dir) < 0)
        manifest = NULL;
    while (!guardian_stop) {
        pid_t r = waitpid(child, &status, WNOHANG);
        if (r == child || (r < 0 && errno == ECHILD))
            break;
        /* geckodriver stays alive when the browser UI exits. Track the actual
         * Firefox process as well, once the public handshake supplied its PID. */
        if (!browser_pid && manifest) {
            bs_error ignored = {0};
            json_t *m = bs_read_json(manifest, &ignored);
            if (m) {
                json_int_t pid = json_integer_value(json_object_get(m, "browser_pid"));
                const char *recorded_start = protocol_string(m, "browser_start");
                if (pid > 1 && pid <= INT_MAX && recorded_start) {
                    browser_pid = (pid_t)pid;
                    browser_start = strtoull(recorded_start, NULL, 10);
                }
                json_decref(m);
            }
        }
        if (browser_pid && bs_process_start(browser_pid, NULL) != browser_start)
            break;
        struct timespec t = {.tv_nsec = 100000000};
        nanosleep(&t, NULL);
    }
    free(manifest);
    /* This process created and still leads this group; never use name-based kill. */
    kill(-getpgrp(), SIGTERM);
    double until = bs_now() + 3;
    while (bs_now() < until) {
        pid_t r = waitpid(child, &status, WNOHANG);
        if (r == child || (r < 0 && errno == ECHILD))
            break;
        struct timespec t = {.tv_nsec = 50000000};
        nanosleep(&t, NULL);
    }
    bs_process_reap_owned_descendants();
    remove_instance(dir);
    _exit(0);
}

static bool manifest_write(instance *i, bs_error *e)
{
    char *data = json_dumps(i->meta, JSON_COMPACT);
    if (!data) {
        bs_fail(e, BS_IO, "Cannot encode managed manifest");
        return false;
    }
    char *internal = join(i->dir, "state.json");
    bool ok = internal && bs_write_new(internal, data, strlen(data), e);
    /* Publish a second link only while the internal state still exists.
     * The supervisor removes the public link last, preventing exit/publication
     * races from leaving an orphan root manifest behind. */
    if (ok && link(internal, i->manifest)) {
        bs_fail(e, BS_IO, "Cannot publish managed instance manifest");
        ok = false;
    }
    free(internal);
    free(data);
    return ok;
}

static char *chrome_endpoint(const char *profile)
{
    char *path = join(profile, "DevToolsActivePort");
    if (!path)
        return NULL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    free(path);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 4096) {
        close(fd);
        return NULL;
    }
    char data[4096];
    ssize_t n = read(fd, data, sizeof(data) - 1);
    close(fd);
    if (n <= 0)
        return NULL;
    data[n] = '\0';
    char *end;
    unsigned long port = strtoul(data, &end, 10);
    if (port == 0 || port > 65535 || *end != '\n')
        return NULL;
    char *route = end + 1;
    end = strchr(route, '\n');
    if (end)
        *end = '\0';
    if (strncmp(route, "/devtools/browser/", 18))
        return NULL;
    char *url = NULL;
    if (asprintf(&url, "ws://127.0.0.1:%lu%s", port, route) < 0)
        return NULL;
    unsigned checked;
    const char *p;
    if (!loopback_url(url, true, &checked, &p)) {
        free(url);
        return NULL;
    }
    return url;
}

static bool sleep_start(double deadline)
{
    if (cancelled || bs_now() >= deadline)
        return false;
    struct timespec t = {.tv_nsec = 50000000};
    nanosleep(&t, NULL);
    return !cancelled;
}

static bool google_chrome_binary(const char *binary, double deadline, bs_error *e)
{
    int p[2];
    if (bs_process_pipe(p, true)) {
        bs_fail(e, BS_IO, "Cannot verify Google Chrome binary");
        return false;
    }
    pid_t child = fork();
    if (!child) {
        close(p[0]);
        int flags = fcntl(p[1], F_GETFL);
        if (flags >= 0)
            fcntl(p[1], F_SETFL, flags & ~O_NONBLOCK);
        dup2(p[1], STDOUT_FILENO);
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            dup2(nullfd, STDERR_FILENO);
        }
        close(p[1]);
        execlp(binary, binary, "--version", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    if (child < 0) {
        close(p[0]);
        bs_fail(e, BS_IO, "Cannot inspect browser executable");
        return false;
    }
    char version[4096];
    size_t used = 0;
    int status = 0;
    bool exited = false;
    while (!cancelled && bs_now() < deadline) {
        ssize_t n = read(p[0], version + used, sizeof(version) - 1 - used);
        if (n > 0)
            used += (size_t)n;
        pid_t r = waitpid(child, &status, WNOHANG);
        if (r == child) {
            exited = true;
            break;
        }
        if (used == sizeof(version) - 1)
            break;
        struct timespec t = {.tv_nsec = 10000000};
        nanosleep(&t, NULL);
    }
    if (!exited) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
    }
    /* Read any final buffered output after the direct child has exited. */
    if (used < sizeof(version) - 1) {
        ssize_t n = read(p[0], version + used, sizeof(version) - 1 - used);
        if (n > 0)
            used += (size_t)n;
    }
    close(p[0]);
    version[used] = '\0';
    if (!exited || !WIFEXITED(status) || WEXITSTATUS(status) ||
        strncmp(version, "Google Chrome ", 14)) {
        bs_fail(e, cancelled ? BS_BUSY : BS_UNSUPPORTED,
                "Expected an actual Google Chrome executable (--version); set --binary "
                "or " BS_ENV_PREFIX "_CHROME_BINARY, not Chromium");
        return false;
    }
    return true;
}

json_t *bs_browser_launch(const bs_options *o, bs_error *e)
{
    if (!o->browser || (strcmp(o->browser, "chrome") && strcmp(o->browser, "firefox"))) {
        bs_fail(e, BS_USAGE, "browser launch requires chrome or firefox");
        return NULL;
    }
    if (o->profile || o->instance) {
        bs_fail(e, BS_USAGE,
                "Launch creates a new temporary managed profile; --profile/--instance are not "
                "accepted");
        return NULL;
    }
    bool chrome = !strcmp(o->browser, "chrome");
    const char *kde_version = getenv("KDE_SESSION_VERSION");
    if (chrome && o->key_store && !strcmp(o->key_store, "kwallet") &&
        (!kde_version || (strcmp(kde_version, "5") && strcmp(kde_version, "6")))) {
        bs_fail(e, BS_USAGE, "Chrome KWallet launch requires explicit KDE_SESSION_VERSION=5 or 6");
        return NULL;
    }
    const char *binary = o->binary;
    if (!binary || !*binary)
        binary = bs_env(chrome ? "CHROME_BINARY" : "FIREFOX_BINARY");
    if (!binary || !*binary)
        binary = bs_process_default_browser_binary(chrome);
    if (o->url) {
        bs_url parsed = {0};
        if (strcmp(o->url, "about:blank") && !bs_url_parse(o->url, &parsed, e))
            return NULL;
        bs_url_free(&parsed);
    }
    signals sig;
    signals_begin(&sig);
    instance i = {0};
    char *profile = NULL, *arg_profile = NULL, *endpoint = NULL, *driver_base = NULL,
         *session_id = NULL;
    char *firefox_binary = NULL;
    pid_t owner = -1;
    json_t *answer = NULL;
    double deadline = deadline_for(o);
    double probe_until = bs_now() + 5;
    if (probe_until > deadline)
        probe_until = deadline;
    if (chrome && !google_chrome_binary(binary, probe_until, e))
        goto done;
    if (!chrome) {
        firefox_binary = bs_process_executable_path(binary);
        if (!firefox_binary) {
            bs_fail(e, BS_SOURCE,
                    "Cannot resolve executable Firefox binary; set --binary or " BS_ENV_PREFIX
                    "_FIREFOX_BINARY");
            goto done;
        }
        binary = firefox_binary;
    }
    i.root = bs_runtime_root(e);
    if (!i.root)
        goto done;
    unsigned char random[16];
    char id[33];
    if (!bs_process_random_bytes(random, sizeof(random))) {
        bs_fail(e, BS_IO, "Cannot generate managed instance ID");
        goto done;
    }
    for (size_t n = 0; n < 16; ++n)
        snprintf(id + n * 2, 3, "%02x", random[n]);
    i.dir = join(i.root, id);
    if (i.dir && asprintf(&i.manifest, "%s.json", i.dir) < 0)
        i.manifest = NULL;
    if (!i.manifest || mkdir(i.dir, 0700)) {
        bs_fail(e, BS_IO, "Cannot create private managed instance directory");
        goto done;
    }
    profile = join(i.dir, "profile");
    if (!profile || mkdir(profile, 0700)) {
        bs_fail(e, BS_IO, "Cannot create private managed profile");
        goto done;
    }
    char portstr[16];
    unsigned port = chrome ? 0 : free_port(e);
    if (!chrome && !port)
        goto done;
    snprintf(portstr, sizeof(portstr), "%u", port);
    if (asprintf(&arg_profile, "--user-data-dir=%s", profile) < 0)
        goto done;
    const char *driver = bs_env("GECKODRIVER_BINARY");
    if (!driver || !*driver)
        driver = bs_process_default_driver_binary();
    char *chrome_args[20];
    size_t argc = 0;
    chrome_args[argc++] = (char *)binary;
    chrome_args[argc++] = arg_profile;
    chrome_args[argc++] = "--remote-debugging-address=127.0.0.1";
    chrome_args[argc++] = "--remote-debugging-port=0";
    chrome_args[argc++] = "--no-first-run";
    chrome_args[argc++] = "--no-default-browser-check";
    if (o->key_store && !strcmp(o->key_store, "secret-service"))
        chrome_args[argc++] = "--password-store=gnome-libsecret";
    else if (o->key_store && !strcmp(o->key_store, "kwallet")) {
        chrome_args[argc++] =
            !strcmp(kde_version, "5") ? "--password-store=kwallet5" : "--password-store=kwallet6";
    }
    if (o->headless)
        chrome_args[argc++] = "--headless=new";
    chrome_args[argc++] = (char *)(o->url ? o->url : "about:blank");
    chrome_args[argc] = NULL;
    char *driver_args[] = {(char *)driver,     "--host", "127.0.0.1", "--port", portstr,
                           "--websocket-port", "0",      "--log",     "fatal",  NULL};
    int pipefd[2];
    if (bs_process_pipe(pipefd, false)) {
        bs_fail(e, BS_IO, "Cannot create launcher handshake pipe");
        goto done;
    }
    owner = fork();
    if (owner == 0) {
        close(pipefd[0]);
        guardian(i.dir, chrome ? chrome_args : driver_args, pipefd[1]);
    }
    close(pipefd[1]);
    if (owner < 0) {
        close(pipefd[0]);
        bs_fail(e, BS_IO, "Cannot start managed lifecycle supervisor");
        goto done;
    }
    struct {
        pid_t pid;
        unsigned long long start;
    } info = {0};
    size_t received = 0;
    while (received < sizeof(info) && wait_fd(pipefd[0], POLLIN, deadline, e)) {
        ssize_t n = read(pipefd[0], (char *)&info + received, sizeof(info) - received);
        if (n <= 0)
            break;
        received += (size_t)n;
    }
    close(pipefd[0]);
    if (received != sizeof(info) || !info.start) {
        if (!e->code)
            bs_fail(e, BS_IO, "Browser launcher failed before startup");
        goto done;
    }
    char process[32], owner_start[32];
    snprintf(process, sizeof(process), "%llu", info.start);
    snprintf(owner_start, sizeof(owner_start), "%llu", bs_process_start(owner, NULL));
    i.meta = json_pack("{s:s,s:s,s:i,s:i,s:s,s:i,s:s,s:b,s:i,s:s}", "instance", id, "browser",
                       o->browser, "pid", (int)info.pid, "owner_pid", (int)owner, "owner_start",
                       owner_start, "pgid", (int)owner, "process_start", process, "temporary", 1,
                       "uid", (int)getuid(), "profile", "private-temporary");
    if (!i.meta) {
        bs_fail(e, BS_IO, "Cannot allocate managed manifest");
        goto done;
    }
    json_object_set_new(i.meta, "id", json_string(id));
    if (chrome) {
        while (!endpoint && !cancelled && bs_now() < deadline) {
            if (!owned_process(i.meta, "pid", "process_start", false))
                break;
            endpoint = chrome_endpoint(profile);
            if (!endpoint)
                sleep_start(deadline);
        }
        if (!endpoint) {
            bs_fail(e, cancelled ? BS_BUSY : BS_SOURCE,
                    "Chrome did not publish its private debugging endpoint; verify Google Chrome, "
                    "display/headless and sandbox support; also try a shorter private TMPDIR");
            goto done;
        }
        wire w = {0};
        if (!wire_open(&w, endpoint, deadline, e))
            goto done;
        json_t *version = call(&w, "Browser.getVersion", json_object(), NULL, e);
        wire_close(&w);
        if (!version)
            goto done;
        const char *product = protocol_string(version, "product"),
                   *agent = protocol_string(version, "userAgent");
        if (!product || strncmp(product, "Chrome/", 7) || (agent && strstr(agent, "Chromium"))) {
            json_decref(version);
            bs_fail(e, BS_UNSUPPORTED,
                    "The configured browser is not Google Chrome; Chromium substitution is not "
                    "supported");
            goto done;
        }
        json_object_set_new(i.meta, "runtime_version", version);
    } else {
        if (asprintf(&driver_base, "http://127.0.0.1:%u", port) < 0)
            goto done;
        char *status_url = join(driver_base, "status");
        bool ready = false;
        while (!cancelled && bs_now() < deadline) {
            if (!owned_process(i.meta, "pid", "process_start", false))
                break;
            bs_error probe = {0};
            json_t *status = http_json(status_url, "GET", NULL, deadline, &probe);
            if (status) {
                ready = true;
                json_decref(status);
                break;
            }
            sleep_start(deadline);
        }
        free(status_url);
        if (!ready) {
            bs_fail(e, cancelled ? BS_BUSY : BS_SOURCE,
                    "geckodriver did not become ready; install geckodriver or set " BS_ENV_PREFIX
                    "_GECKODRIVER_BINARY");
            goto done;
        }
        json_t *args = json_pack("[s,s]", "-profile", profile);
        if (o->headless)
            json_array_append_new(args, json_string("-headless"));
        json_t *opts = json_pack("{s:s,s:o,s:{s:s,s:i,s:b}}", "binary", binary, "args", args,
                                 "prefs", "browser.startup.homepage", "about:blank",
                                 "browser.startup.page", 0, "browser.shell.checkDefaultBrowser", 0);
        json_t *request =
            json_pack("{s:{s:{s:s,s:b,s:o}}}", "capabilities", "alwaysMatch", "browserName",
                      "firefox", "webSocketUrl", 1, "moz:firefoxOptions", opts);
        char *session_url = join(driver_base, "session");
        json_t *response = http_json(session_url, "POST", request, deadline, e);
        free(session_url);
        json_decref(request);
        if (!response)
            goto done;
        json_t *value = json_object_get(response, "value"),
               *caps = json_object_get(value, "capabilities");
        const char *sid = protocol_string(value, "sessionId"),
                   *ws = protocol_string(caps, "webSocketUrl");
        session_id = sid ? strdup(sid) : NULL;
        /* geckodriver may spell the same loopback address as localhost. Normalize only that host.
         */
        if (ws && !strncmp(ws, "ws://localhost:", 15)) {
            if (asprintf(&endpoint, "ws://127.0.0.1:%s", ws + 15) < 0)
                endpoint = NULL;
        } else
            endpoint = ws ? strdup(ws) : NULL;
        json_object_set(i.meta, "capabilities", caps ? caps : json_null());
        json_int_t browser_pid = json_integer_value(json_object_get(caps, "moz:processID"));
        if (browser_pid > 1 && browser_pid <= INT_MAX) {
            unsigned long long start = bs_process_start((pid_t)browser_pid, NULL);
            if (start) {
                char value_start[32];
                snprintf(value_start, sizeof(value_start), "%llu", start);
                json_object_set_new(i.meta, "browser_pid", json_integer(browser_pid));
                json_object_set_new(i.meta, "browser_start", json_string(value_start));
            }
        }
        json_decref(response);
        if (!json_object_get(i.meta, "browser_start")) {
            bs_fail(e, BS_UNSUPPORTED,
                    "Firefox/geckodriver did not provide a live moz:processID for managed "
                    "lifecycle verification");
            goto done;
        }
        if (!session_id || !endpoint) {
            bs_fail(e, BS_UNSUPPORTED,
                    "Firefox/geckodriver did not provide a public BiDi webSocketUrl");
            goto done;
        }
        json_object_set_new(i.meta, "webdriver_session", json_string(session_id));
        json_object_set_new(i.meta, "webdriver_http", json_string(driver_base));
        wire w = {0};
        if (!wire_open(&w, endpoint, deadline, e))
            goto done;
        json_t *tree =
            call(&w, "browsingContext.getTree", json_pack("{s:i}", "maxDepth", 0), NULL, e);
        if (tree) {
            json_t *contexts = json_object_get(tree, "contexts"),
                   *first = json_array_get(contexts, 0);
            const char *context = protocol_string(first, "context");
            if (!context) {
                bs_fail(e, BS_PROTOCOL, "Firefox created no browsing context");
                json_decref(tree);
                tree = NULL;
            } else {
                json_t *nav = call(&w, "browsingContext.navigate",
                                   json_pack("{s:s,s:s,s:s}", "context", context, "url",
                                             o->url ? o->url : "about:blank", "wait", "complete"),
                                   NULL, e);
                if (!nav) {
                    json_decref(tree);
                    tree = NULL;
                }
                json_decref(nav);
            }
        }
        wire_close(&w);
        if (!tree)
            goto done;
        json_decref(tree);
    }
    json_object_set_new(i.meta, "websocket", json_string(endpoint));
    if (!owned_process(i.meta, "owner_pid", "owner_start", true) ||
        !owned_process(i.meta, "pid", "process_start", false)) {
        bs_fail(e, BS_SOURCE, "Managed browser exited during launch");
        goto done;
    }
    if (!manifest_write(&i, e))
        goto done;
    answer = json_pack(
        "{s:s,s:s,s:i,s:b,s:s,s:s}", "instance", id, "browser", o->browser, "pid", (int)info.pid,
        "temporary", 1, "status", "launched", "note",
        "Private temporary profile is removed on exit; browser UI may make network requests");
    if (answer)
        json_object_set_new(answer, "id", json_string(id));
done:
    if (!answer) {
        if (!e->code)
            bs_fail(e, BS_IO, "Cannot initialize managed instance");
        if (owner > 1) {
            /* owner is our unreaped direct child, so PID reuse cannot redirect this signal. */
            kill(owner, SIGTERM);
            int status;
            while (waitpid(owner, &status, 0) < 0 && errno == EINTR) {
            }
        }
        if (i.dir)
            remove_instance(i.dir);
    }
    free(profile);
    free(arg_profile);
    free(endpoint);
    free(driver_base);
    free(session_id);
    free(firefox_binary);
    instance_free(&i);
    signals_end(&sig);
    return answer;
}

json_t *bs_browser_stop(const bs_options *o, bs_error *e)
{
    instance i = {0};
    if (!instance_load(o, &i, e))
        return NULL;
    pid_t owner = (pid_t)json_integer_value(json_object_get(i.meta, "owner_pid"));
    /* Recheck immediately before signalling; the supervisor is the ownership anchor. */
    if (!owned_process(i.meta, "owner_pid", "owner_start", true) ||
        !owned_process(i.meta, "pid", "process_start", false)) {
        bs_fail(e, BS_SOURCE, "Owned process identity changed; refusing to stop");
        instance_free(&i);
        return NULL;
    }
    unsigned long long owner_start = strtoull(protocol_string(i.meta, "owner_start"), NULL, 10);
    bs_process_signal_result sent = bs_process_signal_verified(owner, owner_start, true, SIGTERM);
    if (sent == BS_PROCESS_SIGNAL_UNVERIFIED) {
        bs_fail(e, BS_UNSUPPORTED,
                "Cannot acquire a verified Linux pidfd; refusing unsafe process signalling");
        instance_free(&i);
        return NULL;
    }
    if (sent == BS_PROCESS_SIGNAL_FAILED) {
        bs_fail(e, BS_IO, "Cannot signal owned lifecycle supervisor");
        instance_free(&i);
        return NULL;
    }
    double until = deadline_for(o);
    while (bs_now() < until) {
        struct stat st;
        if (lstat(i.dir, &st) < 0 && errno == ENOENT && lstat(i.manifest, &st) < 0 &&
            errno == ENOENT) {
            json_t *out = json_pack("{s:s,s:s,s:b}", "instance", o->instance, "status", "stopped",
                                    "temporary_data_removed", 1);
            instance_free(&i);
            return out;
        }
        struct timespec t = {.tv_nsec = 50000000};
        nanosleep(&t, NULL);
    }
    bs_fail(e, BS_BUSY, "Owned supervisor was signalled but private cleanup has not completed");
    instance_free(&i);
    return NULL;
}
