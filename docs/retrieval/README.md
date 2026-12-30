# Retrieval

This is the heart of graft. Three orthogonal operations, each with a different shape, each tuned for a different question:

| Op | Question it answers | Cost | Returns |
| -- | ------------------- | ---- | ------- |
| `query`    | "Have I solved this before? Give me the answer with high confidence." | One-shot, ~30–80 ms warm | At most **one** verified node + signals. |
| `retrieve` | "Show me the top-k most relevant memories." | Three lists + RRF fusion | Up to `top_k` ranked nodes. |
| `explore`  | "Walk the graph from a topic, follow keyword/semantic edges, give me the connected sub-graph." | Beam search × depth | Visited nodes + traversed edges. |

The pipelines share two building blocks:

- the **embedding** (`mg_embed_text` over BGE-M3),
- the **verification stack** (`mg_verify_score` — trigram Jaccard + cosine + optional cross-encoder).

---

## 1. `query` — cache lookup with multi-signal gating

```
embed(q)
   │
   ▼
vector_topk(10)
   │
   ▼
for each candidate i (sorted by s_vec desc):
    s_lex     = trigram_jaccard(query, candidate.title)
    s_vec     = candidate.cosine
    s_jaccard = same as s_lex (kept for symmetry; CE-aware future)
    s_ce      = -1 if cross-encoder disabled
    hit_level = mg_verify_score(...)
    rank_i    = 2·(STRONG) + 1·(WEAK)
              + 0.45·s_ce + 0.25·s_lex + 0.20·s_jaccard + 0.10·s_vec
   │
   ▼
pick the best HIT (STRONG or WEAK) by rank;
otherwise: MISS + fallback_retrieve(k = query_fallback_top_k)
```

### Gating

`mg_verify_score` makes the call:

```c
strong = (CE on  ? s_ce >= cfg.strong_hit_min_ce : true)
       && s_lex  >= cfg.strong_hit_min_lex
       && s_vec  >= 0.7f;

weak   = !strong
       && s_vec  >= cfg.weak_hit_min_vec
       && s_lex  >= cfg.min_lex_overlap;
```

Default thresholds:

| Field | Default | Where |
| ----- | ------- | ----- |
| Vector sanity floor (early MISS)       | `0.30` | hard-coded |
| `s_vec` for STRONG, lexical path       | `0.70` | `verification.lex_strong_min_vec` |
| `s_lex` for STRONG, lexical path       | `0.15` | `cache.strong_hit_min_lex` |
| `s_vec` for STRONG, semantic path      | `0.75` | `verification.sem_strong_min_vec` |
| `s_vec` for WEAK                       | `0.85` | `cache.weak_hit_min_vec` |
| `s_lex` for WEAK                       | `0.05` | `cache.min_lex_overlap` |
| `s_ce` for STRONG (when CE enabled)    | `0.60` | `cache.strong_hit_min_ce` |

The `cache.weak_hit_min_vec >= STRONG vector floor` ordering is intentional: a WEAK hit requires **more** vector similarity than a STRONG hit because it gets *less* lexical / CE confirmation. In practice WEAK is rare.

Why not stricter STRONG thresholds? [`bench/`](../../bench/) tried raising them (0.75 / 0.80, WEAK from 0.75): confident answers to unanswerable questions halved, but answers that were right dropped to WEAK, which carries no body. An agent given a wrong note set it aside every time; an agent given only a title lost the answer. End to end the stricter values were worse, so the defaults stayed.

`graft query --explain` lists every candidate the verifier scored, with its vector rank and signals, to see why a question got the answer it did.

### The margin gate (opt-in)

```yaml
verification:
  gate: margin        # default: legacy (the rules above)
```

An absolute cosine says little on a real graph. On a 1,300-note graph the cosine between a question and an **unrelated** note already sits around 0.68, and the first candidate's median is 0.77: the `0.75` STRONG floor is inside the noise, so an unanswerable question often gets a confident answer. What separates a right answer from a wrong one is not how high the first candidate scores but **how far it stands out from the others**.

With `gate: margin`, among the candidates the verifier scored (top 10):

