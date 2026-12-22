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

#define BS_TUI_HELP_LINE_COUNT 11u

typedef struct {
    bs_tui_screen screen;
    json_t *records;
    size_t selected, first, result_scroll, result_column, help_scroll;
    const char *browser, *scope, *status, *result, *url_input;
    unsigned columns, lines;
    bs_tui_status_kind status_kind;
    bool color, nerd_font, busy, redacted, help;
} bs_tui_view;

/* Render only. Untrusted metadata must never be interpreted as terminal control. */
void bs_tui_render(FILE *out, const bs_tui_view *view);
int bs_tui_run(const bs_options *options, bs_error *error);

#endif
