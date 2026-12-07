/* Context recall ops: lookups by exact key, no embedding.
 *
 * about args (at least one of keys / files / text):
 *   { "keys":  [str],   literal anchors (a symbol, a flag, a file name)
 *     "files": [str],   paths; each expands to its name and path suffixes
 *     "text":  str,     free text (an error message, a command) scanned
 *                       for anchors with the same rules as a note
 *     "project": str,   prefer that project's notes
 *     "top_k": int,     default 5
 *     "gap_key": str,   when nothing matches, count a miss for this key
 *     "gap_kind": str } "file" (default) or "symbol"
 * result:
 *   { "results": [ { "id_hex", "title", "state", "score", "matched" } ],
 *     "keys": [str],                    the keys actually looked up
 *     "gap": { "key", "misses" } }      only when a miss was recorded
 *
 * gaps args:
 *   { "project": str?, "limit": int?, "dismiss": str? }
 * result:
 *   { "gaps": [ { "project", "kind", "key", "misses", "first_ts", "last_ts" } ] }
 *   or, with dismiss, { "dismissed": int }
 *
 * A gap is a place the agent looked for memory and found none. It stays
 * listed until a note about it exists, so `graft gaps` is the to-do list of
 * what a future session would have to rediscover. */

#include "internal.h"
#include "graft/recall.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ABOUT_MAX_TOP_K 50

static int opt_str(mpack_node_t map, const char *key, char **out) {
    mpack_node_t n = mpack_node_map_cstr_optional(map, key);
    *out = NULL;
    if (mpack_node_is_missing(n) || mpack_node_is_nil(n)) return 0;
    if (mpack_node_type(n) != mpack_type_str) return -1;
    *out = mg_retrieve_node_str_dup(n);
    return *out ? 0 : -1;
}

/* Feeds each string of an optional array to `add`. */
static int each_str(mpack_node_t map, const char *key, mg_anchor_list_t *out, int as_path) {
    mpack_node_t arr = mpack_node_map_cstr_optional(map, key);
    size_t n;
    if (mpack_node_is_missing(arr) || mpack_node_is_nil(arr)) return 0;
    if (mpack_node_type(arr) != mpack_type_array) return -1;
    n = mpack_node_array_length(arr);
    for (size_t i = 0u; i < n; ++i) {
        mpack_node_t it = mpack_node_array_at(arr, i);
        char *s;
        int rc;
        if (mpack_node_type(it) != mpack_type_str) return -1;
        s = mg_retrieve_node_str_dup(it);
        if (!s) return -1;
        rc = as_path ? mg_anchors_from_path(s, out) : mg_anchor_list_add(out, s, strlen(s));
        free(s);
        if (rc != 0) return -1;
    }
    return 0;
}

