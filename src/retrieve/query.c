/* mg_op_query: cache lookup with multi-signal gating.
 *
 * Decision flow:
 *   1. Embed query text -> q.
 *   2. vector_topk(q, 1) -> top1.
 *   3. Sanity floor: if no candidate or s_vec < 0.3 -> MISS + fallback retrieve.
 *   4. Get candidate node, compute s_lex via trigram Jaccard.
 *   5. mg_verify_score() fills s_jaccard, s_ce, hit_level.
 *   6. STRONG -> touch_access, return title+body.
 *      WEAK   -> return title only (no body).
 *      NONE   -> MISS + fallback retrieve.
 *
 * Side effects:
 *   - On STRONG hit: mg_storage_touch_access(top1.id).
 *   - On any non-empty top1 (HIT or MISS): record_sample(kind=1, s_vec).
 *   - signals_only=true suppresses BOTH side effects (read-only inspection).
 *
 * Result map (handler writes a single mpack VALUE):
 *
 *  HIT (STRONG | WEAK):
 *   { "hit": "STRONG"|"WEAK", "id_hex", "title",
 *     "body": string|nil,
 *     "signals": { s_vec, s_lex, s_jaccard, s_ce|nil } }
 *
 *  MISS:
 *   { "hit": "MISS",
 *     "fallback_retrieve": { results, distinct_keywords },
 *     "signals": { ... } }
 *
 *  explain=true adds "candidates": [{ id_hex, title, vec_rank, hit, signals }]
 *  to either shape: every candidate the verifier scored, in vector order.
 */

#include "internal.h"
#include "graft/storage.h"
#include "graft/embed.h"
#include "graft/verify.h"
#include "graft/config.h"
#include "graft/types.h"
#include "graft/error.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MG_QUERY_VEC_SANITY_FLOOR 0.3f
#define MG_QUERY_SAMPLE_KIND      1   /* "query_top1" */
#define MG_QUERY_MARGIN_MIN_CAND   4   /* fewer scored candidates: legacy gate */

static const char *hit_label(mg_hit_t h) {
    switch (h) {
        case MG_HIT_STRONG: return "STRONG";
        case MG_HIT_WEAK:   return "WEAK";
        default:            return "NONE";
    }
}

static void write_signals_map(mpack_writer_t *w,
                              const mg_verify_signals_t *sig) {
    mpack_build_map(w);
    mpack_write_cstr(w, "s_vec");     mpack_write_float(w, sig->s_vec);
    mpack_write_cstr(w, "s_lex");     mpack_write_float(w, sig->s_lex);
    mpack_write_cstr(w, "s_jaccard"); mpack_write_float(w, sig->s_jaccard);
    mpack_write_cstr(w, "s_ce");
    if (!isnan(sig->s_ce)) mpack_write_float(w, sig->s_ce);
    else                   mpack_write_nil(w);
    /* only with verification.gate = margin, so the legacy map is unchanged */
    if (!isnan(sig->s_margin)) {
        mpack_write_cstr(w, "s_margin");
        mpack_write_float(w, sig->s_margin);
    }
    mpack_complete_map(w);
}

/* One verified candidate, kept only when the caller asked for `explain`. */
typedef struct {
    mg_node_id_t id;
    char *title;
    mg_node_state_t state;
    int vec_rank;
    mg_verify_signals_t sig;
} query_candidate_t;

typedef struct {
    query_candidate_t items[16];
    int n;
    bool enabled;
} query_explain_t;

static void explain_free(query_explain_t *x) {
    for (int i = 0; i < x->n; ++i) free(x->items[i].title);
    x->n = 0;
}

static void explain_add(query_explain_t *x, const mg_node_id_t id, const char *title,
                        mg_node_state_t state, int vec_rank, const mg_verify_signals_t *sig) {
    if (!x->enabled || x->n >= (int)(sizeof(x->items) / sizeof(x->items[0]))) return;
    query_candidate_t *c = &x->items[x->n++];
    memcpy(c->id, id, MG_NODE_ID_BYTES);
    size_t len = title ? strlen(title) : 0;
    c->title = (char *)malloc(len + 1);
    if (c->title) {
        if (len) memcpy(c->title, title, len);
        c->title[len] = '\0';
    }
    c->state = state;
    c->vec_rank = vec_rank;
    c->sig = *sig;
}

/* "candidates": every candidate the verifier scored, in vector order, so a
 * caller can see why the answer was STRONG, WEAK or MISS. */
