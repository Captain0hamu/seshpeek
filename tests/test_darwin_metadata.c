#include "bsess_platform.h"
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

void bs_fail(bs_error *e, int code, const char *fmt, ...)
{
    e->code = code;
    va_list args;
    va_start(args, fmt);
    vsnprintf(e->message, sizeof e->message, fmt, args);
    va_end(args);
}

int main(int argc, char **argv)
{
    assert(argc > 0);
    char buffer[PATH_MAX];
    ssize_t length = bs_executable_path(buffer, sizeof buffer);
    assert(length > 0 && (size_t)length == strlen(buffer) && buffer[0] == '/');
    char *expected = realpath(argv[0], NULL);
    assert(expected && !strcmp(expected, buffer));
    free(expected);
    char tiny[2];
    errno = 0;
    assert(bs_executable_path(tiny, sizeof tiny) == -1 && errno == ENAMETOOLONG);
    assert(bs_executable_path(NULL, 0) == -1 && errno == EINVAL);
    struct stat st;
    assert(!stat(buffer, &st));
    struct timespec mtime = bs_stat_mtime(&st), ctime = bs_stat_ctime(&st);
    assert(mtime.tv_sec == st.st_mtimespec.tv_sec && mtime.tv_nsec == st.st_mtimespec.tv_nsec);
    assert(ctime.tv_sec == st.st_ctimespec.tv_sec && ctime.tv_nsec == st.st_ctimespec.tv_nsec);
    assert(bs_peak_rss_kib(2048) == 2);
    assert(bs_peak_rss_kib(0) == 0);
    struct rusage usage;
    assert(!getrusage(RUSAGE_SELF, &usage));
    assert(bs_peak_rss_kib(usage.ru_maxrss) > 0);
    assert(!setenv("HOME", "/synthetic-home", 1));
    bs_error e = {0};
    json_t *roots = bs_firefox_registry_roots(&e);
    assert(roots && json_array_size(roots) == 1);
    assert(!strcmp(json_string_value(json_array_get(roots, 0)),
                   "/synthetic-home/Library/Application Support/Firefox"));
    json_decref(roots);
    assert(!unsetenv("HOME"));
    assert(!bs_firefox_registry_roots(&e) && e.code == BS_SOURCE);
    return 0;
}
