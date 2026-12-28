#include "bsess.h"
#include "bsess_platform.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static char *canonical_key(const json_t *record, const char *kind)
{
    json_t *identity = json_object();
    if (!identity)
        return NULL;
    if (!strcmp(kind, "cookies")) {
        const char *fields[] = {"name", "domain", "path", "context", "host_only", "partition",
                                "origin_attributes"};
        for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i)
            json_object_set(identity, fields[i],
                            json_object_get(record, fields[i])
                                ? json_object_get(record, fields[i])
                                : json_null());
    } else if (!strcmp(kind, "storage")) {
        const char *fields[] = {"origin", "area", "key"};
        for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i)
            json_object_set(identity, fields[i],
                            json_object_get(record, fields[i])
                                ? json_object_get(record, fields[i])
                                : json_null());
    } else if (!strcmp(kind, "passwords")) {
        const char *fields[] = {"origin", "username"};
        for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i)
            json_object_set(identity, fields[i],
                            json_object_get(record, fields[i])
                                ? json_object_get(record, fields[i])
                                : json_null());
    } else if (!strcmp(kind, "sessions")) {
        json_t *id = json_object_get(record, "id");
        if (id)
            json_object_set(identity, "id", id);
        else
            json_object_set_new(identity, "url", json_string(bs_str(record, "url")));
    } else if (!strcmp(kind, "artifacts")) {
        const char *fields[] = {"artifact_type", "path", "line", "name", "format"};
        for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i)
            json_object_set(identity, fields[i],
                            json_object_get(record, fields[i])
                                ? json_object_get(record, fields[i])
                                : json_null());
    } else if (!strcmp(kind, "findings")) {
        const char *fields[] = {"rule", "severity", "score", "message"};
        for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i)
            json_object_set(identity, fields[i],
                            json_object_get(record, fields[i])
                                ? json_object_get(record, fields[i])
                                : json_null());
        /* Findings identify cookie scope only; never include a value. */
        const char *cookie_files[] = {"name", "domain", "path", "context"};
        json_t *cookie = json_object_get(record, "cookie");
        for (size_t i = 0; i < sizeof cookie_files / sizeof *cookie_files; ++i)
            json_object_set(identity, cookie_files[i],
                            json_is_object(cookie) && json_object_get(cookie, cookie_files[i])
                                ? json_object_get(cookie, cookie_files[i])
                                : json_null());
    } else {
        json_t *id = json_object_get(record, "id");
        if (id)
            json_object_set(identity, "id", id);
        else
            json_object_set(identity, "record", (json_t *)record);
    }
    char *key = json_dumps(identity, JSON_COMPACT | JSON_SORT_KEYS);
    json_decref(identity);
    return key;
}

static const char *record_value(const json_t *record, const char *kind, const char **field)
{
    if (!strcmp(kind, "passwords")) {
        *field = "password";
        json_t *password = json_object_get(record, "password");
        return json_is_string(password) ? json_string_value(password) : NULL;
    }
    *field = "value";
    json_t *value = json_object_get(record, "value");
    return json_is_string(value) ? json_string_value(value) : NULL;
}

