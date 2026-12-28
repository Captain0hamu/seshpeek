#include "bsess.h"
#include "bsess_mcp.h"
#include "bsess_platform.h"
#include "bsess_tui.h"
#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Match the installed firefox-local / Python argparse palette. Only syntax,
 * not user data, is passed here. Widths are applied before adding ANSI spans. */
static void help_syntax(FILE *f, const char *text, bool color)
{
    while (*text) {
        if (!isalnum((unsigned char)*text) && *text != '-' && *text != '_') {
            fputc(*text++, f);
            continue;
        }
        const char *start = text;
        while (isalnum((unsigned char)*text) || *text == '-' || *text == '_')
            ++text;
        size_t length = (size_t)(text - start);
        char word[64];
        const char *style = NULL;
        if (length < sizeof word) {
            memcpy(word, start, length);
            word[length] = '\0';
            bool metavar = isupper((unsigned char)*word) != 0;
            for (size_t i = 1; i < length; ++i)
                if (islower((unsigned char)word[i]))
                    metavar = false;
            if (!strcmp(word, BS_APP_NAME) || !strcmp(word, BS_TUI_NAME))
                style = "\033[1;35m";
            else if (*word == '-')
                style = "\033[1;36m";
            else if (!strcmp(word, "Usage") || !strcmp(word, "Commands") ||
                     !strcmp(word, "Options") || !strcmp(word, "Browser"))
                style = "\033[1;34m";
            else if (bs_command_exists(word) || !strcmp(word, "launch") || !strcmp(word, "stop"))
                style = "\033[1;32m";
            else if (metavar || !strcmp(word, "options"))
                style = "\033[1;33m";
        }
        if (color && style)
            fputs(style, f);
        fwrite(start, 1, length, f);
        if (color && style)
            fputs("\033[0m", f);
    }
}

static void help_row(FILE *f, const char *syntax, int width, const char *description, bool color)
{
    fputs("  ", f);
    help_syntax(f, syntax, color);
    int padding = width - (int)strlen(syntax);
    fprintf(f, "%*s%s\n", padding > 1 ? padding : 1, "", description);
}

static void help_usage(FILE *f, const char *cmd, bool color)
{
    help_syntax(f, "Usage: " BS_APP_NAME " ", color);
    if (cmd) {
        help_syntax(f, cmd, color);
        help_syntax(f,
                    !strcmp(cmd, "session") || !strcmp(cmd, "cookies") ||
                            !strcmp(cmd, "audit") || !strcmp(cmd, "storage") ||
                            !strcmp(cmd, "passwords")
                        ? " [URL] [options]\n"
                    : !strcmp(cmd, "browser")      ? " COMMAND [options]\n"
                    : !strcmp(cmd, "completion")   ? " SHELL\n"
                                                   : " [options]\n",
                    color);
        return;
    }
    help_syntax(f, "COMMAND [options]\n       " BS_TUI_NAME " [options]\n\n", color);
    help_row(f, "tabs", 20, "List tabs", color);
    help_row(f, "urls", 20, "List URLs", color);
    help_row(f, "session URL", 20, "Inspect auth/CSRF candidates", color);
    help_row(f, "cookies URL", 20, "List cookies", color);
    help_row(f, "audit URL", 20, "Static cookie hygiene candidates", color);
    help_row(f, "storage, sessions, passwords, artifacts", 20,
             "Storage, restore, passwords, artifact scan", color);
    help_row(f, "browser COMMAND", 20, "Manage a browser", color);
    fputc('\n', f);
    help_row(f, "--help", 20, "All commands and options", color);
    help_row(f, "help COMMAND", 20, "Command help", color);
}

