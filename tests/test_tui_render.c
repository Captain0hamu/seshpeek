#define _XOPEN_SOURCE 700
#include "bsess_tui.h"
#include <assert.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static char *render(bs_tui_view *view)
{
    char *output = NULL;
    size_t size = 0;
    FILE *stream = open_memstream(&output, &size);
    assert(stream);
    bs_tui_render(stream, view);
    assert(fclose(stream) == 0);
    assert(size < 1024 * 1024);
    return output;
}

/* Check every printable run in terminal cells, accepting only renderer-owned CSI. */
static void bounded(const char *s, unsigned columns, unsigned rows, bool color)
{
    unsigned cells = 0;
    mbstate_t state = {0};
    while (*s) {
        if (*s == '\033') {
            if (s[1] == ']' && !strncmp(s, "\033]52;c;", 7)) {
                /* OSC 52 clipboard: comma-free base64 until BEL, then frame state. */
                const char *payload = s + 7;
                const char *end = strchr(payload, '\a');
                assert(end && end > payload);
                for (const char *p = payload; p < end; ++p)
                    assert((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                           (*p >= '0' && *p <= '9') || *p == '+' || *p == '/' || *p == '=');
                assert(!strncmp(end + 1, "\033[?25l\033[?7l", 13));
                s = end + 1 + 13;
                continue;
            }
            assert(s[1] == '[');
            s += 2;
            const char *arguments = s;
            while ((*s >= '0' && *s <= '9') || *s == ';')
                ++s;
            assert(*s == 'H' || *s == 'J' || (color && *s == 'm'));
            if (*s == 'H') {
                if (s != arguments) {
                    unsigned row = 0, column = 0;
                    assert(sscanf(arguments, "%u;%u", &row, &column) == 2);
                    assert(row >= 1 && row <= rows && column == 1);
                }
                cells = 0;
            }
            ++s;
            continue;
        }
        wchar_t wc;
        size_t n = mbrtowc(&wc, s, MB_CUR_MAX, &state);
        assert(n != (size_t)-1 && n != (size_t)-2 && n != 0);
        int width = wcwidth(wc);
        assert(width >= 0);
        cells += (unsigned)width;
        assert(cells < columns);
        s += n;
    }
}

static char *strip_sgr(const char *s)
{
    char *out = malloc(strlen(s) + 1);
    assert(out);
    size_t n = 0;
    while (*s) {
        if (*s == '\033') {
            const char *start = s;
            assert(s[1] == '[');
            s += 2;
            while (*s && !(*s >= '@' && *s <= '~'))
                ++s;
            assert(*s);
            if (*s != 'm') {
                size_t length = (size_t)(s + 1 - start);
                memcpy(out + n, start, length);
                n += length;
            }
            ++s;
            continue;
        }
        out[n++] = *s++;
    }
    out[n] = '\0';
    return out;
}

static void palette(void)
{
    bs_tui_view view = {
        .screen = BS_TUI_RESULT,
        .columns = 80,
        .lines = 24,
        .redacted = true,
        .color = true,
        .result = "{\n  \"key\": \"synthetic\",\n  \"value\": \"[redacted]\",\n"
                  "  \"url\": \"https://example.test/\",\n  \"count\": 2,\n"
                  "  \"flag\": true\n}\n"};
    char *colored = render(&view);
    char *plain = strip_sgr(colored);
    view.color = false;
    char *mono = render(&view);
    assert(!strcmp(plain, mono));
    assert(strstr(colored, "\033[0;1;38;5;81m\"key\""));
    assert(strstr(colored, "\033[0;38;5;252m\"synthetic\""));
    assert(strstr(colored, "\033[0;1;38;5;221m\"[redacted]\""));
    assert(strstr(colored, "\033[0;38;5;114m\"https://example.test/\""));
    assert(strstr(colored, "\033[0;38;5;177m2"));
    assert(strstr(colored, "\033[0;38;5;141mtrue"));
    assert(strstr(colored, "\033[0;1;38;5;221mResult [REDACTED]"));
    assert(strstr(colored, "\033[0;38;5;114mReady"));
    assert(strstr(colored, "\033[0;1;38;5;177m[ /<>\\ ]  "));
    assert(strstr(colored, "\033[0;38;5;141mSCOPE FIRST / INSPECT / EXTRACT"));
    assert(strstr(colored, "\033[0;1;38;5;81m  5/5 Result"));
    bounded(colored, 80, 24, true);
    free(plain);
    free(mono);
    free(colored);

    view.color = true;
    view.redacted = false;
    colored = render(&view);
    assert(strstr(colored, "\033[0;1;38;5;203mResult [VALUES VISIBLE]"));
    bounded(colored, 80, 24, true);
    free(colored);

    view.busy = true;
    view.result = NULL;
    colored = render(&view);
    assert(strstr(colored, "\033[0;1;38;5;221mWorking | "));
    assert(strstr(colored, "\033[0;1;38;5;221m  [working...]"));
    assert(strstr(colored, "Loading result..."));
    assert(!strstr(colored, "Use e to choose"));
    bounded(colored, 80, 24, true);
    free(colored);

    view.busy = false;
    view.result = "{\n  \"key\": \"synthetic\",\n  \"value\": \"[redacted]\",\n"
                  "  \"url\": \"https://example.test/\",\n  \"count\": 2,\n"
                  "  \"flag\": true\n}\n";
    view.color = true;
    view.screen = BS_TUI_URL;
    view.url_input = "https://example.test/path";
    colored = render(&view);
    assert(strstr(colored, "\033[0;1;38;5;81mURL> "));
    assert(strstr(colored, "\033[0;38;5;114mhttps://example.test/path"));
    assert(strstr(colored, "\033[0;1;38;5;81m  3/5 URL"));
    bounded(colored, 80, 24, true);
    free(colored);
    view.screen = BS_TUI_TABS;
    view.help = true;
    colored = render(&view);
    assert(strstr(colored, "\033[0;1;38;5;81mh"));
    assert(strstr(colored, "\033[0;1;38;5;81mh / Left"));
    assert(strstr(colored, "\033[0;38;5;252mBack (discard extracted values)"));
    assert(strstr(colored, "\033[0;2;38;5;245m            "));
    assert(strstr(colored, "\033[0;1;38;5;221mValues are redacted until explicitly requested."));
    assert(strstr(colored, "\033[0;2;38;5;245mSelected row is highlighted; dim text is secondary metadata."));
    assert(strstr(colored, "warning yellow"));
    bounded(colored, 80, 24, true);
    free(colored);

    view.help = true;
    view.help_scroll = 5;
    colored = render(&view);
    {
        char *help_plain = strip_sgr(colored);
        assert(strstr(help_plain, "s session | c cookies | v values (result only)"));
        assert(strstr(help_plain, "y copy curl"));
        assert(strstr(help_plain, "[redacted] stays [redacted]"));
        assert(strstr(help_plain, "Colors: ref magenta"));
        free(help_plain);
    }
    bounded(colored, 80, 24, true);
    free(colored);
    view.help_scroll = 6;
    colored = render(&view);
    assert(strstr(colored, "\033[0;1;38;5;221my copy curl"));
    bounded(colored, 80, 24, true);
    free(colored);
    view.help_scroll = 0;
    view.help = false;
    view.help_scroll = 0;

    view.screen = BS_TUI_RESULT;
    view.status_kind = BS_TUI_STATUS_ERR;
    view.status = "Error sample";
    colored = render(&view);
    assert(strstr(colored, "\033[0;1;38;5;203mError sample"));
    free(colored);
    view.status_kind = BS_TUI_STATUS_WARN;
    colored = render(&view);
    assert(strstr(colored, "\033[0;1;38;5;221mError sample"));
    free(colored);
    view.status_kind = BS_TUI_STATUS_READY;
    view.status = "Ready";

    view.screen = BS_TUI_RESULT;
    view.result = "{\n  \"title\": \"prefix Long title\",\n  \"count\": 42\n}\n";
    view.result_column = 19;
    colored = render(&view);
    assert(strstr(colored, "\033[0;1;38;5;255mLong title\""));
    bounded(colored, 80, 24, true);
    free(colored);
    view.result_column = 0;
}

static void menus(void)
{
    json_error_t error;
    json_t *browsers = json_loads(
        "[{\"id\":\"firefox\",\"name\":\"Firefox\",\"description\":\"Saved profiles\"},"
        "{\"id\":\"chrome\",\"name\":\"Google Chrome\",\"description\":\"Unavailable on this target\"}]",
        0, &error);
    json_t *actions = json_loads(
        "[{\"id\":\"metadata\",\"name\":\"Tab details\",\"description\":\"Metadata only\"},"
        "{\"id\":\"session\",\"name\":\"Session candidates\",\"description\":\"Redacted extraction\"},"
        "{\"id\":\"cookies\",\"name\":\"Cookies\",\"description\":\"Selected scope only\"}]",
        0, &error);
    assert(browsers && actions);
    bs_tui_view view = {.screen = BS_TUI_BROWSERS, .records = browsers,
                        .columns = 80, .lines = 24, .redacted = true};
    char *s = render(&view);
    assert(strstr(s, "Choose a browser"));
    assert(strstr(s, "> firefox | Firefox | Saved profiles"));
    assert(strstr(s, "chrome | Google Chrome | Unavailable on this target"));
    assert(strstr(s, "u URL | b browser | e items | s session | c cookies | r refresh"));
    assert(strstr(s, "h back | j/k move | l/Enter select | ? help | q quit"));
    bounded(s, 80, 24, false);
    free(s);
    view.screen = BS_TUI_ACTIONS;
    view.records = actions;
    view.selected = 1;
    s = render(&view);
    assert(strstr(s, "Choose extraction item"));
    assert(strstr(s, "  metadata | Tab details | Metadata only"));
    assert(strstr(s, "> session | Session candidates | Redacted extraction"));
    assert(strstr(s, "  cookies | Cookies | Selected scope only"));
    bounded(s, 80, 24, false);
    free(s);
    assert(json_object_set_new(json_array_get(actions, 0), "description",
                               json_string("\033]52;c;synthetic\a\xe2\x80\xae")) == 0);
    s = render(&view);
    assert(strstr(s, "\\x1b]52;c;synthetic\\x07\\u202e"));
    assert(!strstr(s, "\033]52"));
    bounded(s, 80, 24, false);
    free(s);
    view.help = true;
    view.lines = 16;
    s = render(&view);
    assert(strstr(s, "b browser (clear scope/values) | e extraction items"));
    assert(strstr(s, "r refresh | ? close help | q quit"));
    bounded(s, 80, 16, false);
    free(s);
    json_decref(actions);
    json_decref(browsers);
}

static void horizontal_results(void)
{
    char result[10001];
    memset(result, 'x', sizeof result - 1);
    memcpy(result, "{\"value\":\"", 10);
    memcpy(result + sizeof result - 7, "TAIL\"}", 6);
    result[sizeof result - 1] = '\0';
    bs_tui_view view = {.screen = BS_TUI_RESULT, .result = result,
                        .columns = 80, .lines = 16, .redacted = true};
    char *s = render(&view);
    assert(!strstr(s, "TAIL"));
    assert(strstr(s, "[/] horizontal | 0 reset"));
    bounded(s, 80, 16, false);
    free(s);
    view.result_column = sizeof result - 7;
    s = render(&view);
    assert(strstr(s, "\033[7;1H< TAIL\"}"));
    bounded(s, 80, 16, false);
    free(s);
    view.result_column = 0;
    s = render(&view);
    assert(!strstr(s, "TAIL"));
    bounded(s, 80, 16, false);
    free(s);

    view.result = "A\xc2\x9b\033[99H\xe2\x80\xae";
    for (size_t column = 0; column <= strlen(view.result); ++column) {
        view.result_column = column;
        s = render(&view);
        assert(!strstr(s, "\033[99H"));
        if (column == 2)
            assert(strstr(s, "< \\x9b\\x1b[99H\\u202e"));
        bounded(s, 80, 16, false);
        free(s);
    }
    view.result_column = (size_t)-1;
    const char *const empty_cases[] = {NULL, "", "\n", "short\nlonger\n"};
    for (size_t i = 0; i < sizeof empty_cases / sizeof empty_cases[0]; ++i) {
        view.result = empty_cases[i];
        s = render(&view);
        bounded(s, 80, 16, false);
        free(s);
    }
    view.help = true;
    s = render(&view);
    assert(strstr(s, "[/] horizontal | 0 reset (result only)"));
    assert(strstr(s, "h / Left") && strstr(s, "l / Right / Enter"));
    assert(strstr(s, "b browser (clear scope/values) | e extraction items"));
    assert(strstr(s, "? close help | q quit"));
    bounded(s, 80, 16, false);
    free(s);
}

static void cookie_results(void)
{
    json_error_t error;
    json_t *data = json_loads(
        "{\"url\":\"https://example.test/app\",\"schema_version\":1,"
        "\"cookies\":["
        "{\"name\":\"sessionid\",\"value\":\"[redacted]\",\"domain\":\".example.test\","
        "\"path\":\"/\",\"secure\":true,\"http_only\":true,\"applicability\":\"unknown\"},"
        "{\"name\":\"theme\",\"value\":\"0123456789TAIL\",\"domain\":\"example.test\","
        "\"path\":\"/app\",\"secure\":false}"
        "]}",
        9, &error);
    assert(data);
    bs_tui_view view = {.screen = BS_TUI_RESULT,
                        .columns = 80,
                        .lines = 24,
                        .redacted = true,
                        .result_data = data};
    char *plain = render(&view);
    assert(strstr(plain, "> { \"name\": \"sessionid\", \"domain\": \".example.test\", "
                         "\"path\": \"/\" }"));
    assert(strstr(plain, "    { \"name\": \"theme\", \"domain\": \"example.test\", "
                         "\"path\": \"/app\" }"));
    assert(strstr(plain, "  \"cookies\": ["));
    assert(strstr(plain, "  \"schema_version\": 1"));
    assert(!strstr(plain, "\"value\""));
    assert(!strstr(plain, "\"secure\""));
    assert(!strstr(plain, "\"applicability\""));
    assert(!strstr(plain, "0123456789TAIL"));
    assert(strstr(plain, "5/5 Result"));
    bounded(plain, 80, 24, false);
    assert(bs_tui_result_line_count(&view) == 8);
    assert(bs_tui_result_cookie_line(&view, 0) == 2);
    assert(bs_tui_result_cookie_line(&view, 1) == 3);
    free(plain);

    view.color = true;
    char *colored = render(&view);
    assert(strstr(colored, "\033[1;38;5;141;48;5;53m  "));
    assert(strstr(colored, "\033[0;1;38;5;255;48;5;53m\"sessionid\""));
    assert(strstr(colored, "\033[0;38;5;114;48;5;53m\".example.test\""));
    {
        char *stripped = strip_sgr(colored);
        view.color = false;
        char *mono = render(&view);
        assert(!strcmp(stripped, mono));
        free(stripped);
        free(mono);
    }
    bounded(colored, 80, 24, true);
    free(colored);

    view.color = false;
    view.result_selected = 1;
    plain = render(&view);
    assert(strstr(plain, "    { \"name\": \"sessionid\""));
    assert(strstr(plain, "  > { \"name\": \"theme\""));
    bounded(plain, 80, 24, false);
    free(plain);

    view.result_selected = 0;
    view.result_expanded = 1;
    plain = render(&view);
    assert(strstr(plain, "  > { \"name\": \"sessionid\", \"domain\": \".example.test\", "
                         "\"path\": \"/\","));
    assert(strstr(plain, "\"applicability\": \"unknown\""));
    assert(strstr(plain, "\"http_only\": true"));
    assert(strstr(plain, "\"secure\": true"));
    assert(strstr(plain, "\"value\": \"[redacted]\""));
    assert(strstr(plain, "    { \"name\": \"theme\""));
    assert(!strstr(plain, "0123456789TAIL"));
    assert(strstr(plain, "      \"value\": \"[redacted]\""));
    assert(bs_tui_result_line_count(&view) == 13);
    assert(bs_tui_result_cookie_line(&view, 1) == 8);
    bounded(plain, 80, 24, false);
    free(plain);

    view.result_expanded = 2;
    plain = render(&view);
    assert(strstr(plain, "  > { \"name\": \"sessionid\""));
    assert(strstr(plain, "    { \"name\": \"theme\", \"domain\": \"example.test\", "
                         "\"path\": \"/app\","));
    assert(strstr(plain, "\"value\": \"0123456789TAIL\""));
    assert(strstr(plain, "\"secure\": false"));
    assert(!strstr(plain, "\"applicability\""));
    bounded(plain, 80, 24, false);
    free(plain);

    size_t width = bs_tui_result_width(&view);
    assert(width > 60);
    view.result_column = 26;
    plain = render(&view);
    assert(strstr(plain, "< "));
    assert(strstr(plain, "TAIL\""));
    bounded(plain, 80, 24, false);
    free(plain);
    view.result_column = 0;

    view.result_expanded = 0;
    view.result_selected = 1;
    view.result_scroll = 2;
    plain = render(&view);
    assert(strstr(plain, "\033[7;1H    { \"name\": \"sessionid\""));
    assert(strstr(plain, "\033[8;1H  > { \"name\": \"theme\""));
    bounded(plain, 80, 24, false);
    free(plain);

    view.result_scroll = 0;
    view.result_selected = 0;
    view.result_data = json_loads("{\"cookies\":[],\"schema_version\":1}", 0, &error);
    assert(view.result_data);
    plain = render(&view);
    assert(strstr(plain, "  \"cookies\": [],"));
    assert(!strstr(plain, "> {"));
    bounded(plain, 80, 24, false);
    free(plain);
    json_decref((json_t *)view.result_data);

    view.result_data = json_loads(
        "{\"cookies\":[{\"name\":\"\\u001b[99H\",\"domain\":\"example.test\","
        "\"path\":\"/\",\"value\":\"[redacted]\"}]}",
        0, &error);
    assert(view.result_data);
    view.result_expanded = 1;
    plain = render(&view);
    assert(strstr(plain, "\\u001B[99H"));
    assert(!strstr(plain, "\x1b[99H"));
    bounded(plain, 80, 24, false);
    free(plain);
    json_decref((json_t *)view.result_data);
    json_decref(data);
}

static void decode_base64(const char *input, size_t length, char *output)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t used = 0;
    for (size_t i = 0; i + 3 < length; i += 4) {
        unsigned value = 0;
        for (size_t j = 0; j < 4; ++j) {
            char c = input[i + j];
            const char *found = c == '=' ? NULL : strchr(alphabet, c);
            if (c != '=')
                assert(found);
            value = (value << 6) | (found ? (unsigned)(found - alphabet) : 0);
        }
        output[used++] = (char)((value >> 16) & 0xff);
        if (input[i + 2] != '=')
            output[used++] = (char)((value >> 8) & 0xff);
        if (input[i + 3] != '=')
            output[used++] = (char)(value & 0xff);
    }
    output[used] = '\0';
}

