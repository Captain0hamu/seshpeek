#include "bsess.h"
#include "bsess_platform.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Firefox NSS PKCS#11 SDR entry points; loaded lazily so the native CLI has
 * no hard runtime dependency on libnss3. Only an isolated profile copy is
 * opened, never the user's live key4.db. */
typedef struct {
    int type;
    unsigned char *data;
    unsigned int len;
} nss_item;

typedef struct {
    void *handle;
    int (*init)(const char *);
    int (*shutdown)(void);
    void *(*get_internal_key_slot)(void);
    void (*free_slot)(void *);
    int (*check_user_password)(void *, const char *);
    int (*sdr_decrypt)(nss_item *, nss_item *, void *);
    void (*free_item)(nss_item *, int);
} nss_api;

static const char *nss_error_text(const nss_api *nss)
{
    (void)nss;
    return "NSS error";
}

static char *nss_library_from_binary_directory(void)
{
    const char *binary = bs_env("FIREFOX_BINARY");
    if (!binary || !*binary)
        return NULL;
    char *resolved = realpath(binary, NULL);
    const char *path = resolved ? resolved : binary;
    const char *slash = strrchr(path, '/');
    if (!slash) {
        free(resolved);
        return NULL;
    }
    size_t length = (size_t)(slash - path);
    if (length > 4096) {
        free(resolved);
        return NULL;
    }
    char directory[4097];
    memcpy(directory, path, length);
    directory[length] = 0;
    char *result = NULL;
    const char *suffixes[] = {"/libnss3.so", "/../lib/libnss3.so", "/lib/libnss3.so",
                              "/libnss3.dylib", "/../Frameworks/NSS.framework/NSS"};
    for (size_t i = 0; i < sizeof suffixes / sizeof *suffixes; ++i) {
        if (asprintf(&result, "%s%s", directory, suffixes[i]) < 0)
            result = NULL;
        if (result && access(result, R_OK) == 0)
            break;
        free(result);
        result = NULL;
    }
    free(resolved);
    return result;
}