static void write_candidates(mpack_writer_t *w, const query_explain_t *x) {
    if (!x->enabled) return;
    mpack_write_cstr(w, "candidates");
    mpack_build_array(w);
    for (int i = 0; i < x->n; ++i) {
        const query_candidate_t *c = &x->items[i];
        char id_hex[2 * MG_NODE_ID_BYTES + 1];
        mg_retrieve_hex_encode(c->id, MG_NODE_ID_BYTES, id_hex);
        mpack_build_map(w);
        mpack_write_cstr(w, "id_hex");   mpack_write_cstr(w, id_hex);
        mpack_write_cstr(w, "title");    mpack_write_cstr(w, c->title ? c->title : "");
        mpack_write_cstr(w, "state");    mpack_write_cstr(w, mg_node_state_name(c->state));
        mpack_write_cstr(w, "vec_rank"); mpack_write_int(w, c->vec_rank);
        mpack_write_cstr(w, "hit");      mpack_write_cstr(w, hit_label(c->sig.hit_level));
        mpack_write_cstr(w, "signals");
        write_signals_map(w, &c->sig);
        mpack_complete_map(w);
    }
    mpack_complete_array(w);
}

static void write_miss(mg_ctx_t *ctx,
                       const char *text,
                       const mg_embedding_t q,
                       const mg_verify_signals_t *sig,
                       const query_explain_t *explain,
                       mpack_writer_t *result) {
    mpack_build_map(result);

    mpack_write_cstr(result, "hit");
    mpack_write_cstr(result, "MISS");

    mpack_write_cstr(result, "fallback_retrieve");
    /* Run RRF; if it fails internally we still want a map placeholder.
     * Use a tighter cap than the standalone retrieve op: a MISS fallback is a
     * "by the way" hint, not the answer, and a wide list of neighbors can blow
     * the agent's context on broad queries (e.g. single-keyword lookups). */
    int fallback_k = ctx->config->query_fallback_top_k;
    if (fallback_k <= 0) fallback_k = 5;
    if (fallback_k > ctx->config->retrieve_top_k && ctx->config->retrieve_top_k > 0)
        fallback_k = ctx->config->retrieve_top_k;
    if (mg_retrieve_run_rrf(ctx, text, q,
                            fallback_k, result) != MG_OK) {
        /* run_rrf may have left writer in error state. Best-effort: write nil. */
        mpack_write_nil(result);
    }

    mpack_write_cstr(result, "signals");
    write_signals_map(result, sig);
    write_candidates(result, explain);

    mpack_complete_map(result);
}

static float query_verification_rank(const mg_verify_signals_t *sig) {
    float ce = !isnan(sig->s_ce) ? sig->s_ce : 0.0f;
    float level = 0.0f;

    if (sig->hit_level == MG_HIT_STRONG) {
        level = 2.0f;
    } else if (sig->hit_level == MG_HIT_WEAK) {
        level = 1.0f;
    }

    return level +
           (0.45f * ce) +
           (0.25f * sig->s_lex) +
           (0.20f * sig->s_jaccard) +
           (0.10f * sig->s_vec);
}

