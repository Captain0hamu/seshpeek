#ifndef BSESS_OFFLINE_INTERNAL_H
#define BSESS_OFFLINE_INTERNAL_H

#include "bsess.h"
#include "bsess_platform.h"

char *bs_offline_join_path(const char *a, const char *b);
void bs_offline_file_error(bs_error *e, const char *operation);
bool bs_offline_same_stat(const struct stat *a, const struct stat *b);
void bs_offline_generation(const struct stat *st, const void *data, size_t len, char out[32]);
bool bs_offline_numeric_context(const char *s);
void bs_offline_origin_metadata(const char *origin, json_t **context, json_t **partition);
json_t *bs_offline_load_profile_snapshot(const char *profile, char gen[32], bs_error *last);
bool bs_offline_merge_session_cookies(json_t *cookies, const char *profile, const bs_options *o,
                                      const char *url, char gen[32], size_t *added,
                                      size_t *duplicates, size_t *skipped, bs_error *e);

#endif
