// agoo's HTTP server, fed raw request bytes over a real connection.
//
// LLVMFuzzerInitialize starts one in-process agoo server (listener + connection
// threads, no Ruby) bound to a unix socket in a private temp dir, with:
//   - a static file root (pages: agoo_page_get) and a page group (/assets),
//   - the GraphQL endpoint (GET/POST/OPTIONS /graphql -> gql_eval_*_hook)
//     against a fixed schema with a C resolver,
//   - a catch-all C handler so every other request gets a response.
// All hooks are "quick" (run on the connection thread), so a request is fully
// handled before the server closes the connection.
//
// Each input is one client connection: connect, write the input, half-close,
// read until the server closes. The server does not keep anything per
// connection after it closes; the only cross-input state is the page cache of
// the fixed files created at start-up, which inputs cannot modify.
//
// FUZZ_GRAPHQL_POST (fuzz_graphql_http): the input is wrapped as the body of a
// POST /graphql request; its first byte picks the Content-Type.
// FUZZ_WEBSOCKET (fuzz_websocket): a fixed, valid WebSocket upgrade request is
// sent first; once the server's 101 response has arrived the input is sent as
// WebSocket frames.
//
// WebSocket and SSE (Accept: text/event-stream) upgrades are accepted by the
// catch-all handler the way the gem's rserver.c does it (agoo_upgraded_create +
// agoo_ws_add_headers / agoo_sse_upgrade). Frames the
// server decodes are queued on agoo_server.eval_queue; a worker thread (the
// gem uses Ruby threads) echoes text/binary messages back and releases them.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "bind.h"
#include "con.h"
#include "hook.h"
#include "http.h"
#include "page.h"
#include "req.h"
#include "res.h"
#include "server.h"
#include "sse.h"
#include "pub.h"
#include "upgraded.h"
#include "websocket.h"

#include "gql_common.h"

static char sock_path[512];

static void write_file(const char *dir, const char *name, const char *content) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (NULL == f) {
        abort();
    }
    fputs(content, f);
    fclose(f);
}

static int ws_ctx;  // non-NULL handler context for upgraded connections

static void *push_worker(void *arg) {
    (void)arg;
    for (;;) {
        agooReq req = (agooReq)agoo_queue_pop(&agoo_server.eval_queue, 1.0);
        if (NULL == req) {
            continue;
        }
        if (NULL != req->up) {
            switch (req->method) {
            case AGOO_ON_MSG:
            case AGOO_ON_BIN:
                // Take the reference the write consumes, as the gem's get_upgraded() does.
                pthread_mutex_lock(&agoo_server.up_lock);
                atomic_fetch_add(&req->up->ref_cnt, 1);
                pthread_mutex_unlock(&agoo_server.up_lock);
                agoo_upgraded_write(req->up, req->msg, req->mlen, AGOO_ON_BIN == req->method, false);
                break;
            case AGOO_ON_CLOSE:
                agoo_upgraded_ref(req->up);
                agoo_server_publish(agoo_pub_close(req->up));
                break;
            default:
                break;
            }
            agoo_upgraded_release(req->up);
        }
        agoo_req_destroy(req);
    }
    return NULL;
}

// Upgrade a WebSocket or SSE connection the way rserver.c does: create the
// upgraded object, register it, and answer with the 101 (WS) or the
// text/event-stream preamble from agoo_sse_upgrade (SSE).
static bool push_upgrade(agooReq req) {
    agooConKind kind = req->res->con_kind;
    agooUpgraded up;
    if ((AGOO_CON_WS != kind && AGOO_CON_SSE != kind) ||
        NULL == (up = agoo_upgraded_create(req->res->con, &ws_ctx, NULL))) {
        return false;
    }
    up->on_msg = true;
    up->on_close = true;
    agoo_server_add_upgraded(up);
    agooText t = agoo_text_allocate(1024);
    if (AGOO_CON_SSE == kind) {
        if (NULL != t) {
            t = agoo_sse_upgrade(req, t);
        }
    } else {
        if (NULL != t) {
            t = agoo_text_append(t, "HTTP/1.1 101 Switching Protocols\r\n", 34);
        }
        if (NULL != t) {
            t = agoo_ws_add_headers(req, t);
        }
        if (NULL != t) {
            t = agoo_text_append(t, "\r\n", 2);
        }
    }
    if (NULL != t) {
        agoo_res_message_push(req->res, t);
    }
    return true;
}

static void echo_hook(agooReq req) {
    if (push_upgrade(req)) {
        return;
    }
    static const char body[] = "hello from agoo";
    char head[256];
    int hlen = snprintf(head, sizeof(head),
                        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n",
                        (int)sizeof(body) - 1);
    agooText t = agoo_text_create(head, hlen);
    if (NULL != t) {
        t = agoo_text_append(t, body, sizeof(body) - 1);
    }
    if (NULL != t) {
        agoo_res_message_push(req->res, t);
    }
}

