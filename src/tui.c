#include "bsess_platform.h"
#include "bsess_tui.h"
#include "bsess_tui_input.h"
#include "bsess_tui_job.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <openssl/crypto.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define TUI_TEXT_LIMIT (8u * 1024u * 1024u)

typedef enum {
    REQUEST_NONE,
    REQUEST_PROFILES,
    REQUEST_TABS,
    REQUEST_SESSION,
    REQUEST_COOKIES
} request;
typedef struct {
    bs_options options;
    char executable[PATH_MAX];
    char *profile, *instance, *browser, *result;
    char *typed_url; /* Owned editor scope; options.url may instead borrow initial_url. */
    const char *initial_url;
    char url_input[4097];
    bs_tui_screen url_return;
    const char *backend;
    json_t *profiles, *tabs, *browsers, *actions, *result_data;
    size_t tab_selected;
    bs_tui_view view;
    bs_tui_job job;
    request pending_request, last_result;
    char status[512];
    bs_tui_status_kind status_kind;
    int quit_code;
    bs_tui_input input;
    bool quit, dirty;
} tui_state;

static volatile sig_atomic_t terminal_signal, terminal_resize;
static volatile sig_atomic_t signal_writer = -1;

static void draw(tui_state *state);

static void terminal_handler(int number)
{
    int saved = errno;
    if (number == SIGWINCH)
        terminal_resize = 1;
    else
        terminal_signal = number;
    if (signal_writer >= 0) {
        char byte = 0;
        ssize_t ignored = write((int)signal_writer, &byte, 1);
        (void)ignored;
    }
    errno = saved;
}

static void wipe_free(char **text)
{
    if (*text) {
        OPENSSL_cleanse(*text, strlen(*text));
        free(*text);
        *text = NULL;
    }
}