static void help(FILE *f, const char *cmd, const bs_options *options)
{
    bool color = bs_ux_color(options, fileno(f));
    if (cmd && !strcmp(cmd, "tui")) {
        help_syntax(
            f,
            BS_TUI_NAME
            " " BSESS_VERSION " - native terminal interface for " BS_APP_NAME "\n"
            "Usage: " BS_TUI_NAME " [--browser firefox|chrome] [scope options]\n"
            "       " BS_APP_NAME " tui [scope options] (compatibility entry)\n\n"
            "Browser -> scope -> extraction item; --profile/--instance preselects a scope.\n"
            "Requires TTY stdin/stdout and a non-dumb TERM.\n"
            "Scope: --profile, --instance, --backend, --tab or --url, --context,\n"
            "       --top-level-site, --patterns, --key-store, --timeout-ms, --color.\n"
            "h/Left back; j/Down down; k/Up up; l/Right/Enter select.\n"
            "b browser; e items; s session; c cookies; v reveal/redact; r refresh; u URL; ? help; "
            "q "
            "quit.\n"
            "Values start redacted. --redact locks redaction; v cannot override it.\n"
            "Cookie results start collapsed per cookie; l/Right/Enter expands or folds the "
            "selected cookie's { ... } contents.\n"
            "y copies a curl command for the selected cookie to the terminal clipboard (OSC 52;\n"
            "terminal support varies, no other clipboard is used). Clipboard values follow the\n"
            "current redaction: redacted stays [redacted], visible values only after explicit v.\n"
            "[/] scroll long result lines horizontally; 0 resets the horizontal position.\n"
            "Step indicator and semantic colors distinguish ref/title/URL/value/warning;\n"
            "selected row is highlighted. --color never, NO_COLOR and TERM=dumb disable SGR.\n"
            "No implicit browser launch or result saving.\n"
            "Optional Nerd Font eye: SESHPEEK_TUI_NERD_FONT=1 (ASCII by default).\n",
            color);
        return;
    }
    fprintf(f, BS_APP_NAME " " BSESS_VERSION " - scoped browser session inspection\n\n");
    help_usage(f, cmd, color);
    if (!cmd) {
        help_syntax(f,
                    "\nMultiple commands:\n"
                    "  " BS_APP_NAME " tabs urls\n"
                    "  " BS_APP_NAME " tabs -- urls --json\n"
                    "  " BS_APP_NAME " help tabs urls\n"
                    "Global options before/after commands apply to every command; local\n"
                    "options bind to their command. Use -- between commands when needed.\n",
                    color);
    }
    if (!cmd || !strcmp(cmd, "browser"))
        help_syntax(f,
                    "\nBrowser:\n"
                    "  " BS_APP_NAME " browser launch BROWSER --temporary [options]\n"
                    "  " BS_APP_NAME " browser stop --instance ID [options]\n"
                    "  BROWSER: firefox, chrome\n",
                    color);
    if (!cmd || !strcmp(cmd, "extract"))
        help_syntax(f,
                    "\nLegacy extraction:\n"
                    "  " BS_APP_NAME " extract -b BROWSER --url URL -f [-c] [-s]\n"
                    "  " BS_APP_NAME " extract -b BROWSER --tab ID -a [-c] [-s]\n",
                    color);
    fputs("\n"
          "Purpose-command default: Firefox; a unique default/profile is selected automatically.\n"
          "Explicit --instance uses its verified managed browser; never launches implicitly.\n"
          "tabs lists saved/live metadata; urls prints complete URLs, one per line.\n"
          "session extracts auth/CSRF candidates, not proof of login or a lifetime filter.\n"
          "cookies extracts all records within one URL/context; --name is exact.\n"
          "audit reports static cookie hygiene candidates from selected records only.\n"
          "Values are secrets; use --redact to hide them. No authenticated requests.\n"
          "Human output shows essential fields; add --details (-d) for all fields/metadata.\n"
          "all is limited to the selected URL/context and supported source.\n"
          "Offline refs require tabs from the same profile/context/snapshot within 5 minutes.\n"
          "Saved state may be stale; memory-only/private data may be absent.\n\n",
          f);
    if (cmd) {
        fprintf(f, "Command: %s\n", cmd);
        if (!strcmp(cmd, "session") || !strcmp(cmd, "cookies"))
            fprintf(f,
                    "Example: " BS_APP_NAME
                    " %s https://example.test/\nTarget: URL, --url URL, --tab REF or "
                    "explicit --pick. Do not mix legacy -f/-a/-c/-s.\n\n",
                    cmd);
        else if (!strcmp(cmd, "audit"))
            fprintf(f,
                    "Example: " BS_APP_NAME
                    " audit https://example.test/\nTarget: URL, --url URL, --tab REF or "
                    "explicit --pick.\nStatic candidate hygiene only; not server "
                    "validation, authentication, or exploitation. Cookie values are "
                    "never included.\nFormat: text, json, ndjson.\n\n");
        else if (!strcmp(cmd, "storage"))
            fprintf(f,
                    "Example: " BS_APP_NAME
                    " storage https://example.test/\nTarget: URL, --url URL, or --tab REF "
                    "for live storage.\nHuman output is concise; add --details for all "
                    "record metadata.\n\n");
        else if (!strcmp(cmd, "passwords"))
            fprintf(f,
                    "Example: " BS_APP_NAME
                    " passwords https://example.test/\nTarget: optional URL or --url URL.\n"
                    "Human output is concise; add --details for all record metadata.\n\n");
        else if (!strcmp(cmd, "sessions") || !strcmp(cmd, "artifacts"))
            fprintf(f,
                    "Example: " BS_APP_NAME " %s\n"
                    "Human output is concise; add --details for all record metadata.\n\n",
                    cmd);
        else if (!strcmp(cmd, "tabs") || !strcmp(cmd, "urls"))
            fprintf(f,
                    "Example: " BS_APP_NAME
                    " %s\nMetadata only; --tab selects one tab for urls.\n"
                    "Add --details for IDs/generation/source metadata.\n\n",
                    cmd);
        else if (!strcmp(cmd, "mcp"))
            fprintf(f,
                    "Example: " BS_APP_NAME
                    " mcp [--redact] [--timeout-ms MS]\n"
                    "Line-delimited JSON-RPC 2.0 on stdin/stdout (MCP stdio transport).\n"
                    "Methods: initialize, notifications/initialized, ping, tools/list, "
                    "tools/call.\n"
                    "Tools: cookies_for(url, profile?, browser?, backend?, instance?, "
                    "context?,\n"
                    "        include_expired?, reveal?) and tabs(profile?, browser?, "
                    "backend?,\n"
                    "        instance?, context?).\n"
                    "Security boundary: no network listener, no implicit browser launch, no\n"
                    "authenticated HTTP request, and no claim that a server accepted a "
                    "session.\n"
                    "Cookie values are [redacted] unless reveal=true is passed explicitly;\n"
                    "--redact locks redaction for the whole server. tabs returns metadata "
                    "only.\n"
                    "stdout carries protocol messages only; diagnostics go to stderr without "
                    "ANSI.\n"
                    "Only --redact, --timeout-ms, --color never, --help and --version are "
                    "valid\n"
                    "on the command line; tool scope is passed inside JSON-RPC arguments.\n"
                    "A request line longer than 1 MiB is rejected with a JSON-RPC error.\n"
                    "No TTY is required. Exit 0 on stdin EOF; 7 on transport failure.\n\n");
    } else {
        help_syntax(f, "\nCommands:\n", color);
        help_row(f, "profiles", 20, "List browser profiles", color);
        help_row(f, "doctor", 20, "Check browser support (requires -b)", color);
        help_row(f, "extract", 20, "Legacy extraction flags", color);
        help_row(f, "storage", 20, "Inspect localStorage/IndexedDB/extension storage", color);
        help_row(f, "sessions", 20, "List Firefox/Chrome restorable sessions", color);
        help_row(f, "passwords", 20, "List saved passwords (candidates marked)", color);
        help_row(f, "artifacts", 20, "Scan credential artifacts and token patterns", color);
        help_row(f, "audit URL", 20, "Static cookie hygiene candidates", color);
        help_row(f, "browser launch", 20, "Start a managed browser", color);
        help_row(f, "browser stop", 20, "Stop a managed browser", color);
        help_row(f, "completion SHELL", 20, "Generate shell completion", color);
        help_row(f, "tui", 20, "Open the TUI (or run " BS_TUI_NAME ")", color);
        help_row(f, "mcp", 20, "Run local stdio MCP server for agents", color);
        fputs("Also: profiles (metadata), doctor (requires -b), extract (legacy).\n"
              "Useful options: --profile ID_OR_PATH, --json, --redact, --details, --color auto|always|never.\n"
              "Compatibility: bsess and BSESS_* remain supported; runtime namespace is unchanged.\n"
              "Use " BS_APP_NAME " help COMMAND for options.\n",
              f);
    }
    help_syntax(f, "\nOptions:\n", color);
    size_t n;
    const bs_optdef *defs = bs_option_registry(&n);
    for (size_t i = 0; i < n; i++) {
        const char *name = defs[i].name;
        bool purpose =
            cmd && (!strcmp(cmd, "session") || !strcmp(cmd, "cookies") || !strcmp(cmd, "audit"));
        bool metadata =
            cmd && (!strcmp(cmd, "tabs") || !strcmp(cmd, "urls") || !strcmp(cmd, "profiles"));
        if ((purpose || metadata) && (defs[i].short_name == 'f' || defs[i].short_name == 'a' ||
                                      defs[i].short_name == 'c' || defs[i].short_name == 's'))
            continue;
        if (cmd && !strcmp(cmd, "mcp")) {
            const char *mcp_allowed[] = {"redact", "timeout-ms", "help", "version"};
            bool allowed = false;
            for (size_t k = 0; k < sizeof mcp_allowed / sizeof mcp_allowed[0]; ++k)
                if (!strcmp(name, mcp_allowed[k]))
                    allowed = true;
            if (!allowed || (defs[i].short_name && name[0] == 'v'))
                continue;
        }
        if (cmd && !strcmp(cmd, "audit") && !strcmp(name, "name"))
            continue;
        if (cmd && !strcmp(cmd, "audit") &&
            (!strcmp(name, "verify") || !strcmp(name, "relaunch") || !strcmp(name, "min-score")))
            continue;
        if (cmd &&
            ((strcmp(cmd, "cookies") && !strcmp(name, "name")) ||
             (!purpose && !strcmp(name, "pick")) ||
             ((!strcmp(cmd, "sessions") || !strcmp(cmd, "passwords") ||
               !strcmp(cmd, "artifacts")) &&
              !strcmp(name, "tab")) ||
             (!strcmp(cmd, "artifacts") &&
              (!strcmp(name, "browser") || !strcmp(name, "profile") ||
               !strcmp(name, "instance") || !strcmp(name, "url") ||
               !strcmp(name, "context") || !strcmp(name, "top-level-site") ||
               !strcmp(name, "verify") || !strcmp(name, "relaunch"))) ||
             ((purpose || metadata) && (!strcmp(name, "headless") || !strcmp(name, "temporary") ||
                                        !strcmp(name, "binary")))))
            continue;
        char syntax[128];
        if (defs[i].short_name)
            snprintf(syntax, sizeof syntax, "-%c, --%s%s", defs[i].short_name, name,
                     defs[i].argument ? " VALUE" : "");
        else
            snprintf(syntax, sizeof syntax, "    --%s%s", name, defs[i].argument ? " VALUE" : "");
        help_row(f, syntax, 31, defs[i].help, color);
    }
    fputs("\nExit codes: 0 success (including zero matches), 2 usage, 3 source, "
          "4 unsupported, 5 permission, 6 contention, 7 IO, 8 protocol.\n",
          f);
}
static bool enum_ok(const char *s, const char *a, const char *b, const char *c)
{
    return s && (!strcmp(s, a) || (b && !strcmp(s, b)) || (c && !strcmp(s, c)));
}
static void redact_tree(json_t *v)
{
    if (json_is_array(v)) {
        size_t i;
        json_t *a;
        json_array_foreach(v, i, a) redact_tree(a);
        return;
    }
    if (!json_is_object(v))
        return;
    const char *key;
    json_t *a;
    json_object_foreach(v, key, a)
    {
        bool private_field =
            !strcmp(key, "value") || !strcmp(key, "password") || !strcmp(key, "secret") ||
            !strcmp(key, "url") || !strcmp(key, "title") || !strcmp(key, "profile") ||
            !strcmp(key, "profile_path") || !strcmp(key, "path") ||
            !strcmp(key, "origin_attributes") || !strcmp(key, "top_level_site") ||
            !strcmp(key, "partition") || !strcmp(key, "endpoint") ||
            !strcmp(key, "webSocketUrl") || !strcmp(key, "credential") ||
            !strcmp(key, "username") || !strcmp(key, "realm") ||
            !strcmp(key, "_encrypted_hex") || !strcmp(key, "token") ||
            !strcmp(key, "authorization") || !strcmp(key, "encrypted_value") ||
            !strcmp(key, "password_value");
        const char *s = json_string_value(a);
        if ((private_field || (s && (s[0] == '/' || strstr(s, "://")))) && !json_is_null(a))
            json_object_set_new(v, key, json_string("[redacted]"));
        else
            redact_tree(a);
    }
}
static void text_render(FILE *f, json_t *v, int depth)
{
    if (depth > 24) {
        fputs("[nested data]\n", f);
        return;
    }
    if (json_is_object(v)) {
        const char *key;
        json_t *a;
        json_object_foreach(v, key, a)
        {
            json_t *key_value = json_string(key);
            char *label =
                key_value ? json_dumps(key_value, JSON_ENCODE_ANY | JSON_ENSURE_ASCII) : NULL;
            fprintf(f, "%*s%s:", depth * 2, "", label ? label : "\"?\"");
            free(label);
            json_decref(key_value);
            if (json_is_object(a) || json_is_array(a)) {
                fputc('\n', f);
                text_render(f, a, depth + 1);
            } else {
                char *s = json_dumps(a, JSON_ENCODE_ANY | JSON_ENSURE_ASCII);
                fprintf(f, " %s\n", s ? s : "null");
                free(s);
            }
        }
    } else if (json_is_array(v)) {
        size_t i;
        json_t *a;
        if (!json_array_size(v))
            fprintf(f, "%*s(none)\n", depth * 2, "");
        json_array_foreach(v, i, a)
        {
            fprintf(f, "%*s[%zu]\n", depth * 2, "", i + 1);
            text_render(f, a, depth + 1);
        }
    } else {
        char *s = json_dumps(v, JSON_ENCODE_ANY | JSON_ENSURE_ASCII);
        fprintf(f, "%*s%s\n", depth * 2, "", s ? s : "null");
        free(s);
    }
}
static bool cookie_export_format(const char *format)
{
    return !strcmp(format, "netscape") || !strcmp(format, "curl") || !strcmp(format, "har") ||
           !strcmp(format, "burp-json") || !strcmp(format, "env") ||
           !strcmp(format, "playwright");
}
static bool emit(json_t *data, const bs_options *o, bs_error *e)
{
    if (o->redact)
        redact_tree(data);
    char *buffer = NULL;
    size_t size = 0;
    FILE *f = open_memstream(&buffer, &size);
    if (!f) {
        bs_fail(e, BS_IO, "Cannot allocate output buffer");
        return false;
    }
    if (!strcmp(o->format, "text")) {
        if (o->command && (bs_command_exists(o->command) || !strcmp(o->command, "extract")))
            bs_ux_render(f, data, o);
        else
            text_render(f, data, 0);
    } else if (cookie_export_format(o->format)) {
        if (!bs_export_cookies(f, data, o->format, e)) {
            fclose(f);
            free(buffer);
            return false;
        }
    } else if (!strcmp(o->format, "ndjson") && o->command && !strcmp(o->command, "audit")) {
        /* Audit NDJSON streams one finding object per line and a final summary
         * object; no cookie values or partial records. */
        json_t *lines = bs_audit_ndjson_objects(data, e);
        if (!lines) {
            fclose(f);
            free(buffer);
            return false;
        }
        bool ok = true;
        for (size_t i = 0; ok && i < json_array_size(lines); ++i) {
            char *s = json_dumps(json_array_get(lines, i),
                                 JSON_COMPACT | JSON_ENSURE_ASCII | JSON_ENCODE_ANY);
            if (!s)
                ok = false;
            else {
                ok = fprintf(f, "%s\n", s) >= 0;
                free(s);
            }
        }
        json_decref(lines);
        if (!ok) {
            fclose(f);
            free(buffer);
            bs_fail(e, BS_IO, "JSON encoding failed");
            return false;
        }
    } else if (!strcmp(o->format, "ndjson")) {
        /* One complete, versioned result envelope per line; no partial records. */
        char *s = json_dumps(data, JSON_COMPACT | JSON_ENSURE_ASCII);
        if (s) {
            fprintf(f, "%s\n", s);
            free(s);
        } else {
            fclose(f);
            free(buffer);
            bs_fail(e, BS_IO, "JSON encoding failed");
            return false;
        }
    } else {
        char *s = json_dumps(data, JSON_INDENT(2) | JSON_ENSURE_ASCII);
        if (s) {
            fprintf(f, "%s\n", s);
            free(s);
        } else {
            fclose(f);
            free(buffer);
            bs_fail(e, BS_IO, "JSON encoding failed");
            return false;
        }
    }
    if (fclose(f)) {
        free(buffer);
        bs_fail(e, BS_IO, "Output rendering failed");
        return false;
    }
    bool ok;
    if (o->output)
        ok = bs_write_new(o->output, buffer, size, e);
    else {
        ok = fwrite(buffer, 1, size, stdout) == size && fflush(stdout) == 0;
        if (!ok)
            bs_fail(e, BS_IO, "Output stream failed");
    }
    free(buffer);
    return ok;
}
static void cache_ids(const char *kind, json_t *records)
{
    bs_error ignored = {0};
    char *root = bs_runtime_root(&ignored);
    if (!root)
        return;
    char *path = NULL, *temporary = NULL;
    if (asprintf(&path, "%s/metadata-cache.json", root) < 0)
        path = NULL;
    if (asprintf(&temporary, "%s/cache-XXXXXX", root) < 0)
        temporary = NULL;
    free(root);
    if (!path || !temporary) {
        free(path);
        free(temporary);
        return;
    }
    json_t *old = bs_read_json(path, &ignored), *cache = json_object();
    const char *kinds[] = {"profiles", "tabs", "instances"};
    for (size_t k = 0; k < 3; k++) {
        json_t *ids = json_array(), *a = json_object_get(old, kinds[k]), *value;
        size_t i;
        if (!strcmp(kind, kinds[k]))
            a = records;
        json_array_foreach(a, i, value)
        {
            const char *id = json_is_string(value) ? json_string_value(value) : bs_str(value, "id");
            if (!*id || strlen(id) > 256)
                continue;
            bool safe = true;
            for (const unsigned char *p = (const unsigned char *)id; *p; p++)
                if (!isalnum(*p) && !strchr("_.:-", *p)) {
                    safe = false;
                    break;
                }
            if (safe)
                json_array_append_new(ids, json_string(id));
            if (json_array_size(ids) >= 4096)
                break;
        }
        json_object_set_new(cache, kinds[k], ids);
    }
    json_object_set_new(cache, "schema_version", json_integer(1));
    json_object_set_new(cache, "updated_at", json_integer((json_int_t)time(NULL)));
    int fd = mkstemp(temporary);
    if (fd >= 0) {
        bool ok = !fchmod(fd, 0600) && json_dumpfd(cache, fd, JSON_COMPACT) == 0;
        if (close(fd))
            ok = false;
        if (ok && rename(temporary, path))
            ok = false;
        if (!ok)
            unlink(temporary);
    }
    json_decref(cache);
    json_decref(old);
    free(path);
    free(temporary);
}
static json_t *managed_profiles(const bs_options *o, bs_error *e)
{
    char *root = bs_runtime_root(e);
    if (!root)
        return NULL;
    DIR *d = opendir(root);
    if (!d) {
        free(root);
        bs_fail(e, BS_IO, "Cannot enumerate managed instances");
        return NULL;
    }
    json_t *a = json_array();
    struct dirent *ent;
    while ((ent = readdir(d))) {
        size_t n = strlen(ent->d_name);
        if (n < 6 || strcmp(ent->d_name + n - 5, ".json"))
            continue;
        char *p = NULL;
        if (asprintf(&p, "%s/%s", root, ent->d_name) < 0)
            continue;
        bs_error ignored = {0};
        json_t *state = bs_read_json(p, &ignored);
        free(p);
        if (!state)
            continue;
        const char *browser = bs_str(state, "browser");
        if (!strcmp(browser, o->browser)) {
            json_t *item = json_pack("{s:s,s:s,s:s}", "id", bs_str(state, "id"), "browser", browser,
                                     "source", "managed-instance");
            json_array_append_new(a, item);
        }
        json_decref(state);
    }
    closedir(d);
    free(root);
    return a;
}
static bool live_backend(const bs_options *o)
{
    return !strcmp(o->backend, "live") || (!strcmp(o->backend, "auto") && o->instance) ||
           o->relaunch;
}
static int execute_command(bs_options o, const char *cmd, bool explicit_command, int argc,
                           char **argv, bs_error *err)
{
    (void)explicit_command;
    int pos = 0, rc = 0;
    json_t *result = NULL, *tabs = NULL, *cookies = NULL, *source = NULL, *bundles = NULL;
    char *profile = NULL, *selected_url = NULL, *selected_context = NULL;
    char *browser = NULL, *selected_tab = NULL;
    bs_tab_metadata selected_binding = {0};
    double start = bs_now(), profile_ms = 0, tabs_ms = 0, cookies_ms = 0, classify_ms = 0;
    o.command = cmd;
    if (!strcmp(cmd, "tui")) {
        if (pos != argc) {
            bs_fail(err, BS_USAGE, "tui accepts scope options, not positional arguments");
            goto error;
        }
        rc = bs_tui_run(&o, err);
        if (err->code)
            goto error;
        goto done;
    }
    if (!strcmp(cmd, "mcp")) {
        if (pos != argc) {
            bs_fail(err, BS_USAGE, "mcp accepts no positional arguments");
            goto error;
        }
        fflush(stdout);
        rc = bs_mcp_run(&o, err);
        if (err->code)
            goto error;
        goto done;
    }
    if (!strcmp(cmd, "completion")) {
        if (pos + 1 != argc) {
            bs_fail(err, BS_USAGE, "completion requires bash, zsh or fish");
            goto error;
        }
        rc = bs_completion(argv[pos], stdout, err);
        if (err->code)
            goto error;
        goto done;
    }
#ifdef __APPLE__
    /* Reject unavailable capabilities before profile, manifest, or runtime IO. */
    if (!strcmp(cmd, "browser") || o.instance || !strcmp(o.backend, "live") || o.relaunch) {
        bs_fail(err, BS_UNSUPPORTED,
                "Managed live is not implemented on experimental Darwin; use Firefox or Chrome offline");
        goto error;
    }
#endif
    if (!strcmp(cmd, "browser")) {
        if (pos >= argc) {
            bs_fail(err, BS_USAGE, "browser requires launch or stop");
            goto error;
        }
        const char *action = argv[pos++];
        if (!strcmp(action, "launch")) {
            if (pos < argc) {
                if (o.browser && strcmp(o.browser, argv[pos])) {
                    bs_fail(err, BS_USAGE, "Conflicting browser selections");
                    goto error;
                }
                o.browser = argv[pos++];
            }
            if (!o.browser || !enum_ok(o.browser, "firefox", "chrome", NULL) || pos != argc) {
                bs_fail(err, BS_USAGE, "browser launch requires firefox or chrome");
                goto error;
            }
            result = bs_browser_launch(&o, err);
        } else if (!strcmp(action, "stop") && pos == argc)
            result = bs_browser_stop(&o, err);
        else {
            bs_fail(err, BS_USAGE, "Unknown browser action or extra argument");
            goto error;
        }
        if (!result)
            goto error;
        if (!emit(result, &o, err)) {
            if (!strcmp(action, "launch")) {
                bs_options cleanup = o;
                cleanup.instance = bs_str(result, "instance");
                cleanup.timeout_ms = 10000;
                bs_error cleanup_error = {0};
                json_t *stopped = bs_browser_stop(&cleanup, &cleanup_error);
                if (!stopped)
                    fprintf(stderr,
                            BS_APP_NAME
                            ": cleanup also failed; stop managed instance %s explicitly\n",
                            cleanup.instance);
                json_decref(stopped);
            }
            goto error;
        }
        if (!strcmp(action, "launch")) {
            json_t *ids = json_array();
            json_array_append(ids, result);
            cache_ids("instances", ids);
            json_decref(ids);
        }
        goto done;
    }
    bool new_command = !strcmp(cmd, "storage") || !strcmp(cmd, "sessions") ||
                       !strcmp(cmd, "passwords") || !strcmp(cmd, "artifacts");
    if (new_command) {
        if (strcmp(cmd, "artifacts") == 0) {
            if (pos != argc || o.url || o.profile || o.instance || o.tab || o.pick ||
                o.name || o.browser || o.context || o.top_level_site || o.fetch || o.all ||
                o.cookies || o.session) {
                bs_fail(err, BS_USAGE,
                        "artifacts scans known local user paths and accepts no URL/profile/tab/browser scope");
                goto error;
            }
            if (o.verify || o.relaunch || !strcmp(o.backend, "live")) {
                bs_fail(err, BS_USAGE,
                        "--verify/--relaunch/--backend live are not valid for artifacts");
                goto error;
            }
            json_t *artifacts = bs_artifacts_scan(&o, &source, err);
            if (!artifacts)
                goto error;
            result = json_pack(
                "{s:i,s:s,s:s,s:i,s:s,s:O}", "schema_version", 1, "tool_version", BSESS_VERSION,
                "backend", "offline", "count", (int)json_array_size(artifacts), "validation",
                "candidate-only; server acceptance not tested", "artifacts", artifacts);
            json_decref(artifacts);
            if (!result) {
                bs_fail(err, BS_IO, "Out of memory");
                goto error;
            }
            json_object_set_new(result, "source", source ? source : json_null());
            source = NULL;
            json_t *limits = json_array();
            json_array_append_new(limits, json_string(
                "Known local artifact paths and bounded text scans only; symlinks are not followed."));
            json_array_append_new(limits, json_string(
                "Artifact candidates are not proven valid; verify with the relevant service."));
            json_object_set_new(result, "limitations", limits);
            if (o.diff && !bs_apply_diff(result, o.diff, err)) {
                json_decref(result);
                result = NULL;
                goto error;
            }
            if (!emit(result, &o, err))
                goto error;
            goto done;
        }
        bool storage_cmd = !strcmp(cmd, "storage");
        bool sessions_cmd = !strcmp(cmd, "sessions");
        bool passwords_cmd = !strcmp(cmd, "passwords");
        if (o.verify || o.min_score_set || o.relaunch) {
            bs_fail(err, BS_USAGE,
                    "--verify/--min-score/--relaunch are not valid for this command");
            goto error;
        }
        if (o.name || o.fetch || o.all || o.cookies || o.session || o.pick ||
            o.top_level_site) {
            bs_fail(err, BS_USAGE, "This option is not valid for the selected command");
            goto error;
        }
        if (o.tab && !storage_cmd) {
            bs_fail(err, BS_USAGE, "--tab is only valid for live storage");
            goto error;
        }
        if (sessions_cmd) {
            if (pos != argc || o.url || o.tab || o.pick) {
                bs_fail(err, BS_USAGE, "sessions accepts scope/profile options, not a URL or tab");
                goto error;
            }
        } else if (pos < argc) {
            if (pos + 1 != argc || o.url) {
                bs_fail(err, BS_USAGE, "Unexpected or duplicate URL; provide at most one URL");
                goto error;
            }
            o.url = argv[pos++];
            bs_url parsed;
            if (!bs_url_parse(o.url, &parsed, err))
                goto error;
            bs_url_free(&parsed);
        }
        if (pos != argc) {
            bs_fail(err, BS_USAGE, "Unexpected positional argument");
            goto error;
        }
        if (!o.browser) {
            if (o.instance) {
                browser = bs_instance_browser(&o, err);
                if (!browser)
                    goto error;
                o.browser = browser;
            } else if (!sessions_cmd || !o.profile) {
                o.browser = "firefox";
            }
        }
        if (!o.browser) {
            if (o.profile) {
                /* sessions without browser: try Firefox default selection first; Chrome
                 * requires an explicit browser because profile layouts differ. */
                o.browser = "firefox";
            } else {
                bs_fail(err, BS_USAGE, "--browser is required");
                goto error;
            }
        }
        bool live = live_backend(&o);
        if (live && !storage_cmd) {
            bs_fail(err, BS_UNSUPPORTED,
                    "This command reads persisted data only and does not support live backend");
            goto error;
        }
        if (o.tab && !live) {
            bs_fail(err, BS_USAGE, "--tab requires a live managed instance for storage");
            goto error;
        }
        if (!live && !strcmp(o.browser, "chrome")) {
            profile = bs_chrome_profile(o.profile, err);
            if (!profile)
                goto error;
            o.profile = profile;
        } else if (!live) {
            profile = o.profile ? bs_ff_profile(o.profile, err) : bs_ff_default_profile(err);
            if (!profile)
                goto error;
            o.profile = profile;
        }
        json_t *records = NULL;
        if (sessions_cmd)
            records = bs_sessions_list(o.browser, profile, &source, err);
        else if (passwords_cmd)
            records = bs_passwords_extract(o.browser, profile, &o, o.url, &source, err);
        else if (live)
            records = bs_live_storage(&o, o.url, &source, err);
        else
            records = bs_storage_extract(o.browser, profile, &o, o.url, &source, err);
        if (!records)
            goto error;
        const char *key = storage_cmd ? "storage" : sessions_cmd ? "sessions" : "passwords";
        const char *validation =
            live ? "live browser storage result; candidates only; server acceptance not tested"
                 : passwords_cmd
                       ? "candidates only; passwords not tested against any service"
                       : "not-tested; persisted candidates only";
        result = json_pack(
            "{s:i,s:s,s:s,s:s,s:s,s:O,s:i,s:s,s:O}", "schema_version", 1, "tool_version",
            BSESS_VERSION, "browser", o.browser, "backend", live ? "live" : "offline", "profile",
            profile ? profile : "managed", "source", source ? source : json_null(), "count",
            (int)json_array_size(records), "validation", validation, key, records);
        json_decref(records);
        if (!result) {
            bs_fail(err, BS_IO, "Out of memory");
            goto error;
        }
        if (o.url && storage_cmd)
            json_object_set_new(result, "url", json_string(o.url));
        if (o.url && passwords_cmd)
            json_object_set_new(result, "url", json_string(o.url));
        json_t *limits = json_array();
        json_array_append_new(
            limits,
            json_string(live ? "Values come from the selected live tab; DOM/header data and "
                               "server acceptance are not validated."
                             : "Persisted data only; live memory-only state and server acceptance "
                               "are not validated."));
        json_object_set_new(result, "limitations", limits);
        if (o.diff && !bs_apply_diff(result, o.diff, err)) {
            json_decref(result);
            result = NULL;
            goto error;
        }
        if (!emit(result, &o, err))
            goto error;
        goto done;
    }
    bool audit_cmd = !strcmp(cmd, "audit");
    bool preset = !strcmp(cmd, "session") || !strcmp(cmd, "cookies") || audit_cmd;
    bool simple =
        preset || !strcmp(cmd, "tabs") || !strcmp(cmd, "urls") || !strcmp(cmd, "profiles");
    if (preset && pos < argc && pos + 1 == argc && !o.url) {
        o.url = argv[pos++];
        bs_url parsed;
        if (!bs_url_parse(o.url, &parsed, err))
            goto error;
        bs_url_free(&parsed);
    }
    if (pos != argc) {
        bs_fail(err, BS_USAGE,
                "Unexpected or duplicate URL; try " BS_APP_NAME " session https://example.test/");
        goto error;
    }
    if (!bs_command_exists(cmd)) {
        bs_fail(err, BS_USAGE,
                "Unknown command; try " BS_APP_NAME " tabs or " BS_APP_NAME " help session");
        goto error;
    }
    if (o.verify && strcmp(cmd, "cookies") && strcmp(cmd, "extract")) {
        bs_fail(err, BS_USAGE, "--verify is only valid for cookies/extract");
        goto error;
    }
    if (audit_cmd && cookie_export_format(o.format)) {
        bs_fail(err, BS_USAGE,
                "audit format must be text, json or ndjson; cookie export formats are not valid");
        goto error;
    }
    if (audit_cmd && o.verify) {
        bs_fail(err, BS_USAGE, "--verify is not valid for audit; audit is static-only");
        goto error;
    }
    if (audit_cmd && o.relaunch) {
        bs_fail(err, BS_USAGE, "--relaunch is not valid for audit");
        goto error;
    }
    if (audit_cmd && o.min_score_set) {
        bs_fail(err, BS_USAGE, "--min-score is not valid for audit");
        goto error;
    }
    if (o.min_score_set && strcmp(cmd, "artifacts")) {
        bs_fail(err, BS_USAGE, "--min-score is only valid for artifacts");
        goto error;
    }
    if (o.diff && strcmp(cmd, "cookies") && strcmp(cmd, "session") && strcmp(cmd, "extract") &&
        strcmp(cmd, "audit") && strcmp(cmd, "storage") && strcmp(cmd, "sessions") &&
        strcmp(cmd, "passwords") && strcmp(cmd, "artifacts")) {
        bs_fail(err, BS_USAGE,
                "--diff is only valid for cookies/session/extract, audit and new extraction "
                "commands");
        goto error;
    }
    if (o.relaunch && strcmp(cmd, "cookies") && strcmp(cmd, "session") && strcmp(cmd, "extract")) {
        bs_fail(err, BS_USAGE, "--relaunch is only valid for live cookie/session extraction");
        goto error;
    }
    if (preset) {
        if (o.fetch || o.all || o.cookies || o.session) {
            bs_fail(err, BS_USAGE,
                    "Do not mix session/cookies with -f/-a/-c/-s; use legacy extract instead");
            goto error;
        }
        o.fetch = !strcmp(cmd, "session");
        o.session = o.fetch;
        o.all = !o.fetch || audit_cmd;
        o.cookies = o.all;
        if (!audit_cmd && !o.url && !o.tab && !o.pick) {
            bs_fail(err, BS_USAGE,
                    "Target required; try " BS_APP_NAME
                    " session https://example.test/ or session --pick");
            goto error;
        }
    }
    if (o.name && strcmp(cmd, "cookies") && !audit_cmd) {
        bs_fail(err, BS_USAGE,
                "--name is only valid for cookies; try " BS_APP_NAME
                " cookies URL --name sessionid");
        goto error;
    }
    if (o.pick && (!preset || o.url || o.tab)) {
        bs_fail(err, BS_USAGE, "--pick requires session/cookies/audit without a URL or --tab");
        goto error;
    }
    if (o.pick && (!isatty(STDIN_FILENO) || !isatty(STDERR_FILENO))) {
        bs_fail(err, BS_USAGE,
                "--pick requires TTY stdin and stderr; use --url URL or --tab REF in scripts");
        goto error;
    }
    if (simple && !o.browser) {
        if (o.instance) {
            browser = bs_instance_browser(&o, err);
            if (!browser)
                goto error;
            o.browser = browser;
        } else
            o.browser = "firefox";
    }
    if (!o.browser) {
        bs_fail(err, BS_USAGE, "--browser is required");
        goto error;
    }
    bool live = live_backend(&o);
    if (!strcmp(cmd, "profiles")) {
        if (!strcmp(o.browser, "chrome") && !live) {
            result = bs_chrome_profiles(err);
            if (!result)
                goto error;
            cache_ids("profiles", result);
            if (!strcmp(o.backend, "auto")) {
#ifndef __APPLE__
                json_t *managed = managed_profiles(&o, err);
                if (!managed)
                    goto error;
                cache_ids("instances", managed);
                json_array_extend(result, managed);
                json_decref(managed);
#endif
            }
        } else {
            result = !live ? bs_ff_profiles(err) : managed_profiles(&o, err);
            if (result)
                cache_ids(live ? "instances" : "profiles", result);
        }
        if (!result)
            goto error;
        if (!emit(result, &o, err))
            goto error;
        goto done;
    }
    if (strcmp(cmd, "tabs") && strcmp(cmd, "urls") && !preset && strcmp(cmd, "doctor") &&
        strcmp(cmd, "extract")) {
        bs_fail(err, BS_USAGE, "Unknown command");
        goto error;
    }
    if (!strcmp(cmd, "extract") && (!o.fetch && !o.all)) {
        bs_fail(err, BS_USAGE, "Extraction requires --fetch or --all");
        goto error;
    }
    if (!strcmp(cmd, "extract") && !o.tab && !o.url) {
        bs_fail(err, BS_USAGE, "Extraction requires --tab or --url");
        goto error;
    }
    if (!o.cookies && !o.session)
        o.session = true;
    if (!live && !strcmp(o.browser, "chrome")) {
        if (!strcmp(cmd, "doctor")) {
            if (o.profile) {
                profile = bs_chrome_profile(o.profile, err);
                if (!profile)
                    goto error;
                o.profile = profile;
            }
            result = bs_chrome_offline_doctor(&o, err);
            if (!result)
                goto error;
            if (!emit(result, &o, err))
                goto error;
            goto done;
        }
        if ((!preset && strcmp(cmd, "extract")) || o.tab || o.pick) {
            bs_fail(err, BS_UNSUPPORTED,
                    "Chrome offline requires an explicit --url; saved tabs are unsupported");
            goto error;
        }
        profile = bs_chrome_profile(o.profile, err);
        if (!profile)
            goto error;
        o.profile = profile;
        if (o.context && strcmp(o.context, "default")) {
            bs_fail(err, BS_USAGE,
                    "Chrome offline context is the explicitly selected profile (default)");
            goto error;
        }
        o.context = "default";
    }
    double stage = bs_now();
    if (!live && !strcmp(o.browser, "firefox")) {
        profile = simple && !o.profile ? bs_ff_default_profile(err) : bs_ff_profile(o.profile, err);
        if (!profile && o.pick && !o.profile && err->code == BS_USAGE) {
            memset(err, 0, sizeof *err);
            json_t *profiles = bs_ff_profiles(err);
            char *selection = profiles ? bs_ux_pick(profiles, true, err) : NULL;
            json_decref(profiles);
            if (selection) {
                profile = bs_ff_profile(selection, err);
                free(selection);
            }
        }
        if (!profile)
            goto error;
    }
    profile_ms = (bs_now() - stage) * 1000;
    if (!strcmp(cmd, "doctor")) {
        result = live ? bs_live_doctor(&o, err) : bs_ff_doctor(profile, err);
        if (!result)
            goto error;
        if (!emit(result, &o, err))
            goto error;
        goto done;
    }
    stage = bs_now();
    if (!strcmp(cmd, "tabs") || !strcmp(cmd, "urls") || o.tab || o.pick) {
        tabs = live ? bs_live_tabs(&o, err) : bs_ff_tabs(profile, err);
        if (!tabs)
            goto error;
        /* Scope metadata listings / aliases, but never hide a duplicate formal
         * ID before the ID-first selection below. Live IDs are always opaque. */
        if (o.context && !live && (!o.tab || bs_tab_short_ref(o.tab)))
            for (size_t i = json_array_size(tabs); i > 0; i--) {
                bool keep;
                {
                    bs_tab_metadata view;
                    if (!bs_tab_decode(json_array_get(tabs, i - 1), &view, err))
                        goto error;
                    keep = bs_tab_matches(&view, &(bs_tab_query){.context = o.context});
                }
                if (!keep)
                    json_array_remove(tabs, i - 1);
            }
        if (!live && !bs_ux_refs(tabs, profile, &o, !strcmp(cmd, "tabs"), err))
            goto error;
        tabs_ms = (bs_now() - stage) * 1000;
        if (!strcmp(cmd, "tabs")) {
            cache_ids("tabs", tabs);
            result = tabs;
            tabs = NULL;
            if (!emit(result, &o, err))
                goto error;
            goto done;
        }
        if (o.pick) {
            selected_tab = bs_ux_pick(tabs, false, err);
            if (!selected_tab)
                goto error;
            /* Reload metadata after the interaction, before any value acquisition. */
            json_t *fresh = live ? bs_live_tabs(&o, err) : bs_ff_tabs(profile, err);
            if (!fresh)
                goto error;
            bs_tab_batch before = {0}, after = {0};
            bool stable = false;
            if (bs_tab_batch_decode(tabs, &before, err) &&
                bs_tab_batch_decode(fresh, &after, err)) {
                bs_tab_selection chosen = bs_tab_select(
                    before.items, before.count, &(bs_tab_query){.id = selected_tab});
                stable = chosen.status == BS_TAB_OK &&
                         bs_tab_revalidate(&before.items[chosen.index], after.items,
                                           after.count).status == BS_TAB_OK;
            }
            bs_tab_batch_free(&before);
            bs_tab_batch_free(&after);
            if (!stable) {
                json_decref(fresh);
                if (!err->code)
                    bs_fail(err, BS_SOURCE, "Selected tab changed; run session --pick again");
                goto error;
            }
            json_decref(tabs);
            tabs = fresh;
            o.tab = selected_tab;
        } else if (o.tab && !live) {
            selected_tab = bs_ux_resolve(o.tab, tabs, profile, &o, err);
            if (!selected_tab)
                goto error;
            o.tab = selected_tab;
        }
        if (!strcmp(cmd, "urls") && !o.tab) {
            result = json_array();
            size_t index;
            json_t *item;
            json_array_foreach(tabs, index, item) json_array_append_new(
                result, json_string(o.redact ? "[redacted]" : bs_str(item, "url")));
            if (!emit(result, &o, err))
                goto error;
            goto done;
        }
        bs_tab_batch decoded = {0};
        if (!bs_tab_batch_decode(tabs, &decoded, err))
            goto error;
        /* Formal IDs are opaque. Establish uniqueness before checking scope. */
        bs_tab_selection chosen =
            bs_tab_select(decoded.items, decoded.count, &(bs_tab_query){.id = o.tab});
        bs_tab_metadata found = {0};
        if (chosen.status == BS_TAB_OK)
            found = decoded.items[chosen.index];
        bs_tab_batch_free(&decoded);
        if (chosen.status != BS_TAB_OK) {
            bs_fail(err, BS_SOURCE, chosen.status == BS_TAB_AMBIGUOUS
                                       ? "Ambiguous tab ID"
                                       : "Tab ID is absent or stale; run tabs again");
            goto error;
        }
        if (!bs_tab_matches(&found, &(bs_tab_query){.url = o.url})) {
            bs_fail(err, BS_SOURCE, "Tab URL changed or does not match --url");
            goto error;
        }
        if (!bs_tab_matches(&found, &(bs_tab_query){.context = o.context})) {
            bs_fail(err, BS_SOURCE, "Tab context does not match --context");
            goto error;
        }
        if (!bs_tab_binding_usable(&found) || (!live && !found.context)) {
            bs_fail(err, BS_SOURCE, "Selected tab has incomplete binding metadata");
            goto error;
        }
        if (live) {
            selected_binding = found;
            o.tab_binding = &selected_binding;
        }
        selected_url = strdup(found.url);
        selected_context = found.context ? strdup(found.context) : NULL;
        if (!selected_url || (found.context && !selected_context)) {
            bs_fail(err, BS_IO, "Out of memory");
            goto error;
        }
        o.url = selected_url;
        if (selected_context)
            o.context = selected_context;
        if (!strcmp(cmd, "urls")) {
            result = json_pack("[s]", o.redact ? "[redacted]" : o.url);
            if (!emit(result, &o, err))
                goto error;
            goto done;
        }
        bs_url p;
        if (!bs_url_parse(o.url, &p, err))
            goto error;
        bs_url_free(&p);
    }
    if (!live && !o.context)
        o.context = "0";
    stage = bs_now();
    cookies = live && o.relaunch ? bs_live_relaunch_cookies(&o, o.url, &source, err)
              : live ? bs_live_cookies(&o, o.url, &source, err)
              : !strcmp(o.browser, "chrome")
                  ? bs_chrome_offline_cookies(o.profile, &o, o.url, &source, err)
                  : bs_ff_cookies(profile, &o, o.url, &source, err);
    if (!cookies)
        goto error;
    cookies_ms = (bs_now() - stage) * 1000;
    bs_url scope_url;
    if (!bs_url_parse(o.url, &scope_url, err))
        goto error;
    bs_cookie_query query = {&scope_url, o.context, o.name, o.include_expired};
    json_t *selected = bs_cookie_select(cookies, &query, (double)time(NULL), err);
    bs_url_free(&scope_url);
    if (!selected)
        goto error;
    json_decref(cookies);
    cookies = selected;
    {
        size_t ci = 0;
        json_t *cookie_record;
        json_array_foreach(cookies, ci, cookie_record)
            if (json_is_object(cookie_record) &&
                !json_object_get(cookie_record, "record_kind"))
                json_object_set_new(cookie_record, "record_kind",
                                    json_string("cookie-candidate"));
    }
    json_t *verification_summary = NULL;
    if (o.verify && !bs_verify_cookies(cookies, o.url, o.timeout_ms, &verification_summary, err)) {
        json_decref(verification_summary);
        goto error;
    }
    if (audit_cmd) {
        json_t *audit = bs_audit_records(cookies, (double)time(NULL), err);
        if (!audit)
            goto error;
        json_t *limits = json_object_get(audit, "limitations");
        if (!live && !strcmp(o.browser, "firefox"))
            json_array_append_new(
                limits,
                json_string(
                    "Only disk-persisted Firefox records; memory-only/private cookies may be "
                    "absent."));
        if (!live && !strcmp(o.browser, "chrome"))
            json_array_append_new(
                limits,
                json_string("Only disk-persisted Chrome records; unflushed, memory-only and "
                            "private cookies may be absent; offline state may be stale."));
        result = json_object();
        if (result) {
            bool built = json_object_set_new(result, "schema_version", json_integer(1)) == 0 &&
                         json_object_set_new(result, "tool_version", json_string(BSESS_VERSION)) ==
                             0 &&
                         json_object_set_new(result, "browser", json_string(o.browser)) == 0 &&
                         json_object_set_new(result, "backend",
                                             json_string(live ? "live" : "offline")) == 0 &&
                         json_object_set_new(result, "url", json_string(o.url)) == 0 &&
                         json_object_set_new(result, "context",
                                             json_string(o.context ? o.context : "unknown")) == 0 &&
                         json_object_set_new(result, "profile",
                                             json_string(profile     ? profile
                                                         : o.profile ? o.profile
                                                                     : "managed")) == 0 &&
                         json_object_set_new(result, "source",
                                             source ? json_incref(source) : json_null()) == 0 &&
                         json_object_set(result, "score", json_object_get(audit, "score")) == 0 &&
                         json_object_set(result, "count", json_object_get(audit, "count")) == 0 &&
                         json_object_set(result, "findings",
                                         json_object_get(audit, "findings")) == 0 &&
                         json_object_set(result, "validation",
                                         json_object_get(audit, "validation")) == 0 &&
                         json_object_set_new(result, "limitations", json_deep_copy(limits)) ==
                             0 &&
                         json_object_set(result, "analyzed_cookies",
                                         json_object_get(audit, "analyzed_cookies")) == 0 &&
                         json_object_set(result, "raw_score",
                                         json_object_get(audit, "raw_score")) == 0 &&
                         json_object_set(result, "severity_counts",
                                         json_object_get(audit, "severity_counts")) == 0 &&
                         json_object_set(result, "thresholds",
                                         json_object_get(audit, "thresholds")) == 0;
            if (!built) {
                json_decref(result);
                result = NULL;
            }
        }
        json_decref(audit);
        if (!result) {
            bs_fail(err, BS_IO, "Out of memory");
            goto error;
        }
        if (o.diff && !bs_apply_diff(result, o.diff, err)) {
            json_decref(result);
            result = NULL;
            goto error;
        }
        if (!emit(result, &o, err))
            goto error;
        goto done;
    }
    stage = bs_now();
    bundles = (o.fetch || o.session) ? bs_session_select(&cookies, &o, err) : json_array();
    if (!bundles) {
        json_decref(verification_summary);
        goto error;
    }
    classify_ms = (bs_now() - stage) * 1000;
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    result = json_pack("{s:i,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:O,s:s,s:i,s:O,s:[]}", "schema_version",
                       1, "tool_version", BSESS_VERSION, "browser", o.browser, "backend",
                       live ? "live" : "offline", "url", o.url, "context",
                       o.context ? o.context : "unknown", "profile",
                       profile     ? profile
                       : o.profile ? o.profile
                                   : "managed",
                       "mode", o.fetch ? "fetch" : "all", "source", source ? source : json_null(),
                       "validation", "not-tested; candidates only", "count",
                       (int)json_array_size(cookies), "top_level_site", json_null(), "limitations");
    if (!result) {
        bs_fail(err, BS_IO, "Cannot allocate result");
        goto error;
    }
    if (o.top_level_site)
        json_object_set_new(result, "top_level_site", json_string(o.top_level_site));
    json_t *limits = json_object_get(result, "limitations");
    json_array_append_new(limits,
                          json_string("No authenticated requests, token refresh, DOM, browser "
                                      "storage or Authorization headers are collected."));
    json_array_append_new(
        limits,
        json_string("SameSite/request eligibility and server acceptance are not validated."));
    if (!live && !strcmp(o.browser, "firefox"))
        json_array_append_new(
            limits,
            json_string(
                "Only disk-persisted Firefox records; memory-only/private cookies may be absent."));
    if (!live && !strcmp(o.browser, "chrome"))
        json_array_append_new(
            limits, json_string("Only disk-persisted Chrome records; unflushed, memory-only and "
                                "private cookies may be absent; offline state may be stale."));
    if (o.cookies || cookie_export_format(o.format))
        json_object_set(result, "cookies", cookies);
    if (verification_summary) {
        json_object_set(result, "verification", verification_summary);
        json_object_set_new(result, "validation",
                            json_string("candidate-vs-verified differential response; "
                                        "server acceptance and session lifetime are not proven"));
    }
    if (o.session)
        json_object_set(result, "sessions", bundles);
    json_object_set_new(result, "timings_ms",
                        json_pack("{s:f,s:f,s:f,s:f,s:f}", "profile", profile_ms, "tabs", tabs_ms,
                                  "cookie_acquisition", cookies_ms, "classification", classify_ms,
                                  "before_render", (bs_now() - start) * 1000));
    json_object_set_new(
        result, "process_usage",
        json_pack("{s:I,s:f,s:f}", "peak_rss_kib", bs_peak_rss_kib(usage.ru_maxrss), "cpu_user_ms",
                  (double)usage.ru_utime.tv_sec * 1000 + (double)usage.ru_utime.tv_usec / 1000,
                  "cpu_system_ms",
                  (double)usage.ru_stime.tv_sec * 1000 + (double)usage.ru_stime.tv_usec / 1000));
    if (o.diff && !bs_apply_diff(result, o.diff, err)) {
        json_decref(verification_summary);
        json_decref(result);
        result = NULL;
        goto error;
    }
    if (!emit(result, &o, err)) {
        json_decref(verification_summary);
        goto error;
    }
    json_decref(verification_summary);
    goto done;
    goto done;
error:
    rc = err->code ? err->code : BS_IO;
    fputs(BS_APP_NAME ": ", stderr);
    bs_ux_escape(stderr, *err->message ? err->message : "operation failed");
    fputc('\n', stderr);
done:
    if (err->code && rc == 0) {
        rc = err->code;
        fputs(BS_APP_NAME ": ", stderr);
        bs_ux_escape(stderr, err->message);
        fputc('\n', stderr);
    }
    json_decref(result);
    json_decref(tabs);
    json_decref(cookies);
    json_decref(source);
    json_decref(bundles);
    free(profile);
    free(selected_url);
    free(selected_context);
    free(browser);
    free(selected_tab);
    return rc;
}

