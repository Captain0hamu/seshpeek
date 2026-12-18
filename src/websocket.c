#include "bsess_ws.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static bool random_bytes(unsigned char *data, size_t size)
{
    return size <= INT_MAX && RAND_bytes(data, (int)size) == 1;
}

void bs_ws_init(bs_ws *ws)
{
    if (ws) {
        ws->fd = -1;
        ws->deadline = 0;
        ws->cancelled = NULL;
    }
}

void bs_ws_close(bs_ws *ws)
{
    if (!ws)
        return;
    if (ws->fd >= 0)
        close(ws->fd);
    bs_ws_init(ws);
}

static bool interrupted(const bs_ws *ws)
{
    return ws->cancelled && *ws->cancelled;
}

static bool wait_socket(bs_ws *ws, short events, const char *timeout_message, bs_error *e)
{
    for (;;) {
        if (interrupted(ws)) {
            bs_fail(e, BS_BUSY, "Live operation interrupted");
            return false;
        }
        double left = ws->deadline - bs_now();
        if (left <= 0) {
            bs_fail(e, BS_BUSY, "%s", timeout_message);
            return false;
        }
        int ms = left > 0.2 ? 200 : (int)(left * 1000.0) + 1;
        struct pollfd p = {.fd = ws->fd, .events = events};
        int n = poll(&p, 1, ms);
        if (n > 0) {
            if (p.revents & events)
                return true;
            if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                bs_fail(e, BS_PROTOCOL, "Managed WebSocket connection closed");
                return false;
            }
        } else if (n < 0 && errno != EINTR) {
            bs_fail(e, BS_IO, "Live socket polling failed");
            return false;
        }
    }
}