bool bs_apply_diff(json_t *result, const char *path, bs_error *e)
{
    if (!path || !*path)
        return true;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        bs_fail(e, errno == EACCES ? BS_PERMISSION : BS_SOURCE,
                "Cannot open diff baseline: %s", strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > BS_LIMIT) {
        close(fd);
        bs_fail(e, BS_SOURCE, "Diff baseline is not a bounded regular file");
        return false;
    }
    size_t size = (size_t)st.st_size;
    char *data = malloc(size + 1);
    if (!data) {
        close(fd);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    size_t used = 0;
    while (used < size) {
        ssize_t n = read(fd, data + used, size - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            free(data);
            close(fd);
            bs_fail(e, BS_BUSY, "Diff baseline changed while reading");
            return false;
        }
        used += (size_t)n;
    }
    close(fd);
    data[size] = 0;
    /* NDJSON may contain one envelope line; also accept a pretty JSON baseline. */
    char *line = data;
    while (*line == '\n' || *line == '\r')
        ++line;
    char *newline = strchr(line, '\n');
    if (newline)
        *newline = 0;
    json_error_t je;
    json_t *old = json_loads(line, JSON_REJECT_DUPLICATES, &je);
    if (!old) {
        /* Retry the complete file when it was pretty-printed multi-line JSON. */
        if (newline)
            *newline = '\n';
        old = json_loads(line, JSON_REJECT_DUPLICATES, &je);
    }
    free(data);
    if (!old) {
        bs_fail(e, BS_SOURCE, "Invalid diff baseline JSON/NDJSON");
        return false;
    }
    const char *kinds[] = {"cookies", "storage", "passwords", "artifacts", "sessions",
                           "findings"};
    const char *kind = NULL;
    json_t *current = NULL, *old_array = NULL;
    for (size_t i = 0; i < sizeof kinds / sizeof *kinds; ++i) {
        json_t *candidate = json_object_get(result, kinds[i]);
        if (json_is_array(candidate)) {
            kind = kinds[i];
            current = candidate;
            old_array = json_object_get(old, kinds[i]);
            if (!json_is_array(old_array))
                old_array = NULL;
            break;
        }
    }
    if (!kind) {
        if (json_is_array(result) && json_is_array(old)) {
            kind = "generic";
            current = result;
            old_array = old;
        } else {
            json_decref(old);
            bs_fail(e, BS_SOURCE, "Diff baseline does not contain comparable records");
            return false;
        }
    }
    json_t *added = json_array(), *removed = json_array(), *rotated = json_array();
    json_t *changed = json_array();
    size_t i;
    json_t *record;
    json_array_foreach(current, i, record)
    {
        char *key = canonical_key(record, kind);
        if (!key)
            continue;
        json_t *match = NULL;
        if (old_array) {
            for (size_t j = 0; j < json_array_size(old_array); ++j) {
                char *old_key = canonical_key(json_array_get(old_array, j), kind);
                bool same = old_key && !strcmp(key, old_key);
                free(old_key);
                if (same) {
                    match = json_array_get(old_array, j);
                    break;
                }
            }
        }
        json_t *identity = json_loads(key, 0, NULL);
        free(key);
        if (!match) {
            if (identity) {
                json_object_set_new(identity, "record", json_incref(record));
                json_array_append_new(added, identity);
            }
            continue;
        }
        const char *field = "value";
        const char *old_value = record_value(match, kind, &field);
        const char *new_value = record_value(record, kind, &field);
        if ((old_value || new_value) &&
            (!old_value || !new_value || strcmp(old_value, new_value))) {
            json_t *entry = json_object();
            if (identity)
                json_object_set_new(entry, "identity", identity);
            json_object_set_new(entry, "change", json_string("rotated"));
            json_object_set_new(entry, "field", json_string(field));
            json_object_set_new(entry, "old",
                                json_pack("{s:s}", "value", old_value ? old_value : ""));
            json_object_set_new(entry, "new",
                                json_pack("{s:s}", "value", new_value ? new_value : ""));
            json_array_append_new(rotated, entry);
        } else if (identity) {
            json_object_set_new(identity, "record", json_incref(record));
            json_array_append_new(changed, identity);
        }
    }
    /* Removed records: present in baseline but absent in current. */
    if (old_array) {
        json_array_foreach(old_array, i, record)
        {
            char *key = canonical_key(record, kind);
            if (!key)
                continue;
            bool found = false;
            for (size_t j = 0; j < json_array_size(current); ++j) {
                char *new_key = canonical_key(json_array_get(current, j), kind);
                bool same = new_key && !strcmp(key, new_key);
                free(new_key);
                if (same) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                json_t *identity = json_loads(key, 0, NULL);
                if (identity) {
                    json_array_append_new(removed, identity);
                }
            }
            free(key);
        }
    }
    json_decref(old);
    json_t *diff = json_pack("{s:s,s:s,s:b,s:O,s:O,s:O,s:i}", "baseline", path, "kind", kind,
                             "changed",
                             json_array_size(added) || json_array_size(removed) ||
                                 json_array_size(rotated),
                             "added", added, "removed", removed, "rotated", rotated,
                             "rotation_detected", (int)json_array_size(rotated));
    if (!diff) {
        json_decref(added);
        json_decref(removed);
        json_decref(rotated);
        json_decref(changed);
        bs_fail(e, BS_IO, "Out of memory");
        return false;
    }
    json_object_set_new(result, "diff", diff);
    json_decref(added);
    json_decref(removed);
    json_decref(rotated);
    json_decref(changed);
    return true;
}