```text
pick   j      = argmax( s_vec + 0.3 * s_lex )
margin        = s_vec[j] - mean(s_vec of the other candidates) + 0.5 * s_lex[j]
STRONG  if margin >= 0.093     (verification.margin_strong_min)
WEAK    if margin >= 0.069     (verification.margin_weak_min)
MISS    otherwise
```

It costs nothing: the same signals, one subtraction, no model call. With fewer than 4 scored candidates there is no population to stand out from, and the legacy rules decide. The `signals` map gains `s_margin`.

Measured on a copy of a real graph plus the bench corpus (1,409 notes, held-out questions; thresholds chosen on the dev half):

| | legacy | margin |
| --- | --- | --- |
| Right note returned as STRONG | 73% | 65% (+7% as WEAK) |
| Wrong note returned as STRONG | 38 | 14 |
| Precision of a STRONG hit | 0.75 | 0.88 |
| Unanswerable questions answered STRONG | 75% | 30% |

It is opt-in because it trades some STRONG hits for WEAK ones, and the note on stricter thresholds above showed that trade can lose end to end when a WEAK hit carries nothing. The prompt hook now injects the title of a WEAK hit, which is what makes the trade worth trying; the default stays `legacy` until the end-to-end bench confirms it.

### What you actually get back

**STRONG** — agent can quote the body:

```json
{
  "hit":   "STRONG",
  "id_hex": "...",
  "title":  "...",
  "state":  "active",
  "body":   "...",
  "signals": { "s_vec": 0.91, "s_lex": 0.42, "s_jaccard": 0.38, "s_ce": null }
}
```

**WEAK** — agent should treat it as a hint, not a fact. The body is `null` on purpose:

```json
{
  "hit":   "WEAK",
  "id_hex": "...",
  "title":  "...",
  "state":  "active",
  "body":   null,
  "signals": { "s_vec": 0.86, "s_lex": 0.07, "s_jaccard": 0.09, "s_ce": null }
}
```

**MISS** — no candidate passed gating. The fallback gives the agent up to 5 close-but-not-good-enough neighbours so it doesn't have to re-issue a wider call:

```json
{
  "hit":  "MISS",
  "fallback_retrieve": {
    "results": [{ "id_hex": "...", "title": "...", "state": "active", "score": 0.014 }, ...],
    "distinct_keywords": ["..."]
  },
  "signals": { "s_vec": 0.21, ... }
}
```

`state` is the matched node's lifecycle state, `active` or `stale` (the same field appears on every `retrieve` result, every `explore` node and every `--explain` candidate). A STALE note is still searchable, because doubtful context beats none, but it can come back as a `STRONG` hit: treat a stale hit as a lead to verify against the current code and sources, never as an answer. The Claude Code prompt hook says so explicitly when it injects one.

### Side effects

- On STRONG: `mg_storage_touch_access(top1.id)` — bumps `access_count` and `last_access`. The `analytics` report uses these to identify "champion" nodes.
- On any non-empty `top1`: a row in `similarity_samples` with `kind=1`. Powers the `query_top1` percentiles in `graft stats`.
- `signals_only: true` (advanced; HTTP layer) suppresses both side effects, for read-only inspection.

---

## 2. `retrieve` — hybrid top-k via Reciprocal Rank Fusion

```
embed(q)
   │
   ▼
R_vec      = vector_topk(50)           (cosine on title embedding)
R_bm25_t   = fts5_search(50, title)    (BM25 over title only, any query word)
R_bm25_b   = fts5_search(50, body)     (BM25 over body only, any query word)
R_anchor   = anchor_lookup(50)         (notes naming a file / symbol / flag / code that the query names)
   │
   ▼
for each list L_i and each candidate c at rank r (1-indexed):
    rrf[c] += w_i / (k_const + r)      (w_vec = 1, w_bm25 = retrieval.lexical_weight = 0.1,
                                        w_anchor = retrieval.anchor_weight = 0.5)

return top-K of rrf  (default K = retrieval.top_k = 25)
```

Why these lists:

- **`R_vec`** catches paraphrases. ("HikariCP pool exhaustion" finds "connection pool starvation".)
- **`R_bm25_t`** catches exact phrasing in the **retrieval anchor**. A title-level hit is a much stronger signal than a body-level hit.
- **`R_bm25_b`** catches incidental keyword overlap in the prose. Lower-confidence than the title, but recovers cases where the body uses different wording from the title.
- **`R_anchor`** catches exact names. When the query contains a file path, an identifier (`snake_case`, `camelCase`), a `--flag` or an error code, the notes that contain the same key vote here. The list is empty for a query with no such token, so plain-language questions are unaffected. A key carried by more than 8 notes is ignored (it is a product name, not a pointer). On the 1,409-note evaluation graph: recall@1 0.760 → 0.773, MRR@10 0.830 → 0.838 over 304 held-out questions, most of which name nothing; the gain is on the ones that do. `graft about` queries this index alone (see [CLI → about](../cli/README.md#about)).

Why the BM25 lists match **any** query word and vote at a tenth of the vector list:

- With every word required (FTS5's implicit AND), a natural-language question almost never matches: some word of it is always missing from the note, and the lists came back empty for 90 of 90 held-out questions. Matching any word (OR), BM25 ranks notes by how much of the question they share.
- At full weight those OR lists hurt: a generic word can rank an unrelated note first, and two lexical votes outvote a correct vector list. As a small tie-breaker they help exactly where vectors are weakest, team-specific vocabulary (service names, commands, flags): on the extended benchmark, held-out project questions ranked better 18 times and worse 7, with general questions unchanged. Measurements: [`bench/results/2026-10-05-fts-match`](../../bench/results/2026-10-05-fts-match/README.md), [`bench/results/2026-10-06-lexical-weight`](../../bench/results/2026-10-06-lexical-weight/README.md).

Score arithmetic:

- `k_const = 60` (config `retrieval.rrf_k_const`) — the standard RRF constant.
- Theoretical max per node: `(1 + 2 × 0.1 + 0.5) / (60 + 1) ≈ 0.0279` (rank-1 in all four at the default weights); a vector-only rank 1 scores `1/61 ≈ 0.0164`.
- Scores are only comparable within one response: they rank, they do not measure confidence. Use `query` for a gated answer.

`distinct_keywords` is a flat list of every keyword present on the returned nodes. Useful for the viewer's keyword chips and for the agent's `/recall` follow-ups.

### When to use `retrieve` vs `query`

- `query` when you want **one** answer with high confidence, suitable for being injected into the agent's context as a quote.
- `retrieve` when you want a small ranked list — to choose between candidates, to render a list in the UI, or to feed an LLM doing the final selection itself.

The agent integrations follow a coarse rule: **`query` first, fall back to `retrieve` on MISS**. That's what the [`recall`](../integrations/) skill does.

---

## 3. `explore` — beam search over the memory graph

```
embed(q) → q_vec
keyword filter K_set = upsert each requested keyword

seeds = vector_topk(q_vec, 2·beam_width)
seeds = filter(seeds where node has at least one KEYWORD edge with kw_id in K_set)
        (skip filter if K_set is empty)

for step in 1..depth:
    for each beam:
        candidates = neighbors(beam.tail, edges in {KEYWORD, SEMANTIC}, keyword_filter=K_set)
        skip candidates already in path
        sem_score  = clamp((cos(q_vec, dst_emb) + 1) / 2, eps, 1)
        edge_score = clamp(edge.weight, eps, 1)
        base = beam.score + log(edge_score) + alpha · log(sem_score)
                            − depth_penalty · step
        mmr  = max cos(dst_emb, m_emb)  for m in beam.path
        score' = base − mmr_lambda · mmr
    keep top-beam_width across all candidates by score'

return visited (best score per id, sorted) + traversed edges
```

Defaults (`explore.*`):

| Key | Default | Range that makes sense |
| --- | ------- | ---------------------- |
| `depth`         | 3      | 2–5 |
| `beam`          | 4      | 1–8 (1 = focused chain; 8 = wide scan) |
| `decay_gamma`   | 0.85   | 0.5–0.95 |
| `alpha`         | 0.5    | 0.3–0.8 (higher = more weight to semantic-to-query relevance) |
| `mmr_lambda`    | 0.7    | 0.5–0.9 (lower = more diverse path; higher = greedier follow) |

Output shape:

- `nodes` — every visited node, with its **best** beam score and the `depth_reached` at which it first appeared.
- `edges` — the edges the search **actually traversed**, deduped by `(src, dst, kind, keyword_id)`. Useful for the viewer to show the walk path; **not** a full subgraph dump.

### When to use `explore`

- "What do I know about X, and what's nearby?"
- "Find related decisions to this one" — feed the title of an existing node back in.
- "Walk a keyword cluster" — pass `--keyword <k>` to constrain the walk.

It is **not** a substitute for `retrieve` — beam search composes locally and can dodge a globally better answer that isn't reachable from the seeds.

---

## The verification stack

```c
mg_verify_score(ctx, query, candidate_title,
                pre_computed_s_vec, pre_computed_s_lex,
                &out);
```

Signals filled in:

| Signal | Source | Range | Meaning |
| ------ | ------ | ----- | ------- |
| `s_vec`     | `mg_storage_vector_topk`        | [-1, 1] | Cosine of query vs candidate title. |
| `s_lex`     | trigram Jaccard (`mg_text_trigram_jaccard`) | [0, 1] | Character-trigram Jaccard between query and title. |
| `s_jaccard` | same trigram Jaccard, normalised, kept separately for the future CE-aware mix | [0, 1] | Today identical to `s_lex`. |
| `s_ce`      | optional cross-encoder | [0, 1] or `-1` if disabled | BGE-reranker-v2-m3 (when wired). Today stubbed. |

The composite rank (`query_verification_rank`) is:

```
2·(STRONG) + 1·(WEAK)
 + 0.45·s_ce
 + 0.25·s_lex
 + 0.20·s_jaccard
 + 0.10·s_vec
```

The hit-level bias (`+2` / `+1`) makes the categorical gate dominate the continuous signals: a STRONG candidate always wins over a WEAK candidate, even when the WEAK candidate's continuous signals would have outscored it. Within a level, the continuous signals break ties.

---

## Calibrating thresholds for your corpus

Run `graft stats` after a few hundred nodes:

```json
"query_top1": { "p25": 0.32, "p50": 0.61, "p75": 0.84, "p90": 0.91, "p95": 0.94, "p99": 0.97 }
```

Then read the distribution:

- If `p50` is around **0.6–0.7**, the default thresholds are tuned right — most queries hit, the misses are real misses.
- If `p50 < 0.5`, the corpus is sparse or your titles are too long / off-shape. Lower `weak_hit_min_vec` toward `p50 + 0.05`, but plan a content-quality pass.
- If `p50 > 0.85`, your corpus is dense and noisy — many queries land on near-duplicates. Either consolidate (manually, for now) or raise `strong_hit_min_lex` so titles must lexically overlap before claiming a STRONG.

Re-measure after a few hundred more inserts. Threshold tuning is empirical.

---

## What's missing and how to improve it

- **Cross-encoder reranker wiring.** The stub returns `-1`; the gating already handles the disabled case correctly, but enabling a real CE would noticeably improve `s_ce` resolution on the close cases.
- **Surface `CONTRADICTS` edges in results.** Contradictions are recorded by the agent (`maintain resolve --action contradicts`, see [maintenance](../maintenance/README.md#contradictions)) and resolved through `maintain scan`, but `query` / `retrieve` / `explore` do not flag a hit that has an unsettled `CONTRADICTS` partner yet. Returning the partner next to the hit would let the agent see both sides before quoting one.
- **Adaptive thresholds.** Today the user edits `config.yaml`. A `graft consolidate --tune` mode that proposes new thresholds based on the recent percentiles would close the loop.
- **`retrieve` per-list weighting.** RRF is unweighted across the three lists. For corpora dominated by long bodies, downweighting `R_bm25_b` would reduce noise.
- **`query` early exit on very-strong vector hits.** The current loop touches up to 10 candidates even when `s_vec > 0.95` on the first. A small short-circuit would shave a few ms on the warm hot path.
- **Distance metric switch.** Some corpora respond better to L2 than to cosine on these vectors. A config switch + the same threshold remap math would be straightforward, but is unproven on real graft corpora today.
