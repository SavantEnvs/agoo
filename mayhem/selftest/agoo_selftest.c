// Known-answer tests for agoo's C core (the upstream suite is Ruby and needs the gem).
// Each check compares real output against an expected value; prints
//   PASS <name> / FAIL <name>: got ... expected ...
// and a final "SUMMARY passed=<n> failed=<m>" line that mayhem/test.sh parses.
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "bind.h"
#include "hook.h"
#include "page.h"
#include "req.h"
#include "res.h"
#include "server.h"

#include "gql_common.h"

static int passed = 0, failed = 0;

static void check_str(const char *name, const char *got, const char *want) {
    if (NULL != got && 0 == strcmp(got, want)) {
        passed++;
        printf("PASS %s\n", name);
    } else {
        failed++;
        printf("FAIL %s:\n  got:      %s\n  expected: %s\n", name, got ? got : "(null)", want);
    }
}

static void check_contains(const char *name, const char *got, const char *want) {
    if (NULL != got && NULL != strstr(got, want)) {
        passed++;
        printf("PASS %s\n", name);
    } else {
        failed++;
        printf("FAIL %s:\n  got:      %s\n  expected to contain: %s\n", name, got ? got : "(null)", want);
    }
}

static void check_true(const char *name, int cond) {
    if (cond) {
        passed++;
        printf("PASS %s\n", name);
    } else {
        failed++;
        printf("FAIL %s\n", name);
    }
}

static void test_json(void) {
    struct _agooErr err = AGOO_ERR_INIT;
    const char *src = "{\"a\":[1,2.5,null,\"x\\u00e9\\n\"],\"b\":true,\"c\":{\"d\":-7}}";
    gqlValue v = gql_json_parse(&err, src, strlen(src));
    check_true("json_parse_ok", NULL != v);
    if (NULL == v) {
        return;
    }
    agooText t = gql_value_json(agoo_text_allocate(256), v, 0, 0);
    check_str("json_roundtrip", t->text, "{\"a\":[1,2.5,null,\"x\xc3\xa9\\n\"],\"b\":true,\"c\":{\"d\":-7}}");
    agoo_text_release(t);
    t = gql_value_sdl(agoo_text_allocate(256), v, 0, 0);
    check_str("json_to_sdl", t->text, "{a:[1,2.5,null,\"x\xc3\xa9\\n\"],b:true,c:{d:-7}}");
    agoo_text_release(t);
    gql_value_destroy(v);

    agoo_err_clear(&err);
    v = gql_json_parse(&err, "[1, 2", 5);
    check_true("json_parse_error", NULL == v && AGOO_ERR_OK != err.code);
    if (NULL != v) {
        gql_value_destroy(v);
    }
}

static void test_schema(void) {
    agooText t = gql_type_sdl(agoo_text_allocate(256), gql_type_get("Song"), false);
    check_str("schema_type_sdl", t->text,
              "type Song {\n  name: String!\n  artist: Artist\n  duration: Int\n  release: Time\n  likes: Float\n}\n");
    agoo_text_release(t);
    t = gql_type_sdl(agoo_text_allocate(256), gql_type_get("Genre"), false);
    check_str("schema_enum_sdl", t->text, "enum Genre {\n  ROCK\n  POP\n  JAZZ\n}\n");
    agoo_text_release(t);

    struct _agooErr err = AGOO_ERR_INIT;
    const char *bad = "type Broken { name: }";
    check_true("schema_parse_error", AGOO_ERR_OK != sdl_parse(&err, bad, (int)strlen(bad)) &&
                                         NULL != strstr(err.msg, " at 1:"));
}

static char *eval_query(const char *q) {
    struct _agooErr err = AGOO_ERR_INIT;
    gqlDoc doc = sdl_parse_doc(&err, q, (int)strlen(q), NULL, GQL_QUERY);
    if (NULL == doc) {
        return strdup(err.msg);
    }
    doc->op = doc->ops;  // no operationName: the first operation, as gql_eval_*_hook do
    gqlValue r = gql_doc_eval(&err, doc);
    char *out;
    if (NULL == r) {
        out = strdup(err.msg);
    } else {
        agooText t = gql_value_json(agoo_text_allocate(256), r, 0, 0);
        out = strdup(t->text);
        agoo_text_release(t);
        gql_value_destroy(r);
    }
    gql_doc_destroy(doc);
    return out;
}

static void test_query(void) {
    char *s = eval_query("{ artist(name: \"Fazerdaze\") { name genre songs { name likes } } }");
    check_str("query_eval", s, "{\"artist\":{\"name\":\"name\",\"genre\":\"genre\",\"songs\":{\"name\":\"name\",\"likes\":\"likes\"}}}");
    free(s);
    s = eval_query("query Q { a: hello ...F } fragment F on Query { artist(name: \"x\") { __typename } }");
    check_str("query_alias_fragment", s, "{\"a\":\"hello\",\"artist\":{\"__typename\":\"Artist\"}}");
    free(s);
    s = eval_query("{ __type(name: \"Genre\") { kind enumValues { name } } }");
    check_str("query_introspection", s,
              "{\"__type\":{\"kind\":\"ENUM\",\"enumValues\":[{\"name\":\"ROCK\"},{\"name\":\"POP\"},{\"name\":\"JAZZ\"}]}}");
    free(s);
    s = eval_query("{ artist(name: \"x\" }");
    check_str("query_parse_error", s, "Name not provided at 1:20");
    free(s);

    struct _agooErr err = AGOO_ERR_INIT;
    const char *q = "query Q($n: String = \"x\") { artist(name: $n) { name } }";
    gqlDoc doc = sdl_parse_doc(&err, q, (int)strlen(q), NULL, GQL_QUERY);
    check_true("doc_parse_ok", NULL != doc);
    if (NULL != doc) {
        agooText t = gql_doc_sdl(doc, agoo_text_allocate(256));
        check_str("doc_sdl", t->text, "query Q($n: String = \"x\") {\n  artist(name: $n) {\n    name\n  }\n}\n");
        agoo_text_release(t);
        gql_doc_destroy(doc);
    }
}