mg_err_t mg_op_query(mg_ctx_t *ctx, mpack_node_t args, mpack_writer_t *result) {
    enum { QUERY_VERIFY_TOP_K = 10 };

    if (!ctx || !ctx->storage || !ctx->embed || !ctx->config || !result)
        return MG_ERR_INVALID_ARG;

    char *text = mg_retrieve_node_str_dup(mpack_node_map_cstr(args, "text"));
    if (!text) return MG_ERR_INVALID_ARG;

    bool signals_only = false;
    mpack_node_t so_node = mpack_node_map_cstr_optional(args, "signals_only");
    if (!mpack_node_is_missing(so_node) && !mpack_node_is_nil(so_node)) {
        if (mpack_node_type(so_node) != mpack_type_bool) {
            free(text);
            return MG_ERR_INVALID_ARG;
        }
        signals_only = mpack_node_bool(so_node);
    }

    query_explain_t explain = {0};
    mpack_node_t ex_node = mpack_node_map_cstr_optional(args, "explain");
    if (!mpack_node_is_missing(ex_node) && !mpack_node_is_nil(ex_node)) {
        if (mpack_node_type(ex_node) != mpack_type_bool) {
            free(text);
            return MG_ERR_INVALID_ARG;
        }
        explain.enabled = mpack_node_bool(ex_node);
    }

    mg_embedding_t q;
    mg_err_t e = mg_embed_text(ctx->embed, text, q);
    if (mg_embed_lexical(ctx->config, e)) {
        mg_verify_signals_t empty = {0};
        empty.s_ce = empty.s_margin = NAN;
        empty.hit_level = MG_HIT_NONE;
        write_miss(ctx, text, NULL, &empty, &explain, result);
        free(text);
        return MG_OK;
    }
    if (e != MG_OK) { free(text); return e; }

    mg_node_score_t candidates[QUERY_VERIFY_TOP_K];
    int n_candidates = 0;
    e = mg_storage_vector_topk(ctx->storage, q, QUERY_VERIFY_TOP_K,
                               candidates, &n_candidates);
    if (e != MG_OK) { free(text); return e; }

    /* No candidate at all: pure MISS, no signals available. */
    if (n_candidates == 0) {
        mg_verify_signals_t empty = {0};
        empty.s_ce = NAN;
        empty.s_margin = NAN;
        empty.hit_level = MG_HIT_NONE;
        write_miss(ctx, text, q, &empty, &explain, result);
        free(text);
        return MG_OK;
    }

    if (!signals_only) {
        (void)mg_storage_record_sample(ctx->storage,
                                       MG_QUERY_SAMPLE_KIND,
                                       candidates[0].score);
    }

    /* Sanity floor before paying for verify: definite MISS. Vector results are
     * sorted descending, so if top-1 is below floor every later candidate is too. */
    if (candidates[0].score < MG_QUERY_VEC_SANITY_FLOOR) {
        mg_verify_signals_t sig = {0};
        sig.s_vec = candidates[0].score;
        sig.s_ce = NAN;
        sig.s_margin = NAN;
        sig.hit_level = MG_HIT_NONE;
        write_miss(ctx, text, q, &sig, &explain, result);
        free(text);
        return MG_OK;
    }

    mg_node_t best_node = {0};
    mg_node_id_t best_id = {0};
    mg_verify_signals_t best_sig = {0};
    best_sig.s_ce = NAN;
    best_sig.s_margin = NAN;
    best_sig.hit_level = MG_HIT_NONE;
    float best_rank = -1.0f;
    bool have_best_hit = false;

    mg_verify_signals_t best_miss_sig = {0};
    best_miss_sig.s_ce = NAN;
    best_miss_sig.s_margin = NAN;
    best_miss_sig.hit_level = MG_HIT_NONE;
    float best_miss_rank = -1.0f;

    /* every scored candidate, for the margin gate */
    mg_verify_signals_t scored[QUERY_VERIFY_TOP_K];
    int scored_idx[QUERY_VERIFY_TOP_K];
    int n_scored = 0;

    for (int i = 0; i < n_candidates; ++i) {
        if (candidates[i].score < MG_QUERY_VEC_SANITY_FLOOR) {
            continue;
        }

        mg_node_t cand = {0};
        e = mg_storage_get_node(ctx->storage, candidates[i].id, &cand);
        if (e != MG_OK) {
            mg_node_free(&best_node);
            explain_free(&explain);
            free(text);
            return e;
        }

        /* MVP s_lex proxy: trigram Jaccard between query text and candidate
         * title (BM25 scores aren't directly comparable across queries
         * without per-query normalization, and Jaccard is bounded in [0,1]). */
        float s_lex = mg_text_trigram_jaccard(text,
                                              cand.title ? cand.title : "");

        mg_verify_signals_t sig = {0};
        sig.s_ce = NAN;
        e = mg_verify_score((mg_verify_ctx_t *)ctx->verify,
                            text, cand.title ? cand.title : "",
                            candidates[i].score, s_lex, &sig);
        if (e != MG_OK) {
            mg_node_free(&cand);
            mg_node_free(&best_node);
            explain_free(&explain);
            free(text);
            return e;
        }
        explain_add(&explain, candidates[i].id, cand.title, cand.state, i + 1, &sig);
        scored[n_scored] = sig;
        scored_idx[n_scored++] = i;

        float rank = query_verification_rank(&sig);
        if (sig.hit_level == MG_HIT_STRONG || sig.hit_level == MG_HIT_WEAK) {
            if (!have_best_hit || rank > best_rank) {
                mg_node_free(&best_node);
                best_node = cand;
                cand = (mg_node_t){0};
                memcpy(best_id, candidates[i].id, MG_NODE_ID_BYTES);
                best_sig = sig;
                best_rank = rank;
                have_best_hit = true;
            }
        } else if (rank > best_miss_rank) {
            best_miss_sig = sig;
            best_miss_rank = rank;
        }

        mg_node_free(&cand);
    }

    /* Margin gate (verification.gate = margin). An absolute cosine says
     * little on a large graph: the tenth neighbour of an unrelated question
     * scores almost as high as the first. What separates a real match is
     * how far it stands above the other candidates, so the level is decided
     * on margin = s_vec - mean(s_vec of the others) + w * s_lex. With too
     * few candidates the mean means nothing and the legacy rules decide. */
    if (ctx->config->verify_gate_margin && n_scored >= MG_QUERY_MARGIN_MIN_CAND) {
        const mg_config_t *cfg = ctx->config;
        float sum = 0.0f, best_sel = -1e9f;
        int sel = 0;
        for (int i = 0; i < n_scored; ++i) {
            float pick = scored[i].s_vec + cfg->verify_margin_select_lex * scored[i].s_lex;
            sum += scored[i].s_vec;
            if (pick > best_sel) { best_sel = pick; sel = i; }
        }
        for (int i = 0; i < n_scored; ++i) {
            float others = (sum - scored[i].s_vec) / (float)(n_scored - 1);
            scored[i].s_margin = scored[i].s_vec - others +
                                 cfg->verify_margin_lex_weight * scored[i].s_lex;
            scored[i].hit_level = MG_HIT_NONE;
        }
        {
            mg_verify_signals_t *w = &scored[sel];
            bool ce_ok = isnan(w->s_ce) || w->s_ce >= cfg->strong_hit_min_ce;
            if (w->s_margin >= cfg->verify_margin_strong_min && ce_ok) w->hit_level = MG_HIT_STRONG;
            else if (w->s_margin >= cfg->verify_margin_weak_min)        w->hit_level = MG_HIT_WEAK;
        }
        for (int i = 0; i < n_scored && i < explain.n; ++i) explain.items[i].sig = scored[i];
        mg_node_free(&best_node);
        have_best_hit = false;
        best_miss_sig = scored[sel];
        if (scored[sel].hit_level != MG_HIT_NONE) {
            memcpy(best_id, candidates[scored_idx[sel]].id, MG_NODE_ID_BYTES);
            e = mg_storage_get_node(ctx->storage, best_id, &best_node);
            if (e != MG_OK) {
                explain_free(&explain);
                free(text);
                return e;
            }
            best_sig = scored[sel];
            have_best_hit = true;
        }
    }

    if (have_best_hit) {
        if (!signals_only && best_sig.hit_level == MG_HIT_STRONG) {
            (void)mg_storage_touch_access(ctx->storage, best_id);
        }

        char id_hex[2 * MG_NODE_ID_BYTES + 1];
        mg_retrieve_hex_encode(best_id, MG_NODE_ID_BYTES, id_hex);

        mpack_build_map(result);

        mpack_write_cstr(result, "hit");
        mpack_write_cstr(result, hit_label(best_sig.hit_level));

        mpack_write_cstr(result, "id_hex");
        mpack_write_cstr(result, id_hex);

        mpack_write_cstr(result, "title");
        mpack_write_cstr(result, best_node.title ? best_node.title : "");

        /* STALE notes stay searchable for context, but a caller must be
         * able to tell them from ACTIVE ones before relying on them. */
        mpack_write_cstr(result, "state");
        mpack_write_cstr(result, mg_node_state_name(best_node.state));

        mpack_write_cstr(result, "body");
        if (best_sig.hit_level == MG_HIT_STRONG) {
            mpack_write_cstr(result, best_node.body ? best_node.body : "");
        } else {
            mpack_write_nil(result);
        }

        mpack_write_cstr(result, "signals");
        write_signals_map(result, &best_sig);
        write_candidates(result, &explain);

        mpack_complete_map(result);

        mg_node_free(&best_node);
        explain_free(&explain);
        free(text);
        return MG_OK;
    }

    /* MG_HIT_NONE: MISS with fallback, carrying the strongest verified miss. */
    mg_node_free(&best_node);
    write_miss(ctx, text, q, &best_miss_sig, &explain, result);
    explain_free(&explain);
    free(text);
    return MG_OK;
}
