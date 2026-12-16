// JSON as agoo parses it for GraphQL variables and application/json bodies:
// gql_json_parse() -> gql_value_json()/gql_value_sdl()/gql_value_dup().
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
    char *buf = fuzz_cstr(data, size);
    if (NULL == buf) {
        return 0;
    }
    gqlValue v = gql_json_parse(&err, buf, size);
    if (NULL != v) {
        agooText t = agoo_text_allocate(1024);
        if (NULL != t) {
            t = gql_value_json(t, v, 2, 0);
            agoo_text_reset(t);
            t = gql_value_sdl(t, v, 2, 0);
            agoo_text_release(t);
        }
        gqlValue d = gql_value_dup(&err, v);
        if (NULL != d) {
            gql_value_destroy(d);
        }
        gql_value_destroy(v);
    }
    free(buf);
    return 0;
}
