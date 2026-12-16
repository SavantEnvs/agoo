// Shared helpers for the agoo GraphQL harnesses: a fixed schema and a
// Ruby-free resolver (the gem's resolver lives in rgraphql.c and needs a Ruby VM).
// A gqlRef here is the gqlType of the object being resolved.
#ifndef AGOO_FUZZ_GQL_COMMON_H
#define AGOO_FUZZ_GQL_COMMON_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "err.h"
#include "gqleval.h"
#include "gqlintro.h"
#include "gqljson.h"
#include "gqlvalue.h"
#include "graphql.h"
#include "sdl.h"
#include "text.h"

static const char fuzz_schema_sdl[] =
    "\"\"\"An artist.\"\"\"\n"
    "type Artist {\n"
    "  name: String!\n"
    "  songs(first: Int): [Song]\n"
    "  origin: [String]\n"
    "  genre: Genre\n"
    "}\n"
    "type Song {\n"
    "  name: String!\n"
    "  artist: Artist\n"
    "  duration: Int\n"
    "  release: Time\n"
    "  likes: Float\n"
    "}\n"
    "enum Genre { ROCK POP JAZZ }\n"
    "union Thing = Artist | Song\n"
    "interface Named { name: String! }\n"
    "input SongInput { name: String! duration: Int = 1 artist: String }\n"
    "type Query {\n"
    "  artist(name: String!): Artist\n"
    "  artists(genre: Genre, limit: Int): [Artist]\n"
    "  thing(id: ID): Thing\n"
    "  hello(name: String): String\n"
    "}\n"
    "type Mutation {\n"
    "  like(artist: String!, song: String!, input: SongInput): Song\n"
    "}\n"
    "schema { query: Query mutation: Mutation }\n";

static gqlType fuzz_type_of(gqlRef ref) { return (gqlType)ref; }

// The type of the schema's query/mutation/subscription field (the gem sets this in rgraphql.c).
static gqlRef fuzz_root_op(const char *op) {
    gqlType schema = gql_type_get("schema");
    gqlField f = (NULL == schema) ? NULL : gql_type_get_field(schema, op);
    return (NULL == f) ? NULL : (gqlRef)f->type;
}

static gqlType fuzz_base(gqlType t) {
    while (NULL != t && (GQL_LIST == t->kind || GQL_NON_NULL == t->kind)) {
        t = t->base;
    }
    return t;
}

static int fuzz_resolve(agooErr err, gqlDoc doc, gqlRef target, gqlField field,
                        gqlSel sel, gqlValue result, int depth) {
    const char *key = sel->name;
    const char *name = (NULL != sel->alias) ? sel->alias : sel->name;

    if ('_' == key[0] && '_' == key[1]) {
        if (0 == strcmp("__typename", key)) {
            return gql_set_typename(err, (gqlType)target, name, result);
        }
        if (GQL_QUERY != doc->op->kind) {
            return agoo_err_set(err, AGOO_ERR_EVAL, "%s only on a query.", key);
        }
        return gql_intro_eval(err, doc, sel, result, depth);
    }
    gqlType type = NULL;
    gqlField f = field;
    if (NULL != target) {
        gqlField tf = gql_type_get_field((gqlType)target, key);
        if (NULL != tf) {
            f = tf;
        }
    }
    if (NULL != f) {
        type = fuzz_base(f->type);
    }
    if (0 == depth && NULL != sel->sels && NULL != type) {
        // The root operation field (query/mutation/subscription): its selections
        // go straight into the result, as the gem's response does.
        return gql_eval_sels(err, doc, (gqlRef)type, f, sel->sels, result, depth + 1);
    }
    if (NULL != sel->sels && NULL != type) {
        gqlValue child = gql_object_create(err);
        if (NULL == child) {
            return err->code;
        }
        if (AGOO_ERR_OK != gql_object_set(err, result, name, child)) {
            gql_value_destroy(child);
            return err->code;
        }
        return gql_eval_sels(err, doc, (gqlRef)type, f, sel->sels, child, depth + 1);
    }
    gqlValue leaf = gql_string_create(err, key, -1);
    if (NULL == leaf) {
        return err->code;
    }
    if (AGOO_ERR_OK != gql_object_set(err, result, name, leaf)) {
        gql_value_destroy(leaf);
        return err->code;
    }
    return AGOO_ERR_OK;
}

// gql_init + the fixed schema + the C resolver. Returns 0 on success.
static int fuzz_gql_setup(void) {
    struct _agooErr err = AGOO_ERR_INIT;

    if (AGOO_ERR_OK != gql_init(&err) ||
        AGOO_ERR_OK != sdl_parse(&err, fuzz_schema_sdl, (int)strlen(fuzz_schema_sdl))) {
        fprintf(stderr, "agoo GraphQL setup failed: %s\n", err.msg);
        return -1;
    }
    gql_resolve_func = fuzz_resolve;
    gql_type_func = fuzz_type_of;
    gql_root_op = fuzz_root_op;
    gql_doc_eval_func = gql_doc_eval;
    gql_root = (gqlRef)gql_type_get("schema");
    _gql_root_type = NULL;
    return 0;
}

static char *fuzz_cstr(const uint8_t *data, size_t size) {
    char *s = (char *)malloc(size + 1);
    if (NULL != s) {
        memcpy(s, data, size);
        s[size] = '\0';
    }
    return s;
}

#endif
