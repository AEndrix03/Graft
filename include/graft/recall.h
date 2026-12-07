#ifndef GRAFT_RECALL_H
#define GRAFT_RECALL_H

/* Context recall: anchors, project scope and the gap ledger.
 *
 * Tables (schema v6, src/storage/schema.c), all additive and derived or
 * append-only, so an older database just gains them on open:
 *
 *   node_anchors  the exact keys of each node (include/graft/anchor.h),
 *                 rebuilt from title + body whenever the extraction rules
 *                 change. Nothing in it is authoritative.
 *   node_scope    the project a node was written in, when known.
 *   gaps          lookups by file or symbol that found no note: where the
 *                 memory is missing, counted, so an agent can be told the
 *                 moment it works on such a place.
 *
 * Every function takes the storage mutex for its whole duration. */

#include "graft/anchor.h"
#include "graft/error.h"
#include "graft/storage.h"
#include "graft/types.h"

typedef struct {
  mg_node_id_t id;
  float        score;                        /* comparable within one lookup only */
  int          matched;                      /* how many of the keys matched */
  char         key[MG_ANCHOR_MAX_LEN + 1];   /* the strongest matching key */
} mg_anchor_hit_t;

typedef struct {
  char   *project;   /* "" when unknown */
  char   *kind;      /* file | symbol */
  char   *key;
  int64_t misses;
  int64_t first_ts;  /* unix ms */
  int64_t last_ts;
} mg_gap_t;

/* Indexes every node not indexed yet (new rows, rows merged or pulled from
 * another database), and re-indexes all of them when
 * MG_ANCHOR_RULES_VERSION changed. Also gives a scope to nodes that have a
 * file source and none yet. Cheap when there is nothing to do. *indexed
 * (optional) receives the number of nodes processed. */
mg_err_t mg_storage_anchors_sync(mg_storage_t *s, int64_t *indexed);

/* Records the project a node belongs to. An empty or NULL project is a
 * no-op; an existing scope is kept. */
mg_err_t mg_storage_scope_set(mg_storage_t *s, const mg_node_id_t id, const char *project);

/* ACTIVE / STALE nodes carrying any of `keys` as an anchor, or having a
 * file source whose path is (or ends with) one of them, best first.
 *
 * A key shared by more than max_df nodes says nothing and is ignored
 * (max_df <= 0: the built-in default). A rarer key weighs more, and so does
 * a longer path. project (optional) prefers the nodes of that project and
 * pushes down the ones scoped to another; unscoped nodes are neutral. */
mg_err_t mg_storage_anchor_lookup(mg_storage_t *s,
                                  const char *const *keys, size_t n_keys,
                                  const char *project, int max_df,
                                  mg_anchor_hit_t *out, int max_out, int *out_count);

/* Counts one more lookup that found nothing for (project, kind, key). */
mg_err_t mg_storage_gap_record(mg_storage_t *s, const char *project, const char *kind,
                               const char *key, int64_t now_ms, int64_t *misses);

/* Open gaps, most missed first: rows whose key still matches no live node.
 * A gap closes by itself once a note about it exists. project NULL = all.
 * Free with mg_gaps_free. */
mg_err_t mg_storage_gaps_list(mg_storage_t *s, const char *project, int limit,
                              mg_gap_t **out, size_t *out_count);
void     mg_gaps_free(mg_gap_t *gaps, size_t count);

/* Forgets a gap ("nothing worth saving here"). *removed: rows deleted. */
mg_err_t mg_storage_gap_dismiss(mg_storage_t *s, const char *project, const char *key,
                                int64_t *removed);

#endif