int LLVMFuzzerInitialize(int *argc, char ***argv) {
    struct _agooErr err = AGOO_ERR_INIT;
    (void)argc;
    (void)argv;
    signal(SIGPIPE, SIG_IGN);

    const char *tmp = getenv("TMPDIR");
    char base[400];
    snprintf(base, sizeof(base), "%s/agoo-fuzz-XXXXXX", (NULL != tmp && '\0' != *tmp) ? tmp : "/tmp");
    if (NULL == mkdtemp(base)) {
        abort();
    }
    char root[450], nest[470];
    snprintf(root, sizeof(root), "%s/root", base);
    snprintf(nest, sizeof(nest), "%s/nest", root);
    if (0 != mkdir(root, 0700) || 0 != mkdir(nest, 0700)) {
        abort();
    }
    write_file(root, "index.html", "<html><body>agoo</body></html>\n");
    write_file(root, "odd.odd", "odd\n");
    write_file(root, "space in name.html", "space\n");
    write_file(nest, "something.txt", "nested file\n");
    snprintf(sock_path, sizeof(sock_path), "%s/s", base);

    if (0 != fuzz_gql_setup() || AGOO_ERR_OK != agoo_server_setup(&err) ||
        AGOO_ERR_OK != agoo_pages_set_root(&err, root)) {
        abort();
    }
    agoo_server.thread_cnt = 0;
    agoo_server.loop_max = 1;
    agoo_server.root_first = true;
    agooGroup g = agoo_group_create("/assets");
    if (NULL == g || NULL == agoo_group_add(&err, g, nest)) {
        abort();
    }
    agoo_header_rule(&err, "**", "html", "X-Frame-Options", "DENY");
    mime_set(&err, "odd", "text/odd");

    char url[600];
    snprintf(url, sizeof(url), "unix://%s", sock_path);
    agooBind b = agoo_bind_url(&err, url);
    if (NULL == b) {
        fprintf(stderr, "bind: %s\n", err.msg);
        abort();
    }
    agoo_server_bind(b);
    if (AGOO_ERR_OK != agoo_server_add_func_hook(&err, AGOO_GET, "/graphql", gql_eval_get_hook, &agoo_server.eval_queue, true) ||
        AGOO_ERR_OK != agoo_server_add_func_hook(&err, AGOO_POST, "/graphql", gql_eval_post_hook, &agoo_server.eval_queue, true) ||
        AGOO_ERR_OK != agoo_server_add_func_hook(&err, AGOO_OPTIONS, "/graphql", gql_eval_options_hook, &agoo_server.eval_queue, true)) {
        abort();
    }
    static const agooMethod methods[] = {AGOO_GET, AGOO_POST, AGOO_PUT, AGOO_PATCH, AGOO_DELETE,
                                         AGOO_HEAD, AGOO_OPTIONS, AGOO_CONNECT};
    for (size_t i = 0; i < sizeof(methods) / sizeof(*methods); i++) {
        if (AGOO_ERR_OK != agoo_server_add_func_hook(&err, methods[i], "**", echo_hook, &agoo_server.eval_queue, true)) {
            abort();
        }
    }
    if (AGOO_ERR_OK != setup_listen(&err) || AGOO_ERR_OK != agoo_server_start(&err, "agoo-fuzz", "0")) {
        fprintf(stderr, "start: %s\n", err.msg);
        abort();
    }
    agoo_server.inited = true;
    pthread_t worker;
    if (0 != pthread_create(&worker, NULL, push_worker, NULL)) {
        abort();
    }
    pthread_detach(worker);
    return 0;
}

static void send_all(int fd, const uint8_t *data, size_t size) {
    while (0 < size) {
        ssize_t n = send(fd, data, size, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && EINTR == errno) {
                continue;
            }
            return;  // the server closed the connection early
        }
        data += n;
        size -= (size_t)n;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > 64 * 1024) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        abort();
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    while (0 != connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        if (EINTR != errno && EAGAIN != errno) {
            abort();
        }
    }
#ifdef FUZZ_GRAPHQL_POST
    static const char *ctypes[] = {"application/graphql", "application/json", "text/plain"};
    const char *ctype = ctypes[0];
    if (0 < size) {
        ctype = ctypes[data[0] % 3];
        data++;
        size--;
    }
    char head[256];
    int hlen = snprintf(head, sizeof(head),
                        "POST /graphql HTTP/1.1\r\nHost: localhost\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n",
                        ctype, size);
    send_all(fd, (const uint8_t *)head, (size_t)hlen);
#endif
#ifdef FUZZ_WEBSOCKET
    static const char upgrade[] =
        "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    send_all(fd, (const uint8_t *)upgrade, sizeof(upgrade) - 1);
    // Wait for the end of the 101 response headers before sending frames.
    {
        char hb[2048];
        size_t hn = 0;
        while (hn < sizeof(hb) - 1) {
            ssize_t n = recv(fd, hb + hn, 1, 0);
            if (n <= 0) {
                if (n < 0 && EINTR == errno) {
                    continue;
                }
                abort();  // the fixed upgrade request must be answered
            }
            hn++;
            if (4 <= hn && 0 == memcmp(hb + hn - 4, "\r\n\r\n", 4)) {
                break;
            }
        }
        hb[hn] = '\0';
        if (NULL == strstr(hb, "101")) {
            abort();
        }
    }
#endif
    send_all(fd, data, size);
    shutdown(fd, SHUT_WR);
    char buf[4096];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            continue;
        }
        if (n < 0 && EINTR == errno) {
            continue;
        }
        break;
    }
    close(fd);
    return 0;
}
