# CLI reference

Every subcommand `graft` accepts, in one place.

The binary `graft` is a thin client. It auto-spawns `graftd` on the first call of a session (the cold start pays the embedding-model load cost once). Every command prints a deterministic JSON-ish view of the daemon's MessagePack response.

```text
graft <subcommand> [args] [flags]
```

Exit codes:

| Code | Meaning |
| ---- | ------- |
| `0`  | OK. |
| `1`  | I/O error (socket, encode/decode, daemon not reachable). |
| `2`  | Usage error (bad argv, missing required flag). |
| `3`  | Daemon returned a non-zero `status`. The full error string is in the JSON output. |

---

## Index

- [`insert`](#insert)
- [`query`](#query)
- [`retrieve`](#retrieve)
- [`explore`](#explore)
- [`about`](#about)       (notes that mention a file, symbol, flag or error code: exact keys, no embedding)
- [`gaps`](#gaps)         (places looked up by name where no note answered)
- [`get`](#get)
- [`delete`](#delete)
- [`classify`](#classify)
- [`stats`](#stats)
- [`consolidate`](#consolidate)
- [`sources`](#sources)     (provenance freshness: `diff`, `refresh`)
- [`project`](#project)     (bootstrap coverage state: `status`, `mark`, `reset`; CLI-only)
- [`maintain`](#maintain)   (autonomous maintenance: `status`, `scan`, `resolve`, `apply-safe`, `log`)
- [`status`](#status-1)     (one-call housekeeping state for agents; never starts the daemon)
- [`hook`](#hook)         (the Claude Code plugin hooks: `session-start`, `prompt`, `tool`)
- [`analytics`](#analytics) (CLI-only — never touches the daemon)
- [`profile`](#profile)   (CLI-only)
- [`setup`](#setup)       (CLI-only)
- [`upgrade`](#upgrade)   (CLI-only)
- [`view`](#view)         (opens the browser viewer at the daemon's HTTP layer)

An option a command does not know, or a known option without its value, is an error (exit code `2`) before anything reaches the daemon.

---

## insert

```bash
graft insert \
  --title  "Short retrieval-shaped statement of what you learned" \
  --body   "Longer prose: the why, the trap, the workaround" \
  --keyword spring-boot --keyword validation --keyword gotcha \
  [--author "name@host"] \
  [--expires-at <unix-ms>] \
  [--source file:src/auth/JwtService.java] \
  [--tag <kw>]   # alias for --keyword
```

Idempotent on the content hash (`title + body + sorted keywords`). The first insert returns `duplicate: false`; an identical second insert returns `duplicate: true` and the existing `id_hex`.

`--source` (repeatable, at most 64) records where the memory comes from:

| Locator | Stored as |
|---|---|
| `file:<path>` | the path relative to its project root, `/`-separated, plus the project id and the BLAKE3 fingerprint of the file's bytes |
| `url:<url>` | the URL verbatim |
| `conversation[:tag]` | learned in a conversation |
| `manual[:tag]` | written by hand |

A `file:` path is resolved from the working directory by the CLI itself, which also hashes the file; a missing file is an error (exit `2`) before the daemon is contacted. The **project root** is the nearest ancestor holding a `.git` entry (a linked worktree's `.git` file is followed to its repository); without one, the working directory when it contains the file, else the file's own directory. The **project id** keeps one profile shared across many repositories collision-free (`README.md` in two repos are two sources): it is the repository's `origin` remote normalized to `host/path` (scheme, credentials and the trailing `.git` dropped, host lowercased, so the ssh and https clones of a repo agree, e.g. `github.com/AEndrix03/Graft`), or the absolute root path when there is no `origin`.

Inserting identical content again with new `--source` values attaches them to the existing node (`duplicate: true`, plus `sources_attached`), so repeated ingestion runs accumulate provenance instead of failing; re-attaching a file source records its current fingerprint. Nodes inserted without `--source` carry no provenance and are otherwise unaffected. See [`sources`](#sources) for checking freshness later.

Response shape:

```json
{
  "status": 0,
  "result": {
    "id_hex":      "019e0a4466...",
    "duplicate":   false,
    "state":       "active",
    "n_kw_edges":  3,
    "n_sem_edges": 2,
    "similar": [
      { "id_hex": "019d...", "title": "Retries are enabled by default for outgoing HTTP calls",
        "state": "active", "similarity": 0.9749 }
    ]
  }
}
```

`similar` (new notes only, absent on a duplicate) lists up to `edges.similar_report_max` (default 3, at most 10; `0` leaves it empty) existing active or stale notes whose cosine to the new note's title is >= `edges.similar_report_min` (default `0.8`), most similar first, each with `id_hex`, `title`, `state` and `similarity`. The agent that wrote the note checks them right away: the new note corrects one → `graft maintain resolve --node <old> --action supersede --by <new>`; they conflict and it cannot tell yet which is right → `graft maintain resolve --node <new> --action contradicts --by <old>`; merely related → nothing.

`--author` defaults to `<user>@<host>` taken from the OS. Override with `GRAFT_AUTHOR=...`, or set it to empty (`GRAFT_AUTHOR=""`) to opt out entirely.

---

## query

```bash
graft query "the question or topic"
```

Verified **cache lookup**. Embeds the input, runs `vector_topk(10)`, then for each candidate computes trigram Jaccard + (optional) cross-encoder, picks the best by composite rank, and gates into `STRONG` / `WEAK` / `MISS`.

- **STRONG** — returns `id_hex`, `title`, `body`, and `signals`.
- **WEAK**   — returns `title` and `signals`. The `body` is intentionally `null`. (Don't quote a fact you can't verify.)
- **MISS**   — returns `signals` and a small `fallback_retrieve` list (capped at `retrieval.query_fallback_top_k`, default 5) so the caller can still surface neighbours.

`--explain` adds `candidates` to any of the three: every candidate the verifier
scored, in vector order, with `id_hex`, `title`, `vec_rank`, its own `hit` and
`signals`. Use it to see why a question got the answer it did.

Defaults:

| Threshold | Default | Tune in `config.yaml` |
| --------- | ------- | --------------------- |
| Cosine sanity floor | `0.30` | hard-coded |
| `STRONG` (lexical path) requires `s_vec >= …` and `s_lex >= …` | `0.70`, `0.15` | `verification.lex_strong_min_vec`, `cache.strong_hit_min_lex` |
| `STRONG` (semantic path) requires `s_vec >= …` | `0.75` | `verification.sem_strong_min_vec` |
| `WEAK` requires `s_vec >= …`     | `0.85` | `cache.weak_hit_min_vec` |
| `WEAK` requires `s_lex >= …`     | `0.05` | `cache.min_lex_overlap` |

> Read [`retrieval/`](../retrieval/) for the full multi-signal gating story.

---

## retrieve

```bash
graft retrieve "topic" [--top-k N]
```

Hybrid top-k. Returns nodes ranked by **Reciprocal Rank Fusion** over three independent lists:

- `R_vec` — vector top-k on the title embedding (cosine).
- `R_bm25_title` — FTS5 BM25 over `nodes.title`.
- `R_bm25_body`  — FTS5 BM25 over `nodes.body`.

Score is `Σ w_i / (k_const + rank_i)`, with weight 1 for the vector list and `retrieval.lexical_weight` (default 0.1) for each BM25 list. Default `k_const = 60`. Theoretical max for a node that ranks #1 in all three lists is `(1 + 2 × 0.1) / 61 ≈ 0.0197`.

`--top-k` defaults to `retrieval.top_k` from config (25). Capped at 256 internally.

---

## explore

```bash
graft explore "topic" \
  [--keyword K]... \
  [--depth N] \
  [--beam N]
```

Keyword-conditioned **beam search** over the memory graph.

- Seed: `vector_topk(2 * beam)` filtered by the provided keywords (or unfiltered if none).
- Step: expand each beam through stored edges (KEYWORD + SEMANTIC), scoring with `log(edge_weight) + α·log(sem_score) − γ^step · depth_penalty`.
- Selection: greedy MMR (`mmr_lambda`) until `beam` candidates are kept.
- Output: visited nodes (with the best score and depth they were reached at) and the edges actually traversed.

Defaults from config (`explore.*`):

| Key | Default |
| --- | ------- |
| `depth`         | 3 |
| `beam`          | 4 |
| `decay_gamma`   | 0.85 |
| `alpha`         | 0.5 |

---

## about

```text
graft about [KEY]... [--file PATH]... [--text T] [--root DIR] [--top-k N] [--note-gap]
```

The notes that mention exactly this file, symbol, flag or error code. It is an indexed equality match on the **anchors** graft extracts from every note when it is written (see [insert → anchors](../insert/README.md#anchors)): no embedding, no threshold, about 30 ms including process start. Where `query` answers "is there a note close to this question", `about` answers "which notes name this thing".

```bash
graft about mg_verify_score                 # a symbol
graft about --file src/verify/verify.c      # a file: full path, its suffixes and its base name
graft about mg_verify_score query.c         # several keys: notes matching more of them rank first
graft about --text "test_verify.exe failed with 0xc0000139"   # keys extracted from free text (an error message)
```

```json
{
  "results": [
    { "id_hex": "01a0ac5b…", "title": "Windows ctest 0xc0000139 in Graft: fixed via ENVIRONMENT_MODIFICATION in CMake",
      "state": "active", "score": 1.0, "matched": "0xc0000139" }
  ],
  "keys": ["0xc0000139"]
}
```

- A key is matched lowercase and whole: `verify` does not match `mg_verify_score`. `matched` is the strongest key the note answered for, `keys` what was looked up.
- A positional key cannot start with `-`; look up a flag through `--text "--explain"`.
- A key carried by too many notes (more than 25) says nothing and is ignored, so a common name cannot flood the result.
- A note written with `--source file:<path>` answers for that file even when its text never names it, and ranks above notes that only mention the file.
- Inside a git repository, notes of the same project rank higher and notes scoped to another project lower. `--root DIR` picks the project of another directory.
- `score` ranks within one answer only. There is no hit level: a match by name is exact, but it is not proof that the note is still true. Read it with `graft get`.
- `--note-gap` (one key or one `--file`, no `--text`): when nothing matches, the miss is counted in the [gap ledger](#gaps) and returned as `"gap": {"key": ..., "misses": N}`.

`retrieve` uses the same index: keys found in the query text vote as a fourth list (see [retrieval](../retrieval/README.md)).

---

## gaps

```text
graft gaps [--all] [--root DIR] [--limit N]
graft gaps dismiss KEY
```

The places of this project that were looked up by name and had no note: files an agent edited (recorded by the Claude Code [tool hook](#hook)) and keys asked with `about --note-gap`. Most missed first.

```json
{ "gaps": [ { "project": "github.com/Owner/Repo", "kind": "file", "key": "src/cli/hook.c",
              "misses": 3, "first_ts": 1796685921000, "last_ts": 1796771000000 } ] }
```

A gap needs no bookkeeping: it stops being listed as soon as a live note matches its key (a note that names the file, or one saved with `--source file:<path>`). `dismiss KEY` removes one that is not worth a note. `--all` lists every project in the profile; the default is the project of the working directory (or of `--root`).

---

## get

```bash
graft get <hex_id>            # JSON-ish
graft get <hex_id> --markdown # human-readable YAML-frontmatter Markdown
```

Fetches a single node. The Markdown form prints the node as:

```markdown
---
title: ...
author: ...      # skipped if missing
date: 2026-05-12T13:00:00Z
expire on: ...   # skipped if 0
keywords: #spring-boot #validation
sources:         # skipped if none
  - file:src/auth/JwtService.java @3f9a1c27b0de (changed)
  - conversation
---

<body>
```

The JSON form carries the same provenance as `sources: [{kind, locator, project, fingerprint, role, observed_at}]`, and the node's lifecycle `state` (`active`, `stale`, `superseded`, `retired`): `get` still answers for a retired node, which no search returns. In the Markdown form a file source shows the first 12 hex digits of the fingerprint recorded for this node and, when it belongs to the working directory's project, its state (`unchanged`, `changed`, `removed`); a file source of another project shows that project instead.

Optional rows are omitted when their underlying field is absent. Designed for human consumption; agents continue to use the JSON form.

---

## delete

```bash
graft delete <hex_id>
```

Hard-delete. Cascades to `node_keywords`, the FTS5 mirror, `node_vec` (sqlite-vec), and to every `edges` row referencing the node. Returns the deleted id or `MG_ERR_NOT_FOUND`.

> The HTTP equivalent is **off by default** (`endpoint_delete: false`). The CLI is the trusted local surface.

---

## classify

```bash
graft classify --title "your draft title"
```

Suggests 3–6 keywords drawn from the existing graph. Internally: `vector_topk(50)` on the title embedding, walk each result's KEYWORD edges, count keyword occurrences, sort by frequency. Result map:

```json
{ "status": 0, "result": { "suggested_keywords": ["spring-boot", "validation", "gotcha"] } }
```

If the graph is empty you get an empty list — there is no synthetic keyword model.

---

## stats

```bash
graft stats
```

Runtime metrics + similarity-distribution percentiles:

```json
{
  "status": 0,
  "result": {
    "n_nodes":    1284,
    "n_edges":    5612,
    "n_keywords": 312,
    "distributions": {
      "insert_topk": { "p25": ..., "p50": ..., "p75": ..., "p90": ..., "p95": ..., "p99": ... },
      "query_top1":  { "p25": ..., "p50": ..., "p75": ..., "p90": ..., "p95": ..., "p99": ... }
    }
  }
}
```

Use the percentiles to set thresholds. If your `query_top1.p50` is `0.78` and you're complaining that too many queries MISS, the right answer is to lower `cache.weak_hit_min_vec` toward your p50, not to scale a Python service.

---

## consolidate

```bash
graft consolidate
```

Safe maintenance pass:

- prune expired nodes,
- remove legacy orphan / duplicate / invalid edges,
- refresh SQLite planner stats (`ANALYZE`),
- delete source rows no node links to any more (`maintenance.orphan_sources_deleted`; deleting a node already drops its links),
- report graph-health signals (isolated nodes, bidirectional pairs, contradictions found).

The pass is **non-destructive** for semantic content — it never merges nodes by similarity. Semantic cleanup goes through [`maintain`](#maintain): Graft reports candidates, the agent decides, one narrow action applies the decision. `maintain apply-safe` runs this same pass.

---

## sources

```bash
graft sources diff [--root <dir>] [--changed-only]
graft sources refresh <hex_id> [--root <dir>]
```

Provenance freshness for the `file:` sources recorded with [`insert --source`](#insert). Both commands resolve the project of `--root` (default: the working directory) exactly like `insert` does, so they can run from any subdirectory of the repository. The daemon only reads the recorded rows (no embedding); the files are re-hashed by the CLI, and nothing but their BLAKE3 fingerprint is ever computed from them.

`diff` re-hashes every file source recorded for the project and classifies it:

| State | Meaning |
|---|---|
| `unchanged` | the file still matches the fingerprint recorded on every node it supports |
| `changed` | it no longer matches the fingerprint of at least one node |
| `removed` | the file is gone |
| `unavailable` | it exists but cannot be read |

```json
{
  "status": 0,
  "result": {
    "project": "github.com/AEndrix03/Graft",
    "root": "/home/me/src/graft",
    "summary": { "sources": 12, "unchanged": 10, "changed": 1, "removed": 1,
                 "unavailable": 0, "nodes_to_revalidate": 2 },
    "sources": [
      { "kind": "file", "locator": "src/auth/JwtService.java", "state": "changed",
        "fingerprint": "<current blake3 hex>",
        "nodes": [ { "id_hex": "019e...", "title": "...", "state": "changed",
                     "recorded_fingerprint": "<blake3 hex>" } ] }
    ]
  }
}
```

Each node carries its own state, because each link records the version that node was derived from (or last revalidated against). `--changed-only` leaves `unchanged` sources out of the list (the summary still counts them). Superseded nodes are not listed. A changed source never deletes anything: the agent compares the memory with the file and keeps it, supersedes it with a corrected node, or deletes it.

`refresh` is the "keep it" step: after revalidating a node, it re-hashes the node's file sources of this project and stores the new fingerprints (and `observed_at`) on its links, without touching the node's content. A removed file is reported and left as is; a source of another project is reported as `skipped`.

```json
{ "status": 0, "result": { "id_hex": "019e...", "project": "...", "updated": 1,
  "sources": [ { "locator": "src/auth/JwtService.java", "state": "changed", "refreshed": true,
                 "previous_fingerprint": "...", "fingerprint": "..." } ] } }
```

`state` is what was found before the refresh. Exit codes: `2` for usage errors or a `--root` that is not a directory, `3` when the daemon reports an error (e.g. unknown node id).

---

## project

```bash
graft project status [--root <dir>]
graft project mark   [--root <dir>] [--topic <name>]... [--state covered|pending|skipped|drop]
                     [--priority high|normal|low] [--note <text>] [--run]
graft project reset  [--root <dir>]
```

The bootstrap coverage state of a project in the active profile: what [`/learn bootstrap`](../integrations/README.md) has covered and what is left, so a later run (or `/graft-init` at session start) knows without rescanning the repository. CLI-only: it never starts or calls the daemon, never loads the model. The project is resolved from `--root` (default: the working directory) exactly like [`insert --source`](#insert) does.

`status` reports:

```json
{
  "status": 0,
  "result": {
    "project": "github.com/AEndrix03/Graft",
    "root": "/home/me/src/graft",
    "profile": "default",
    "state_file": "/home/me/.graft/profiles/default/projects/c2c197f1c59356277884ff481217e62d.tsv",
    "bootstrapped": true,
    "runs": 2,
    "last_run_at": 1791147390000,
    "provenance": { "files": 31, "nodes": 44 },
    "topics": { "covered": 7, "pending": 3, "skipped": 1 },
    "pending": [
      { "topic": "http-viewer", "priority": "normal", "note": "src/http/, viewer/", "updated_at": 1791147390000 }
    ],
    "covered": [ "overview", "storage", "..." ],
    "skipped": [ "vendored-deps" ]
  }
}
```

| Field | Meaning |
|---|---|
| `bootstrapped` | at least one bootstrap run was marked (`mark --run`); it does not mean every topic is covered |
| `last_run_at` | unix ms of the last marked run, `null` if none |
| `provenance` | file sources of this project backing at least one live node, and those nodes, read from the profile DB (read-only; safe beside a running daemon). `{files: 0, nodes: 0}` when the DB does not exist yet; `null` plus a `provenance_error` when it cannot be read, e.g. a DB not yet opened by a graft with provenance |
| `pending` | pending topics, high priority first, then in the order they were recorded |

`mark` upserts topics (`--topic` is repeatable; every topic named gets the same `--state`, `--priority` and `--note`; an omitted priority or note keeps the stored one, `--state drop` removes the topic) and, with `--run`, records a completed bootstrap run (`runs + 1`, `last_run_at = now`). It prints the same report as `status`. Tabs and newlines in names and notes become spaces; names are capped at 200 bytes, notes at 500.

`reset` deletes the project's state (`{project, state_file, removed}`); provenance and nodes are untouched.

The state lives next to the DB it describes, in `<db dir>/projects/<hash of the project id>.tsv` (one per profile, or per `GRAFT_DB_PATH`): a small line-oriented file written atomically, not meant to be edited by hand. Exit codes: `2` for usage errors or a `--root` that is not a directory, `1` when the state file cannot be read or written.

---

## maintain

```bash
graft maintain status
graft maintain scan [--limit N] [--root <dir>] [--no-sources]
graft maintain resolve [<candidate-id>] --action <action> [--node <id>] [--by <id>] [--note <text>] [--actor <name>]
graft maintain apply-safe
graft maintain log [--limit N] [--node <id>]
```

The maintenance protocol: Graft does the mechanical part itself (`apply-safe`) and reports what needs judgment as **candidates** (`scan`); the integrated agent checks each candidate against the current code / docs and applies its decision with one narrow, audited, reversible action (`resolve`). The protocol is described in [`maintenance/`](../maintenance/#autonomous-maintenance-graft-maintain).

### status

Cheap (indexed counts and the candidate cache, no embedding): what an agent checks before deciding whether maintenance is due.

```json
{ "last_apply_safe_at": 1791148203000, "last_scan_at": 1791148203000,
  "inserts_since_apply_safe": 12, "inserts_since_scan": 3,
  "pending": { "total": 2, "by_kind": { "contradiction": 0, "possible_contradiction": 0,
               "source_removed": 0, "source_changed": 1,
               "possible_supersession": 0, "near_duplicate": 1,
               "keyword_fragmentation": 0, "isolated_low_value": 0 } },
  "nodes": { "active": 120, "stale": 3, "superseded": 9, "retired": 1, "retired_due": 0 },
  "retention_days": 30, "trigger_inserts": 50,
  "recommended": [ "resolve" ] }
```

`recommended` lists what is due: `apply-safe` (never run, `trigger_inserts` inserts since the last run, or retired nodes past retention), `scan` (never run on a graph with more than one active node, or `trigger_inserts` inserts since the last scan) and `resolve` (pending candidates). Empty means nothing to do.

### scan

Emits candidates, most urgent first, **without changing any node, edge or source**; it only replaces the candidate cache that `status` counts and `resolve` reads. Like `sources diff`, it re-hashes on the CLI side the `file:` sources recorded for the project of `--root` (default: the working directory); `--no-sources` skips that (no provenance candidates). Nodes without file sources are simply not provenance candidates.

```json
{ "summary": { "pending": 2, "by_kind": { "...": 0 }, "dismissed": 1, "truncated": false,
               "scanned_nodes": 120, "sources_checked": true },
  "candidates": [
    { "id": "14c40c58e7bab133", "kind": "possible_supersession", "score": 0.9923,
      "nodes": [ { "id_hex": "019a...", "title": "Auth uses sessions", "state": "active",
                   "created_at": 1791140000000, "access_count": 4 },
                 { "id_hex": "019b...", "title": "Auth uses JWT", "state": "active",
                   "created_at": 1791148203000, "access_count": 0 } ],
      "signals": { "semantic_similarity": 0.9923, "shared_keywords": [ "auth" ],
                   "newer": "b", "age_gap_hours": 2, "source_changed": false },
      "suggested_actions": [ "supersede_a", "supersede_b", "keep_both", "merge" ] } ] }
```

| Kind (priority order) | Found when | Signals | Suggested actions |
|---|---|---|---|
| `contradiction` | a `CONTRADICTS` edge (recorded with `resolve --action contradicts`) joins two active nodes | `edge_weight`, `shared_keywords` | `supersede_a`, `supersede_b`, `stale`, `keep_both` |
| `possible_contradiction` | a near-duplicate pair whose texts (title + body) diverge with a score >= `maintenance.contradiction_min`: a negation on one side only, opposite terms split across the two (`enabled`/`disabled`, `always`/`never`, `sync`/`async`, Italian `sempre`/`mai`, ...), different numbers | as `near_duplicate`, plus `divergence: { score, negation, numbers, opposites[] }` | `supersede_a`, `supersede_b`, `stale`, `contradicts`, `keep_both` |
| `source_removed` | a file source of an active node is gone | `project`, `sources[]` | `retire`, `stale`, `supersede`, `keep` |
| `source_changed` | a file source of an active node no longer matches the fingerprint recorded on its link | `project`, `sources[]` with recorded and current fingerprint | `refresh`, `stale`, `supersede`, `retire` |
| `possible_supersession` | a near-duplicate pair sharing a keyword, created at least an hour apart | as `near_duplicate` | `supersede_a`, `supersede_b`, `keep_both`, `merge` |
| `near_duplicate` | two active nodes with cosine >= `maintenance.near_duplicate_min` | `semantic_similarity`, `shared_keywords`, `newer`, `age_gap_hours`, `source_changed` | `merge`, `supersede_a`, `supersede_b`, `keep_both` |
| `keyword_fragmentation` | a keyword carried by one active node while a spelling variant (case, `-` / `_`, plural) is in use | `keyword`, `similar_keyword`, uses of both | `keep`, `supersede` |
| `isolated_low_value` | an active node with no edge, never read, older than `maintenance.isolated_min_age_days` | `age_days` | `keep`, `retire`, `stale` |

Pair candidates list the **older node first** (`a`), so `supersede_a` ("a is replaced by b") is the usual outcome of a supersession. The divergence check is a deterministic word-list heuristic (English and Italian, no model) tuned to miss rather than over-flag: a negation scores 0.5, each split pair of opposites 0.5, different numbers 0.25 (so numbers alone stay below the default 0.5); a conflict with no polarity words ("Auth uses sessions" vs "Auth uses JWT") stays a `near_duplicate` / `possible_supersession`. A pair already joined by a `CONTRADICTS` edge is reported only as `contradiction`. Candidate ids are deterministic (kind + node ids): the same finding keeps its id across scans. The work is bounded: near-duplicates compare the newest `maintenance.scan_max_nodes` active nodes pairwise and keep at most `maintenance.scan_neighbors` partners per node; at most `maintenance.scan_cap` candidates are kept and `--limit` (default 20) of them returned.

### resolve

Applies one decision, in one transaction with its audit row. A candidate id targets its nodes; `--node` acts on any node directly (next to a candidate id it must be one of the candidate's nodes).

| Action | Effect |
|---|---|
| `keep`, `keep_both` | dismiss the candidate: it stays hidden until its evidence changes (node content, current source fingerprint) |
| `stale` | `ACTIVE -> STALE`: still searchable, flagged as doubtful |
| `retire` | soft delete: hidden from `query` / `retrieve` / `explore`, restorable, physically deleted by `apply-safe` after `maintenance.retention_days` |
| `restore` | `STALE` / `SUPERSEDED` / `RETIRED -> ACTIVE`, dropping the `SUPERSEDES` edges that point at the node |
| `supersede --by <id>` | `SUPERSEDED` by `<id>`, with a `SUPERSEDES` edge. On a pair candidate, `--by` one of the two supersedes the other |
| `supersede_a`, `supersede_b` | pair candidates: `a` superseded by `b`, or `b` by `a` |
| `merge --by <id>` | after inserting the merged note `<id>`: every candidate node is superseded by it |
| `refresh` | `source_changed` only: store the fingerprints the scan observed on the node's links (the memory was revalidated) |
| `contradicts --by <id>` | record an unsettled conflict: a `CONTRADICTS` edge between `--node` and `<id>` (both active or stale, distinct), no state change. On a pair candidate, no `--node` / `--by` pairs its two nodes. The next scan reports the pair as `contradiction` until it is settled or dismissed |

Without `--node`, `stale` / `retire` / `restore` / `supersede` need a single-node candidate (`supersede` and `contradicts` also take a pair candidate plus `--by` one of its nodes). The result lists the touched nodes with their new state. Saving again the exact content of a retired node (`insert` deduplicates on content) restores it.

### apply-safe

The mechanical pass, safe to run any time:

1. purge retired nodes whose retention window has elapsed (one `purge` audit row each);
2. collapse exact duplicates: active / stale nodes with byte-identical title and body (they differ only in keywords). The oldest is kept, the others are superseded by it and their provenance links copied to it; `restore` undoes it;
3. the [`consolidate`](#consolidate) pass (expired nodes, orphan / duplicate / invalid rows, orphan sources, `ANALYZE`);
4. drop cached candidates whose nodes are no longer active;
5. record the run (`last_apply_safe_at`; `inserts_since_apply_safe` starts again from 0).

```json
{ "previous_apply_safe_at": 0, "last_apply_safe_at": 1791148203000, "inserts_since_last": 2,
  "retention_days": 30, "purged_retired": 0, "collapsed_duplicates": 0, "candidates_dropped": 0,
  "consolidate": { "expired_deleted": 0, "duplicate_edges_deleted": 0, "orphan_edges_deleted": 0,
                   "orphan_node_keywords_deleted": 0, "invalid_edges_deleted": 0,
                   "orphan_sources_deleted": 0, "sqlite_analyzed": true },
  "graph": { "n_nodes": 2, "n_edges": 2, "n_keywords": 1 } }
```

### log

The audit trail, newest first: every resolution, purge, collapse and apply-safe run. `--node` keeps the rows naming that node; `--limit` defaults to 50.

```json
{ "entries": [ { "id": 1, "ts": 1791148203000, "actor": "agent", "action": "keep",
                 "candidate_id": "14c40c58e7bab133", "kind": "near_duplicate",
                 "nodes": [ "019a...", "019b..." ],
                 "detail": "dismissed until the evidence changes", "note": "both are fine" } ] }
```

`actor` is `--actor`, else `GRAFT_AUTHOR`, else `agent`. Exit codes: `2` for usage errors or a `--root` that is not a directory, `3` when the daemon refuses (unknown candidate, a transition the node's state does not allow, a missing `--by`).

---

## status

```text
graft status [--root <dir>]
```

Everything an agent needs to decide, at the start of a turn, whether any graft housekeeping is due in the project of `--root` (default: the working directory), in one call. It reads the `project` state file and the DB read-only, and asks the daemon for `maintain status` **only if a daemon is already running**: starting one loads the embedding model, which nothing here needs. Budget: well under a second (about 40 ms on a warm machine).

```json
{ "project": { "name": "github.com/owner/repo", "root": "/home/u/repo", "profile": "default",
               "git": true, "bootstrapped": false, "runs": 0, "last_run_at": null,
               "topics": { "covered": 0, "pending": 0, "skipped": 0 }, "next_topic": null,
               "provenance": { "files": 0, "nodes": 0 } },
  "daemon": "running",
  "maintenance": { "...": "the maintain status result, verbatim" },
  "sources": { "changed": 0, "removed": 0, "as_of": null },
  "next": [
    { "action": "apply-safe", "priority": "high",
      "reason": "mechanical cleanup due (52 inserts since the last pass)",
      "command": "graft maintain apply-safe" },
    { "action": "bootstrap", "priority": "normal", "reason": "project not bootstrapped yet",
      "command": "/learn bootstrap (one bounded pass, the task area first)" } ] }
```

- `daemon`: `running` or `not running`. With no daemon, `maintenance` and `sources` are `null` and `maintenance_error` says why; the project part and a `bootstrap` step still come back.
- `sources`: notes backed by files that changed or disappeared **as of the last `maintain scan`** (its `source_changed` / `source_removed` candidates), not a fresh re-hash: re-hashing every recorded file on each call is not cheap. `graft sources diff` is the fresh check.
- `next`: the housekeeping worth doing now, most urgent first; empty means nothing. `priority` is `high`, `normal` or `low`.

| `action` | When | Priority |
| -------- | ---- | -------- |
| `apply-safe` | `maintain status` recommends it | high |
| `resolve` | pending candidates other than sources | high with a `contradiction` / `possible_contradiction` among them, else normal |
| `refresh-sources` | `source_changed` / `source_removed` candidates | normal |
| `bootstrap` | a git project never bootstrapped (normal), or a bootstrapped one with pending topics (low) | normal / low |
| `scan` | `maintain status` recommends it | low |

A directory that is not inside a git checkout is never offered a bootstrap (a home or downloads folder is not a project). Exit codes: `2` for an unknown option or a `--root` that is not a directory, `1` when the project state cannot be read.

---

## hook

```text
graft hook session-start     # reads the SessionStart JSON on stdin
graft hook prompt            # reads the UserPromptSubmit JSON on stdin
graft hook tool              # reads the PreToolUse / PostToolUse / PostToolUseFailure JSON on stdin
```

The commands behind the Claude Code plugin hooks (`plugins/graft/hooks/hooks.json`). Each reads the hook's JSON on stdin and prints either nothing or one `{"hookSpecificOutput": {"hookEventName": ..., "additionalContext": ...}}` object:

- `session-start`: the `status` logic for the JSON's `cwd` (falling back to the working directory); when `next` is not empty, one line listing the steps.
- `prompt`: skips slash commands, `!` / `#` prompts and prompts under 3 words or 12 characters; otherwise sends the opening of the prompt as a `query` (all of it up to 400 bytes, else cut at the last sentence end before that), and injects the note's id, title and the first 800 bytes of its body on a `STRONG` hit, or one line with id and title on a `WEAK` one.
- `tool`: recall by what the agent is doing, with [`about`](#about) lookups (no embedding, about 30 ms a call):
  - `PreToolUse` of `Read`, `Edit`, `Write`, `MultiEdit`, `NotebookEdit`: the titles of up to 3 notes that mention the file, each note once per session and each file once per session. On an edit of a file no note covers, the miss is counted in the [gap ledger](#gaps); from the second miss on, one reminder to save what the work turns up (at most 2 such reminders per session).
  - `PostToolUseFailure` of `Bash`: the titles of the notes that mention a file, symbol or error code found in the error text.
  - `PostToolUse` of `Bash`: when a command that failed earlier in the session succeeds, one reminder (once per command) to save the symptom, cause and fix.

  What a session was already told lives in `<GRAFT_HOME>/sessions/<session_id>.tsv`, deleted after 7 days. It holds note ids, relative file paths and the first two words of failed commands, nothing else.

None starts the daemon, blocks a tool call or changes its input. Any run-time failure (no daemon, malformed input, an older daemon) prints nothing and exits `0`; only an unknown event name exits `2`. `GRAFT_HOOKS=0` (or `off`, `false`, `no`) turns all off, `GRAFT_HOOK_PROMPT=0` only `prompt`, `GRAFT_HOOK_TOOL=0` only `tool`.

---

## analytics

```bash
graft analytics                       # last 7 days
graft analytics --since 7d
graft analytics --since 24h
graft analytics --since 30d --seconds-per-hit 90
```

CLI-only. Streams `~/.graft/usage.jsonl` and prints aggregates:

- counts per op,
- average latency per op,
- cache hit rate (STRONG / WEAK / MISS) on `query`,
- estimated time saved at `<seconds-per-hit>` per STRONG hit.

The seconds-per-hit knob is a coarse calibration — pick a value that reflects how long the question would have taken a fresh agent to figure out from scratch. The aggregator never makes a network call and never touches the daemon.

---

## profile

```bash
graft profile list
graft profile current
graft profile add    <name>
graft profile remove <name> [--yes]
graft profile set    <name> [--shell bash|zsh|fish|powershell|cmd]
graft profile export <name> --path <file>
graft profile import --name <name> --file <file> [--force]
graft profile merge  --into <name> --from <file> [--overwrite]
graft profile remote bind   <name> --url <file-or-url> [--token T]
graft profile remote status <name>
graft profile remote sync   <name>
graft profile remote detach <name>
```

Each profile is a full tenant: its own DB, its own daemon, its own socket. `default` is created on first run.

`profile set` does **not** mutate your shell — it prints the right `export` / `$env:` / `set` line for the detected shell. You decide whether to `eval` it for the current session or persist it in your rc file.

See [`profiles/`](../profiles/) for the full multi-tenancy story.

---

## setup

```bash
graft setup                 # every agent found on this machine
graft setup claudecode      # or name one explicitly
graft setup codex
graft setup opencode
```

Copies the shared skills package (`plugins/graft/skills/` in a checkout,
`share/graft/integrations/standard/skills/` in an install) into the agent's
user config directory (`~/.claude/skills`, `~/.codex/skills`, `~/.config/opencode/skills`).
With no argument it sets up every agent whose config directory exists. Claude Code
and Codex are skipped when the graft plugin is installed from the marketplace:
the skills already come from it, and a copy would list each one twice. Re-running
overwrites in place - safe and idempotent.

That is all it does. It installs **no hooks**, and it does not touch `settings.json`,
`config.toml`, `CLAUDE.md` or `AGENTS.md`. The instruction wiring is done from inside
the agent by `/graft-init`, which is one of the skills this command installs.

---

## upgrade

```bash
graft upgrade
graft upgrade --check
graft upgrade --yes
```

Checks the latest GitHub Release, compares it with `graft --version`, prompts
for confirmation, downloads the platform archive plus `SHA256SUMS`, verifies
the archive hash, and updates the installed graft runtime.

`upgrade` only works from the standard install layout (`<root>/bin/graft`) and
does not overwrite user profiles, DBs, models, or `~/.graft/config.yaml`.

### Automatic updates

Every other `graft` command checks for a new release at most once every 24 hours
and, when one exists, runs `graft upgrade --yes` in a detached background
process. The command you ran is never slowed down or interrupted, and nothing is
printed: the new version takes effect from the next run (a running `graftd`
keeps the old one until it restarts). The last attempt is logged to
`$GRAFT_HOME/auto-update.log`, and the time of the last check is kept in
`$GRAFT_HOME/auto-update.stamp`.

Automatic updates are skipped for dev builds, when `CI` is set, outside the
standard `<root>/bin/graft` layout, and for Scoop and Homebrew installs (update
those through the package manager). Set `GRAFT_AUTO_UPDATE=0` (or `off`,
`false`, `no`) to turn them off.

Environment overrides for forks/tests:

| Variable | Effect |
| -------- | ------ |
| `GRAFT_UPGRADE_REPO` | Override `owner/repo` used for GitHub Releases. |
| `GRAFT_UPGRADE_LATEST_URL` | Override the latest-release API URL. |

---

## view

```bash
graft view              # opens http://127.0.0.1:9977/
graft view --port 9977
```

Opens the **3D viewer** in your default browser. On first run the CLI **auto-builds** the viewer SPA (`npm install && npm run build` in `viewer/`) and points the daemon's `http.viewer_path` at the resulting `dist/`. Subsequent calls are instant.

Requires `http.enabled: true` in `config.yaml`. If it's off, the CLI prints the exact config snippet you need to add.

---

## Environment variables

Read by the CLI:

| Variable | Default | Effect |
| -------- | ------- | ------ |
| `GRAFT_SOCKET` | per-profile socket path | Override the daemon socket. |
| `GRAFT_DB_PATH` | per-profile DB path | Override the DB path the daemon should open. |
| `GRAFT_PROFILE` | `default` | Active profile (the CLI computes socket / DB paths from it). |
| `GRAFT_HOME`    | `~/.graft` | Where profiles, sockets, usage log live. |
| `GRAFT_CONFIG`  | _(auto-discovered)_ | Override the path to `config.yaml`. |
| `GRAFT_AUTHOR`  | `<user>@<host>` | Default author on `insert` (empty string opts out), and the audit `actor` of `maintain resolve` (default `agent`). |
| `GRAFT_USAGE_LOG` | `$GRAFT_HOME/usage.jsonl` | Override the usage log path. |
| `GRAFT_HOOKS` | _(on)_ | `0` / `off` / `false` / `no`: `graft hook` prints nothing (turns off the Claude Code plugin hooks). |
| `GRAFT_HOOK_PROMPT` | _(on)_ | Same, for `graft hook prompt` only. |
| `GRAFT_HOOK_TOOL` | _(on)_ | Same, for `graft hook tool` only. |
| `GRAFT_AUTO_UPDATE` | _(on)_ | `0` / `off` / `false` / `no`: no background update check (see [upgrade](#upgrade)). |

The full list lives in [`configuration/`](../configuration/).

---

## What's missing and how to improve it

- **`graft import` from text** (raw Markdown, NDJSON of `{title, body, keywords}`). The current entry point is N×`graft insert`, which is wasteful when ingesting whole folders. The `/learn` skill works around it on the agent side, but a native batch endpoint would be much faster.
- **`graft logs`** — print the last N lines from `~/.graft/memgraphd.err.log` with a colourised hit-level view. Today the user has to know where the log lives.
- **`graft doctor`** — single command that runs `stats`, prints the percentiles, checks model presence, checks socket, prints the resolved config, and lists active profiles. Useful for first-time setup.
- **Shell completion**. Bash / zsh / fish / PowerShell completion files are not generated. A `graft completions <shell>` subcommand printing the completion script would be a clean fix.
- **`--json` flag** that switches the pretty-printer to strict JSON output. Today the pretty-print is JSON-shaped but uses `'` for keys and trailing whitespace — fine for humans, less ergonomic for scripts that parse it.
