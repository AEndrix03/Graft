/* Context recall storage (src/storage/recall_store.c): the anchor index,
 * project scope and the gap ledger. */

#include "graft/recall.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;

#define CHECK(cond, msg) do { \
  if (!(cond)) { \
    fprintf(stderr, "test_recall: %s\n", msg); \
    g_fail++; \
  } \
} while (0)

static void make_embedding(mg_embedding_t e, int seed) {
  float norm = 0.0f;
  for (size_t i = 0; i < MG_EMBEDDING_DIM; ++i) {
    e[i] = (float)(((i + (size_t)seed) % 17) + 1);
    norm += e[i] * e[i];
  }
  norm = sqrtf(norm);
  for (size_t i = 0; i < MG_EMBEDDING_DIM; ++i) e[i] /= norm;
}

static int g_seed = 0;

static void add_note(mg_storage_t *s, const char *title, const char *body,
                     const char *file, mg_node_id_t out_id) {
  mg_node_t node;
  mg_embedding_t emb;
  mg_source_t src;
  mg_err_t err;
  char hashed[2048];

  memset(&node, 0, sizeof(node));
  mg_uuidv7(node.id);
  snprintf(hashed, sizeof(hashed), "%s\n%s", title, body);
  mg_blake3((const uint8_t *)hashed, strlen(hashed), node.content_hash);
  node.title = (char *)title;
  node.body = (char *)body;
  node.created_at = 1;
  node.last_access = 1;
  node.state = MG_NODE_ACTIVE;
  make_embedding(emb, g_seed++);
  if (file) {
    memset(&src, 0, sizeof(src));
    src.project = (char *)"proj/a";
    src.kind = (char *)"file";
    src.locator = (char *)file;
    err = mg_storage_insert_node_with_sources(s, &node, emb, NULL, 0, NULL, 0, NULL, &src, 1);
  } else {
    err = mg_storage_insert_node_with_edges(s, &node, emb, NULL, 0, NULL, 0, NULL);
  }
  CHECK(err == MG_OK, "insert note");
  memcpy(out_id, node.id, MG_NODE_ID_BYTES);
}

static int lookup(mg_storage_t *s, const char *key, const char *project, int max_df,
                  mg_anchor_hit_t *hits, int cap) {
  const char *keys[1];
  int n = -1;
  keys[0] = key;
  CHECK(mg_storage_anchor_lookup(s, keys, 1u, project, max_df, hits, cap, &n) == MG_OK, "lookup");
  return n;
}

static int same(const mg_node_id_t a, const mg_node_id_t b) {
  return memcmp(a, b, MG_NODE_ID_BYTES) == 0;
}