mg_err_t mg_op_about(mg_ctx_t *ctx, mpack_node_t args, mpack_writer_t *result) {
    mg_anchor_list_t keys = {0};
    mg_anchor_hit_t hits[ABOUT_MAX_TOP_K];
    char *text = NULL, *project = NULL, *gap_key = NULL, *gap_kind = NULL;
    int n_hits = 0, top_k = 5;
    int64_t misses = 0;
    bool gap = false;
    mg_err_t err = MG_ERR_INVALID_ARG;

    if (!ctx || !ctx->storage || !result) return MG_ERR_INVALID_ARG;
    if (mpack_node_is_missing(args) || mpack_node_is_nil(args)) return MG_ERR_INVALID_ARG;

    if (each_str(args, "keys", &keys, 0) != 0 || each_str(args, "files", &keys, 1) != 0) goto done;
    if (opt_str(args, "text", &text) != 0 || opt_str(args, "project", &project) != 0 ||
        opt_str(args, "gap_key", &gap_key) != 0 || opt_str(args, "gap_kind", &gap_kind) != 0) goto done;
    if (text && mg_anchors_from_text(text, &keys) != 0) { err = MG_ERR_OOM; goto done; }
    {
        mpack_node_t k = mpack_node_map_cstr_optional(args, "top_k");
        if (!mpack_node_is_missing(k) && !mpack_node_is_nil(k)) {
            int v = (int)mpack_node_int(k);
            if (v > 0) top_k = v;
        }
        if (top_k > ABOUT_MAX_TOP_K) top_k = ABOUT_MAX_TOP_K;
    }
    if (gap_kind && strcmp(gap_kind, "file") != 0 && strcmp(gap_kind, "symbol") != 0) goto done;

    /* notes merged or pulled since the last insert are not indexed yet */
    err = mg_storage_anchors_sync(ctx->storage, NULL);
    if (err != MG_OK) goto done;
    err = mg_storage_anchor_lookup(ctx->storage, (const char *const *)keys.items, keys.n,
                                   project, 0, hits, top_k, &n_hits);
    if (err != MG_OK) goto done;

    if (n_hits == 0 && gap_key && *gap_key) {
        err = mg_storage_gap_record(ctx->storage, project, gap_kind ? gap_kind : "file", gap_key,
                                    (int64_t)time(NULL) * 1000, &misses);
        if (err != MG_OK) goto done;
        gap = true;
    }

    mpack_start_map(result, gap ? 3 : 2);
    mpack_write_cstr(result, "results");
    mpack_build_array(result);
    for (int i = 0; i < n_hits; ++i) {
        mg_node_t node = {0};
        char id_hex[2 * MG_NODE_ID_BYTES + 1];
        if (mg_storage_get_node(ctx->storage, hits[i].id, &node) != MG_OK) continue;
        mg_retrieve_hex_encode(hits[i].id, MG_NODE_ID_BYTES, id_hex);
        mpack_start_map(result, 5);
        mpack_write_cstr(result, "id_hex");  mpack_write_cstr(result, id_hex);
        mpack_write_cstr(result, "title");   mpack_write_cstr(result, node.title ? node.title : "");
        mpack_write_cstr(result, "state");   mpack_write_cstr(result, mg_node_state_name(node.state));
        mpack_write_cstr(result, "score");   mpack_write_float(result, hits[i].score);
        mpack_write_cstr(result, "matched"); mpack_write_cstr(result, hits[i].key);
        mpack_finish_map(result);
        mg_node_free(&node);
    }
    mpack_complete_array(result);
    mpack_write_cstr(result, "keys");
    mpack_start_array(result, (uint32_t)keys.n);
    for (size_t i = 0u; i < keys.n; ++i) mpack_write_cstr(result, keys.items[i]);
    mpack_finish_array(result);
    if (gap) {
        mpack_write_cstr(result, "gap");
        mpack_start_map(result, 2);
        mpack_write_cstr(result, "key");    mpack_write_cstr(result, gap_key);
        mpack_write_cstr(result, "misses"); mpack_write_i64(result, misses);
        mpack_finish_map(result);
    }
    mpack_finish_map(result);
    err = MG_OK;

done:
    mg_anchor_list_free(&keys);
    free(text);
    free(project);
    free(gap_key);
    free(gap_kind);
    return err;
}

mg_err_t mg_op_gaps(mg_ctx_t *ctx, mpack_node_t args, mpack_writer_t *result) {
    char *project = NULL, *dismiss = NULL;
    mg_gap_t *gaps = NULL;
    size_t n = 0u;
    int limit = 20;
    mg_err_t err;

    if (!ctx || !ctx->storage || !result) return MG_ERR_INVALID_ARG;
    if (!mpack_node_is_missing(args) && !mpack_node_is_nil(args)) {
        mpack_node_t l;
        if (opt_str(args, "project", &project) != 0 || opt_str(args, "dismiss", &dismiss) != 0) {
            free(project);
            free(dismiss);
            return MG_ERR_INVALID_ARG;
        }
        l = mpack_node_map_cstr_optional(args, "limit");
        if (!mpack_node_is_missing(l) && !mpack_node_is_nil(l)) {
            int v = (int)mpack_node_int(l);
            if (v > 0) limit = v;
        }
    }

    if (dismiss) {
        int64_t removed = 0;
        err = mg_storage_gap_dismiss(ctx->storage, project, dismiss, &removed);
        if (err == MG_OK) {
            mpack_start_map(result, 1);
            mpack_write_cstr(result, "dismissed");
            mpack_write_i64(result, removed);
            mpack_finish_map(result);
        }
        free(project);
        free(dismiss);
        return err;
    }

    err = mg_storage_anchors_sync(ctx->storage, NULL);
    if (err == MG_OK) err = mg_storage_gaps_list(ctx->storage, project, limit, &gaps, &n);
    free(project);
    if (err != MG_OK) return err;

    mpack_start_map(result, 1);
    mpack_write_cstr(result, "gaps");
    mpack_start_array(result, (uint32_t)n);
    for (size_t i = 0u; i < n; ++i) {
        mpack_start_map(result, 6);
        mpack_write_cstr(result, "project");  mpack_write_cstr(result, gaps[i].project);
        mpack_write_cstr(result, "kind");     mpack_write_cstr(result, gaps[i].kind);
        mpack_write_cstr(result, "key");      mpack_write_cstr(result, gaps[i].key);
        mpack_write_cstr(result, "misses");   mpack_write_i64(result, gaps[i].misses);
        mpack_write_cstr(result, "first_ts"); mpack_write_i64(result, gaps[i].first_ts);
        mpack_write_cstr(result, "last_ts");  mpack_write_i64(result, gaps[i].last_ts);
        mpack_finish_map(result);
    }
    mpack_finish_array(result);
    mpack_finish_map(result);
    mg_gaps_free(gaps, n);
    return MG_OK;
}