static void clipboard_actions(void)
{
    json_error_t error;
    json_t *data = json_loads(
        "{\"url\":\"https://example.test/app\",\"schema_version\":1,"
        "\"cookies\":["
        "{\"name\":\"sessionid\",\"value\":\"TEST-SESSION-ONLY\",\"domain\":\"example.test\","
        "\"path\":\"/\",\"secure\":true},"
        "{\"name\":\"quote'name\",\"value\":\"it's a value\",\"domain\":\"example.test\","
        "\"path\":\"/\",\"secure\":false}"
        "]}",
        0, &error);
    assert(data);
    char *failure = NULL;
    char *curl = bs_tui_cookie_curl(data, 0, &failure);
    assert(curl && !failure);
    assert(!strcmp(curl, "curl -b 'sessionid=TEST-SESSION-ONLY' "
                         "'https://example.test/app'\n"));
    size_t sequence_length = 0;
    char *sequence = bs_tui_osc52(curl, strlen(curl), &sequence_length);
    assert(sequence && sequence_length > 8);
    assert(strncmp(sequence, "\033]52;c;", 7) == 0);
    assert(sequence[sequence_length - 1] == '\a');
    assert(sequence_length == strlen(sequence));
    char *decoded = malloc(sequence_length);
    assert(decoded);
    decode_base64(sequence + 7, sequence_length - 8, decoded);
    assert(!strcmp(decoded, curl));
    free(decoded);
    for (const char *p = sequence; *p; ++p)
        assert(*p == '\033' || *p == '\a' || (*p >= 0x20 && *p < 0x7f));
    {
        char *output = NULL;
        size_t size = 0;
        FILE *stream = open_memstream(&output, &size);
        assert(stream);
        bs_tui_render_clipboard(stream, sequence, sequence_length);
        assert(fclose(stream) == 0);
        assert(size == sequence_length + strlen("\033[?25l\033[?7l"));
        assert(memcmp(output, sequence, sequence_length) == 0);
        assert(!strcmp(output + sequence_length, "\033[?25l\033[?7l"));
        free(output);
    }
    free(sequence);
    free(curl);

    failure = NULL;
    curl = bs_tui_cookie_curl(data, 1, &failure);
    assert(curl && !failure);
    assert(!strcmp(curl, "curl -b 'quote'\\''name=it'\\''s a value' "
                         "'https://example.test/app'\n"));
    free(curl);
    failure = NULL;

    /* Terminal controls in metadata never reach the clipboard unescaped. */
    json_t *unsafe = json_loads(
        "{\"url\":\"https://example.test/app\",\"cookies\":["
        "{\"name\":\"sessionid\",\"value\":\"TEST\\u001b]52;c;INJECT\\u0007\"}]}",
        0, &error);
    assert(unsafe);
    curl = bs_tui_cookie_curl(unsafe, 0, &failure);
    assert(curl && !failure);
    sequence = bs_tui_osc52(curl, strlen(curl), &sequence_length);
    assert(sequence);
    for (const char *p = sequence; *p; ++p)
        assert(*p == '\033' || *p == '\a' || (*p >= 0x20 && *p < 0x7f));
    free(sequence);
    free(curl);
    failure = NULL;
    json_decref(unsafe);

    curl = bs_tui_cookie_curl(data, 2, &failure);
    assert(curl == NULL && failure && *failure);
    free(failure);
    failure = NULL;
    json_t *empty = json_loads("{\"url\":\"https://example.test/\",\"cookies\":[]}", 0, &error);
    assert(empty);
    assert(bs_tui_cookie_curl(empty, 0, &failure) == NULL && failure && *failure);
    free(failure);
    failure = NULL;
    json_decref(empty);
    json_t *no_cookies = json_loads("{\"url\":\"https://example.test/\",\"sessions\":[]}", 0,
                                    &error);
    assert(no_cookies);
    assert(bs_tui_cookie_curl(no_cookies, 0, &failure) == NULL && failure && *failure);
    free(failure);
    failure = NULL;
    json_decref(no_cookies);
    json_t *no_url = json_loads("{\"cookies\":[{\"name\":\"sessionid\",\"value\":\"x\"}]}", 0,
                                &error);
    assert(no_url);
    assert(bs_tui_cookie_curl(no_url, 0, &failure) == NULL && failure && *failure);
    free(failure);
    failure = NULL;
    json_decref(no_url);
    json_t *bad_record = json_loads(
        "{\"url\":\"https://example.test/\",\"cookies\":["
        "{\"name\":\"sessionid\",\"value\":\"line\\nvalue\"}]}",
        0, &error);
    assert(bad_record);
    assert(bs_tui_cookie_curl(bad_record, 0, &failure) == NULL && failure && *failure);
    free(failure);
    failure = NULL;
    json_decref(bad_record);

    sequence = bs_tui_osc52("", 0, &sequence_length);
    assert(sequence && !strcmp(sequence, "\033]52;c;\a") && sequence_length == 8);
    free(sequence);
    char *empty_sequence = bs_tui_osc52(NULL, 0, &sequence_length);
    assert(empty_sequence && !strcmp(empty_sequence, "\033]52;c;\a"));
    free(empty_sequence);

    /* Redacted results keep the marker in the copied command; no synthetic secret. */
    json_t *redacted = json_loads(
        "{\"url\":\"https://example.test/app\",\"cookies\":["
        "{\"name\":\"sessionid\",\"value\":\"[redacted]\"}]}",
        0, &error);
    assert(redacted);
    curl = bs_tui_cookie_curl(redacted, 0, &failure);
    assert(curl && !failure);
    assert(strstr(curl, "sessionid=[redacted]"));
    free(curl);
    json_decref(redacted);

    bs_tui_view view = {.screen = BS_TUI_RESULT,
                        .columns = 80,
                        .lines = 24,
                        .redacted = true,
                        .result_data = data};
    char *plain = render(&view);
    assert(strstr(plain, "[/] horizontal | 0 reset | b browser | e items | u URL | v values | y curl"));
    bounded(plain, 80, 24, false);
    free(plain);
    json_decref(data);
}

