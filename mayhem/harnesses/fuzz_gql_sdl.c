// GraphQL schema definition language: sdl_parse() into the global type table,
// then gql_validate() and gql_schema_sdl() to dump it back out.
#include "gql_common.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    struct _agooErr err = AGOO_ERR_INIT;
    if (size > 1 << 20) {
        return -1;
    }
    char *buf = fuzz_cstr(data, size);
    if (NULL == buf) {
        return 0;
    }
    // The schema is process-global: build it fresh for every input.
    if (AGOO_ERR_OK == gql_init(&err)) {
        if (AGOO_ERR_OK == sdl_parse(&err, buf, (int)size)) {
            agoo_err_clear(&err);
            if (AGOO_ERR_OK == gql_validate(&err)) {
                agooText t = agoo_text_allocate(4096);
                if (NULL != t) {
                    t = gql_schema_sdl(t, true, true);
                    agoo_text_release(t);
                }
            }
        }
    }
    gql_destroy();
    free(buf);
    return 0;
}
