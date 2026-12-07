/* Context recall storage: anchors, project scope, gap ledger.
 * Contract in include/graft/recall.h, tables in src/storage/schema.c (v6). */

#include "graft/recall.h"
#include "internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RECALL_LOCKED(s, call) do { \
  mg_err_t locked_err_; \
  if (!(s)) return MG_ERR_INVALID_ARG; \
  mg_storage_lock(s); \
  locked_err_ = (call); \
  mg_storage_unlock(s); \
  return locked_err_; \
} while (0)

#define RECALL_DEFAULT_MAX_DF 25
#define RECALL_MAX_HITS       256

static const char LIVE[] =
  "n.state IN (0,1) AND (n.expires_at IS NULL OR n.expires_at = 0 "
  "OR n.expires_at > (CAST(strftime('%s','now') AS INTEGER) * 1000))";

static mg_err_t prep(sqlite3 *db, const char *sql, sqlite3_stmt **stmt) {
  return sqlite3_prepare_v2(db, sql, -1, stmt, NULL) == SQLITE_OK ? MG_OK : MG_ERR_STORAGE;
}

static mg_err_t exec(sqlite3 *db, const char *sql) {
  return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK ? MG_OK : MG_ERR_STORAGE;
}

static mg_err_t meta_get(sqlite3 *db, const char *key, int64_t *out) {
  sqlite3_stmt *stmt = NULL;
  int rc;
  *out = 0;
  if (prep(db, "SELECT value FROM maintenance_meta WHERE key=?;", &stmt) != MG_OK) return MG_ERR_STORAGE;
  sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
  rc = sqlite3_step(stmt);
  if (rc == SQLITE_ROW) *out = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return (rc == SQLITE_ROW || rc == SQLITE_DONE) ? MG_OK : MG_ERR_STORAGE;
}

static mg_err_t meta_set(sqlite3 *db, const char *key, int64_t value) {
  sqlite3_stmt *stmt = NULL;
  int rc;
  if (prep(db, "INSERT INTO maintenance_meta(key, value) VALUES(?, ?) "
               "ON CONFLICT(key) DO UPDATE SET value = excluded.value;", &stmt) != MG_OK) {
    return MG_ERR_STORAGE;
  }
  sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 2, value);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE ? MG_OK : MG_ERR_STORAGE;
}

/* ---------------------------------------------------------------- index */

static mg_err_t index_row(sqlite3 *db, sqlite3_stmt *ins, const void *id,
                          const char *title, const char *body) {
  mg_anchor_list_t list = {0};
  mg_err_t err = MG_OK;
  (void)db;
  if (mg_anchors_from_text(title, &list) != 0 || mg_anchors_from_text(body, &list) != 0) {
    mg_anchor_list_free(&list);
    return MG_ERR_OOM;
  }
  for (size_t i = 0u; i < list.n && err == MG_OK; ++i) {
    sqlite3_reset(ins);
    sqlite3_bind_blob(ins, 1, id, MG_NODE_ID_BYTES, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 2, list.items[i], -1, SQLITE_TRANSIENT);
    if (sqlite3_step(ins) != SQLITE_DONE) err = MG_ERR_STORAGE;
  }
  mg_anchor_list_free(&list);
  return err;
}

