// GraphQL query documents (what a client sends to the /graphql endpoint):
// sdl_parse_doc() -> gql_doc_sdl() -> gql_doc_eval() against a fixed schema.
#include "gql_common.h"

int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc;
    (void)argv;
    if (0 != fuzz_gql_setup()) {
        abort();
    }
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    struct _agooErr err = AGOO_ERR_INIT;
    if (size > 1 << 20) {
        return -1;
    }
    // sdl_parse_doc() takes a C string (it parses up to str+len, and the
    // agoo HTTP layer always hands it a NUL-terminated body).
    char *buf = fuzz_cstr(data, size);
    if (NULL == buf) {
        return 0;
    }
    gqlDoc doc = sdl_parse_doc(&err, buf, (int)size, NULL, GQL_QUERY);
    if (NULL != doc) {
        agooText t = agoo_text_allocate(1024);
        if (NULL != t) {
            t = gql_doc_sdl(doc, t);
            agoo_text_release(t);
        }
        // No operationName: evaluate the first operation, as gql_eval_*_hook do.
        doc->op = doc->ops;
        if (NULL != doc->op) {
            agoo_err_clear(&err);
            gqlValue result = gql_doc_eval(&err, doc);
            if (NULL != result) {
                agooText j = agoo_text_allocate(1024);
                if (NULL != j) {
                    j = gql_value_json(j, result, 0, 0);
                    agoo_text_release(j);
                }
                gql_value_destroy(result);
            }
        }
        gql_doc_destroy(doc);
    }
    free(buf);
    return 0;
}