typedef struct {
    const char *command;
    bs_options opt;
    uint64_t seen;
    char **pos;
    int npos, cap;
    bool explicit_command;
} bs_segment;

typedef struct {
    bs_options global;
    uint64_t global_seen;
    bool format_seen;
    bool version;
    bs_segment *segments;
    size_t count, cap;
} bs_invocation;

static bool option_global(const char *name)
{
    static const char *const names[] = {
        "browser", "profile", "instance", "backend", "format", "json", "color", "redact",
        "include-expired", "details", "patterns", "key-store", "timeout-ms", "help", "version"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
        if (!strcmp(name, names[i]))
            return true;
    return false;
}

static bool segment_push(bs_invocation *inv, bs_segment *cur, bs_error *e)
{
    if (inv->count == inv->cap) {
        size_t next = inv->cap ? inv->cap * 2 : 8;
        bs_segment *grown = realloc(inv->segments, next * sizeof *grown);
        if (!grown) {
            bs_fail(e, BS_IO, "Out of memory");
            return false;
        }
        inv->segments = grown;
        inv->cap = next;
    }
    inv->segments[inv->count++] = *cur;
    memset(cur, 0, sizeof *cur);
    return true;
}

static bool segment_add_pos(bs_segment *cur, char *word, bs_error *e)
{
    if (cur->npos == cur->cap) {
        int next = cur->cap ? cur->cap * 2 : 4;
        char **grown = realloc(cur->pos, (size_t)next * sizeof *grown);
        if (!grown) {
            bs_fail(e, BS_IO, "Out of memory");
            return false;
        }
        cur->pos = grown;
        cur->cap = next;
    }
    cur->pos[cur->npos++] = word;
    return true;
}

static bool set_option(bs_invocation *inv, bs_segment *cur, const bs_optdef *defs, size_t n,
                       size_t index, const char *value, bs_error *e)
{
    const char *name = defs[index].name;
    bool global = option_global(name);
    bs_options *target = global ? &inv->global : &cur->opt;
    uint64_t *seen = global ? &inv->global_seen : &cur->seen;
    if (defs[index].argument && ((*seen >> index) & 1)) {
        bs_fail(e, BS_USAGE, "Repeated --%s; select it only once", name);
        return false;
    }
    *seen |= (uint64_t)1 << index;
    if (!strcmp(name, "version")) {
        puts(BS_APP_NAME " " BSESS_VERSION);
        inv->version = true;
        return true;
    }
    if (!strcmp(name, "format") || !strcmp(name, "json")) {
        const char *format = !strcmp(name, "json") ? "json" : value;
        if (inv->format_seen && strcmp(inv->global.format, format)) {
            bs_fail(e, BS_USAGE, "Conflicting formats; use --json or --format FORMAT");
            return false;
        }
        inv->global.format = format;
        inv->format_seen = true;
        return true;
    }
#define VAL(N, F)                                                                                  \
    if (!strcmp(name, N)) {                                                                        \
        target->F = value;                                                                         \
        return true;                                                                               \
    }
#define FLAG(N, F)                                                                                 \
    if (!strcmp(name, N)) {                                                                        \
        target->F = true;                                                                          \
        return true;                                                                               \
    }
    VAL("browser", browser)
    VAL("profile", profile)
    VAL("tab", tab)
    VAL("url", url)
    VAL("context", context)
    VAL("top-level-site", top_level_site)
    VAL("instance", instance)
    VAL("backend", backend)
    VAL("color", color)
    VAL("name", name)
    VAL("output", output)
    VAL("binary", binary)
    VAL("patterns", patterns)
    VAL("key-store", key_store)
    VAL("diff", diff)
    FLAG("fetch", fetch)
    FLAG("all", all)
    FLAG("cookie", cookies)
    FLAG("session", session)
    FLAG("redact", redact)
    FLAG("headless", headless)
    FLAG("temporary", temporary)
    FLAG("pick", pick)
    FLAG("include-expired", include_expired)
    FLAG("verify", verify)
    FLAG("relaunch", relaunch)
    FLAG("help", help)
    FLAG("details", details)
    if (!strcmp(name, "min-score")) {
        char *end;
        errno = 0;
        double x = strtod(value, &end);
        if (errno || !*value || *end || !(x >= 0.0 && x <= 100.0)) {
            bs_fail(e, BS_USAGE, "min-score must be between 0 and 100");
            return false;
        }
        target->min_score = x;
        target->min_score_set = true;
        return true;
    }
    if (!strcmp(name, "timeout-ms")) {
        char *end;
        errno = 0;
        long x = strtol(value, &end, 10);
        if (errno || !*value || *end || x < 1 || x > 120000) {
            bs_fail(e, BS_USAGE, "timeout-ms must be between 1 and 120000");
            return false;
        }
        target->timeout_ms = x;
        return true;
    }
#undef VAL
#undef FLAG
    (void)n;
    (void)cur;
    bs_fail(e, BS_USAGE, "Unknown option; use --help");
    return false;
}

static const bs_optdef *find_long(const bs_optdef *defs, size_t n, const char *body, size_t length,
                                  size_t *index)
{
    for (size_t i = 0; i < n; ++i)
        if (strlen(defs[i].name) == length && !memcmp(defs[i].name, body, length)) {
            if (index)
                *index = i;
            return &defs[i];
        }
    return NULL;
}

static const bs_optdef *find_short(const bs_optdef *defs, size_t n, char c, size_t *index)
{
    for (size_t i = 0; i < n; ++i)
        if (defs[i].short_name == (int)c) {
            if (index)
                *index = i;
            return &defs[i];
        }
    return NULL;
}

static bool parse_invocation(int argc, char **argv, bs_invocation *inv, bs_error *e)
{
    size_t n;
    const bs_optdef *defs = bs_option_registry(&n);
    memset(inv, 0, sizeof *inv);
    inv->global.backend = "auto";
    inv->global.format = "text";
    inv->global.color = "auto";
    inv->global.timeout_ms = 10000;
    bs_segment cur = {0};
    bool end_options = false;
    for (int i = 1; i < argc; ++i) {
        char *word = argv[i];
        if (!end_options && !strcmp(word, "--")) {
            if (cur.command && !strcmp(cur.command, "help")) {
                end_options = true;
                continue;
            }
            if (cur.command && i + 1 < argc && bs_command_exists(argv[i + 1])) {
                if (!segment_push(inv, &cur, e))
                    goto fail;
                continue;
            }
            end_options = true;
            continue;
        }
        if (!end_options && word[0] == '-' && word[1]) {
            if (word[1] == '-') {
                const char *body = word + 2;
                const char *equal = strchr(body, '=');
                size_t length = equal ? (size_t)(equal - body) : strlen(body);
                size_t index = 0;
                const bs_optdef *opt = find_long(defs, n, body, length, &index);
                if (!opt) {
                    bs_fail(e, BS_USAGE, "Unknown option or missing option argument; use --help");
                    goto fail;
                }
                const char *value = NULL;
                if (opt->argument) {
                    if (equal)
                        value = equal + 1;
                    else if (i + 1 < argc)
                        value = argv[++i];
                    else {
                        bs_fail(e, BS_USAGE,
                                "Unknown option or missing option argument; use --help");
                        goto fail;
                    }
                } else if (equal) {
                    bs_fail(e, BS_USAGE, "Unknown option or missing option argument; use --help");
                    goto fail;
                }
                if (!set_option(inv, &cur, defs, n, index, value, e))
                    goto fail;
                if (inv->version)
                    return true;
                continue;
            }
            for (size_t j = 1; word[j]; ++j) {
                size_t index = 0;
                const bs_optdef *opt = find_short(defs, n, word[j], &index);
                if (!opt) {
                    bs_fail(e, BS_USAGE, "Unknown option or missing option argument; use --help");
                    goto fail;
                }
                const char *value = NULL;
                if (opt->argument) {
                    if (word[j + 1])
                        value = word + j + 1;
                    else if (i + 1 < argc)
                        value = argv[++i];
                    else {
                        bs_fail(e, BS_USAGE,
                                "Unknown option or missing option argument; use --help");
                        goto fail;
                    }
                    if (!set_option(inv, &cur, defs, n, index, value, e))
                        goto fail;
                    if (inv->version)
                        return true;
                    break;
                }
                if (!set_option(inv, &cur, defs, n, index, NULL, e))
                    goto fail;
                if (inv->version)
                    return true;
            }
            continue;
        }
        if (!end_options && cur.command && !strcmp(cur.command, "help")) {
            if (!segment_add_pos(&cur, word, e))
                goto fail;
            continue;
        }
        if (!end_options && bs_command_exists(word)) {
            if (cur.command) {
                if (!segment_push(inv, &cur, e))
                    goto fail;
            }
            cur.command = word;
            cur.explicit_command = true;
        } else if (!cur.command) {
            cur.command = word;
            cur.explicit_command = true;
        } else if (!segment_add_pos(&cur, word, e))
            goto fail;
    }
    if (cur.command || cur.seen || cur.npos) {
        if (!segment_push(inv, &cur, e))
            goto fail;
    }
    return true;
fail:
    free(cur.pos);
    return false;
}

static bool validate_options(const bs_options *o, bs_error *e)
{
    if (o->browser && !enum_ok(o->browser, "firefox", "chrome", NULL))
        bs_fail(e, BS_USAGE, "Unknown browser");
    else if (!enum_ok(o->backend, "auto", "offline", "live"))
        bs_fail(e, BS_USAGE, "Unknown backend");
    else if (!o->format || (strcmp(o->format, "text") && strcmp(o->format, "json") &&
                            strcmp(o->format, "ndjson") && strcmp(o->format, "netscape") &&
                            strcmp(o->format, "curl") && strcmp(o->format, "har") &&
                            strcmp(o->format, "burp-json") && strcmp(o->format, "env") &&
                            strcmp(o->format, "playwright")))
        bs_fail(e, BS_USAGE, "Unknown format");
    else if (!enum_ok(o->color, "auto", "always", "never"))
        bs_fail(e, BS_USAGE, "Unknown color mode; use auto, always or never");
#ifdef __APPLE__
    else if (o->key_store && !enum_ok(o->key_store, "auto", "keychain", NULL))
#else
    else if (o->key_store && !enum_ok(o->key_store, "auto", "secret-service", "kwallet"))
#endif
        bs_fail(e, BS_USAGE, "Unknown key store");
    else if (o->all && o->fetch)
        bs_fail(e, BS_USAGE, "--all and --fetch are mutually exclusive");
    else if (o->instance && !strcmp(o->backend, "offline"))
        bs_fail(e, BS_USAGE, "--instance conflicts with --backend offline");
    else if (o->diff && !*o->diff)
        bs_fail(e, BS_USAGE, "--diff requires a baseline path");
    else if (o->min_score_set && o->verify)
        bs_fail(e, BS_USAGE, "--min-score and --verify cannot be combined");
    else if (o->relaunch && !strcmp(o->backend, "offline"))
        bs_fail(e, BS_USAGE, "--relaunch conflicts with --backend offline");
    else if (o->relaunch && o->instance)
        bs_fail(e, BS_USAGE, "--relaunch conflicts with --instance");
    if (!e->code && o->url) {
        bs_url u;
        if (!bs_url_parse(o->url, &u, e))
            return false;
        bs_url_free(&u);
    }
    if (!e->code && o->top_level_site) {
        bs_url u;
        if (!bs_url_parse(o->top_level_site, &u, e))
            return false;
        bs_url_free(&u);
    }
    return !e->code;
}

static bs_options merge_segment(const bs_invocation *inv, const bs_segment *seg)
{
    bs_options o = inv->global;
    size_t n;
    const bs_optdef *defs = bs_option_registry(&n);
    for (size_t i = 0; i < n; ++i) {
        if (!(seg->seen & ((uint64_t)1 << i)))
            continue;
        const char *name = defs[i].name;
#define CP(N, F)                                                                                   \
    if (!strcmp(name, N)) {                                                                        \
        o.F = seg->opt.F;                                                                          \
        continue;                                                                                  \
    }
        CP("tab", tab)
        CP("url", url)
        CP("context", context)
        CP("top-level-site", top_level_site)
        CP("name", name)
        CP("output", output)
        CP("binary", binary)
        CP("diff", diff)
        CP("fetch", fetch)
        CP("all", all)
        CP("cookie", cookies)
        CP("session", session)
        CP("headless", headless)
        CP("temporary", temporary)
        CP("pick", pick)
        CP("verify", verify)
        CP("relaunch", relaunch)
        if (!strcmp(name, "min-score")) {
            o.min_score = seg->opt.min_score;
            o.min_score_set = seg->opt.min_score_set;
        }
#undef CP
    }
    return o;
}

static bool validate_segment_usage(const bs_options *o, const char *cmd, int argc, char **argv,
                                   bs_error *e)
{
    if (!strcmp(cmd, "help")) {
        if (o->format && strcmp(o->format, "text")) {
            bs_fail(e, BS_USAGE, "--format/--json is not valid with help; use text output");
            return false;
        }
        for (int i = 0; i < argc; ++i)
            if (!bs_command_exists(argv[i])) {
                bs_fail(e, BS_USAGE, "Unknown help command; try " BS_APP_NAME " help session");
                return false;
            }
        return true;
    }
    if (!bs_command_exists(cmd)) {
        bs_fail(e, BS_USAGE, "Unknown command; try " BS_APP_NAME " help");
        return false;
    }
    if (!strcmp(cmd, "tui")) {
        if (argc) {
            bs_fail(e, BS_USAGE, "tui accepts scope options, not positional arguments");
            return false;
        }
        return true;
    }
    if (!strcmp(cmd, "mcp")) {
        if (argc) {
            bs_fail(e, BS_USAGE, "mcp accepts no positional arguments");
            return false;
        }
        if (o->format && strcmp(o->format, "text")) {
            bs_fail(e, BS_USAGE,
                    "--format/--json is not valid with mcp; stdout carries JSON-RPC messages only");
            return false;
        }
        if (o->output) {
            bs_fail(e, BS_USAGE, "--output is not valid with mcp");
            return false;
        }
        if (o->color && strcmp(o->color, "auto") && strcmp(o->color, "never")) {
            bs_fail(e, BS_USAGE, "--color always is not valid with mcp");
            return false;
        }
        if (o->browser || o->profile || o->instance || o->tab || o->url || o->context ||
            o->top_level_site || o->name || o->binary || o->patterns || o->diff ||
            o->fetch || o->all || o->cookies || o->session || o->pick || o->verify ||
            o->relaunch || o->headless || o->temporary || o->details || o->min_score_set ||
            o->include_expired) {
            bs_fail(e, BS_USAGE,
                    "Scope/format options are not valid with mcp; pass tool arguments inside "
                    "JSON-RPC tools/call");
            return false;
        }
        if (strcmp(o->backend, "auto")) {
            bs_fail(e, BS_USAGE, "--backend is not valid with mcp; pass it as a tool argument");
            return false;
        }
        if (o->key_store && strcmp(o->key_store, "auto")) {
            bs_fail(e, BS_USAGE, "--key-store is not valid with mcp");
            return false;
        }
        return true;
    }
    if (!strcmp(cmd, "completion")) {
        if (argc != 1) {
            bs_fail(e, BS_USAGE, "completion requires bash, zsh or fish");
            return false;
        }
        return true;
    }
    if (!strcmp(cmd, "browser")) {
        if (!argc) {
            bs_fail(e, BS_USAGE, "browser requires launch or stop");
            return false;
        }
        if (!strcmp(argv[0], "launch")) {
            if (argc > 2) {
                bs_fail(e, BS_USAGE, "browser launch requires firefox or chrome");
                return false;
            }
            if (argc == 2 && o->browser && strcmp(o->browser, argv[1])) {
                bs_fail(e, BS_USAGE, "Conflicting browser selections");
                return false;
            }
            const char *browser = argc == 2 ? argv[1] : o->browser;
            if (!browser || !enum_ok(browser, "firefox", "chrome", NULL)) {
                bs_fail(e, BS_USAGE, "browser launch requires firefox or chrome");
                return false;
            }
            return true;
        }
        if (!strcmp(argv[0], "stop")) {
            if (argc != 1) {
                bs_fail(e, BS_USAGE, "Unknown browser action or extra argument");
                return false;
            }
            return true;
        }
        bs_fail(e, BS_USAGE, "Unknown browser action or extra argument");
        return false;
    }
    if (!strcmp(cmd, "artifacts")) {
        if (argc || o->url || o->profile || o->instance || o->tab || o->pick || o->name ||
            o->browser || o->context || o->top_level_site || o->fetch || o->all || o->cookies ||
            o->session) {
            bs_fail(e, BS_USAGE,
                    "artifacts scans known local user paths and accepts no URL/profile/tab/browser scope");
            return false;
        }
        if (o->verify || o->relaunch || !strcmp(o->backend, "live")) {
            bs_fail(e, BS_USAGE, "--verify/--relaunch/--backend live are not valid for artifacts");
            return false;
        }
        return true;
    }
    bool new_command = !strcmp(cmd, "storage") || !strcmp(cmd, "sessions") ||
                       !strcmp(cmd, "passwords");
    if (new_command) {
        bool storage_cmd = !strcmp(cmd, "storage");
        bool sessions_cmd = !strcmp(cmd, "sessions");
        bool passwords_cmd = !strcmp(cmd, "passwords");
        if (o->verify || o->min_score_set || o->relaunch) {
            bs_fail(e, BS_USAGE, "--verify/--min-score/--relaunch are not valid for this command");
            return false;
        }
        if (o->name || o->fetch || o->all || o->cookies || o->session || o->pick ||
            o->top_level_site) {
            bs_fail(e, BS_USAGE, "This option is not valid for the selected command");
            return false;
        }
        if (o->tab && !storage_cmd) {
            bs_fail(e, BS_USAGE, "--tab is only valid for live storage");
            return false;
        }
        if (o->tab && !live_backend(o)) {
            bs_fail(e, BS_USAGE, "--tab requires a live managed instance for storage");
            return false;
        }
        if (sessions_cmd) {
            if (argc || o->url || o->tab || o->pick) {
                bs_fail(e, BS_USAGE, "sessions accepts scope/profile options, not a URL or tab");
                return false;
            }
        } else if (argc) {
            if (argc != 1 || o->url) {
                bs_fail(e, BS_USAGE, "Unexpected or duplicate URL; provide at most one URL");
                return false;
            }
            if (!strcmp(cmd, "storage") || passwords_cmd) {
                bs_url parsed;
                if (!bs_url_parse(argv[0], &parsed, e))
                    return false;
                bs_url_free(&parsed);
            }
        }
        return true;
    }
    if (strcmp(cmd, "profiles") && strcmp(cmd, "tabs") && strcmp(cmd, "urls") &&
        strcmp(cmd, "doctor") && strcmp(cmd, "extract") && strcmp(cmd, "session") &&
        strcmp(cmd, "cookies") && strcmp(cmd, "audit")) {
        bs_fail(e, BS_USAGE, "Unknown command");
        return false;
    }
    bool audit_cmd = !strcmp(cmd, "audit");
    bool preset = !strcmp(cmd, "session") || !strcmp(cmd, "cookies") || audit_cmd;
    if (strcmp(cmd, "profiles") && strcmp(cmd, "tabs") && strcmp(cmd, "urls") &&
        strcmp(cmd, "doctor") && strcmp(cmd, "extract")) {
        if (argc > 1 || (argc == 1 && o->url)) {
            bs_fail(e, BS_USAGE,
                    "Unexpected or duplicate URL; try " BS_APP_NAME
                    " session https://example.test/");
            return false;
        }
    } else if (argc) {
        bs_fail(e, BS_USAGE,
                "Unexpected or duplicate URL; try " BS_APP_NAME " session https://example.test/");
        return false;
    }
    if (!strcmp(cmd, "doctor") && !o->browser) {
        bs_fail(e, BS_USAGE, "--browser is required");
        return false;
    }
    if (o->verify && strcmp(cmd, "cookies") && strcmp(cmd, "extract")) {
        bs_fail(e, BS_USAGE, "--verify is only valid for cookies/extract");
        return false;
    }
    if (audit_cmd && (o->verify || o->relaunch || o->min_score_set)) {
        bs_fail(e, BS_USAGE, "--verify/--min-score/--relaunch are not valid for audit");
        return false;
    }
    if (audit_cmd && cookie_export_format(o->format)) {
        bs_fail(e, BS_USAGE,
                "audit format must be text, json or ndjson; cookie export formats are not valid");
        return false;
    }
    if (o->min_score_set && strcmp(cmd, "artifacts")) {
        bs_fail(e, BS_USAGE, "--min-score is only valid for artifacts");
        return false;
    }
    if (o->diff && strcmp(cmd, "cookies") && strcmp(cmd, "session") && strcmp(cmd, "extract") &&
        strcmp(cmd, "storage") && strcmp(cmd, "sessions") && strcmp(cmd, "passwords") &&
        strcmp(cmd, "artifacts") && !audit_cmd) {
        bs_fail(e, BS_USAGE,
                "--diff is only valid for cookies/session/extract, audit and new extraction "
                "commands");
        return false;
    }
    if (o->relaunch && strcmp(cmd, "cookies") && strcmp(cmd, "session") && strcmp(cmd, "extract")) {
        bs_fail(e, BS_USAGE, "--relaunch is only valid for live cookie/session extraction");
        return false;
    }
    if (preset) {
        if (o->fetch || o->all || o->cookies || o->session) {
            bs_fail(e, BS_USAGE,
                    "Do not mix session/cookies with -f/-a/-c/-s; use legacy extract instead");
            return false;
        }
        if (!audit_cmd && !o->url && !o->tab && !o->pick && argc == 0) {
            bs_fail(e, BS_USAGE,
                    "Target required; try " BS_APP_NAME
                    " session https://example.test/ or session --pick");
            return false;
        }
        if (audit_cmd && !o->url && !o->tab && !o->pick && argc == 0) {
            bs_fail(e, BS_USAGE,
                    "Target required; try " BS_APP_NAME
                    " audit https://example.test/ or audit --pick");
            return false;
        }
    }
    if (o->name && strcmp(cmd, "cookies") && !audit_cmd) {
        bs_fail(e, BS_USAGE,
                "--name is only valid for cookies; try " BS_APP_NAME
                " cookies URL --name sessionid");
        return false;
    }
    if (o->pick && (!preset || o->url || o->tab || argc)) {
        bs_fail(e, BS_USAGE, "--pick requires session/cookies/audit without a URL or --tab");
        return false;
    }
    if (o->pick && (!isatty(STDIN_FILENO) || !isatty(STDERR_FILENO))) {
        bs_fail(e, BS_USAGE,
                "--pick requires TTY stdin and stderr; use --url URL or --tab REF in scripts");
        return false;
    }
    if (!strcmp(cmd, "extract")) {
        if (!o->fetch && !o->all) {
            bs_fail(e, BS_USAGE, "Extraction requires --fetch or --all");
            return false;
        }
        if (!o->tab && !o->url) {
            bs_fail(e, BS_USAGE, "Extraction requires --tab or --url");
            return false;
        }
    }
    if (preset && argc == 1) {
        bs_url parsed;
        if (!bs_url_parse(argv[0], &parsed, e))
            return false;
        bs_url_free(&parsed);
    }
    return true;
}

int main(int argc, char **argv)
{
    /* Test-only deterministic stall for MCP child timeout tests; never set
     * by the product or documented as a feature. */
    const char *mcp_test_delay = getenv("BSESS_MCP_TEST_BLOCK_MS");
    if (mcp_test_delay && *mcp_test_delay) {
        long delay = strtol(mcp_test_delay, NULL, 10);
        if (delay > 0 && delay <= 60000)
            usleep((useconds_t)delay * 1000u);
    }
    const char *entry = argc > 0 && argv[0] ? strrchr(argv[0], '/') : NULL;
    entry = entry ? entry + 1 : argc > 0 && argv[0] ? argv[0] : BS_APP_NAME;
    bool tui_entry = BS_TUI_NAME[0] && !strcmp(entry, BS_TUI_NAME);
    char **entry_arguments = NULL;
    signal(SIGPIPE, SIG_IGN);
    if (curl_global_init(CURL_GLOBAL_DEFAULT)) {
        fputs(BS_APP_NAME ": curl initialization failed\n", stderr);
        return BS_IO;
    }
    bs_error e = {0};
    bs_invocation inv = {0};
    bs_options defaults = {.backend = "auto", .format = "text", .color = "auto", .timeout_ms = 10000};
    int rc = 0;
    if (argc == 1 && !tui_entry) {
        help_usage(stdout, NULL, bs_ux_color(&defaults, STDOUT_FILENO));
        goto done;
    }
    if (argc > 1 && !strcmp(argv[1], "__complete")) {
        if (tui_entry) {
            int words = argc > 2 ? argc - 1 : 2;
            entry_arguments = calloc((size_t)words + 1, sizeof *entry_arguments);
            if (!entry_arguments) {
                bs_fail(&e, BS_IO, "Cannot allocate TUI completion context");
                goto error;
            }
            entry_arguments[0] = "tui";
            if (argc > 2)
                for (int i = 2; i < argc; ++i)
                    entry_arguments[i - 1] = argv[i];
            else
                entry_arguments[1] = "";
            rc = bs_complete_words(words, entry_arguments, stdout, &e);
        } else
            rc = bs_complete_words(argc - 2, argv + 2, stdout, &e);
        goto done;
    }
    if (tui_entry && (argc < 2 || strcmp(argv[1], "completion"))) {
        entry_arguments = calloc((size_t)argc + 2, sizeof *entry_arguments);
        if (!entry_arguments) {
            bs_fail(&e, BS_IO, "Cannot allocate TUI entry arguments");
            goto error;
        }
        entry_arguments[0] = argv[0];
        entry_arguments[1] = "tui";
        for (int i = 1; i < argc; ++i)
            entry_arguments[i + 1] = argv[i];
        argv = entry_arguments;
        ++argc;
    }
    if (!parse_invocation(argc, argv, &inv, &e))
        goto error;
    if (inv.version) {
        rc = 0;
        goto done_invocation;
    }
    if (inv.count == 0) {
        if (!validate_options(&inv.global, &e))
            goto error;
        if (inv.global.help) {
            help(stdout, NULL, &inv.global);
            goto done_invocation;
        }
        bs_segment implicit = {.command = "extract"};
        if (!segment_push(&inv, &implicit, &e))
            goto error;
    }
    for (size_t i = 0; i < inv.count; ++i) {
        bs_options merged = merge_segment(&inv, &inv.segments[i]);
        if (!validate_options(&merged, &e))
            goto error;
        const char *seg_cmd = inv.segments[i].command ? inv.segments[i].command : "extract";
        if (!strcmp(seg_cmd, "audit") && cookie_export_format(merged.format))
            bs_fail(&e, BS_USAGE,
                    "audit format must be text, json or ndjson; cookie export formats are not "
                    "valid");
    }
    if (inv.global.help) {
        for (size_t i = 0; i < inv.count; ++i) {
            const char *cmd = inv.segments[i].command ? inv.segments[i].command : "extract";
            if (!bs_command_exists(cmd)) {
                bs_fail(&e, BS_USAGE, "Unknown command; try " BS_APP_NAME " help");
                goto error;
            }
            bs_options merged = merge_segment(&inv, &inv.segments[i]);
            help(stdout, cmd, &merged);
        }
        goto done_invocation;
    }
    for (size_t i = 0; i < inv.count; ++i) {
        bs_segment *seg = &inv.segments[i];
        const char *cmd = seg->command ? seg->command : "extract";
        if (inv.count > 1 &&
            (!strcmp(cmd, "completion") || !strcmp(cmd, "tui") || !strcmp(cmd, "mcp"))) {
            bs_fail(&e, BS_USAGE, "%s must be the only command", cmd);
            goto error;
        }
        bs_options merged = merge_segment(&inv, seg);
        if (!validate_segment_usage(&merged, cmd, seg->npos, seg->pos, &e))
            goto error;
        if (!strcmp(cmd, "audit") && cookie_export_format(merged.format)) {
            bs_fail(&e, BS_USAGE,
                    "audit format must be text, json or ndjson; cookie export formats are not "
                    "valid");
            goto error;
        }
    }
    for (size_t i = 0; i < inv.count; ++i) {
        bs_segment *seg = &inv.segments[i];
        const char *cmd = seg->command ? seg->command : "extract";
        bs_options merged = merge_segment(&inv, seg);
        if (!strcmp(cmd, "help")) {
            if (seg->npos == 0) {
                help(stdout, NULL, &merged);
                continue;
            }
            for (int j = 0; j < seg->npos; ++j) {
                if (!bs_command_exists(seg->pos[j])) {
                    bs_fail(&e, BS_USAGE,
                            "Unknown help command; try " BS_APP_NAME " help session");
                    goto error;
                }
                help(stdout, seg->pos[j], &merged);
            }
            continue;
        }
        rc = execute_command(merged, cmd, seg->explicit_command, seg->npos, seg->pos, &e);
        if (rc)
            break;
    }
    goto done_invocation;
error:
    rc = e.code ? e.code : BS_IO;
    fputs(BS_APP_NAME ": ", stderr);
    bs_ux_escape(stderr, *e.message ? e.message : "operation failed");
    fputc('\n', stderr);
done_invocation:
    for (size_t i = 0; i < inv.count; ++i)
        free(inv.segments[i].pos);
    free(inv.segments);
done:
    free(entry_arguments);
    curl_global_cleanup();
    return rc;
}
