#ifndef BSESS_TUI_H
#define BSESS_TUI_H

#include "bsess.h"

typedef enum {
    BS_TUI_BROWSERS,
    BS_TUI_PROFILES,
    BS_TUI_TABS,
    BS_TUI_ACTIONS,
    BS_TUI_RESULT,
    BS_TUI_URL
} bs_tui_screen;

typedef enum {
    BS_TUI_STATUS_READY = 0,
    BS_TUI_STATUS_BUSY,
    BS_TUI_STATUS_WARN,
    BS_TUI_STATUS_ERR
} bs_tui_status_kind;

#define BS_TUI_HELP_LINE_COUNT 13u

typedef struct {
    bs_tui_screen screen;
    json_t *records;
    size_t selected, first, result_scroll, result_column, help_scroll;
    /* Cookie results render as collapsed entries; result_expanded is 0 when
     * all are folded, otherwise the expanded cookie index + 1. */
    const json_t *result_data;
    size_t result_selected, result_expanded;
    const char *browser, *scope, *status, *result, *url_input;
    unsigned columns, lines;
    bs_tui_status_kind status_kind;
    bool color, nerd_font, busy, redacted, help;
} bs_tui_view;

/* Render only. Untrusted metadata must never be interpreted as terminal control. */
void bs_tui_render(FILE *out, const bs_tui_view *view);
/* Shared result layout metrics for scrolling and cookie navigation. */
size_t bs_tui_result_line_count(const bs_tui_view *view);
size_t bs_tui_result_width(const bs_tui_view *view);
size_t bs_tui_result_cookie_line(const bs_tui_view *view, size_t index);
/* Build the curl command for one cookie record using the CLI export format.
 * Returns a heap string, or NULL with a user-facing reason in *error. */
char *bs_tui_cookie_curl(const json_t *result, size_t index, char **error);
/* Encode an OSC 52 sequence for the terminal clipboard. Payload is base64 only. */
char *bs_tui_osc52(const char *text, size_t length, size_t *output_length);
/* Write the sequence built by bs_tui_osc52() and restore the frame state. */
void bs_tui_render_clipboard(FILE *out, const char *sequence, size_t length);
int bs_tui_run(const bs_options *options, bs_error *error);

#endif
