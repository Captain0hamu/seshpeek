#include "bsess_cookie.h"
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool context_equal(const char *a, const char *b)
{
    if (!a || !b || !strcmp(a, b))
        return true;
    if (!isdigit((unsigned char)*a) || !isdigit((unsigned char)*b))
        return false;
    char *ae, *be;
    errno = 0;
    unsigned long long av = strtoull(a, &ae, 10);
    if (errno || *ae)
        return false;
    errno = 0;
    unsigned long long bv = strtoull(b, &be, 10);
    return !errno && !*be && av == bv;
}

/* RFC 6265 section 5.1.3/5.4: IP addresses only match identically. */
static bool ip_address(const char *host)
{
    if (!*host)
        return false;
    if (strchr(host, ':'))
        return true;
    unsigned parts = 0;
    const char *p = host;
    while (*p) {
        if (++parts > 4 || !isdigit((unsigned char)*p))
            return false;
        unsigned value = 0, digits = 0;
        while (isdigit((unsigned char)*p)) {
            if (++digits > 3)
                return false;
            value = value * 10u + (unsigned)(*p - '0');
            ++p;
        }
        if (value > 255)
            return false;
        if (*p == '.') {
            ++p;
            if (!*p)
                return false;
        } else if (*p)
            return false;
    }
    return parts == 4;
}

static const char *cookie_domain(const bs_cookie_metadata *c, bool *leading_dot)
{
    const char *d = c->domain;
    *leading_dot = *d == '.';
    if (*leading_dot)
        ++d;
    return d;
}

static bool domain_match(const char *host, const char *domain)
{
    if (!*domain)
        return false;
    size_t hl = strlen(host), dl = strlen(domain);
    if (hl == dl && !strcasecmp(host, domain))
        return true;
    if (ip_address(host))
        return false;
    return hl > dl && host[hl - dl - 1] == '.' && !strcasecmp(host + hl - dl, domain);
}

static bool path_match(const char *cookie_path, const char *request_path)
{
    if (!*cookie_path) {
        /* RFC 6265 section 5.1.4 derives the default path from the request
         * path. A request path beginning with '/' always matches that derived
         * prefix (the default path ends at the last slash before the final
         * segment, or is "/"), so no allocation or truncation is needed. */
        return request_path && request_path[0] == '/';
    }
    size_t cl = strlen(cookie_path), rl = strlen(request_path);
    if (cl > rl)
        return false;
    if (!strncmp(cookie_path, request_path, cl)) {
        if (cl == rl)
            return true;
        if (cookie_path[cl - 1] == '/')
            return true;
        if (request_path[cl] == '/')
            return true;
    }
    return false;
}

bool bs_cookie_applies(const bs_cookie_metadata *c, const bs_cookie_query *q, double now)
{
    const bs_url *p = q->url;
    bool leading_dot = false;
    const char *domain = cookie_domain(c, &leading_dot);
    size_t hl = strlen(p->host), dl = strlen(domain);
    bool exact_domain = hl == dl && !strcasecmp(domain, p->host);
    /* host_only uses the exact host only. The legacy leading-dot storage
     * convention (Firefox) denotes a domain cookie when host_only is absent. */
    bool host_only = !leading_dot && (c->host_only == BS_COOKIE_TRUE ||
                                      c->host_only == BS_COOKIE_UNKNOWN);
    bool domain_ok = exact_domain || (!host_only && domain_match(p->host, domain));
    bool path_ok = path_match(c->path, p->path);
    bool secure_ok = c->secure != BS_COOKIE_TRUE || !strcasecmp(p->scheme, "https");
    bool lifetime_ok = true;
    if (c->session_only != BS_COOKIE_TRUE && c->has_expiry && c->expiry <= now &&
        !q->include_expired)
        lifetime_ok = false;
    return domain_ok && path_ok && secure_ok && lifetime_ok &&
           context_equal(q->context, c->context) &&
           (!q->exact_name || !strcmp(q->exact_name, c->name));
}