static mg_err_t anchors_sync_unlocked(sqlite3 *db, int64_t *indexed) {
  sqlite3_stmt *sel = NULL, *ins = NULL;
  int64_t rules = 0, mark = 0, top = 0, done = 0;
  mg_err_t err;
  int rc;

  if (indexed) *indexed = 0;
  if ((err = meta_get(db, "anchors_rules", &rules)) != MG_OK) return err;
  if ((err = meta_get(db, "anchors_rowid", &mark)) != MG_OK) return err;
  if (prep(db, "SELECT COALESCE(MAX(rowid), 0) FROM nodes;", &sel) != MG_OK) return MG_ERR_STORAGE;
  if (sqlite3_step(sel) == SQLITE_ROW) top = sqlite3_column_int64(sel, 0);
  sqlite3_finalize(sel);
  sel = NULL;
  if (rules == MG_ANCHOR_RULES_VERSION && top <= mark) return MG_OK;

  if ((err = exec(db, "BEGIN IMMEDIATE;")) != MG_OK) return err;
  if (rules != MG_ANCHOR_RULES_VERSION) {
    err = exec(db, "DELETE FROM node_anchors;");
    mark = 0;
  }
  if (err == MG_OK) {
    err = prep(db, "SELECT rowid, id, title, body FROM nodes WHERE rowid > ? ORDER BY rowid;", &sel);
  }
  if (err == MG_OK) {
    err = prep(db, "INSERT OR IGNORE INTO node_anchors(node_id, anchor) VALUES(?, ?);", &ins);
  }
  if (err == MG_OK) {
    sqlite3_bind_int64(sel, 1, mark);
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
      const unsigned char *title = sqlite3_column_text(sel, 2);
      const unsigned char *body = sqlite3_column_text(sel, 3);
      err = index_row(db, ins, sqlite3_column_blob(sel, 1),
                      title ? (const char *)title : "", body ? (const char *)body : "");
      if (err != MG_OK) break;
      top = sqlite3_column_int64(sel, 0);
      done++;
    }
    if (err == MG_OK && rc != SQLITE_DONE) err = MG_ERR_STORAGE;
  }
  sqlite3_finalize(sel);
  sqlite3_finalize(ins);
  /* a node written from a file belongs to that file's project */
  if (err == MG_OK) {
    err = exec(db,
      "INSERT OR IGNORE INTO node_scope(node_id, project) "
      "SELECT ns.node_id, MIN(src.project) FROM node_sources ns "
      "JOIN sources src ON src.id = ns.source_id "
      "WHERE src.kind = 'file' AND src.project <> '' GROUP BY ns.node_id;");
  }
  if (err == MG_OK) err = meta_set(db, "anchors_rules", MG_ANCHOR_RULES_VERSION);
  if (err == MG_OK) err = meta_set(db, "anchors_rowid", top);
  if (err == MG_OK) err = exec(db, "COMMIT;");
  if (err != MG_OK) {
    (void)exec(db, "ROLLBACK;");
    return err;
  }
  if (indexed) *indexed = done;
  return MG_OK;
}

mg_err_t mg_storage_anchors_sync(mg_storage_t *s, int64_t *indexed) {
  RECALL_LOCKED(s, anchors_sync_unlocked(mg_storage_sqlite(s), indexed));
}

