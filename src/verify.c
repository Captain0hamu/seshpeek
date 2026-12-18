#include "bsess.h"

#include <curl/curl.h>
#include <openssl/evp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_size;
    size_t bytes;
    int status;
    char content_type[128];
    char location[256];
    bool failed;
    bool overflow;
} verify_response;

typedef struct {
    EVP_MD_CTX *ctx;
    verify_response *response;
} verify_write_context;

static size_t verify_write(char *data, size_t size, size_t count, void *userdata)
{
    verify_write_context *context = userdata;
    if (count && size > SIZE_MAX / count)
        return 0;
    size_t total = size * count;
    if (total > 1024 * 1024 - context->response->bytes) {
        context->response->overflow = true;
        return 0;
    }
    if (EVP_DigestUpdate(context->ctx, data, total) != 1)
        return 0;
    context->response->bytes += total;
    return total;
}

static int verify_progress(void *unused, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)unused;
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    return 0;
}

static bool verify_request(const char *url, const char *cookie_header, long timeout_ms,
                           verify_response *response)
{
    memset(response, 0, sizeof *response);
    verify_response *res = response;
    res->status = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx)
        return false;
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        EVP_MD_CTX_free(ctx);
        return false;
    }
    CURL *curl = curl_easy_init();
    if (!curl) {
        EVP_MD_CTX_free(ctx);
        return false;
    }
    verify_write_context write_context = {.ctx = ctx, .response = response};
    struct curl_slist *headers = NULL;
    char cookie_line[8192];
    if (cookie_header) {
        if (snprintf(cookie_line, sizeof cookie_line, "Cookie: %s", cookie_header) >=
            (int)sizeof cookie_line) {
            curl_easy_cleanup(curl);
            EVP_MD_CTX_free(ctx);
            return false;
        }
        headers = curl_slist_append(headers, cookie_line);
        if (!headers) {
            curl_easy_cleanup(curl);
            EVP_MD_CTX_free(ctx);
            return false;
        }
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? timeout_ms : 10000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     timeout_ms > 0 ? timeout_ms : 10000L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, verify_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &write_context);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, verify_progress);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "seshpeek-differential-verifier/1");
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    response->status = (int)status;
    char *content_type = NULL, *location = NULL;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type);
    curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location);
    if (content_type)
        snprintf(response->content_type, sizeof response->content_type, "%s", content_type);
    if (location)
        snprintf(response->location, sizeof response->location, "%s", location);
    response->failed = rc != CURLE_OK;
    if (EVP_DigestFinal_ex(ctx, response->digest, &response->digest_size) != 1)
        response->failed = true;
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    EVP_MD_CTX_free(ctx);
    return !response->failed;
}

static json_t *response_json(const verify_response *response)
{
    char hex[EVP_MAX_MD_SIZE * 2 + 1];
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < response->digest_size && i < EVP_MAX_MD_SIZE; ++i) {
        hex[i * 2] = digits[response->digest[i] >> 4];
        hex[i * 2 + 1] = digits[response->digest[i] & 15];
    }
    hex[response->digest_size * 2] = 0;
    return json_pack("{s:i,s:i,s:s,s:s,s:s}", "http_status", response->status, "body_bytes",
                     (int)response->bytes, "body_sha256", hex, "content_type",
                     response->content_type, "redirect_location", response->location);
}

bool bs_verify_cookies(json_t *cookies, const char *url, long timeout_ms, json_t **summary,
                       bs_error *e)
{
    if (summary)
        *summary = NULL;
    if (!json_is_array(cookies))
        return true;
    size_t total = json_array_size(cookies);
    if (!total) {
        if (summary)
            *summary = json_pack("{s:i,s:i,s:i,s:s}", "candidates", 0, "validated", 0,
                                 "request_failed", 0, "method", "differential-response");
        return true;
    }
    if (!url) {
        bs_fail(e, BS_USAGE, "--verify requires a target URL");
        return false;
    }
    verify_response baseline;
    if (!verify_request(url, NULL, timeout_ms, &baseline)) {
        /* Baseline failed: still report candidate records without inventing validation. */
        size_t i;
        json_t *cookie;
        json_array_foreach(cookies, i, cookie)
        {
            json_object_set_new(cookie, "record_kind", json_string("cookie-candidate"));
            json_object_set_new(cookie, "validation", json_string("candidate-unvalidated"));
            json_object_set_new(cookie, "verification",
                                json_pack("{s:s,s:s}", "method", "differential-response",
                                          "status", "baseline-request-failed"));
        }
        if (summary)
            *summary = json_pack("{s:i,s:i,s:i,s:i,s:s}", "candidates", (int)total, "validated",
                                 0, "request_failed", (int)total, "not_validated", 0, "method",
                                 "differential-response");
        return true;
    }
    json_t *baseline_json = response_json(&baseline);
    size_t validated = 0, failed = 0;
    size_t index;
    json_t *cookie;
    json_array_foreach(cookies, index, cookie)
    {
        const char *name = bs_str(cookie, "name");
        const char *value = bs_str(cookie, "value");
        bool invalid_header = false;
        for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
            if (*p < 0x20 || *p == 0x7f)
                invalid_header = true;
        for (const unsigned char *p = (const unsigned char *)value; *p; ++p)
            if (*p < 0x20 || *p == 0x7f)
                invalid_header = true;
        char header[8192];
        if (invalid_header ||
            snprintf(header, sizeof header, "%s=%s", name, value) >= (int)sizeof header) {
            json_object_set_new(cookie, "record_kind", json_string("cookie-candidate"));
            json_object_set_new(cookie, "validation", json_string("candidate-unvalidated"));
            json_object_set_new(cookie, "verification",
                                json_pack("{s:s,s:s}", "method", "differential-response",
                                          "status", "invalid-cookie-header"));
            continue;
        }
        verify_response with_cookie;
        bool ok = verify_request(url, header, timeout_ms, &with_cookie);
        json_t *with_json = response_json(&with_cookie);
        bool different = ok &&
                         (with_cookie.status != baseline.status ||
                          with_cookie.bytes != baseline.bytes ||
                          with_cookie.digest_size != baseline.digest_size ||
                          memcmp(with_cookie.digest, baseline.digest, baseline.digest_size) ||
                          strcmp(with_cookie.content_type, baseline.content_type) ||
                          strcmp(with_cookie.location, baseline.location));
        const char *status = !ok ? "request-failed"
                              : different ? "validated-differential"
                                          : "unvalidated-identical";
        json_object_set_new(cookie, "record_kind",
                            json_string(different ? "cookie-validated-differential"
                                                  : "cookie-candidate"));
        json_object_set_new(cookie, "validation",
                            json_string(different ? "validated-differential-response"
                                                  : !ok ? "request-failed"
                                                        : "candidate-unvalidated"));
        json_t *verification = json_pack(
            "{s:s,s:s,s:O,s:O}", "method", "differential-response", "status", status,
            "without_cookie", baseline_json, "with_cookie", with_json);
        if (verification)
            json_object_set_new(cookie, "verification", verification);
        json_decref(with_json);
        if (!ok)
            ++failed;
        else if (different)
            ++validated;
    }
    json_decref(baseline_json);
    if (summary)
        *summary = json_pack("{s:i,s:i,s:i,s:i,s:s}", "candidates", (int)total,
                             "validated", (int)validated, "request_failed", (int)failed,
                             "not_validated", (int)(total - validated - failed), "method",
                             "differential-response");
    return true;
}
