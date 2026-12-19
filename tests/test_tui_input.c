#include "bsess_tui_input.h"
#include <assert.h>
#include <stdio.h>

static void none(bs_tui_input_event event)
{
    assert(event.kind == BS_TUI_INPUT_NONE);
}

static void key_event(bs_tui_input_event event, unsigned char key)
{
    assert(event.kind == BS_TUI_INPUT_KEY);
    assert(event.key == key);
}

static void cursor_event(bs_tui_input_event event, unsigned char key)
{
    assert(event.kind == BS_TUI_INPUT_CURSOR);
    assert(event.key == key);
}

/* Moved from the wall-clock PTY test: each gap is 100 ms, the full sequence
 * exceeds 150 ms. Expire between fragments so missing deadline refresh fails. */
static void split_arrows_use_inter_byte_not_whole_sequence_deadline(void)
{
    const unsigned char prefixes[] = {'[', 'O'};
    const unsigned char keys[] = {'k', 'j', 'l', 'h'};
    for (unsigned p = 0; p < 2; ++p) {
        for (unsigned direction = 0; direction < 4; ++direction) {
            bs_tui_input input = {0};
            none(bs_tui_input_byte(&input, 27, 0.0));
            none(bs_tui_input_expire(&input, 0.1));
            none(bs_tui_input_byte(&input, prefixes[p], 0.1));
            none(bs_tui_input_expire(&input, 0.2));
            cursor_event(bs_tui_input_byte(&input, (unsigned char)('A' + direction), 0.2),
                         keys[direction]);
            assert(!input.escape);
            none(bs_tui_input_expire(&input, 1.0));
        }
    }
    for (unsigned char page = '5'; page <= '6'; ++page) {
        bs_tui_input input = {0};
        none(bs_tui_input_byte(&input, 27, 0.0));
        none(bs_tui_input_expire(&input, 0.1));
        none(bs_tui_input_byte(&input, '[', 0.1));
        none(bs_tui_input_expire(&input, 0.2));
        none(bs_tui_input_byte(&input, page, 0.2));
        none(bs_tui_input_expire(&input, 0.3));
        bs_tui_input_event event = bs_tui_input_byte(&input, '~', 0.3);
        assert(event.kind == (page == '5' ? BS_TUI_INPUT_PAGE_UP : BS_TUI_INPUT_PAGE_DOWN));
        assert(!input.escape);
    }
}

static void expiry_boundaries(void)
{
    for (unsigned state = 1; state <= 4; ++state) {
        bs_tui_input input = {0};
        none(bs_tui_input_byte(&input, 27, 0.0));
        if (state >= 2)
            none(bs_tui_input_byte(&input, '[', 0.0));
        if (state >= 3)
            none(bs_tui_input_byte(&input, state == 3 ? '5' : '6', 0.0));
        assert(input.escape == state);
        assert(input.deadline == 0.15);
        bs_tui_input late = input;
        none(bs_tui_input_expire(&input, 0.15 - 0.000001));
        key_event(bs_tui_input_expire(&input, 0.15), 27);
        assert(!input.escape);
        none(bs_tui_input_expire(&input, 0.16));
        key_event(bs_tui_input_byte(&input, 'B', 0.16), 'B');
        key_event(bs_tui_input_expire(&late, 0.15 + 0.000001), 27);
        assert(!late.escape);
    }
}

static void queued_fragments_precede_expiry(void)
{
    bs_tui_input input = {0};
    none(bs_tui_input_byte(&input, 27, 0.0));
    /* A delayed event loop drains queued bytes before asking for expiry. */
    none(bs_tui_input_byte(&input, '[', 0.16));
    none(bs_tui_input_expire(&input, 0.16));
    cursor_event(bs_tui_input_byte(&input, 'B', 0.32), 'j');
    none(bs_tui_input_expire(&input, 0.32));
    /* In contrast, an idle timeout followed by new input is not an arrow. */
    none(bs_tui_input_byte(&input, 27, 1.0));
    key_event(bs_tui_input_expire(&input, input.deadline), 27);
    key_event(bs_tui_input_byte(&input, '[', 1.2), '[');
    key_event(bs_tui_input_byte(&input, 'B', 1.2), 'B');
}

static void ordinary_invalid_reset_and_batch(void)
{
    bs_tui_input input = {0};
    for (unsigned value = 0; value < 128; ++value)
        if (value != 27)
            key_event(bs_tui_input_byte(&input, (unsigned char)value, 0.0), (unsigned char)value);
    for (unsigned state = 1; state <= 4; ++state) {
        input = (bs_tui_input){.escape = state, .deadline = 0.15};
        key_event(bs_tui_input_byte(&input, '!', 0.1), '!');
        assert(!input.escape);
        key_event(bs_tui_input_byte(&input, '~', 0.1), '~');
        input = (bs_tui_input){.escape = state, .deadline = 0.15};
        none(bs_tui_input_byte(&input, 27, 0.1));
        assert(input.escape == 1);
        none(bs_tui_input_expire(&input, 0.2));
        key_event(bs_tui_input_expire(&input, input.deadline), 27);
    }
    /* Multiple sequences and ordinary keys from one read, all at one instant. */
    const unsigned char bytes[] = {'j', 27, '[', 'A', 27, 'O', 'C', 27, '[', '6', '~', 'q'};
    const bs_tui_input_event expected[] = {{BS_TUI_INPUT_KEY, 'j'},
                                           {0},
                                           {0},
                                           {BS_TUI_INPUT_CURSOR, 'k'},
                                           {0},
                                           {0},
                                           {BS_TUI_INPUT_CURSOR, 'l'},
                                           {0},
                                           {0},
                                           {0},
                                           {BS_TUI_INPUT_PAGE_DOWN, 0},
                                           {BS_TUI_INPUT_KEY, 'q'}};
    for (unsigned i = 0; i < sizeof bytes; ++i) {
        bs_tui_input_event event = bs_tui_input_byte(&input, bytes[i], 2.0);
        assert(event.kind == expected[i].kind);
        if (event.kind == BS_TUI_INPUT_KEY || event.kind == BS_TUI_INPUT_CURSOR)
            assert(event.key == expected[i].key);
    }
    assert(!input.escape);
}

int main(void)
{
    split_arrows_use_inter_byte_not_whole_sequence_deadline();
    expiry_boundaries();
    queued_fragments_precede_expiry();
    ordinary_invalid_reset_and_batch();
    puts("tui input: deterministic inter-byte deadlines, expiry, queued input and events passed");
    return 0;
}