static bool send_all(bs_ws *ws, const unsigned char *data, size_t size, bs_error *e)
{
    size_t sent = 0;
    while (sent < size) {
        if (!wait_socket(ws, POLLOUT, "WebSocket send timed out", e))
            return false;
        ssize_t n = send(ws->fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0) {
            bs_fail(e, BS_PROTOCOL, "Managed WebSocket send failed");
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool recv_exact(bs_ws *ws, unsigned char *data, size_t size, bs_error *e)
{
    size_t got = 0;
    while (got < size) {
        if (!wait_socket(ws, POLLIN, "WebSocket receive interrupted or timed out", e))
            return false;
        ssize_t n = recv(ws->fd, data + got, size - got, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n == 0) {
            bs_fail(e, BS_PROTOCOL, "Managed WebSocket closed");
            return false;
        }
        if (n < 0) {
            bs_fail(e, BS_PROTOCOL, "Managed WebSocket receive failed");
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

static bool parse_url(const char *url, unsigned *port, const char **path)
{
    const char *prefix = "ws://127.0.0.1:";
    if (!url || strncmp(url, prefix, strlen(prefix)))
        return false;
    const char *p = url + strlen(prefix);
    if (*p < '1' || *p > '9')
        return false;
    char *end;
    unsigned long value = strtoul(p, &end, 10);
    if (value > 65535 || *end != '/')
        return false;
    for (const char *s = end; *s; ++s)
        if ((unsigned char)*s <= 32 || *s == 127)
            return false;
    *port = (unsigned)value;
    *path = end;
    return true;
}

static bool header_token(const char *text, size_t length, const char *wanted)
{
    while (length) {
        const char *end = memchr(text, ',', length);
        size_t n = end ? (size_t)(end - text) : length;
        const char *start = text;
        while (n && isspace((unsigned char)*start)) {
            start++;
            n--;
        }
        while (n && isspace((unsigned char)start[n - 1]))
            n--;
        if (strlen(wanted) == n && !strncasecmp(start, wanted, n))
            return true;
        if (!end)
            break;
        length -= (size_t)(end + 1 - text);
        text = end + 1;
    }
    return false;
}

typedef struct {
    char expected[32];
    bool upgrade, connection, accepted;
    unsigned accept_count;
} handshake;

static bool parse_headers(const char *buffer, size_t size, handshake *h, bs_error *e)
{
    const char *end = buffer + size;
    const char *line = buffer;
    bool status = false;
    unsigned lines = 0;
    char expected[32];
    memcpy(expected, h->expected, sizeof expected);
    memset(h, 0, sizeof(*h));
    memcpy(h->expected, expected, sizeof expected);
    while (line < end) {
        const char *next = memchr(line, '\n', (size_t)(end - line));
        if (!next) {
            bs_fail(e, BS_PROTOCOL, "Malformed WebSocket upgrade response");
            return false;
        }
        size_t n = (size_t)(next - line);
        if (n && line[n - 1] == '\r')
            n--;
        if (!status) {
            /* HTTP/1.1 101 Switching Protocols */
            const char *space = memchr(line, ' ', n);
            if (n < 12 || memcmp(line, "HTTP/1.", 7) || !space)
                goto invalid;
            size_t prefix = (size_t)(space - line);
            if (prefix != 8 || line[7] < '0' || line[7] > '9')
                goto invalid;
            const char *code = space + 1;
            size_t remaining = n - prefix - 1;
            if (remaining < 3 || memcmp(code, "101", 3) ||
                (remaining > 3 && code[3] != ' '))
                goto invalid;
            status = true;
            line = next + 1;
            continue;
        }
        if (!n)
            break; /* final blank line reached */
        if (++lines > 100)
            goto invalid;
        const char *colon = memchr(line, ':', n);
        if (!colon)
            goto invalid;
        size_t key_size = (size_t)(colon - line);
        const char *value = colon + 1;
        size_t length = n - key_size - 1;
        while (length && isspace((unsigned char)*value)) {
            value++;
            length--;
        }
        while (length && isspace((unsigned char)value[length - 1]))
            length--;
        if (key_size == 20 && !strncasecmp(line, "Sec-WebSocket-Accept", 20)) {
            h->accept_count++;
            h->accepted =
                length == strlen(h->expected) && CRYPTO_memcmp(value, h->expected, length) == 0;
        } else if (key_size == 7 && !strncasecmp(line, "Upgrade", 7)) {
            h->upgrade = header_token(value, length, "websocket");
        } else if (key_size == 10 && !strncasecmp(line, "Connection", 10)) {
            h->connection |= header_token(value, length, "Upgrade");
        }
        line = next + 1;
    }
    if (!status || !h->upgrade || !h->connection || !h->accepted || h->accept_count != 1)
        goto invalid;
    return true;
invalid:
    bs_fail(e, BS_PROTOCOL, "Invalid RFC6455 WebSocket upgrade response");
    return false;
}

bool bs_ws_connect(bs_ws *ws, const char *url, const volatile sig_atomic_t *cancelled,
                   double deadline, bs_error *e)
{
    bs_ws_init(ws);
    ws->deadline = deadline;
    ws->cancelled = cancelled;
    unsigned port;
    const char *path;
    if (!parse_url(url, &port, &path)) {
        bs_fail(e, BS_PERMISSION, "Managed WebSocket must use 127.0.0.1 and a local port");
        return false;
    }
    if (interrupted(ws) || bs_now() >= deadline) {
        bs_fail(e, BS_BUSY, "WebSocket connection timed out or interrupted");
        return false;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        bs_fail(e, BS_IO, "Cannot create WebSocket socket");
        return false;
    }
    int descriptor_flags = fcntl(fd, F_GETFD, 0);
    int status_flags = fcntl(fd, F_GETFL, 0);
    if (descriptor_flags < 0 || status_flags < 0 ||
        fcntl(fd, F_SETFD, descriptor_flags | FD_CLOEXEC) < 0 ||
        fcntl(fd, F_SETFL, status_flags | O_NONBLOCK) < 0) {
        close(fd);
        bs_fail(e, BS_IO, "Cannot configure WebSocket socket");
        return false;
    }
    ws->fd = fd;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&address, sizeof address)) {
        if (errno != EINPROGRESS) {
            bs_fail(e, BS_BUSY, "Cannot connect to managed WebSocket endpoint");
            goto fail;
        }
        for (;;) {
            if (interrupted(ws)) {
                bs_fail(e, BS_BUSY, "WebSocket connection timed out or interrupted");
                goto fail;
            }
            double left = deadline - bs_now();
            if (left <= 0) {
                bs_fail(e, BS_BUSY, "WebSocket connection timed out or interrupted");
                goto fail;
            }
            int ms = left > 0.2 ? 200 : (int)(left * 1000.0) + 1;
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            int n = poll(&p, 1, ms);
            if (n > 0) {
                int error = 0;
                socklen_t length = sizeof error;
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) || error) {
                    bs_fail(e, BS_BUSY, "Cannot connect to managed WebSocket endpoint");
                    goto fail;
                }
                break;
            }
            if (n < 0 && errno != EINTR) {
                bs_fail(e, BS_IO, "Live socket polling failed");
                goto fail;
            }
        }
    }
    unsigned char nonce[16], digest[EVP_MAX_MD_SIZE], key[32] = {0};
    unsigned digest_size = 0;
    if (!random_bytes(nonce, sizeof nonce) || EVP_EncodeBlock(key, nonce, 16) != 24) {
        bs_fail(e, BS_IO, "Cannot generate WebSocket handshake nonce");
        goto fail;
    }
    key[24] = 0;
    handshake h = {0};
    char challenge[128];
    snprintf(challenge, sizeof challenge, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    if (EVP_Digest(challenge, strlen(challenge), digest, &digest_size, EVP_sha1(), NULL) != 1 ||
        digest_size != 20 || EVP_EncodeBlock((unsigned char *)h.expected, digest, 20) != 28) {
        bs_fail(e, BS_UNSUPPORTED, "RFC6455 handshake digest is unavailable");
        goto fail;
    }
    char request[1024];
    int length = snprintf(request, sizeof request,
                          "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nUpgrade: websocket\r\n"
                          "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
                          "Sec-WebSocket-Version: 13\r\n\r\n",
                          path, port, key);
    if (length <= 0 || (size_t)length >= sizeof request) {
        bs_fail(e, BS_PROTOCOL, "Managed WebSocket request path is too long");
        goto fail;
    }
    if (!send_all(ws, (const unsigned char *)request, (size_t)length, e))
        goto fail;
    char response[8193];
    size_t used = 0;
    bool complete = false;
    while (!complete) {
        if (used >= 8192) {
            bs_fail(e, BS_PROTOCOL, "Managed WebSocket handshake response is too large");
            goto fail;
        }
        if (!recv_exact(ws, (unsigned char *)response + used, 1, e))
            goto fail;
        used++;
        if (used >= 4 && !memcmp(response + used - 4, "\r\n\r\n", 4))
            complete = true;
    }
    if (!parse_headers(response, used, &h, e))
        goto fail;
    return true;
fail:
    bs_ws_close(ws);
    return false;
}

bool bs_ws_send(bs_ws *ws, unsigned opcode, const void *payload, size_t size, bs_error *e)
{
    if (size > BS_WS_LIMIT) {
        bs_fail(e, BS_PROTOCOL, "WebSocket payload exceeds the 4 MiB limit");
        return false;
    }
    unsigned char header[14];
    size_t header_size = 0;
    header[header_size++] = (unsigned char)(0x80u | (opcode & 0x0fu));
    if (size < 126)
        header[header_size++] = (unsigned char)(0x80u | size);
    else if (size <= 65535) {
        header[header_size++] = 0x80u | 126u;
        header[header_size++] = (unsigned char)(size >> 8);
        header[header_size++] = (unsigned char)(size & 0xffu);
    } else {
        header[header_size++] = 0x80u | 127u;
        uint64_t value = size;
        for (int i = 7; i >= 0; --i)
            header[header_size++] = (unsigned char)(value >> (i * 8));
    }
    unsigned char mask[4];
    if (!random_bytes(mask, sizeof mask)) {
        bs_fail(e, BS_IO, "Cannot generate WebSocket frame mask");
        return false;
    }
    memcpy(header + header_size, mask, 4);
    header_size += 4;
    if (!send_all(ws, header, header_size, e))
        return false;
    const unsigned char *source = payload;
    unsigned char chunk[4096];
    size_t offset = 0;
    while (offset < size) {
        size_t count = size - offset < sizeof chunk ? size - offset : sizeof chunk;
        for (size_t i = 0; i < count; ++i)
            chunk[i] = (unsigned char)(source[offset + i] ^ mask[(offset + i) & 3u]);
        if (!send_all(ws, chunk, count, e))
            return false;
        offset += count;
    }
    return true;
}

typedef struct {
    unsigned char *data;
    size_t size;
} message_buffer;

static bool append_payload(message_buffer *message, const unsigned char *payload, size_t size,
                           bs_error *e)
{
    if (size > BS_WS_LIMIT - message->size) {
        bs_fail(e, BS_PROTOCOL, "Invalid or oversized WebSocket frame");
        return false;
    }
    if (!size)
        return true;
    unsigned char *next = realloc(message->data, message->size + size + 1);
    if (!next) {
        bs_fail(e, BS_IO, "Cannot allocate WebSocket message");
        return false;
    }
    message->data = next;
    memcpy(next + message->size, payload, size);
    message->size += size;
    next[message->size] = '\0';
    return true;
}

typedef bool (*ws_read_callback)(void *context, unsigned char *data, size_t size, bs_error *e);
typedef bool (*ws_pong_callback)(void *context, const void *data, size_t size, bs_error *e);

static bool socket_read(void *context, unsigned char *data, size_t size, bs_error *e)
{
    return recv_exact(context, data, size, e);
}

static bool socket_pong(void *context, const void *data, size_t size, bs_error *e)
{
    return bs_ws_send(context, 10, data, size, e);
}

static json_t *read_json_callback(ws_read_callback read, void *read_context, ws_pong_callback pong,
                                  void *pong_context, bs_error *e)
{
    message_buffer message = {0};
    bool in_message = false;
    for (;;) {
        unsigned char head[2];
        if (!read(read_context, head, 2, e))
            goto fail;
        bool fin = (head[0] & 0x80u) != 0;
        if (head[0] & 0x70u) {
            bs_fail(e, BS_PROTOCOL, "Invalid WebSocket RSV bits");
            goto fail;
        }
        unsigned opcode = head[0] & 0x0fu;
        if (head[1] & 0x80u) {
            bs_fail(e, BS_PROTOCOL, "Server WebSocket frame must not be masked");
            goto fail;
        }
        uint64_t length = head[1] & 0x7fu;
        if (length == 126) {
            unsigned char ext[2];
            if (!read(read_context, ext, 2, e))
                goto fail;
            length = (uint64_t)ext[0] << 8 | ext[1];
        } else if (length == 127) {
            unsigned char ext[8];
            if (!read(read_context, ext, 8, e))
                goto fail;
            if (ext[0] & 0x80u) {
                bs_fail(e, BS_PROTOCOL, "Invalid WebSocket frame length");
                goto fail;
            }
            length = 0;
            for (int i = 0; i < 8; ++i)
                length = length << 8 | ext[i];
        }
        if (length > BS_WS_LIMIT) {
            bs_fail(e, BS_PROTOCOL, "Invalid or oversized WebSocket frame");
            goto fail;
        }
        bool control = opcode >= 8;
        if (control && (!fin || length > 125)) {
            bs_fail(e, BS_PROTOCOL, "Invalid WebSocket control frame");
            goto fail;
        }
        if (opcode == 8) {
            bs_fail(e, BS_PROTOCOL, "Managed WebSocket closed");
            goto fail;
        }
        if (opcode == 9 || opcode == 10) {
            unsigned char control_payload[125];
            if (length && !read(read_context, control_payload, (size_t)length, e))
                goto fail;
            if (opcode == 9 && pong && !pong(pong_context, control_payload, (size_t)length, e))
                goto fail;
            continue;
        }
        if (opcode > 2) {
            bs_fail(e, BS_PROTOCOL, "Invalid WebSocket opcode");
            goto fail;
        }
        if (opcode == 2) {
            bs_fail(e, BS_PROTOCOL, "Invalid or oversized WebSocket frame");
            goto fail;
        }
        if (opcode == 1) {
            if (in_message) {
                bs_fail(e, BS_PROTOCOL, "Invalid WebSocket fragmentation");
                goto fail;
            }
            in_message = true;
        } else if (!in_message) {
            bs_fail(e, BS_PROTOCOL, "Invalid WebSocket fragmentation");
            goto fail;
        }
        size_t payload_size = (size_t)length;
        unsigned char *payload = NULL;
        if (payload_size) {
            payload = malloc(payload_size);
            if (!payload) {
                bs_fail(e, BS_IO, "Cannot allocate WebSocket frame");
                goto fail;
            }
            if (!read(read_context, payload, payload_size, e)) {
                free(payload);
                goto fail;
            }
        }
        bool ok = append_payload(&message, payload, payload_size, e);
        free(payload);
        if (!ok)
            goto fail;
        if (fin) {
            if (!message.data) {
                bs_fail(e, BS_PROTOCOL, "Invalid protocol JSON message");
                goto fail;
            }
            json_error_t je;
            json_t *result =
                json_loadb((const char *)message.data, message.size, JSON_REJECT_DUPLICATES, &je);
            free(message.data);
            message.data = NULL;
            if (json_is_object(result))
                return result;
            json_decref(result);
            bs_fail(e, BS_PROTOCOL, "Invalid protocol JSON message");
            return NULL;
        }
    }
fail:
    free(message.data);
    return NULL;
}

json_t *bs_ws_read_json(bs_ws *ws, bs_error *e)
{
    return read_json_callback(socket_read, ws, socket_pong, ws, e);
}

typedef struct {
    const unsigned char *data;
    size_t size, position;
} memory_reader;

static bool memory_read(void *context, unsigned char *data, size_t size, bs_error *e)
{
    memory_reader *reader = context;
    if (size > reader->size - reader->position) {
        bs_fail(e, BS_PROTOCOL, "Truncated WebSocket frame");
        return false;
    }
    memcpy(data, reader->data + reader->position, size);
    reader->position += size;
    return true;
}

json_t *bs_ws_fuzz_decode(const unsigned char *data, size_t size, bs_error *e)
{
    memory_reader reader = {.data = data, .size = size, .position = 0};
    return read_json_callback(memory_read, &reader, NULL, NULL, e);
}
