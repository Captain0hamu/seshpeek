#ifndef BSESS_AUDIT_H
#define BSESS_AUDIT_H

#include "bsess_cookie.h"
#include "bsess_session.h"

#include <jansson.h>
#include <stdbool.h>
#include <stddef.h>

/* Audit uses the same error contract as the extraction commands; defined here
 * so this header does not depend on include order with bsess.h. */
typedef struct {
    int code;
    char message[512];
} bs_error;

/* Static cookie hygiene thresholds. Long-lived cookies are candidates only; the
 * 400-day limit matches the modern browser cap and the 180-day limit is a
 * stricter hygiene threshold. Neither proves server validation or risk. */
#define BS_AUDIT_LONG_LIVED_SECONDS (180.0 * 86400.0)
#define BS_AUDIT_HIGH_SEVERITY_SCORE 20

/* Deterministic JSON audit report over selected cookie records. Records may
 * carry private JSON fields; only hygiene metadata is copied into findings. */
json_t *bs_audit_records(const json_t *cookies, double now, bs_error *e);

/* Compact NDJSON body: one finding object per line in deterministic order and
 * one final summary object line. It never contains cookie values. */
json_t *bs_audit_ndjson_objects(const json_t *report, bs_error *e);

#endif