static mg_err_t scope_set_unlocked(sqlite3 *db, const mg_node_id_t id, const char *project) {
  sqlite3_stmt *stmt = NULL;
  int rc;
  if (!project || !*project) return MG_OK;
  if (prep(db, "INSERT OR IGNORE INTO node_scope(node_id, project) VALUES(?, ?);", &stmt) != MG_OK) {
    return MG_ERR_STORAGE;
  }
  sqlite3_bind_blob(stmt, 1, id, MG_NODE_ID_BYTES, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, project, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE ? MG_OK : MG_ERR_STORAGE;
}

mg_err_t mg_storage_scope_set(mg_storage_t *s, const mg_node_id_t id, const char *project) {
  if (!id) return MG_ERR_INVALID_ARG;
  RECALL_LOCKED(s, scope_set_unlocked(mg_storage_sqlite(s), id, project));
}

/* --------------------------------------------------------------- lookup */

typedef struct {
  mg_anchor_hit_t hit;
  float           best;   /* weight of hit.key */
} acc_t;

static acc_t *acc_find(acc_t *acc, int *n, const void *id) {
  for (int i = 0; i < *n; ++i) {
    if (memcmp(acc[i].hit.id, id, MG_NODE_ID_BYTES) == 0) return &acc[i];
  }
  if (*n >= RECALL_MAX_HITS) return NULL;
  memset(&acc[*n], 0, sizeof(acc[*n]));
  memcpy(acc[*n].hit.id, id, MG_NODE_ID_BYTES);
  return &acc[(*n)++];
}

static void acc_add(acc_t *acc, int *n, const void *id, const char *key, float w) {
  acc_t *a = acc_find(acc, n, id);
  if (!a) return;
  a->hit.score += w;
  a->hit.matched++;
  if (w > a->best) {
    a->best = w;
    strncpy(a->hit.key, key, MG_ANCHOR_MAX_LEN);
    a->hit.key[MG_ANCHOR_MAX_LEN] = '\0';
  }
}

static int cmp_acc(const void *a, const void *b) {
  float x = ((const acc_t *)a)->hit.score, y = ((const acc_t *)b)->hit.score;
  return (x < y) - (x > y);
}

/* A path names its target better the more of it is given. */
static float path_bonus(const char *key) {
  float b = 1.0f;
  for (const char *p = key; *p; ++p) {
    if (*p == '/') b += 0.5f;
  }
  return b > 3.0f ? 3.0f : b;
}

static mg_err_t anchor_lookup_unlocked(sqlite3 *db, const char *const *keys, size_t n_keys,
                                       const char *project, int max_df,
                                       mg_anchor_hit_t *out, int max_out, int *out_count) {
  sqlite3_stmt *by_anchor = NULL, *by_source = NULL, *scope = NULL;
  acc_t *acc;
  int n = 0, rc;
  char sql[512];
  mg_err_t err = MG_OK;

  *out_count = 0;
  if (n_keys == 0u || max_out <= 0) return MG_OK;
  if (max_df <= 0) max_df = RECALL_DEFAULT_MAX_DF;
  acc = (acc_t *)calloc(RECALL_MAX_HITS, sizeof(*acc));
  if (!acc) return MG_ERR_OOM;

  sqlite3_snprintf((int)sizeof(sql), sql,
    "SELECT a.node_id FROM node_anchors a JOIN nodes n ON n.id = a.node_id "
    "WHERE a.anchor = ? AND %s LIMIT ?;", LIVE);
  if (prep(db, sql, &by_anchor) != MG_OK) err = MG_ERR_STORAGE;
  sqlite3_snprintf((int)sizeof(sql), sql,
    "SELECT ns.node_id FROM sources src JOIN node_sources ns ON ns.source_id = src.id "
    "JOIN nodes n ON n.id = ns.node_id "
    "WHERE src.kind = 'file' AND (lower(src.locator) = ?1 OR lower(src.locator) LIKE '%%/' || ?1) "
    "AND %s LIMIT ?2;", LIVE);
  if (err == MG_OK && prep(db, sql, &by_source) != MG_OK) err = MG_ERR_STORAGE;

  for (size_t k = 0u; k < n_keys && err == MG_OK; ++k) {
    const void *ids[RECALL_DEFAULT_MAX_DF * 4];
    unsigned char buf[RECALL_DEFAULT_MAX_DF * 4][MG_NODE_ID_BYTES];
    int df = 0, cap = max_df < RECALL_DEFAULT_MAX_DF * 4 ? max_df : RECALL_DEFAULT_MAX_DF * 4;
    float w;
    if (!keys[k] || !*keys[k]) continue;

    sqlite3_reset(by_anchor);
    sqlite3_bind_text(by_anchor, 1, keys[k], -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(by_anchor, 2, cap + 1);
    while ((rc = sqlite3_step(by_anchor)) == SQLITE_ROW) {
      if (df < cap) {
        memcpy(buf[df], sqlite3_column_blob(by_anchor, 0), MG_NODE_ID_BYTES);
        ids[df] = buf[df];
      }
      df++;
    }
    if (rc != SQLITE_DONE) { err = MG_ERR_STORAGE; break; }
    if (df > 0 && df <= cap) {   /* over the cap: too common to mean anything */
      w = path_bonus(keys[k]) / (1.0f + (float)log((double)df));
      for (int i = 0; i < df; ++i) acc_add(acc, &n, ids[i], keys[k], w);
    }

    /* a note written from this very file is the strongest match there is */
    if (strchr(keys[k], '.') || strchr(keys[k], '/')) {
      sqlite3_reset(by_source);
      sqlite3_bind_text(by_source, 1, keys[k], -1, SQLITE_TRANSIENT);
      sqlite3_bind_int(by_source, 2, cap);
      while ((rc = sqlite3_step(by_source)) == SQLITE_ROW) {
        acc_add(acc, &n, sqlite3_column_blob(by_source, 0), keys[k], 1.5f * path_bonus(keys[k]));
      }
      if (rc != SQLITE_DONE) { err = MG_ERR_STORAGE; break; }
    }
  }

  if (err == MG_OK && project && *project && n > 0) {
    if (prep(db, "SELECT project FROM node_scope WHERE node_id = ?;", &scope) != MG_OK) {
      err = MG_ERR_STORAGE;
    }
    for (int i = 0; i < n && err == MG_OK; ++i) {
      sqlite3_reset(scope);
      sqlite3_bind_blob(scope, 1, acc[i].hit.id, MG_NODE_ID_BYTES, SQLITE_TRANSIENT);
      rc = sqlite3_step(scope);
      if (rc == SQLITE_ROW) {
        const unsigned char *p = sqlite3_column_text(scope, 0);
        acc[i].hit.score *= (p && !strcmp((const char *)p, project)) ? 1.5f : 0.3f;
      } else if (rc != SQLITE_DONE) {
        err = MG_ERR_STORAGE;
      }
    }
  }
  sqlite3_finalize(by_anchor);
  sqlite3_finalize(by_source);
  sqlite3_finalize(scope);

  if (err == MG_OK) {
    qsort(acc, (size_t)n, sizeof(*acc), cmp_acc);
    if (n > max_out) n = max_out;
    for (int i = 0; i < n; ++i) out[i] = acc[i].hit;
    *out_count = n;
  }
  free(acc);
  return err;
}

mg_err_t mg_storage_anchor_lookup(mg_storage_t *s, const char *const *keys, size_t n_keys,
                                  const char *project, int max_df,
                                  mg_anchor_hit_t *out, int max_out, int *out_count) {
  if (!out || !out_count || (!keys && n_keys > 0u)) return MG_ERR_INVALID_ARG;
  RECALL_LOCKED(s, anchor_lookup_unlocked(mg_storage_sqlite(s), keys, n_keys, project, max_df,
                                          out, max_out, out_count));
}

/* ----------------------------------------------------------------- gaps */

static mg_err_t gap_record_unlocked(sqlite3 *db, const char *project, const char *kind,
                                    const char *key, int64_t now_ms, int64_t *misses) {
  sqlite3_stmt *stmt = NULL;
  int rc;
  if (misses) *misses = 0;
  if (prep(db,
      "INSERT INTO gaps(project, kind, key, misses, first_ts, last_ts) VALUES(?1, ?2, ?3, 1, ?4, ?4) "
      "ON CONFLICT(project, kind, key) DO UPDATE SET misses = misses + 1, last_ts = excluded.last_ts;",
      &stmt) != MG_OK) {
    return MG_ERR_STORAGE;
  }
  sqlite3_bind_text(stmt, 1, project ? project : "", -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, kind, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, key, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 4, now_ms);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) return MG_ERR_STORAGE;
  if (!misses) return MG_OK;
  if (prep(db, "SELECT misses FROM gaps WHERE project = ? AND kind = ? AND key = ?;", &stmt) != MG_OK) {
    return MG_ERR_STORAGE;
  }
  sqlite3_bind_text(stmt, 1, project ? project : "", -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, kind, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, key, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  if (rc == SQLITE_ROW) *misses = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return rc == SQLITE_ROW ? MG_OK : MG_ERR_STORAGE;
}

mg_err_t mg_storage_gap_record(mg_storage_t *s, const char *project, const char *kind,
                               const char *key, int64_t now_ms, int64_t *misses) {
  if (!kind || !*kind || !key || !*key) return MG_ERR_INVALID_ARG;
  RECALL_LOCKED(s, gap_record_unlocked(mg_storage_sqlite(s), project, kind, key, now_ms, misses));
}

void mg_gaps_free(mg_gap_t *gaps, size_t count) {
  if (!gaps) return;
  for (size_t i = 0u; i < count; ++i) {
    free(gaps[i].project);
    free(gaps[i].kind);
    free(gaps[i].key);
  }
  free(gaps);
}

static char *col_dup(sqlite3_stmt *stmt, int col) {
  const unsigned char *t = sqlite3_column_text(stmt, col);
  size_t n = t ? strlen((const char *)t) : 0u;
  char *out = (char *)malloc(n + 1u);
  if (out) {
    if (n) memcpy(out, t, n);
    out[n] = '\0';
  }
  return out;
}

/* Does any live node answer this key now? */
static int gap_closed(sqlite3 *db, const char *kind, const char *key, const char *project) {
  mg_anchor_list_t keys = {0};
  mg_anchor_hit_t hit;
  int n = 0;
  if (!strcmp(kind, "file")) (void)mg_anchors_from_path(key, &keys);
  else                       (void)mg_anchor_list_add(&keys, key, strlen(key));
  (void)anchor_lookup_unlocked(db, (const char *const *)keys.items, keys.n, project, 0, &hit, 1, &n);
  mg_anchor_list_free(&keys);
  return n > 0;
}

static mg_err_t gaps_list_unlocked(sqlite3 *db, const char *project, int limit,
                                   mg_gap_t **out, size_t *out_count) {
  sqlite3_stmt *stmt = NULL;
  mg_gap_t *gaps = NULL;
  size_t n = 0u, cap = 0u;
  int rc;
  mg_err_t err = MG_OK;

  *out = NULL;
  *out_count = 0u;
  if (limit <= 0) limit = 20;
  if (prep(db, project
      ? "SELECT project, kind, key, misses, first_ts, last_ts FROM gaps WHERE project = ? "
        "ORDER BY misses DESC, last_ts DESC;"
      : "SELECT project, kind, key, misses, first_ts, last_ts FROM gaps "
        "ORDER BY misses DESC, last_ts DESC;", &stmt) != MG_OK) {
    return MG_ERR_STORAGE;
  }
  if (project) sqlite3_bind_text(stmt, 1, project, -1, SQLITE_TRANSIENT);
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW && n < (size_t)limit) {
    mg_gap_t g;
    g.project = col_dup(stmt, 0);
    g.kind = col_dup(stmt, 1);
    g.key = col_dup(stmt, 2);
    g.misses = sqlite3_column_int64(stmt, 3);
    g.first_ts = sqlite3_column_int64(stmt, 4);
    g.last_ts = sqlite3_column_int64(stmt, 5);
    if (!g.project || !g.kind || !g.key) {
      free(g.project); free(g.kind); free(g.key);
      err = MG_ERR_OOM;
      break;
    }
    if (gap_closed(db, g.kind, g.key, g.project)) {
      free(g.project); free(g.kind); free(g.key);
      continue;
    }
    if (n == cap) {
      size_t ncap = cap ? cap * 2u : 16u;
      mg_gap_t *grown = (mg_gap_t *)realloc(gaps, ncap * sizeof(*grown));
      if (!grown) {
        free(g.project); free(g.kind); free(g.key);
        err = MG_ERR_OOM;
        break;
      }
      gaps = grown;
      cap = ncap;
    }
    gaps[n++] = g;
  }
  if (err == MG_OK && rc != SQLITE_ROW && rc != SQLITE_DONE) err = MG_ERR_STORAGE;
  sqlite3_finalize(stmt);
  if (err != MG_OK) {
    mg_gaps_free(gaps, n);
    return err;
  }
  *out = gaps;
  *out_count = n;
  return MG_OK;
}

mg_err_t mg_storage_gaps_list(mg_storage_t *s, const char *project, int limit,
                              mg_gap_t **out, size_t *out_count) {
  if (!out || !out_count) return MG_ERR_INVALID_ARG;
  RECALL_LOCKED(s, gaps_list_unlocked(mg_storage_sqlite(s), project, limit, out, out_count));
}

static mg_err_t gap_dismiss_unlocked(sqlite3 *db, const char *project, const char *key,
                                     int64_t *removed) {
  sqlite3_stmt *stmt = NULL;
  int rc;
  if (removed) *removed = 0;
  if (prep(db, project ? "DELETE FROM gaps WHERE key = ?1 AND project = ?2;"
                       : "DELETE FROM gaps WHERE key = ?1;", &stmt) != MG_OK) {
    return MG_ERR_STORAGE;
  }
  sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
  if (project) sqlite3_bind_text(stmt, 2, project, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) return MG_ERR_STORAGE;
  if (removed) *removed = sqlite3_changes(db);
  return MG_OK;
}

mg_err_t mg_storage_gap_dismiss(mg_storage_t *s, const char *project, const char *key,
                                int64_t *removed) {
  if (!key || !*key) return MG_ERR_INVALID_ARG;
  RECALL_LOCKED(s, gap_dismiss_unlocked(mg_storage_sqlite(s), project, key, removed));
}