static void url_input(void)
{
    bs_tui_view view = {.screen = BS_TUI_URL, .columns = 80, .lines = 24,
                        .url_input = "https://example.test/\033[99H\a\xe2\x80\xae\xff"};
    char *s = render(&view);
    assert(strstr(s, "Enter URL scope") && strstr(s, "URL> https://example.test/"));
    assert(strstr(s, "\\x1b[99H\\x07\\u202e\\xff"));
    assert(!strstr(s, "\033[99H"));
    assert(strstr(s, "Esc cancel") && strstr(s, "Ctrl-U clear"));
    bounded(s, 80, 24, false);
    free(s);
    char long_url[4097];
    memset(long_url, 'x', sizeof long_url - 1);
    long_url[4096] = 0;
    view.url_input = long_url;
    for (unsigned columns = 3; columns <= 300; ++columns) {
        view.columns = columns;
        s = render(&view);
        bounded(s, columns, 24, false);
        free(s);
    }
}

int main(void)
{
    assert(setlocale(LC_ALL, "C.UTF-8") || setlocale(LC_ALL, "en_US.UTF-8"));
    palette();
    menus();
    horizontal_results();
    cookie_results();
    clipboard_actions();
    url_input();
    json_t *records = json_array();
    assert(records);
    for (unsigned i = 0; i < 200; ++i) {
        json_t *record = json_pack("{s:i,s:s,s:s,s:s,s:s,s:s}", "id", (int)i, "name", "Synthetic",
                                   "path", "/synthetic/profile", "title", "Title", "url",
                                   "https://example.test/", "context", "default");
        assert(record && json_array_append_new(records, record) == 0);
    }
    bs_tui_view view = {.screen = BS_TUI_PROFILES,
                        .records = records,
                        .columns = 80,
                        .lines = 24,
                        .browser = "firefox",
                        .scope = "Synthetic",
                        .status = "Ready",
                        .redacted = true};
    char *s = render(&view);
    assert(strstr(s, "Profiles / managed instances"));
    assert(strstr(s, "> 0 | Synthetic | /synthetic/profile"));
    assert(!strstr(s, "14 | Synthetic"));
    assert(strstr(s, "? help") && !strstr(s, "h help"));
    bounded(s, 80, 24, false);
    free(s);
    assert(json_object_set_new(json_array_get(records, 0), "description",
                               json_string("Not a profile path")) == 0);
    s = render(&view);
    assert(strstr(s, "> 0 | Synthetic | /synthetic/profile"));
    assert(!strstr(s, "Not a profile path"));
    bounded(s, 80, 24, false);
    free(s);

    view.screen = BS_TUI_TABS;
    view.first = 50;
    view.selected = 51;
    view.color = true;
    s = render(&view);
    {
        char *plain = strip_sgr(s);
        assert(strstr(plain, "> 51 | default | Title | https://example.test/"));
        assert(strstr(plain, "> 51"));
        assert(!strstr(plain, "> 0 | default"));
        free(plain);
    }
    assert(strstr(s, "\033[1;38;5;141;48;5;53m> "));
    assert(strstr(s, "\033[0;1;38;5;213;48;5;53m51"));
    assert(strstr(s, "\033[0;1;38;5;255;48;5;53mTitle"));
    assert(strstr(s, "\033[0;38;5;114;48;5;53mhttps://example.test/"));
    assert(strstr(s, "\033[0;1;38;5;213m50"));
    bounded(s, 80, 24, true);
    free(s);

    view.color = false;
    view.screen = BS_TUI_RESULT;
    view.result = "{\n  \"key\": \"synthetic\"\n}\n";
    view.result_scroll = 1;
    s = render(&view);
    assert(strstr(s, "\033[7;1H  \"key\": \"synthetic\"\033[8;1H}"));
    assert(!strstr(s, "synthetic\"~"));
    bounded(s, 80, 24, false);
    free(s);

    view.result_scroll = 0;
    view.result = "\033]52;c;INJECT\a\r\t\xc2\x9b\xe2\x80\xae\xff";
    view.browser = "\033[31m";
    view.scope = "\xe2\x81\xa6";
    view.status = "\xff\033[99H";
    s = render(&view);
    assert(strstr(s, "\\x1b]52;c;INJECT\\x07\\x0d\\x09\\x9b\\u202e\\xff"));
    assert(strstr(s, "\\u2066") && strstr(s, "\\x1b[31m"));
    assert(!strstr(s, "\033]52") && !strstr(s, "\033[99H"));
    bounded(s, 80, 24, false);
    free(s);

    char wide[16384];
    size_t offset = 0;
    for (unsigned i = 0; i < 2000; ++i) {
        memcpy(wide + offset, "\xe7\x95\x8c\xcc\x81", 5);
        offset += 5;
    }
    wide[offset] = '\0';
    view.result = wide;
    view.scope = wide;
    view.status = wide;
    for (unsigned columns = 3; columns <= 300; ++columns) {
        view.columns = columns;
        view.lines = columns < 60 ? 5 : 16;
        s = render(&view);
        assert(strstr(s, "q"));
        bounded(s, columns, view.lines, false);
        free(s);
    }
    view.columns = 80;
    view.lines = 24;
    view.help = true;
    s = render(&view);
    assert(strstr(s, "h / Left") && strstr(s, "l / Right / Enter"));
    assert(strstr(s, "? close help | q quit"));
    bounded(s, 80, 24, false);
    free(s);
    view.help = false;
    view.nerd_font = true;
    s = render(&view);
    assert(strstr(s, "\xef\x81\xae"));
    bounded(s, 80, 24, false);
    free(s);
    view.nerd_font = false;
    view.busy = true;
    view.screen = BS_TUI_PROFILES;
    json_t *record = json_array_get(records, 0);
    assert(json_object_set_new(record, "name", json_string("\033[99H\xe2\x80\xae")) == 0);
    view.first = 0;
    s = render(&view);
    assert(strstr(s, "\\x1b[99H\\u202e"));
    assert(strstr(s, "[working...]") && strstr(s, "Working | "));
    bounded(s, 80, 24, false);
    free(s);
    assert(setlocale(LC_ALL, "C"));
    view.screen = BS_TUI_RESULT;
    s = render(&view);
    assert(strstr(s, "\\u754c\\u0301"));
    assert(!strstr(s, "\xe7\x95\x8c") && !strstr(s, "\xcc\x81"));
    bounded(s, 80, 24, false);
    free(s);
    view.columns = 1000;
    view.lines = 1000;
    s = render(&view);
    bounded(s, 300, 120, false);
    free(s);
    view.columns = 1;
    view.lines = 1;
    s = render(&view);
    assert(!strcmp(s, "\033[H\033[2Jq"));
    free(s);
    json_decref(records);
    puts("tui renderer: synthetic escaping, viewport, color and Unicode checks passed");
    return 0;
}