static void *nss_dlopen(const char *path)
{
#ifdef __APPLE__
    /* Firefox.app bundles libnss3.dylib with @rpath/libmozglue.dylib in the same directory. */
    const char *slash = strrchr(path, '/');
    if (slash) {
        size_t dir_len = (size_t)(slash - path);
        char *mozglue = NULL;
        if (asprintf(&mozglue, "%.*s/libmozglue.dylib", (int)dir_len, path) >= 0 && mozglue) {
            if (access(mozglue, R_OK) == 0)
                (void)dlopen(mozglue, RTLD_LAZY | RTLD_GLOBAL);
            free(mozglue);
        }
    }
#endif
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

static bool nss_load(nss_api *nss, bs_error *e)
{
    memset(nss, 0, sizeof *nss);
    const char *configured = bs_env("NSS_LIBRARY");
    char *from_binary = nss_library_from_binary_directory();
    const char *candidates[] = {configured && *configured ? configured : NULL,
                                "libnss3.so",
                                "libnss3.dylib",
                                "/usr/lib/x86_64-linux-gnu/libnss3.so",
                                "/usr/lib/aarch64-linux-gnu/libnss3.so",
#ifdef __APPLE__
                                "/opt/homebrew/opt/nss/lib/libnss3.dylib",
                                "/usr/local/opt/nss/lib/libnss3.dylib",
                                "/opt/homebrew/lib/libnss3.dylib",
                                "/usr/local/lib/libnss3.dylib",
                                "/Applications/Firefox.app/Contents/MacOS/libnss3.dylib",
#endif
                                from_binary,
                                NULL};
    for (size_t i = 0; i < sizeof candidates / sizeof *candidates && !nss->handle; ++i)
        if (candidates[i])
            nss->handle = nss_dlopen(candidates[i]);
    free(from_binary);
    if (!nss->handle) {
        bs_fail(e, BS_UNSUPPORTED, "Firefox saved-password decryption requires libnss3");
        return false;
    }
#define NSS_SYM(field, name)                                                                       \
    do {                                                                                           \
        *(void **)(&nss->field) = dlsym(nss->handle, name);                                        \
        if (!nss->field) {                                                                         \
            dlclose(nss->handle);                                                                  \
            memset(nss, 0, sizeof *nss);                                                          \
            bs_fail(e, BS_UNSUPPORTED, "libnss3 lacks required PKCS#11 entry point %s", name);      \
            return false;                                                                          \
        }                                                                                          \
    } while (0)
    NSS_SYM(init, "NSS_Init");
    NSS_SYM(shutdown, "NSS_Shutdown");
    NSS_SYM(get_internal_key_slot, "PK11_GetInternalKeySlot");
    NSS_SYM(free_slot, "PK11_FreeSlot");
    NSS_SYM(check_user_password, "PK11_CheckUserPassword");
    NSS_SYM(sdr_decrypt, "PK11SDR_Decrypt");
    *(void **)(&nss->free_item) = dlsym(nss->handle, "SECITEM_FreeItem");
#undef NSS_SYM
    return true;
}

static void nss_unload(nss_api *nss)
{
    if (nss && nss->handle)
        dlclose(nss->handle);
    memset(nss, 0, sizeof *nss);
}

static bool base64_decode(const char *text, unsigned char **out, size_t *out_size)
{
    size_t length = strlen(text);
    while (length && (text[length - 1] == '\n' || text[length - 1] == '\r' ||
                      text[length - 1] == ' ' || text[length - 1] == '\t'))
        --length;
    if (length % 4)
        return false;
    size_t capacity = length / 4 * 3 + 1;
    unsigned char *buffer = malloc(capacity);
    if (!buffer)
        return false;
    int decoded = EVP_DecodeBlock(buffer, (const unsigned char *)text, (int)length);
    if (decoded < 0) {
        free(buffer);
        return false;
    }
    size_t padding = 0;
    if (length && text[length - 1] == '=')
        ++padding;
    if (length > 1 && text[length - 2] == '=')
        ++padding;
    size_t size = (size_t)decoded - padding;
    buffer[size] = 0;
    *out = buffer;
    *out_size = size;
    return true;
}

static bool copy_regular(const char *from, const char *to, unsigned char **data, size_t *size)
{
    int in = open(from, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (in < 0)
        return false;
    struct stat st;
    if (fstat(in, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > BS_LIMIT) {
        close(in);
        return false;
    }
    size_t length = (size_t)st.st_size;
    unsigned char *buffer = malloc(length + 1);
    if (!buffer) {
        close(in);
        return false;
    }
    size_t used = 0;
    while (used < length) {
        ssize_t n = read(in, buffer + used, length - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    close(in);
    if (used != length) {
        free(buffer);
        return false;
    }
    if (to) {
        int out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (out < 0) {
            free(buffer);
            return false;
        }
        size_t written = 0;
        while (written < length) {
            ssize_t n = write(out, buffer + written, length - written);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            written += (size_t)n;
        }
        if (close(out) || written != length) {
            free(buffer);
            return false;
        }
    }
    if (data)
        *data = buffer;
    else
        free(buffer);
    if (size)
        *size = length;
    return true;
}

static char *copy_nss_profile(const char *profile)
{
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp)
        tmp = "/tmp";
    char *template_path = NULL;
    if (asprintf(&template_path, "%s/seshpeek-nss-XXXXXX", tmp) < 0)
        return NULL;
    char *directory = mkdtemp(template_path);
    if (!directory) {
        free(template_path);
        return NULL;
    }
    char *owned = strdup(directory);
    free(template_path);
    if (!owned) {
        rmdir(directory);
        return NULL;
    }
    const char *files[] = {"key4.db", "cert9.db", "pkcs11.txt", "secmod.db"};
    bool any_key = false;
    for (size_t i = 0; i < sizeof files / sizeof *files; ++i) {
        char *source = NULL, *target = NULL;
        if (asprintf(&source, "%s/%s", profile, files[i]) < 0 ||
            asprintf(&target, "%s/%s", owned, files[i]) < 0) {
            free(source);
            free(target);
            continue;
        }
        if (!strcmp(files[i], "key4.db") && copy_regular(source, target, NULL, NULL))
            any_key = true;
        else if (strcmp(files[i], "key4.db"))
            copy_regular(source, target, NULL, NULL);
        free(source);
        free(target);
    }
    if (!any_key) {
        char *cleanup = NULL;
        for (size_t i = 0; i < sizeof files / sizeof *files; ++i) {
            if (asprintf(&cleanup, "%s/%s", owned, files[i]) >= 0) {
                unlink(cleanup);
                free(cleanup);
            }
        }
        rmdir(owned);
        free(owned);
        return NULL;
    }
    return owned;
}

static void remove_nss_copy(char *directory)
{
    if (!directory)
        return;
    const char *files[] = {"key4.db", "cert9.db", "pkcs11.txt", "secmod.db", "cert9.db-journal",
                           "key4.db-journal", "key4.db-wal", "key4.db-shm", "cert9.db-wal",
                           "cert9.db-shm", "pkcs11.txt.lock", ".parentlock", "parent.lock"};
    for (size_t i = 0; i < sizeof files / sizeof *files; ++i) {
        char *path = NULL;
        if (asprintf(&path, "%s/%s", directory, files[i]) >= 0) {
            unlink(path);
            free(path);
        }
    }
    rmdir(directory);
    free(directory);
}

typedef struct {
    bool loaded;
    bool initialized;
    nss_api api;
    char *profile_copy;
    bool authenticated;
    const char *auth_status;
} nss_session;

static bool nss_session_open(nss_session *session, const char *profile, bs_error *e)
{
    memset(session, 0, sizeof *session);
    session->profile_copy = copy_nss_profile(profile);
    if (!session->profile_copy) {
        bs_fail(e, BS_SOURCE, "Firefox key4.db is missing or unreadable");
        return false;
    }
    bs_error load_error = {0};
    if (!nss_load(&session->api, &load_error)) {
        session->auth_status = "libnss3-unavailable";
        *e = load_error;
        return false;
    }
    session->loaded = true;
    if (session->api.init(session->profile_copy) != 0) {
        session->auth_status = "nss-init-failed";
        bs_fail(e, BS_SOURCE, "NSS could not open isolated Firefox key4.db: %s",
                nss_error_text(&session->api));
        return false;
    }
    session->initialized = true;
    void *slot = session->api.get_internal_key_slot();
    if (!slot) {
        session->auth_status = "nss-internal-slot-unavailable";
        bs_fail(e, BS_SOURCE, "NSS internal key slot is unavailable");
        return false;
    }
    /* Never call PK11_Authenticate with a NULL context: its fallback password
     * callback may try to prompt. Only check the empty password non-interactively. */
    int auth = session->api.check_user_password(slot, "");
    session->api.free_slot(slot);
    if (auth == 0) {
        session->authenticated = true;
        session->auth_status = "empty-master-password";
    } else {
        session->auth_status = "master-password-required";
        bs_fail(e, BS_PERMISSION,
                "Firefox key4.db requires a master password; interactive prompting is disabled");
        return false;
    }
    return true;
}

static void nss_session_close(nss_session *session)
{
    if (session->loaded) {
        if (session->initialized)
            session->api.shutdown();
        nss_unload(&session->api);
        session->loaded = false;
        session->initialized = false;
    }
    if (session->profile_copy) {
        remove_nss_copy(session->profile_copy);
        session->profile_copy = NULL;
    }
}

static bool nss_decrypt_login(nss_session *session, const char *base64, unsigned char **plain,
                              size_t *plain_size, bs_error *e)
{
    if (!session->authenticated) {
        bs_fail(e, BS_UNSUPPORTED, "NSS decryption is unavailable");
        return false;
    }
    unsigned char *cipher = NULL;
    size_t cipher_size = 0;
    if (!base64_decode(base64, &cipher, &cipher_size) || cipher_size > UINT_MAX) {
        free(cipher);
        bs_fail(e, BS_SOURCE, "Firefox login encrypted field is not valid base64");
        return false;
    }
    nss_item input = {.type = 0, .data = cipher, .len = (unsigned int)cipher_size};
    nss_item output = {0};
    int rc = session->api.sdr_decrypt(&input, &output, NULL);
    free(cipher);
    if (rc != 0) {
        bs_fail(e, BS_PERMISSION, "Firefox NSS SDR decryption failed: %s",
                nss_error_text(&session->api));
        return false;
    }
    unsigned char *buffer = malloc(output.len + 1);
    if (!buffer) {
        if (session->api.free_item)
            session->api.free_item(&output, 0);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    memcpy(buffer, output.data, output.len);
    buffer[output.len] = 0;
    *plain_size = output.len;
    *plain = buffer;
    if (session->api.free_item)
        session->api.free_item(&output, 0);
    return true;
}

static json_t *string_or_null(const unsigned char *data, size_t size, const char **encoding)
{
    /* JSON strings must be UTF-8 without embedded NULs. */
    bool valid = true;
    size_t i = 0;
    while (i < size) {
        unsigned char c = data[i];
        if (!c) {
            valid = false;
            break;
        }
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t extra;
        if ((c & 0xe0) == 0xc0) {
            if (c < 0xc2) {
                valid = false;
                break;
            }
            extra = 1;
        } else if ((c & 0xf0) == 0xe0)
            extra = 2;
        else if ((c & 0xf8) == 0xf0 && c <= 0xf4)
            extra = 3;
        else {
            valid = false;
            break;
        }
        if (i + extra >= size) {
            valid = false;
            break;
        }
        for (size_t j = 1; j <= extra; ++j)
            if ((data[i + j] & 0xc0) != 0x80) {
                valid = false;
                break;
            }
        if (!valid)
            break;
        i += extra + 1;
    }
    if (valid && size <= (size_t)INT_MAX / 2) {
        json_t *value = json_stringn((const char *)data, size);
        if (value) {
            if (encoding)
                *encoding = "utf-8";
            return value;
        }
    }
    size_t encoded = 4 * ((size + 2) / 3) + 1;
    unsigned char *buffer = malloc(encoded);
    if (!buffer)
        return NULL;
    int length = EVP_EncodeBlock(buffer, data, (int)size);
    if (length < 0) {
        free(buffer);
        return NULL;
    }
    json_t *value = json_stringn((const char *)buffer, (size_t)length);
    free(buffer);
    if (value && encoding)
        *encoding = "base64";
    return value;
}

static bool host_matches(const char *candidate, const char *wanted)
{
    if (!wanted || !*wanted)
        return true;
    if (!candidate || !*candidate)
        return false;
    size_t clen = strlen(candidate), wlen = strlen(wanted);
    if (clen < wlen)
        return false;
    if (strcasecmp(candidate + clen - wlen, wanted))
        return false;
    return clen == wlen || candidate[clen - wlen - 1] == '.';
}

static bool wanted_host(const char *url, char **host, char **scheme, bs_error *e)
{
    *host = *scheme = NULL;
    if (!url || !*url)
        return true;
    bs_url parsed = {0};
    if (!bs_url_parse(url, &parsed, e))
        return false;
    *host = strdup(parsed.host);
    *scheme = strdup(parsed.scheme);
    bs_url_free(&parsed);
    if (!*host || !*scheme) {
        free(*host);
        free(*scheme);
        *host = *scheme = NULL;
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    return true;
}

static const char *chrome_login_path(const char *profile, char **owned)
{
    *owned = NULL;
    const char *suffixes[] = {"/Login Data", "/Default/Login Data"};
    for (size_t i = 0; i < sizeof suffixes / sizeof *suffixes; ++i) {
        char *path = NULL;
        if (asprintf(&path, "%s%s", profile, suffixes[i]) < 0)
            return NULL;
        struct stat st;
        if (!lstat(path, &st) && S_ISREG(st.st_mode)) {
            *owned = path;
            return path;
        }
        free(path);
    }
    return NULL;
}

typedef struct {
    const bs_options *options;
    const char *profile, *host, *scheme;
    json_t *records;
    bool needs_key;
    bool encrypted_present;
} chrome_login_context;

static bool decrypt_chrome_password(const unsigned char *cipher, size_t size,
                                    const unsigned char key[16], const char *host,
                                    unsigned char **plain, size_t *plain_size, bool *host_digest,
                                    bool *fallback_candidate)
{
    if (size < 3 || (memcmp(cipher, "v10", 3) && memcmp(cipher, "v11", 3)))
        return false;
    if (size < 19 || (size - 3) % 16)
        return false;
    unsigned char iv[16];
    memset(iv, ' ', sizeof iv);
    unsigned char *output = malloc(size + 1);
    if (!output)
        return false;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int a = 0, b = 0;
    bool ok = false;
    if (ctx && EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), NULL, key, iv) == 1 &&
        EVP_DecryptUpdate(ctx, output, &a, cipher + 3, (int)size - 3) == 1 &&
        EVP_DecryptFinal_ex(ctx, output + a, &b) == 1) {
        size_t length = (size_t)(a + b);
        size_t offset = 0;
        char *candidate_host = NULL, *candidate_scheme = NULL;
        bs_error ignored = {0};
        if (wanted_host(host, &candidate_host, &candidate_scheme, &ignored) && candidate_host) {
            const char *prefixes[2] = {candidate_host, host};
            for (size_t attempt = 0; attempt < 2 && offset == 0; ++attempt) {
                const char *label = prefixes[attempt];
                if (!label || length < 32)
                    continue;
                unsigned char digest[SHA256_DIGEST_LENGTH];
                unsigned int digest_size = 0;
                if (EVP_Digest(label, strlen(label), digest, &digest_size, EVP_sha256(), NULL) ==
                        1 &&
                    digest_size == 32 && !CRYPTO_memcmp(output, digest, 32)) {
                    offset = 32;
                    *host_digest = true;
                }
            }
        }
        free(candidate_host);
        free(candidate_scheme);
        memmove(output, output + offset, length - offset);
        output[length - offset] = 0;
        *plain = output;
        *plain_size = length - offset;
        *fallback_candidate = false;
        ok = true;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        free(output);
    return ok;
}

static json_t *read_chrome_logins(sqlite3 *db, void *opaque, bs_error *e)
{
    chrome_login_context *context = opaque;
    json_t *out = json_array();
    sqlite3_stmt *stmt = NULL;
    const char *sql =
        "SELECT origin_url, username_value, password_value, signon_realm FROM logins "
        "ORDER BY origin_url, username_value";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        json_decref(out);
        bs_fail(e, BS_SOURCE, "Chrome Login Data schema is unsupported");
        return NULL;
    }
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *origin = (const char *)sqlite3_column_text(stmt, 0);
        const char *username = (const char *)sqlite3_column_text(stmt, 1);
        const unsigned char *cipher = sqlite3_column_blob(stmt, 2);
        int cipher_size = sqlite3_column_bytes(stmt, 2);
        const char *realm = (const char *)sqlite3_column_text(stmt, 3);
        if (cipher_size < 0 || cipher_size > 65536 || !origin || !username)
            continue;
        if (context->host) {
            char *host = NULL, *scheme = NULL;
            bs_error ignored = {0};
            bool matches = wanted_host(origin, &host, &scheme, &ignored) &&
                           host_matches(host, context->host) &&
                           (!context->scheme || (scheme && !strcmp(scheme, context->scheme)));
            free(host);
            free(scheme);
            if (!matches)
                continue;
        }
        json_t *record = json_object();
        if (!record) {
            sqlite3_finalize(stmt);
            json_decref(out);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
        json_object_set_new(record, "browser", json_string("chrome"));
        json_object_set_new(record, "backend", json_string("offline"));
        json_object_set_new(record, "profile", json_string(context->profile));
        json_object_set_new(record, "origin", json_string(origin));
        json_object_set_new(record, "url", json_string(origin));
        json_object_set_new(record, "realm", realm ? json_string(realm) : json_null());
        json_object_set_new(record, "username", json_string(username));
        json_object_set_new(record, "source", json_string("Login Data"));
        json_object_set_new(record, "validation", json_string("candidate-unverified"));
        json_object_set_new(record, "persisted_only", json_true());
        const unsigned char *payload = cipher ? cipher : (const unsigned char *)"";
        size_t payload_size = (size_t)cipher_size;
        if (payload_size >= 3 &&
            (!memcmp(payload, "v10", 3) || !memcmp(payload, "v11", 3))) {
            context->needs_key = true;
            context->encrypted_present = true;
            json_object_set_new(record, "password", json_null());
            json_object_set_new(record, "password_encoding", json_null());
            json_object_set_new(record, "decryption", json_string("pending-key"));
            char *hex = malloc(payload_size * 2 + 1);
            if (hex) {
                static const char digits[] = "0123456789abcdef";
                for (size_t i = 0; i < payload_size; ++i) {
                    hex[i * 2] = digits[payload[i] >> 4];
                    hex[i * 2 + 1] = digits[payload[i] & 15];
                }
                hex[payload_size * 2] = 0;
                json_object_set_new(record, "_encrypted_hex", json_string(hex));
                free(hex);
            }
        } else if (payload_size >= 3 && !memcmp(payload, "v20", 3)) {
            context->needs_key = true;
            context->encrypted_present = true;
            json_object_set_new(record, "password", json_null());
            json_object_set_new(record, "password_encoding", json_null());
            json_object_set_new(record, "decryption", json_string("unsupported-v20"));
            json_object_set_new(record, "encryption", json_string("v20"));
        } else {
            const char *encoding = "utf-8";
            json_t *value = string_or_null(payload, payload_size, &encoding);
            json_object_set_new(record, "password", value ? value : json_null());
            json_object_set_new(record, "password_encoding",
                                json_string(encoding));
            json_object_set_new(record, "decryption", json_string("plaintext"));
            json_object_set_new(record, "encryption", json_string("none"));
        }
        if (json_array_append_new(out, record)) {
            sqlite3_finalize(stmt);
            json_decref(out);
            bs_fail(e, BS_IO, "Cannot retain Chrome password record");
            return NULL;
        }
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        json_decref(out);
        bs_fail(e, BS_SOURCE, "Chrome Login Data query failed");
        return NULL;
    }
    return out;
}

static json_t *chrome_passwords(const char *profile, const bs_options *o, const char *url,
                                json_t **source, bs_error *e)
{
    char *path = NULL;
    if (!chrome_login_path(profile, &path)) {
        bs_fail(e, BS_SOURCE, "No Chrome Login Data database in selected profile");
        return NULL;
    }
    char *host = NULL, *scheme = NULL;
    if (!wanted_host(url, &host, &scheme, e)) {
        free(path);
        return NULL;
    }
    chrome_login_context context = {
        .options = o, .profile = profile, .host = host, .scheme = scheme, .records = NULL};
    json_t *metadata = NULL;
    json_t *rows = bs_private_db_read(path, read_chrome_logins, &context, o->timeout_ms, &metadata,
                                      e);
    free(path);
    free(host);
    free(scheme);
    if (!rows)
        return NULL;
    json_t *provider = NULL;
    json_t *key_info = NULL;
    const char *key_status = "not-needed";
    const char *key_source = "none";
    bool fallback_candidate = false;
    unsigned char key[16] = {0};
    bool have_key = false;
    bool key_error = false;
    char key_message[256] = "";
    if (context.needs_key) {
        bs_secret secret = {0};
        bs_error key_read_error = {0};
        if (bs_key_store_read(o, &secret, &provider, &key_read_error)) {
            if (secret.size > 0 && secret.size <= INT_MAX &&
                PKCS5_PBKDF2_HMAC((const char *)secret.data, (int)secret.size,
                                  (const unsigned char *)"saltysalt", 9,
#ifdef __APPLE__
                                  1003,
#else
                                  1,
#endif
                                  EVP_sha1(), 16, key) == 1) {
                have_key = true;
                key_source = "os-key-store";
                key_status = "os-key-store-read";
            } else {
                bs_fail(&key_read_error, BS_PROTOCOL, "Chrome password key derivation failed");
            }
            bs_secret_clear(&secret);
        }
        if (!have_key) {
            key_error = true;
            snprintf(key_message, sizeof key_message, "%.255s", key_read_error.message);
            /* Linux only: Chromium's legacy "peanuts" candidate is never
             * presented as a verified key. Darwin never falls back. */
#ifndef __APPLE__
            if (PKCS5_PBKDF2_HMAC("peanuts", 7, (const unsigned char *)"saltysalt", 9, 1,
                                  EVP_sha1(), 16, key) == 1) {
                have_key = true;
                fallback_candidate = true;
                key_source = "candidate-peanuts";
                key_status = "candidate-unverified";
            }
#endif
        }
        if (key_error) {
            json_t *diagnostic = json_pack("{s:s,s:s,s:i,s:s}", "status", key_status, "reason",
                                           key_read_error.code ? "key-store-error" : "unknown",
                                           "error_code", key_read_error.code, "message",
                                           key_message);
            if (diagnostic)
                key_info = diagnostic;
        }
        if (provider) {
            if (metadata)
                json_object_set(metadata, "key_store", provider);
            json_decref(provider);
            provider = NULL;
        }
    }
    size_t i;
    json_t *record;
    json_array_foreach(rows, i, record)
    {
        const char *hex = bs_str(record, "_encrypted_hex");
        if (!*hex) {
            json_object_set_new(record, "validation", json_string("candidate-unverified"));
            continue;
        }
        size_t n = strlen(hex) / 2;
        unsigned char *cipher = malloc(n ? n : 1);
        bool valid = cipher != NULL;
        for (size_t j = 0; valid && j < n; ++j) {
            int hi = -1, lo = -1;
            char a = hex[j * 2], b = hex[j * 2 + 1];
            hi = a >= '0' && a <= '9' ? a - '0' : a >= 'a' && a <= 'f' ? a - 'a' + 10 : -1;
            lo = b >= '0' && b <= '9' ? b - '0' : b >= 'a' && b <= 'f' ? b - 'a' + 10 : -1;
            if (hi < 0 || lo < 0)
                valid = false;
            else
                cipher[j] = (unsigned char)(hi * 16 + lo);
        }
        if (!valid) {
            free(cipher);
            json_object_del(record, "_encrypted_hex");
            json_object_set_new(record, "decryption", json_string("invalid-internal-data"));
            continue;
        }
        bool candidate_fallback = false;
        bool digest = false;
        unsigned char *plain = NULL;
        size_t plain_size = 0;
        char cipher_name[48] = "legacy";
        if (n >= 3 && !memcmp(cipher, "v10", 3))
            snprintf(cipher_name, sizeof cipher_name, "v10; AES-128-CBC");
        else if (n >= 3 && !memcmp(cipher, "v11", 3))
            snprintf(cipher_name, sizeof cipher_name, "v11; AES-128-CBC");
        bool decrypted = have_key && decrypt_chrome_password(cipher, n, key,
                                                                       bs_str(record, "url"), &plain,
                                                                       &plain_size, &digest,
                                                                       &candidate_fallback);
        free(cipher);
        json_object_del(record, "_encrypted_hex");
        if (decrypted) {
            const char *encoding = "utf-8";
            json_t *value = string_or_null(plain, plain_size, &encoding);
            OPENSSL_cleanse(plain, plain_size);
            free(plain);
            json_object_set_new(record, "password", value ? value : json_null());
            json_object_set_new(record, "password_encoding", json_string(encoding));
            json_object_set_new(record, "encryption", json_string(cipher_name));
            json_object_set_new(record, "host_digest_prefix_stripped", json_boolean(digest));
            json_object_set_new(record, "key_source", json_string(key_source));
            if (fallback_candidate) {
                json_object_set_new(record, "decryption", json_string("candidate-fallback-key"));
                json_object_set_new(record, "key_verified", json_false());
                json_object_set_new(record, "validation", json_string("candidate-unverified"));
            } else {
                json_object_set_new(record, "decryption", json_string("decrypted"));
                json_object_set_new(record, "key_verified", json_true());
                json_object_set_new(record, "validation", json_string("decrypted-candidate"));
            }
        } else {
            json_object_set_new(record, "password", json_null());
            json_object_set_new(record, "password_encoding", json_null());
            json_object_set_new(record, "key_source", json_string(key_source));
            json_object_set_new(record, "key_verified", json_false());
            json_object_set_new(record, "decryption",
                                json_string(have_key ? "decryption-failed" : "key-unavailable"));
            json_object_set_new(record, "validation", json_string("candidate-unverified"));
        }
    }
    OPENSSL_cleanse(key, sizeof key);
    if (metadata) {
        json_object_set_new(metadata, "browser", json_string("chrome"));
        json_object_set_new(metadata, "backend", json_string("offline"));
        json_object_set_new(metadata, "source", json_string("Login Data; private SQLite snapshot"));
        json_object_set_new(metadata, "key_status", json_string(key_status));
        json_object_set_new(metadata, "key_source", json_string(key_source));
        json_object_set_new(metadata, "key_fallback_candidate", json_boolean(fallback_candidate));
        if (key_info)
            json_object_set_new(metadata, "key_error", key_info);
        key_info = NULL;
        if (source)
            *source = metadata;
        else
            json_decref(metadata);
    } else
        json_decref(key_info);
    json_decref(provider);
    return rows;
}

static bool firefox_login_matches(const json_t *login, const char *host, const char *scheme)
{
    const char *hostname = bs_str(login, "hostname");
    if (!host)
        return true;
    char *parsed_host = NULL, *parsed_scheme = NULL;
    bs_error ignored = {0};
    if (!wanted_host(hostname, &parsed_host, &parsed_scheme, &ignored)) {
        free(parsed_host);
        free(parsed_scheme);
        return false;
    }
    bool matches = host_matches(parsed_host, host) &&
                   (!scheme || (parsed_scheme && !strcmp(parsed_scheme, scheme)));
    free(parsed_host);
    free(parsed_scheme);
    return matches;
}

static bool apply_decrypted_username(json_t *record, const unsigned char *plain,
                                     size_t plain_size)
{
    json_error_t je;
    json_t *decoded = json_loadb((const char *)plain, plain_size, JSON_REJECT_DUPLICATES, &je);
    if (decoded && json_is_object(decoded)) {
        json_t *user = json_object_get(decoded, "username");
        bool applied = json_is_string(user);
        if (applied)
            json_object_set_new(record, "username", json_string(json_string_value(user)));
        json_decref(decoded);
        return applied;
    }
    json_decref(decoded);
    const char *encoding = "utf-8";
    json_t *value = string_or_null(plain, plain_size, &encoding);
    if (!value)
        return false;
    json_object_set_new(record, "username", value);
    return true;
}

static bool apply_decrypted_password(json_t *record, const unsigned char *plain,
                                     size_t plain_size)
{
    json_error_t je;
    json_t *decoded = json_loadb((const char *)plain, plain_size, JSON_REJECT_DUPLICATES, &je);
    if (decoded && json_is_object(decoded)) {
        json_t *user = json_object_get(decoded, "username");
        json_t *password = json_object_get(decoded, "password");
        if (json_is_string(user))
            json_object_set_new(record, "username", json_string(json_string_value(user)));
        bool applied = json_is_string(password);
        if (applied) {
            json_object_set_new(record, "password", json_string(json_string_value(password)));
            json_object_set_new(record, "password_encoding", json_string("utf-8"));
        }
        json_decref(decoded);
        return applied;
    }
    json_decref(decoded);
    const char *encoding = "utf-8";
    json_t *value = string_or_null(plain, plain_size, &encoding);
    if (!value)
        return false;
    json_object_set_new(record, "password", value);
    json_object_set_new(record, "password_encoding", json_string(encoding));
    return true;
}

static json_t *firefox_passwords(const char *profile, const bs_options *o, const char *url,
                                 json_t **source, bs_error *e)
{
    (void)o;
    char *path = NULL;
    if (asprintf(&path, "%s/logins.json", profile) < 0) {
        bs_fail(e, BS_IO, "Out of memory");
        return NULL;
    }
    json_t *root = bs_read_json(path, e);
    free(path);
    if (!root) {
        if (e->code == BS_SOURCE && strstr(e->message, "Cannot open JSON input"))
            bs_fail(e, BS_SOURCE, "No Firefox logins.json in selected profile");
        return NULL;
    }
    json_t *logins = json_object_get(root, "logins");
    if (!logins || !json_is_array(logins)) {
        json_decref(root);
        bs_fail(e, BS_SOURCE, "Firefox logins.json has no logins array");
        return NULL;
    }
    char *host = NULL, *scheme = NULL;
    if (!wanted_host(url, &host, &scheme, e)) {
        json_decref(root);
        return NULL;
    }
    nss_session session = {0};
    bs_error nss_error = {0};
    bool nss_ready = nss_session_open(&session, profile, &nss_error);
    const char *nss_status = session.auth_status;
    if (!nss_ready) {
        if (nss_error.code == BS_SOURCE) {
            char *key_path = NULL;
            struct stat key_stat;
            if (asprintf(&key_path, "%s/key4.db", profile) >= 0) {
                nss_status = stat(key_path, &key_stat) ? "key4-missing" : "nss-init-failed";
                free(key_path);
            } else
                nss_status = "decryption-unavailable";
        } else if (nss_error.code == BS_PERMISSION)
            nss_status = "authentication-required";
        else if (nss_error.code == BS_UNSUPPORTED)
            nss_status = "libnss3-unavailable";
        else
            nss_status = "decryption-unavailable";
        /* Missing keys or unavailable NSS must not hide encrypted candidates. */
        session.auth_status = nss_status;
    }
    json_t *out = json_array();
    size_t i;
    json_t *login;
    json_array_foreach(logins, i, login)
    {
        if (!json_is_object(login))
            continue;
        const char *hostname = bs_str(login, "hostname");
        if (!*hostname || !firefox_login_matches(login, host, scheme))
            continue;
        const char *username = bs_str(login, "username");
        json_t *record = json_pack(
            "{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:b,s:s}", "browser", "firefox", "backend",
            "offline", "profile", profile, "origin", hostname, "url", hostname, "username",
            username, "source", "logins.json", "username_field", bs_str(login, "usernameField"),
            "password_field", bs_str(login, "passwordField"), "validation",
            "candidate-unverified", "persisted_only", 1, "guid", bs_str(login, "guid"));
        if (!record)
            continue;
        json_object_set_new(record, "password", json_null());
        json_object_set_new(record, "password_encoding", json_null());
        const char *encrypted_password =
            json_string_value(json_object_get(login, "encryptedPassword"));
        if (!encrypted_password || !*encrypted_password)
            encrypted_password = json_string_value(json_object_get(login, "encrypted"));
        const char *encrypted_username =
            json_string_value(json_object_get(login, "encryptedUsername"));
        bool has_password = encrypted_password && *encrypted_password;
        bool has_username = encrypted_username && *encrypted_username;
        if (has_password || has_username) {
            if (!nss_ready) {
                json_object_set_new(record, "decryption", json_string(session.auth_status
                                                                           ? session.auth_status
                                                                           : "unavailable"));
                json_object_set_new(record, "key_verified", json_false());
                json_t *plain_password = json_object_get(login, "password");
                if (json_is_string(plain_password) && *json_string_value(plain_password)) {
                    json_object_set(record, "password", plain_password);
                    json_object_set_new(record, "password_encoding", json_string("utf-8"));
                    json_object_set_new(record, "decryption", json_string("plaintext-field"));
                }
            } else {
                bool sdr_success = false, password_decoded = false;
                if (has_username) {
                    unsigned char *plain = NULL;
                    size_t plain_size = 0;
                    bs_error decrypt_error = {0};
                    if (nss_decrypt_login(&session, encrypted_username, &plain, &plain_size,
                                          &decrypt_error)) {
                        sdr_success = true;
                        (void)apply_decrypted_username(record, plain, plain_size);
                    }
                    if (plain) {
                        OPENSSL_cleanse(plain, plain_size);
                        free(plain);
                    }
                }
                if (has_password) {
                    unsigned char *plain = NULL;
                    size_t plain_size = 0;
                    bs_error decrypt_error = {0};
                    if (nss_decrypt_login(&session, encrypted_password, &plain, &plain_size,
                                          &decrypt_error)) {
                        sdr_success = true;
                        password_decoded = apply_decrypted_password(record, plain, plain_size);
                    }
                    if (plain) {
                        OPENSSL_cleanse(plain, plain_size);
                        free(plain);
                    }
                }
                if (sdr_success) {
                    json_object_set_new(record, "decryption", json_string("nss-sdr-decrypted"));
                    json_object_set_new(record, "key_verified", json_true());
                    if (password_decoded)
                        json_object_set_new(record, "validation",
                                            json_string("decrypted-candidate"));
                } else {
                    json_object_set_new(record, "decryption", json_string("nss-sdr-failed"));
                    json_object_set_new(record, "key_verified", json_false());
                    json_object_set_new(record, "decryption_detail",
                                        json_string("NSS SDR decryption did not succeed; "
                                                    "master password or key mismatch may apply"));
                }
            }
        } else if (json_is_string(json_object_get(login, "password"))) {
            json_object_set(record, "password", json_object_get(login, "password"));
            json_object_set_new(record, "password_encoding", json_string("utf-8"));
            json_object_set_new(record, "decryption", json_string("plaintext-field"));
        } else {
            json_object_set_new(record, "decryption", json_string("no-encrypted-field"));
        }
        json_array_append_new(out, record);
    }
    nss_session_close(&session);
    free(host);
    free(scheme);
    json_decref(root);
    if (source) {
        *source = json_pack(
            "{s:s,s:s,s:s,s:s,s:s}", "browser", "firefox", "backend", "offline", "source",
            "logins.json + key4.db (libnss3 PKCS#11 SDR)", "nss_status",
            nss_status,
            "limitations",
            "Decryption uses an isolated copy of key4.db and libnss3; no password-manager "
            "extension data or browser master-password prompt is attempted.");
        if (!*source) {
            json_decref(out);
            bs_fail(e, BS_IO, "Out of memory");
            return NULL;
        }
    }
    return out;
}

json_t *bs_passwords_extract(const char *browser, const char *profile, const bs_options *o,
                             const char *url, json_t **source, bs_error *e)
{
    if (source)
        *source = NULL;
    if (!browser || !profile) {
        bs_fail(e, BS_USAGE, "Password extraction requires browser and profile");
        return NULL;
    }
    if (!strcmp(browser, "chrome"))
        return chrome_passwords(profile, o, url, source, e);
    if (!strcmp(browser, "firefox"))
        return firefox_passwords(profile, o, url, source, e);
    bs_fail(e, BS_USAGE, "Unknown browser for password extraction");
    return NULL;
}