static bool pipe_open(int descriptors[2])
{
    if (pipe(descriptors))
        return false;
    for (int i = 0; i < 2; ++i) {
        int flags = fcntl(descriptors[i], F_GETFD);
        if (flags < 0 || fcntl(descriptors[i], F_SETFD, flags | FD_CLOEXEC) < 0) {
            close(descriptors[0]);
            close(descriptors[1]);
            return false;
        }
    }
    int flags = fcntl(descriptors[0], F_GETFL);
    if (flags < 0 || fcntl(descriptors[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        close(descriptors[0]);
        close(descriptors[1]);
        return false;
    }
    return true;
}

static void set_status_kind(tui_state *state, bs_tui_status_kind kind, const char *message)
{
    snprintf(state->status, sizeof state->status, "%s", message);
    size_t length = strlen(state->status);
    while (length && (state->status[length - 1] == '\n' || state->status[length - 1] == '\r'))
        state->status[--length] = 0;
    state->status_kind = kind;
    state->dirty = true;
}

static void set_status(tui_state *state, const char *message)
{
    set_status_kind(state, BS_TUI_STATUS_READY, message);
}

static void set_warn_status(tui_state *state, const char *message)
{
    set_status_kind(state, BS_TUI_STATUS_WARN, message);
}

static void set_error_status(tui_state *state, const char *message)
{
    set_status_kind(state, BS_TUI_STATUS_ERR, message);
}

static void clear_result(tui_state *state)
{
    wipe_free(&state->result);
    json_decref(state->result_data);
    state->result_data = NULL;
    state->view.result = NULL;
    state->view.result_data = NULL;
    state->view.result_selected = 0;
    state->view.result_expanded = 0;
    state->view.result_scroll = 0;
    state->view.result_column = 0;
    state->view.redacted = true;
    state->last_result = REQUEST_NONE;
}

static json_t *result_cookies(const tui_state *state)
{
    if (!state->result_data || !json_is_object(state->result_data))
        return NULL;
    json_t *cookies = json_object_get(state->result_data, "cookies");
    return json_is_array(cookies) ? cookies : NULL;
}

static size_t result_cookie_count(const tui_state *state)
{
    json_t *cookies = result_cookies(state);
    return cookies ? json_array_size(cookies) : 0;
}

static void keep_result_line_visible(tui_state *state, size_t line)
{
    size_t capacity = state->view.lines > 10 ? state->view.lines - 10 : 1;
    size_t lines = bs_tui_result_line_count(&state->view);
    size_t maximum = lines > capacity ? lines - capacity : 0;
    if (line < state->view.result_scroll)
        state->view.result_scroll = line;
    else if (line - state->view.result_scroll >= capacity)
        state->view.result_scroll = line - capacity + 1;
    if (state->view.result_scroll > maximum)
        state->view.result_scroll = maximum;
}

static void set_cookie_status(tui_state *state, bool expanded)
{
    if (state->options.redact)
        set_status(state, expanded
                              ? "Cookie expanded (locked by --redact). l/Enter folds; j/k selects; y "
                                "copies curl."
                              : "Cookie folded. j/k selects; l/Enter expands; y copies curl.");
    else if (state->view.redacted)
        set_status(state,
                   expanded ? "Cookie expanded (redacted). l/Enter folds; v reveals; y copies curl."
                            : "Cookie folded. j/k selects; l/Enter expands; v reveals; y copies curl.");
    else
        set_status(state,
                   expanded ? "Cookie expanded (values visible). l/Enter folds; v redacts; y copies "
                              "curl."
                            : "Cookie folded. j/k selects; l/Enter expands; v redacts; y copies "
                              "curl.");
}

static void focus_result_cookie(tui_state *state, bool expanded)
{
    size_t count = result_cookie_count(state);
    if (!count) {
        state->view.result_selected = 0;
        state->view.result_expanded = 0;
        return;
    }
    if (state->view.result_selected >= count)
        state->view.result_selected = count - 1;
    if (state->view.result_expanded > count)
        state->view.result_expanded = 0;
    size_t capacity = state->view.lines > 10 ? state->view.lines - 10 : 1;
    size_t lines = bs_tui_result_line_count(&state->view);
    size_t maximum = lines > capacity ? lines - capacity : 0;
    if (expanded && state->view.result_expanded) {
        size_t line =
            bs_tui_result_cookie_line(&state->view, state->view.result_expanded - 1);
        state->view.result_scroll = line < maximum ? line : maximum;
    } else {
        size_t line = bs_tui_result_cookie_line(&state->view, state->view.result_selected);
        keep_result_line_visible(state, line);
    }
    set_cookie_status(state, expanded && state->view.result_expanded);
}

static void clear_typed_url(tui_state *state)
{
    wipe_free(&state->typed_url);
    state->options.url = state->initial_url;
    OPENSSL_cleanse(state->url_input, sizeof state->url_input);
}

static void wipe_secret_text(char *text)
{
    if (text) {
        size_t length = strlen(text);
        OPENSSL_cleanse(text, length);
        free(text);
    }
}

/* Explicit key action: the only path that hands a selected cookie to the
 * terminal clipboard. Redaction stays untouched; OSC 52 payload is base64. */
static void copy_cookie_curl(tui_state *state)
{
    if (state->view.screen != BS_TUI_RESULT) {
        set_warn_status(state, "Curl copy is available only on a cookie result.");
        return;
    }
    char *reason = NULL;
    char *curl = bs_tui_cookie_curl(state->result_data, state->view.result_selected, &reason);
    size_t length = 0;
    char *sequence = curl ? bs_tui_osc52(curl, strlen(curl), &length) : NULL;
    if (!sequence) {
        bool clipboard_limit = curl != NULL;
        if (clipboard_limit)
            set_error_status(state, "Curl command is too large for the clipboard; no clipboard "
                                    "data written.");
        else
            set_warn_status(state, reason && *reason
                                      ? reason
                                      : "Cannot copy this cookie as a curl command. Clipboard "
                                        "unchanged.");
        wipe_secret_text(curl);
        wipe_secret_text(reason);
        return;
    }
    /* Redraw before emitting OSC 52 so the normal frame remains intact and the
     * status line annotates the completed copy on the next frame. */
    draw(state);
    bs_tui_render_clipboard(stdout, sequence, length);
    OPENSSL_cleanse(sequence, length);
    free(sequence);
    wipe_secret_text(curl);
    wipe_secret_text(reason);
    if (!state->view.redacted && !state->options.redact)
        set_warn_status(state,
                        "Copied curl for the selected cookie to the terminal clipboard (OSC 52; "
                        "VALUES VISIBLE; support varies).");
    else
        set_status(state, "Copied redacted curl for the selected cookie to the terminal clipboard "
                          "(OSC 52; [redacted] kept; support varies).");
}

static void url_menu(tui_state *state)
{
    if (state->view.screen == BS_TUI_TABS)
        state->tab_selected = state->view.selected;
    clear_result(state);
    state->url_return = state->tabs ? BS_TUI_TABS : BS_TUI_PROFILES;
    snprintf(state->url_input, sizeof state->url_input, "%s",
             state->options.url ? state->options.url : "");
    state->view.screen = BS_TUI_URL;
    state->view.help = false;
    state->view.help_scroll = 0;
    set_status(state, "Enter an HTTP/HTTPS URL scope. No browser or HTTP request is started.");
}

static void cancel_job(tui_state *state)
{
    bs_tui_job_reset(&state->job);
    state->pending_request = REQUEST_NONE;
    state->view.busy = false;
}

static json_t *selected_tab(tui_state *state)
{
    return json_array_get(state->tabs, state->view.screen == BS_TUI_TABS ? state->view.selected
                                                                         : state->tab_selected);
}

static json_t *screen_records(tui_state *state)
{
    return state->view.screen == BS_TUI_BROWSERS   ? state->browsers
           : state->view.screen == BS_TUI_PROFILES ? state->profiles
           : state->view.screen == BS_TUI_ACTIONS  ? state->actions
                                                   : state->tabs;
}

static void browser_menu(tui_state *state)
{
    clear_result(state);
    clear_typed_url(state);
    free(state->profile);
    free(state->instance);
    free(state->browser);
    state->profile = state->instance = state->browser = NULL;
    json_decref(state->tabs);
    json_decref(state->profiles);
    state->tabs = state->profiles = NULL;
    state->backend = state->options.backend;
    state->view.screen = BS_TUI_BROWSERS;
    state->view.selected = state->view.first = state->tab_selected = 0;
    state->view.help = false;
    set_status(state, "Choose a browser. Existing profiles/sessions only; no browser is launched.");
}

static void action_menu(tui_state *state)
{
    if (state->view.screen == BS_TUI_TABS)
        state->tab_selected = state->view.selected;
    if (!selected_tab(state)) {
        set_warn_status(state, "Select a tab or an explicit URL scope first.");
        return;
    }
    clear_result(state);
    state->view.screen = BS_TUI_ACTIONS;
    state->view.selected = state->view.first = 0;
    set_status(state,
               "Choose metadata, session candidates or cookies. Extraction starts redacted.");
}

static bool begin_job(tui_state *state, request kind, bool redacted)
{
    char *arguments[64];
    size_t count = 0;
    char timeout[32];
    snprintf(timeout, sizeof timeout, "%ld", state->options.timeout_ms);
#define ARG(value) arguments[count++] = (char *)(value)
#define OPTION(name, value)                                                                        \
    do {                                                                                           \
        if (value) {                                                                               \
            ARG(name);                                                                             \
            ARG(value);                                                                            \
        }                                                                                          \
    } while (0)
    /* Force CLI dispatch even if this executable was copied under the TUI name. */
    ARG(BS_APP_NAME);
    ARG(kind == REQUEST_PROFILES  ? "profiles"
        : kind == REQUEST_TABS    ? "tabs"
        : kind == REQUEST_SESSION ? "session"
                                  : "cookies");
    ARG("--json");
    ARG("--color");
    ARG("never");
    OPTION("--browser", state->browser ? state->browser : state->instance ? NULL : "firefox");
    OPTION("--backend", state->backend);
    if (kind != REQUEST_PROFILES) {
        OPTION("--profile", state->profile);
        OPTION("--instance", state->instance);
        OPTION("--context", state->options.context);
    }
    ARG("--timeout-ms");
    ARG(timeout);
    if (kind == REQUEST_SESSION || kind == REQUEST_COOKIES) {
        json_t *tab = selected_tab(state);
        if (!tab) {
            set_warn_status(state, "Select a tab or an explicit URL scope first.");
            return false;
        }
        bs_tab_metadata binding;
        bs_error error = {0};
        if (!bs_tab_decode(tab, &binding, &error)) {
            set_error_status(state, "The selected tab metadata is invalid; refresh metadata.");
            return false;
        }
        if (state->options.include_expired)
            ARG("--include-expired");
        if (!state->options.url) {
            if (!bs_tab_binding_usable(&binding)) {
                set_error_status(state, "The selected tab has no stable ID; refresh metadata.");
                return false;
            }
            bs_tab_batch tabs = {0};
            bool unique = bs_tab_batch_decode(state->tabs, &tabs, &error) &&
                          bs_tab_select(tabs.items, tabs.count,
                                        &(bs_tab_query){.id = binding.id}).status == BS_TAB_OK;
            bs_tab_batch_free(&tabs);
            if (!unique) {
                set_error_status(state, "The selected tab has no unique ID; refresh metadata.");
                return false;
            }
            OPTION("--tab", binding.id);
            /* Snapshot only: never persist a displayed context in options.
             * Explicit URL pseudo-records provide no tab binding evidence. */
            if (!state->options.context)
                OPTION("--context", binding.context);
        }
        /* Bind a live ID to the URL that was actually displayed, too. */
        OPTION("--url", state->options.url ? state->options.url : binding.url);
        OPTION("--top-level-site", state->options.top_level_site);
        OPTION("--patterns", state->options.patterns);
        OPTION("--key-store", state->options.key_store);
        if (redacted)
            ARG("--redact");
    }
    arguments[count] = NULL;
#undef OPTION
#undef ARG
    const char *message;
    if (!bs_tui_job_start(&state->job, state->executable, arguments, state->options.timeout_ms,
                         &message)) {
        set_error_status(state, message);
        return false;
    }
    state->pending_request = kind;
    state->view.busy = true;
    state->view.redacted = redacted;
    set_status(state, kind == REQUEST_PROFILES || kind == REQUEST_TABS
                          ? "Loading metadata. h/Esc cancels."
                          : "Reading the selected scope. h/Esc cancels.");
    return true;
}

static bool show_result(tui_state *state, json_t *data)
{
    char *text = json_dumps(data, JSON_INDENT(2) | JSON_ENSURE_ASCII | JSON_SORT_KEYS);
    if (!text || strlen(text) > TUI_TEXT_LIMIT) {
        wipe_free(&text);
        set_error_status(state, "Result is too large for the TUI; narrow the scope or use the CLI.");
        return false;
    }
    wipe_free(&state->result);
    json_decref(state->result_data);
    state->result_data = json_incref(data);
    state->result = text;
    state->view.result = state->result;
    state->view.result_data = state->result_data;
    state->view.result_selected = 0;
    state->view.result_expanded = 0;
    state->view.result_scroll = 0;
    state->view.result_column = 0;
    state->view.screen = BS_TUI_RESULT;
    return true;
}

static void finish_job(tui_state *state)
{
    bs_tui_job *job = &state->job;
    request kind = state->pending_request;
    if (!WIFEXITED(job->status) || WEXITSTATUS(job->status)) {
        clear_result(state);
        if (job->errors && *job->errors)
            set_error_status(state, job->errors);
        else
            set_error_status(state, "The CLI backend failed; refresh metadata and retry.");
        return;
    }
    json_t *data =
        job->data ? json_loadb(job->data, job->data_size, JSON_REJECT_DUPLICATES, NULL) : NULL;
    if (!data) {
        clear_result(state);
        set_error_status(state, "The CLI backend returned invalid JSON.");
        return;
    }
    if (kind == REQUEST_PROFILES || kind == REQUEST_TABS) {
        bool valid = json_is_array(data);
        size_t index;
        json_t *item;
        bs_tab_batch tabs = {0};
        bs_error error = {0};
        size_t initial = 0;
        bool requested_tab_missing = false;
        if (kind == REQUEST_TABS) {
            valid = bs_tab_batch_decode(data, &tabs, &error);
            if (valid && state->options.tab) {
                bs_tab_selection found = bs_tab_select(
                    tabs.items, tabs.count, &(bs_tab_query){.id = state->options.tab});
                if (found.status == BS_TAB_ABSENT)
                    found = bs_tab_select(tabs.items, tabs.count,
                                          &(bs_tab_query){.ref = state->options.tab});
                if (found.status == BS_TAB_OK)
                    initial = found.index;
                else
                    requested_tab_missing = true;
            }
        } else {
            json_array_foreach(data, index, item)
                if (!json_is_object(item) || !json_is_string(json_object_get(item, "id")))
                    valid = false;
        }
        bs_tab_batch_free(&tabs);
        if (!valid) {
            set_error_status(state, "The CLI backend returned invalid metadata.");
        } else {
            json_t **destination = kind == REQUEST_PROFILES ? &state->profiles : &state->tabs;
            json_decref(*destination);
            *destination = json_incref(data);
            state->view.screen = kind == REQUEST_PROFILES ? BS_TUI_PROFILES : BS_TUI_TABS;
            state->view.selected = state->view.first = 0;
            if (kind == REQUEST_TABS)
                state->view.selected = initial;
            if (kind == REQUEST_TABS)
                state->tab_selected = state->view.selected;
            if (requested_tab_missing)
                set_warn_status(
                    state,
                    "Requested --tab not found; showing the tab list. r refresh.");
            else
                set_status(
                    state,
                    kind == REQUEST_PROFILES
                        ? "Choose a profile or existing managed instance."
                        : "Metadata ready. l extraction items | s session | c cookies (redacted).");
        }
    } else if (!json_is_object(data) ||
               json_integer_value(json_object_get(data, "schema_version")) != 1) {
        set_error_status(state, "The CLI backend result schema is unsupported.");
    } else if (show_result(state, data)) {
        state->last_result = kind;
        if (state->view.redacted)
            set_status(state, state->options.redact
                                  ? "Redacted result (locked by --redact). h discards."
                                  : "Redacted result. v explicitly reveals values; h discards.");
        else
            set_status(state, "VALUES VISIBLE. v redacts again; h discards this result.");
    }
    json_decref(data);
}

static void update_job(tui_state *state)
{
    if (!state->view.busy)
        return;
    bs_tui_job_outcome outcome = bs_tui_job_tick(&state->job);
    if (outcome == BS_TUI_JOB_CAPTURE_FAILED) {
        cancel_job(state);
        clear_result(state);
        set_error_status(state,
                   "Backend capture failed or exceeded 4 MiB; narrow the scope or use the CLI.");
        return;
    }
    if (outcome == BS_TUI_JOB_REAP_FAILED) {
        cancel_job(state);
        clear_result(state);
        set_error_status(state, "Cannot reap the CLI backend.");
    } else if (outcome == BS_TUI_JOB_DONE) {
        finish_job(state);
        cancel_job(state);
        state->dirty = true;
    } else if (outcome == BS_TUI_JOB_TIMEOUT) {
        cancel_job(state);
        clear_result(state);
        set_error_status(state, "Backend deadline exceeded; refresh metadata and retry.");
    }
}

static void load_tabs(tui_state *state)
{
    clear_result(state);
    state->view.screen = BS_TUI_TABS;
    state->view.selected = state->view.first = 0;
    state->tab_selected = 0;
    json_decref(state->tabs);
    state->tabs = NULL;
    if (state->options.url) {
        json_t *scope = json_pack("{s:s,s:s,s:s,s:s?}", "id", "explicit-url", "url",
                                  state->options.url, "title", "Explicit URL scope", "context",
                                  state->options.context);
        state->tabs = json_array();
        if (!scope || !state->tabs || json_array_append(state->tabs, scope))
            set_error_status(state, "Cannot allocate the explicit URL scope.");
        else
            set_status(state, "Explicit URL scope. s session | c cookies (redacted).");
        json_decref(scope);
    } else if (state->browser && !strcmp(state->browser, "chrome") && state->profile &&
               (!state->backend || strcmp(state->backend, "live")))
        url_menu(state);
    else
        (void)begin_job(state, REQUEST_TABS, true);
    state->dirty = true;
}

static void select_record(tui_state *state)
{
    if (state->view.screen == BS_TUI_BROWSERS) {
        json_t *record = json_array_get(state->browsers, state->view.selected);
        if (!record)
            return;
        const char *name = bs_str(record, "id");
        char *browser = strdup(name);
        if (!browser) {
            set_error_status(state, "Cannot allocate browser selection.");
            return;
        }
        free(state->browser);
        state->browser = browser;
        state->view.screen = BS_TUI_PROFILES;
        state->view.selected = state->view.first = 0;
        (void)begin_job(state, REQUEST_PROFILES, true);
    } else if (state->view.screen == BS_TUI_PROFILES) {
        json_t *record = json_array_get(state->profiles, state->view.selected);
        if (!record) {
            set_warn_status(state, "No profile or managed instance is selected.");
            return;
        }
        const char *path = bs_str(record, "path");
        char *selection = strdup(*path ? path : bs_str(record, "id"));
        char *browser = strdup(bs_str(record, "browser"));
        if (!selection || !*selection || !browser || !*browser) {
            free(selection);
            free(browser);
            set_error_status(state, "The selected profile metadata is incomplete.");
            return;
        }
        free(state->profile);
        free(state->instance);
        free(state->browser);
        state->profile = state->instance = NULL;
        state->browser = browser;
        if (*path) {
            state->profile = selection;
            state->backend = "offline";
        } else {
            state->instance = selection;
            state->backend = "live";
        }
        load_tabs(state);
    } else if (state->view.screen == BS_TUI_TABS) {
        action_menu(state);
    } else if (state->view.screen == BS_TUI_ACTIONS) {
        json_t *record = selected_tab(state);
        if (!record) {
            set_warn_status(state, "No tab is selected.");
            return;
        }
        size_t selected = state->view.selected;
        clear_result(state);
        if (!selected) {
            if (show_result(state, record))
                set_status(state,
                           "Tab metadata only. s session | c cookies explicitly reads this scope.");
        } else if (selected < 3) {
            state->view.screen = BS_TUI_RESULT;
            (void)begin_job(state, selected == 1 ? REQUEST_SESSION : REQUEST_COOKIES, true);
        }
    } else if (state->view.screen == BS_TUI_RESULT && result_cookie_count(state)) {
        size_t count = result_cookie_count(state);
        if (state->view.result_selected >= count)
            state->view.result_selected = 0;
        size_t selected = state->view.result_selected;
        bool expand = state->view.result_expanded != selected + 1;
        state->view.result_expanded = expand ? selected + 1 : 0;
        focus_result_cookie(state, expand);
    } else
        set_status(state, "s session | c cookies reads this scope; h returns to items, then tabs.");
}

static void navigate(tui_state *state, int direction, bool page)
{
    size_t capacity = state->view.lines > 10 ? state->view.lines - 10 : 1;
    size_t step = page ? capacity : 1;
    size_t maximum;
    size_t *position;
    if (state->view.help) {
        maximum = BS_TUI_HELP_LINE_COUNT > capacity ? BS_TUI_HELP_LINE_COUNT - capacity : 0;
        position = &state->view.help_scroll;
    } else if (state->view.screen == BS_TUI_RESULT) {
        size_t cookies = result_cookie_count(state);
        if (cookies && !page) {
            size_t selected = state->view.result_selected < cookies ? state->view.result_selected
                                                                    : cookies - 1;
            if (direction < 0)
                selected = selected > 0 ? selected - 1 : 0;
            else
                selected = selected + 1 < cookies ? selected + 1 : cookies - 1;
            state->view.result_selected = selected;
            bool expanded = state->view.result_expanded == selected + 1;
            if (state->view.result_expanded && !expanded)
                state->view.result_expanded = 0;
            size_t line = bs_tui_result_cookie_line(&state->view, selected);
            keep_result_line_visible(state, line);
            set_cookie_status(state, expanded);
            state->dirty = true;
            return;
        }
        maximum = bs_tui_result_line_count(&state->view);
        maximum = maximum > capacity ? maximum - capacity : 0;
        position = &state->view.result_scroll;
    } else {
        size_t count = json_array_size(screen_records(state));
        maximum = count ? count - 1 : 0;
        position = &state->view.selected;
    }
    if (direction < 0)
        *position = *position > step ? *position - step : 0;
    else
        *position = *position < maximum && step < maximum - *position ? *position + step : maximum;
    state->dirty = true;
}

static void url_key(tui_state *state, unsigned char value)
{
    size_t length = strlen(state->url_input);
    if (value == 3 || value == 4) {
        state->quit = true;
        state->quit_code = value == 3 ? 130 : 0;
    } else if (value == 27) {
        OPENSSL_cleanse(state->url_input, sizeof state->url_input);
        state->view.screen = state->url_return;
        if (state->url_return == BS_TUI_PROFILES) {
            clear_typed_url(state);
            state->backend = state->options.backend;
            if (!state->profiles)
                (void)begin_job(state, REQUEST_PROFILES, true);
        } else if (state->url_return == BS_TUI_TABS) {
            state->view.selected = state->tab_selected;
            state->view.first = 0;
        }
        set_warn_status(state, "URL entry canceled. Extracted values discarded.");
    } else if (value == '\r' || value == '\n') {
        bs_url parts = {0};
        bs_error error = {0};
        if (!bs_url_parse(state->url_input, &parts, &error)) {
            set_error_status(state, "Invalid URL. Enter an HTTP/HTTPS URL scope.");
        } else {
            char *url = strdup(state->url_input);
            if (!url)
                set_error_status(state, "Cannot allocate URL scope.");
            else {
                wipe_free(&state->typed_url);
                state->typed_url = url;
                state->options.url = url;
                OPENSSL_cleanse(state->url_input, sizeof state->url_input);
                load_tabs(state);
            }
        }
        bs_url_free(&parts);
    } else if (value == 21) {
        OPENSSL_cleanse(state->url_input, sizeof state->url_input);
    } else if (value == 127 || value == 8) {
        if (length) {
            size_t start = length - 1;
            while (start && ((unsigned char)state->url_input[start] & 0xc0) == 0x80)
                --start;
            OPENSSL_cleanse(state->url_input + start, length - start);
        }
    } else if (value >= 32 && value != 127) {
        if (length < sizeof state->url_input - 1) {
            state->url_input[length] = (char)value;
            state->url_input[length + 1] = 0;
        } else
            set_warn_status(state, "URL input limit is 4096 bytes. Backspace or Ctrl-U edits.");
    }
    state->dirty = true;
}

static void key(tui_state *state, unsigned char value)
{
    if (state->view.screen == BS_TUI_URL) {
        url_key(state, value);
        return;
    }
    if (value == 'q' || value == 3 || value == 4) {
        state->quit = true;
        state->quit_code = value == 3 ? 130 : 0;
        return;
    }
    if (value == '?') {
        state->view.help = !state->view.help;
        state->view.help_scroll = 0;
        state->dirty = true;
        return;
    }
    if (value == 'b') {
        if (state->view.busy)
            cancel_job(state);
        browser_menu(state);
        return;
    }
    if (state->view.busy) {
        if (value == 'h' || value == 27 || value == 127 || value == 8) {
            cancel_job(state);
            clear_result(state);
            set_warn_status(state, "Canceled. r refreshes metadata.");
        }
        return;
    }
    if (value == 'h' || value == 27 || value == 127 || value == 8) {
        state->view.help = false;
        state->view.help_scroll = 0;
        clear_result(state);
        if (state->view.screen == BS_TUI_RESULT) {
            state->view.screen = BS_TUI_ACTIONS;
            state->view.selected = state->view.first = 0;
        } else if (state->view.screen == BS_TUI_ACTIONS) {
            state->view.screen = BS_TUI_TABS;
            state->view.selected = state->tab_selected;
            state->view.first = 0;
        } else if (state->view.screen == BS_TUI_TABS) {
            clear_typed_url(state);
            json_decref(state->tabs);
            state->tabs = NULL;
            state->backend = state->options.backend;
            state->view.screen = BS_TUI_PROFILES;
            state->view.selected = state->view.first = 0;
            (void)begin_job(state, REQUEST_PROFILES, true);
        } else if (state->view.screen == BS_TUI_PROFILES)
            browser_menu(state);
        set_warn_status(state, "Metadata view. Extracted values discarded.");
    } else if (value == 'j' || value == 'k') {
        navigate(state, value == 'j' ? 1 : -1, false);
    } else if (state->view.help) {
        return;
    } else if (value == 'l' || value == '\r' || value == '\n') {
        select_record(state);
    } else if (value == 'u' && (state->profile || state->instance) &&
               (state->view.screen == BS_TUI_TABS || state->view.screen == BS_TUI_ACTIONS ||
                state->view.screen == BS_TUI_RESULT)) {
        url_menu(state);
    } else if (value == 'r') {
        clear_result(state);
        if (state->view.screen == BS_TUI_BROWSERS)
            set_status(state, "Choose a browser; l/Enter continues.");
        else if (state->view.screen == BS_TUI_PROFILES) {
            state->view.selected = state->view.first = 0;
            (void)begin_job(state, REQUEST_PROFILES, true);
        } else
            load_tabs(state);
    } else if (value == 's' || value == 'c') {
        if (state->view.screen == BS_TUI_PROFILES || state->view.screen == BS_TUI_BROWSERS) {
            set_warn_status(state, "Select a profile and tab before extracting values.");
            return;
        }
        if (state->view.screen == BS_TUI_TABS)
            state->tab_selected = state->view.selected;
        if (!selected_tab(state)) {
            set_warn_status(state, "Select a tab or an explicit URL scope first.");
            return;
        }
        clear_result(state);
        state->view.screen = BS_TUI_RESULT;
        (void)begin_job(state, value == 's' ? REQUEST_SESSION : REQUEST_COOKIES, true);
    } else if (value == 'e') {
        if (state->view.screen == BS_TUI_TABS || state->view.screen == BS_TUI_RESULT)
            action_menu(state);
    } else if ((value == '[' || value == ']' || value == '0') &&
               state->view.screen == BS_TUI_RESULT) {
        size_t maximum = bs_tui_result_width(&state->view);
        maximum = maximum > 0 ? maximum - 1 : 0;
        size_t *column = &state->view.result_column;
        if (value == '0')
            *column = 0;
        else if (value == '[')
            *column = *column > 10 ? *column - 10 : 0;
        else
            *column = *column < maximum && maximum - *column > 10 ? *column + 10 : maximum;
    } else if (value == 'v') {
        if (state->options.redact) {
            set_warn_status(state, "Value reveal is disabled by --redact.");
            return;
        }
        request previous = state->last_result;
        bool redacted = !state->view.redacted;
        if (state->view.screen != BS_TUI_RESULT || previous == REQUEST_NONE) {
            set_warn_status(state, "Use s or c before revealing values.");
            return;
        }
        clear_result(state);
        (void)begin_job(state, previous, redacted);
        return;
    } else if (value == 'y') {
        copy_cookie_curl(state);
        return;
    } else if (value == 12)
        state->dirty = true;
    state->dirty = true;
}

static void input_event(tui_state *state, bs_tui_input_event event)
{
    if (event.kind == BS_TUI_INPUT_KEY)
        key(state, event.key);
    else if (state->view.screen == BS_TUI_URL)
        return;
    else if (event.kind == BS_TUI_INPUT_CURSOR)
        key(state, event.key);
    else if ((event.kind == BS_TUI_INPUT_PAGE_UP || event.kind == BS_TUI_INPUT_PAGE_DOWN) &&
             !state->view.busy)
        navigate(state, event.kind == BS_TUI_INPUT_PAGE_UP ? -1 : 1, true);
}

static void draw(tui_state *state)
{
    struct winsize size = {0};
    (void)ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
    state->view.columns = size.ws_col ? size.ws_col : 80;
    state->view.lines = size.ws_row ? size.ws_row : 24;
    if (state->view.columns > 300)
        state->view.columns = 300;
    if (state->view.lines > 120)
        state->view.lines = 120;
    size_t capacity = state->view.lines > 10 ? state->view.lines - 10 : 1;
    if (state->view.selected < state->view.first)
        state->view.first = state->view.selected;
    if (state->view.selected - state->view.first >= capacity)
        state->view.first = state->view.selected - capacity + 1;
    state->view.result = state->result;
    state->view.result_data = state->result_data;
    if (state->view.screen == BS_TUI_RESULT && (state->result || state->result_data)) {
        size_t lines = bs_tui_result_line_count(&state->view);
        size_t maximum = lines > capacity ? lines - capacity : 0;
        if (state->view.result_scroll > maximum)
            state->view.result_scroll = maximum;
    }
    if (state->view.help) {
        size_t maximum = BS_TUI_HELP_LINE_COUNT > capacity
                              ? BS_TUI_HELP_LINE_COUNT - capacity
                              : 0;
        if (state->view.help_scroll > maximum)
            state->view.help_scroll = maximum;
    }
    state->view.status_kind = state->status_kind;
    state->view.records = screen_records(state);
    state->view.browser = state->view.screen == BS_TUI_BROWSERS ? "choose a browser"
                          : state->browser                      ? state->browser
                          : state->instance                     ? "auto (managed)"
                                                                : "firefox";
    json_t *tab = selected_tab(state);
    state->view.scope =
        state->view.screen == BS_TUI_BROWSERS   ? "Browser -> scope -> extraction item"
        : state->view.screen == BS_TUI_PROFILES ? "Choose a profile or managed instance"
        : tab                                   ? bs_str(tab, "url")
        : state->profile                        ? state->profile
                                                : state->instance;
    state->view.status = state->status;
    state->view.url_input = state->url_input;
    bs_tui_render(stdout, &state->view);
    fflush(stdout);
    state->dirty = false;
}

int bs_tui_run(const bs_options *options, bs_error *error)
{
    if (!options || options->output || (options->format && strcmp(options->format, "text")) ||
        options->pick || options->fetch || options->all || options->cookies || options->session ||
        options->temporary || options->headless || options->binary || options->name ||
        (options->tab && options->url) ||
        (options->instance && options->backend && !strcmp(options->backend, "offline"))) {
        bs_fail(error, BS_USAGE,
                "tui accepts scope options, not machine output, legacy presets, picker or launch "
                "options");
        return BS_USAGE;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        bs_fail(error, BS_USAGE,
                "tui requires TTY stdin and stdout; use the ordinary CLI for pipes");
        return BS_USAGE;
    }
    const char *term = getenv("TERM");
    if (!term || !*term || !strcmp(term, "dumb")) {
        bs_fail(error, BS_UNSUPPORTED,
                "tui requires a cursor-addressable terminal (TERM must not be dumb)");
        return BS_UNSUPPORTED;
    }
    tui_state state = {.options = *options,
                       .initial_url = options->url,
                       .backend = options->backend,
                       .view = {.screen = BS_TUI_BROWSERS, .redacted = true},
                       .dirty = true};
    bs_tui_job_init(&state.job);
    state.browsers = json_pack("[{s:s,s:s,s:s},{s:s,s:s,s:s}]", "id", "firefox", "name", "Firefox",
                               "description", "Saved profiles / managed sessions", "id", "chrome",
                               "name", "Google Chrome", "description",
#ifdef __APPLE__
                               "Not implemented on Darwin");
#else
                               "Saved local profiles / managed sessions; explicit URL scope");
#endif
    state.actions =
        json_pack("[{s:s,s:s,s:s},{s:s,s:s,s:s},{s:s,s:s,s:s}]", "id", "metadata", "name",
                  "Tab details", "description", "Metadata only; no cookie database", "id",
                  "session", "name", "Session candidates", "description",
                  "Authentication / CSRF candidates (redacted)", "id", "cookies", "name", "Cookies",
                  "description", "All cookie records in the selected scope (redacted)");
    state.profile = options->profile ? strdup(options->profile) : NULL;
    state.instance = options->instance ? strdup(options->instance) : NULL;
    state.browser = options->browser ? strdup(options->browser) : NULL;
    if (!state.browsers || !state.actions || (options->profile && !state.profile) ||
        (options->instance && !state.instance) || (options->browser && !state.browser) ||
        bs_executable_path(state.executable, sizeof state.executable) < 0) {
        bs_fail(error, BS_IO, "Cannot initialize the TUI executable or scope");
        goto no_terminal;
    }
    (void)setlocale(LC_CTYPE, "");
    state.view.color = bs_ux_color(options, STDOUT_FILENO);
    const char *nerd_font = bs_env("TUI_NERD_FONT");
    state.view.nerd_font = nerd_font && !strcmp(nerd_font, "1");
    struct termios saved, raw;
    if (tcgetattr(STDIN_FILENO, &saved)) {
        bs_fail(error, BS_IO, "Cannot read terminal mode");
        goto no_terminal;
    }
    int notification[2];
    if (!pipe_open(notification)) {
        bs_fail(error, BS_IO, "Cannot create terminal notification pipe");
        goto no_terminal;
    }
    int flags = fcntl(notification[1], F_GETFL);
    if (flags < 0 || fcntl(notification[1], F_SETFL, flags | O_NONBLOCK) < 0) {
        close(notification[0]);
        close(notification[1]);
        bs_fail(error, BS_IO, "Cannot configure terminal notifications");
        goto no_terminal;
    }
    const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGWINCH};
    struct sigaction previous[4], action = {.sa_handler = terminal_handler};
    sigemptyset(&action.sa_mask);
    size_t installed = 0;
    terminal_signal = terminal_resize = 0;
    signal_writer = notification[1];
    for (; installed < sizeof signals / sizeof signals[0]; ++installed)
        if (sigaction(signals[installed], &action, &previous[installed]))
            break;
    if (installed != sizeof signals / sizeof signals[0]) {
        bs_fail(error, BS_IO, "Cannot install terminal signal handlers");
        goto restore_signals;
    }
    raw = saved;
    raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= (tcflag_t) ~(IXON | ICRNL);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw)) {
        bs_fail(error, BS_IO, "Cannot enter terminal input mode");
        goto restore_signals;
    }
    fputs("\033[?1049h\033[?25l\033[?7l", stdout);
    if (state.profile || state.instance)
        load_tabs(&state);
    else if (state.browser) {
        state.view.screen = BS_TUI_PROFILES;
        (void)begin_job(&state, REQUEST_PROFILES, true);
    } else
        set_status(&state,
                   "Choose a browser. Existing profiles/sessions only; no browser is launched.");
    while (!state.quit) {
        if (terminal_signal) {
            state.quit_code = 128 + terminal_signal;
            break;
        }
        if (terminal_resize) {
            terminal_resize = 0;
            state.dirty = true;
        }
        update_job(&state);
        if (state.dirty)
            draw(&state);
        if (ferror(stdout)) {
            bs_fail(error, BS_IO, "Cannot draw the TUI");
            break;
        }
        struct pollfd descriptors[] = {{STDIN_FILENO, POLLIN, 0},
                                       {notification[0], POLLIN, 0},
                                       {state.job.output, POLLIN, 0},
                                       {state.job.diagnostic, POLLIN, 0}};
        int ready = poll(descriptors, 4, state.view.busy || state.input.escape ? 50 : -1);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            bs_fail(error, BS_IO, "Cannot wait for terminal input");
            break;
        }
        if (descriptors[1].revents) {
            char bytes[128];
            while (read(notification[0], bytes, sizeof bytes) > 0) {
            }
        }
        if (descriptors[0].revents & (POLLHUP | POLLERR | POLLNVAL))
            break;
        if (descriptors[0].revents & POLLIN) {
            unsigned char bytes[64];
            ssize_t count = read(STDIN_FILENO, bytes, sizeof bytes);
            if (count < 0 && errno != EINTR && errno != EAGAIN) {
                bs_fail(error, BS_IO, "Cannot read terminal input");
                break;
            }
            for (ssize_t i = 0; i < count && !state.quit; ++i)
                input_event(&state, bs_tui_input_byte(&state.input, bytes[i], bs_now()));
        }
        /* Consume queued fragments before expiring Escape, including after a
         * scheduler delay. The deadline measures silence between fragments. */
        input_event(&state, bs_tui_input_expire(&state.input, bs_now()));
    }
    /* Restore the user's terminal before bounded backend cancellation. */
    if (state.view.color)
        fputs("\033[0m", stdout);
    fputs("\033[?7h\033[?25h\033[?1049l", stdout);
    fflush(stdout);
    int restored;
    do {
        restored = tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    } while (restored < 0 && errno == EINTR);
    if (restored < 0)
        bs_fail(error, BS_IO, "Cannot restore terminal input mode");
    cancel_job(&state);
restore_signals:
    signal_writer = -1;
    while (installed) {
        --installed;
        sigaction(signals[installed], &previous[installed], NULL);
    }
    close(notification[0]);
    close(notification[1]);
no_terminal:
    clear_result(&state);
    clear_typed_url(&state);
    json_decref(state.profiles);
    json_decref(state.tabs);
    json_decref(state.browsers);
    json_decref(state.actions);
    free(state.profile);
    free(state.instance);
    free(state.browser);
    return error->code ? error->code : state.quit_code;
}