static void test_query_decode(void) {
    char buf[] = "a%20b+c%2Fd";
    int len = agoo_req_query_decode(buf, (int)strlen(buf));
    check_true("query_decode_len", 7 == len);
    check_str("query_decode", buf, "a b+c/d");
}

// --- HTTP server ---------------------------------------------------------

static char sock_path[512];

static void write_file(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    if (NULL != f) {
        fputs(content, f);
        fclose(f);
    }
}

static int start_server(void) {
    struct _agooErr err = AGOO_ERR_INIT;
    const char *tmp = getenv("TMPDIR");
    char base[400], root[450], path[600], url[600];

    snprintf(base, sizeof(base), "%s/agoo-test-XXXXXX", (NULL != tmp && '\0' != *tmp) ? tmp : "/tmp");
    if (NULL == mkdtemp(base)) {
        return -1;
    }
    snprintf(root, sizeof(root), "%s/root", base);
    mkdir(root, 0700);
    snprintf(path, sizeof(path), "%s/index.html", root);
    write_file(path, "<html>agoo index</html>\n");
    snprintf(path, sizeof(path), "%s/secret.txt", base);
    write_file(path, "top secret\n");
    snprintf(sock_path, sizeof(sock_path), "%s/s", base);
    snprintf(url, sizeof(url), "unix://%s", sock_path);

    if (AGOO_ERR_OK != agoo_server_setup(&err) || AGOO_ERR_OK != agoo_pages_set_root(&err, root)) {
        return -1;
    }
    agoo_server.thread_cnt = 0;
    agoo_server.loop_max = 1;
    agoo_server.root_first = true;
    agooBind b = agoo_bind_url(&err, url);
    if (NULL == b) {
        return -1;
    }
    agoo_server_bind(b);
    if (AGOO_ERR_OK != agoo_server_add_func_hook(&err, AGOO_GET, "/graphql", gql_eval_get_hook, &agoo_server.eval_queue, true) ||
        AGOO_ERR_OK != agoo_server_add_func_hook(&err, AGOO_POST, "/graphql", gql_eval_post_hook, &agoo_server.eval_queue, true) ||
        AGOO_ERR_OK != setup_listen(&err) || AGOO_ERR_OK != agoo_server_start(&err, "agoo-test", "0")) {
        return -1;
    }
    agoo_server.inited = true;
    return 0;
}

static char *http(const char *request) {
    static char resp[65536];
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    size_t n = 0;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (0 != connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        close(fd);
        return NULL;
    }
    send(fd, request, strlen(request), MSG_NOSIGNAL);
    for (;;) {
        ssize_t r = recv(fd, resp + n, sizeof(resp) - 1 - n, 0);
        if (r <= 0) {
            break;
        }
        n += (size_t)r;
        resp[n] = '\0';
        // Stop once a full response (headers + Content-Length body) has arrived.
        char *body = strstr(resp, "\r\n\r\n");
        const char *cl = strstr(resp, "Content-Length: ");
        if (NULL != body && NULL != cl && (size_t)(body + 4 - resp) + (size_t)atoi(cl + 16) <= n) {
            break;
        }
    }
    close(fd);
    resp[n] = '\0';
    return resp;
}

static void test_http(void) {
    signal(SIGPIPE, SIG_IGN);
    check_true("server_start", 0 == start_server());
    char *r = http("GET /index.html HTTP/1.1\r\nHost: x\r\n\r\n");
    check_contains("http_static_status", r, "HTTP/1.1 200");
    check_contains("http_static_body", r, "<html>agoo index</html>");
    check_contains("http_static_mime", r, "Content-Type: text/html");
    r = http("GET /../secret.txt HTTP/1.1\r\nHost: x\r\n\r\n");
    check_true("http_path_traversal_blocked", NULL != r && NULL == strstr(r, "top secret") && NULL != strstr(r, "HTTP/1.1 404"));
    r = http("GET /nope.html HTTP/1.1\r\nHost: x\r\n\r\n");
    check_contains("http_not_found", r, "HTTP/1.1 404");
    r = http("BREW /pot HTTP/1.1\r\n\r\n");
    check_contains("http_bad_method", r, "HTTP/1.1 400");
    r = http("POST /graphql HTTP/1.1\r\nHost: x\r\nContent-Type: application/graphql\r\n"
             "Content-Length: 33\r\n\r\n{ __schema { queryType { name } }");
    check_contains("http_graphql_post", r, "{\"data\":{\"__schema\":{\"queryType\":{\"name\":\"Query\"}}}}");
    r = http("GET /graphql?query=%7B%20hello%20%7D HTTP/1.1\r\nHost: x\r\n\r\n");
    check_contains("http_graphql_get", r, "{\"data\":{\"hello\":\"hello\"}}");
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (0 != fuzz_gql_setup()) {
        printf("FAIL setup\n");
        return 1;
    }
    test_json();
    test_query();
    test_query_decode();
    test_http();
    test_schema();
    printf("SUMMARY passed=%d failed=%d\n", passed, failed);
    return 0 == failed ? 0 : 1;
}
