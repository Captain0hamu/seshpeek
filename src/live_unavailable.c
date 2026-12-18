#include "bsess.h"

static void unavailable(bs_error *e)
{
    bs_fail(e, BS_UNSUPPORTED,
            "Managed live browsers are not implemented on experimental Darwin: "
            "owned-process identity and cleanup guarantees are unavailable; use Firefox offline");
}

char *bs_instance_browser(const bs_options *o, bs_error *e)
{
    (void)o;
    unavailable(e);
    return NULL;
}

json_t *bs_live_tabs(const bs_options *o, bs_error *e)
{
    (void)o;
    unavailable(e);
    return NULL;
}

json_t *bs_live_cookies(const bs_options *o, const char *url, json_t **source, bs_error *e)
{
    (void)o;
    (void)url;
    if (source)
        *source = NULL;
    unavailable(e);
    return NULL;
}

json_t *bs_live_storage(const bs_options *o, const char *url, json_t **source, bs_error *e)
{
    (void)o;
    (void)url;
    if (source)
        *source = NULL;
    unavailable(e);
    return NULL;
}

json_t *bs_live_relaunch_cookies(const bs_options *o, const char *url, json_t **source,
                                 bs_error *e)
{
    (void)o;
    (void)url;
    if (source)
        *source = NULL;
    unavailable(e);
    return NULL;
}

json_t *bs_live_doctor(const bs_options *o, bs_error *e)
{
    (void)o;
    unavailable(e);
    return NULL;
}

json_t *bs_browser_launch(const bs_options *o, bs_error *e)
{
    (void)o;
    unavailable(e);
    return NULL;
}

json_t *bs_browser_stop(const bs_options *o, bs_error *e)
{
    (void)o;
    unavailable(e);
    return NULL;
}
