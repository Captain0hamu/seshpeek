#ifndef BSESS_COOKIE_H
#define BSESS_COOKIE_H

#include <stdbool.h>

/* Parser-owned parts; release with bs_url_free(), never from the policy core. */
typedef struct { char *scheme, *host, *path; } bs_url;
typedef enum { BS_COOKIE_UNKNOWN, BS_COOKIE_FALSE, BS_COOKIE_TRUE } bs_cookie_flag;
/* Borrowed metadata only: name/domain/path use "" for unknown; context NULL
 * means unknown, whereas "" is known empty. Never retain across record replacement. */
typedef struct {
    const char *name, *domain, *path, *context;
    bs_cookie_flag host_only, secure, session_only;
    bool has_expiry;
    double expiry;
} bs_cookie_metadata;
typedef struct {
    const bs_url *url;
    const char *context, *exact_name; /* NULL disables that constraint. */
    bool include_expired;             /* false: persisted expired records are excluded. */
} bs_cookie_query;

/* Allocation-free policy; now is Unix time in seconds, not a monotonic clock. */
bool bs_cookie_applies(const bs_cookie_metadata *cookie, const bs_cookie_query *query, double now);

#endif