int main(void) {
  const char *path = "./test_recall.db";
  mg_storage_t *s = NULL;
  mg_node_id_t gate, win, sourced, other, common[5];
  mg_anchor_hit_t hits[8];
  mg_gap_t *gaps = NULL;
  size_t n_gaps = 0u;
  int64_t n64 = -1;
  int n;

  remove(path);
  remove("./test_recall.db-wal");
  remove("./test_recall.db-shm");
  if (mg_storage_open(path, &s) != MG_OK || mg_storage_apply_schema(s) != MG_OK) {
    fprintf(stderr, "test_recall: open failed\n");
    return 1;
  }

  add_note(s, "Margin gate picks STRONG by the gap to the other candidates",
           "Implemented in src/retrieve/query.c, see mg_verify_score and --explain.", NULL, gate);
  add_note(s, "Windows ctest exits with 0xC0000139", "Fixed in CMakeLists.txt.", NULL, win);
  add_note(s, "How the storage layer opens the database", "Nothing named here.",
           "src/storage/storage.c", sourced);
  add_note(s, "Another note about mg_verify_score", "It also reads `query.c`.", NULL, other);

  /* --- sync --- */
  CHECK(mg_storage_anchors_sync(s, &n64) == MG_OK && n64 == 4, "sync indexes the new notes");
  CHECK(mg_storage_anchors_sync(s, &n64) == MG_OK && n64 == 0, "a second sync has nothing to do");

  /* --- lookup --- */
  n = lookup(s, "0xc0000139", NULL, 0, hits, 8);
  CHECK(n == 1 && same(hits[0].id, win) && !strcmp(hits[0].key, "0xc0000139"), "error code");
  n = lookup(s, "src/retrieve/query.c", NULL, 0, hits, 8);
  CHECK(n == 1 && same(hits[0].id, gate), "full path");
  n = lookup(s, "query.c", NULL, 0, hits, 8);
  CHECK(n == 2, "base name reaches both notes");
  n = lookup(s, "mg_verify_score", NULL, 0, hits, 8);
  CHECK(n == 2 && hits[0].matched == 1, "symbol shared by two notes");
  CHECK(lookup(s, "nothing_like_this", NULL, 0, hits, 8) == 0, "unknown key");
  CHECK(lookup(s, "storage", NULL, 0, hits, 8) == 0, "an ordinary word is not a key");
  n = lookup(s, "src/storage/storage.c", NULL, 0, hits, 8);
  CHECK(n == 1 && same(hits[0].id, sourced), "a note is found by the file it was written from");
  n = lookup(s, "storage.c", NULL, 0, hits, 8);
  CHECK(n == 1 && same(hits[0].id, sourced), "and by that file's base name");

  {
    const char *keys[2] = { "mg_verify_score", "--explain" };
    CHECK(mg_storage_anchor_lookup(s, keys, 2u, NULL, 0, hits, 8, &n) == MG_OK && n == 2 &&
          same(hits[0].id, gate) && hits[0].matched == 2 && hits[0].score > hits[1].score,
          "more matching keys rank first");
    CHECK(mg_storage_anchor_lookup(s, keys, 2u, NULL, 0, hits, 1, &n) == MG_OK && n == 1,
          "max_out caps the result");
    CHECK(mg_storage_anchor_lookup(s, keys, 0u, NULL, 0, hits, 8, &n) == MG_OK && n == 0, "no keys");
    CHECK(mg_storage_anchor_lookup(s, keys, 2u, NULL, 0, NULL, 8, &n) == MG_ERR_INVALID_ARG, "NULL out");
  }

  /* --- a key too common to mean anything is ignored --- */
  for (int i = 0; i < 5; ++i) {
    char title[64];
    snprintf(title, sizeof(title), "Note %d about shared_helper_fn", i);
    add_note(s, title, "body", NULL, common[i]);
  }
  CHECK(mg_storage_anchors_sync(s, &n64) == MG_OK && n64 == 5, "sync picks up later notes");
  CHECK(lookup(s, "shared_helper_fn", NULL, 4, hits, 8) == 0, "over max_df: dropped");
  CHECK(lookup(s, "shared_helper_fn", NULL, 5, hits, 8) == 5, "at max_df: kept");

  /* --- project scope --- */
  CHECK(mg_storage_scope_set(s, gate, "proj/a") == MG_OK, "scope set");
  CHECK(mg_storage_scope_set(s, other, "proj/b") == MG_OK, "scope set (other project)");
  n = lookup(s, "mg_verify_score", "proj/b", 0, hits, 8);
  CHECK(n == 2 && same(hits[0].id, other), "the asking project's note first");
  n = lookup(s, "mg_verify_score", "proj/a", 0, hits, 8);
  CHECK(n == 2 && same(hits[0].id, gate), "and the other way round");
  n = lookup(s, "src/storage/storage.c", "proj/a", 0, hits, 8);
  CHECK(n == 1, "a file source gives the note its project");

  /* --- a superseded note no longer answers --- */
  {
    mg_node_t node;
    mg_embedding_t emb;
    memset(&node, 0, sizeof(node));
    mg_uuidv7(node.id);
    mg_blake3((const uint8_t *)"replacement", 11u, node.content_hash);
    node.title = (char *)"The Windows ctest failure, rewritten";
    node.body = (char *)"No code in this one.";
    node.created_at = 2;
    node.last_access = 2;
    node.state = MG_NODE_ACTIVE;
    make_embedding(emb, g_seed++);
    CHECK(mg_storage_insert_node_with_edges(s, &node, emb, NULL, 0, NULL, 0,
                                            (const mg_node_id_t *)&win) == MG_OK, "supersede");
    CHECK(mg_storage_anchors_sync(s, NULL) == MG_OK, "sync after supersede");
  }
  CHECK(lookup(s, "0xc0000139", NULL, 0, hits, 8) == 0, "superseded notes are not returned");

  /* --- gaps --- */
  CHECK(mg_storage_gap_record(s, "proj/a", "file", "src/cli/new.c", 1000, &n64) == MG_OK && n64 == 1,
        "first miss");
  CHECK(mg_storage_gap_record(s, "proj/a", "file", "src/cli/new.c", 2000, &n64) == MG_OK && n64 == 2,
        "second miss");
  CHECK(mg_storage_gap_record(s, "proj/a", "symbol", "mg_unknown_fn", 1500, NULL) == MG_OK, "symbol miss");
  CHECK(mg_storage_gap_record(s, "proj/b", "file", "lib/x.dart", 1500, NULL) == MG_OK, "other project");
  CHECK(mg_storage_gap_record(s, "proj/a", "file", "", 1, NULL) == MG_ERR_INVALID_ARG, "empty key");

  CHECK(mg_storage_gaps_list(s, "proj/a", 0, &gaps, &n_gaps) == MG_OK && n_gaps == 2u,
        "gaps of one project");
  if (n_gaps == 2u) {
    CHECK(!strcmp(gaps[0].key, "src/cli/new.c") && gaps[0].misses == 2 && gaps[0].first_ts == 1000 &&
          gaps[0].last_ts == 2000 && !strcmp(gaps[0].kind, "file"), "most missed first");
  }
  mg_gaps_free(gaps, n_gaps);
  CHECK(mg_storage_gaps_list(s, NULL, 0, &gaps, &n_gaps) == MG_OK && n_gaps == 3u, "all projects");
  mg_gaps_free(gaps, n_gaps);

  /* a note about the file closes its gap, with no bookkeeping */
  {
    mg_node_id_t filler;
    add_note(s, "Why src/cli/new.c parses arguments twice", "Because.", NULL, filler);
    CHECK(mg_storage_anchors_sync(s, NULL) == MG_OK, "sync after the closing note");
  }
  CHECK(mg_storage_gaps_list(s, "proj/a", 0, &gaps, &n_gaps) == MG_OK && n_gaps == 1u &&
        !strcmp(gaps[0].key, "mg_unknown_fn"), "the covered gap is no longer listed");
  mg_gaps_free(gaps, n_gaps);

  CHECK(mg_storage_gap_dismiss(s, "proj/a", "mg_unknown_fn", &n64) == MG_OK && n64 == 1, "dismiss");
  CHECK(mg_storage_gap_dismiss(s, "proj/a", "mg_unknown_fn", &n64) == MG_OK && n64 == 0, "dismiss again");
  CHECK(mg_storage_gaps_list(s, "proj/a", 0, &gaps, &n_gaps) == MG_OK && n_gaps == 0u, "none left");
  mg_gaps_free(gaps, n_gaps);

  /* --- the index survives a reopen and is not rebuilt --- */
  mg_storage_close(s);
  s = NULL;
  if (mg_storage_open(path, &s) != MG_OK || mg_storage_apply_schema(s) != MG_OK) {
    fprintf(stderr, "test_recall: reopen failed\n");
    return 1;
  }
  CHECK(mg_storage_anchors_sync(s, &n64) == MG_OK && n64 == 0, "nothing to index after reopen");
  CHECK(lookup(s, "src/retrieve/query.c", NULL, 0, hits, 8) == 1, "lookup after reopen");
  mg_storage_close(s);

  remove(path);
  remove("./test_recall.db-wal");
  remove("./test_recall.db-shm");
  if (g_fail) {
    fprintf(stderr, "test_recall: %d failure(s)\n", g_fail);
    return 1;
  }
  printf("test_recall: ok\n");
  return 0;
}
