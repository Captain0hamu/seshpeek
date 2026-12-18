#ifndef BSESS_WS_H
#define BSESS_WS_H

#include "bsess.h"

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>

/* Minimal RFC 6455 client for managed loopback endpoints.
 * 4 MiB application-message limit; client frames are always masked. */
#define BS_WS_LIMIT (4u * 1024u * 1024u)

typedef struct {
    int fd;
    double deadline;
    const volatile sig_atomic_t *cancelled;
} bs_ws;

void bs_ws_init(bs_ws *ws);
void bs_ws_close(bs_ws *ws);
bool bs_ws_connect(bs_ws *ws, const char *url, const volatile sig_atomic_t *cancelled,
                   double deadline, bs_error *e);
bool bs_ws_send(bs_ws *ws, unsigned opcode, const void *payload, size_t size, bs_error *e);
json_t *bs_ws_read_json(bs_ws *ws, bs_error *e);
/* In-memory decoder for deterministic tests and fuzzing; never touches sockets. */
json_t *bs_ws_fuzz_decode(const unsigned char *data, size_t size, bs_error *e);

#endif
