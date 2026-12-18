#include "bsess.h"
#include <assert.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* This harness links only the unavailable adapters: no network, DB or keyring library. */
void bs_fail(bs_error *e, int code, const char *fmt, ...)
{
    e->code = code;
    va_list args;
    va_start(args, fmt);
    vsnprintf(e->message, sizeof e->message, fmt, args);
    va_end(args);
}

static void rejected(const bs_error *e)
{
    assert(e->code == BS_UNSUPPORTED);
    assert(strstr(e->message, "Darwin"));
    assert(strstr(e->message, "not implemented"));
}

int main(void)
{
    bs_options o = {.browser = "chrome",
                    .profile = "/nonexistent/synthetic-profile",
                    .instance = "synthetic-instance",
                    .backend = "live"};
    bs_error e = {0};
    json_t *source = (json_t *)&o;
    assert(!bs_instance_browser(&o, &e));
    rejected(&e);
    assert(!bs_live_tabs(&o, &e));
    rejected(&e);
    assert(!bs_live_cookies(&o, "https://example.test/", &source, &e));
    assert(!source);
    rejected(&e);
    source = (json_t *)&o;
    assert(!bs_live_storage(&o, "https://example.test/", &source, &e));
    assert(!source);
    rejected(&e);
    source = (json_t *)&o;
    assert(!bs_live_relaunch_cookies(&o, "https://example.test/", &source, &e));
    assert(!source);
    rejected(&e);
    assert(!bs_live_doctor(&o, &e));
    rejected(&e);
    assert(!bs_browser_launch(&o, &e));
    rejected(&e);
    assert(!bs_browser_stop(&o, &e));
    rejected(&e);
    return 0;
}
