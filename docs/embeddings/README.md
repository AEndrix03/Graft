# Embeddings

Graft turns text into 1024-dimensional vectors with **BGE-M3** running on a tightly-scoped fork of **llama.cpp**. The vectors are L2-normalised at write time and stored verbatim in `sqlite-vec`.

This document covers:

- which model graft uses and why,
- how to control threads / context size,
- CPU vs CUDA vs ROCm,
- what to do when embeddings look "off".

The C surface is in [`include/graft/embed.h`](../../include/graft/embed.h); the implementation in [`src/embed/embed.c`](../../src/embed/embed.c) and the llama backend lifecycle in [`src/common/llama_backend.c`](../../src/common/llama_backend.c).

---

## The model

| Property | Value |
| -------- | ----- |
| Family | BGE-M3 (BAAI General Embeddings, multilingual) |
| Dimensions | **1024** |
| Quantisation | **Q8_0** GGUF |
| File on disk | `models/bge-m3.gguf` (~600 MB) |
| Source | `huggingface.co/lm-kit/bge-m3-gguf` |
| Pin (Homebrew) | a specific commit with SHA256, see `Formula/graft.rb` |
| L2-normalised output | yes, by the daemon (`mg_embed_text`) |

Why BGE-M3:

- **Multilingual out of the box** — the same vector space across English, Italian, Spanish, German, Chinese, etc. The unit tests include cross-lingual queries.
- **Small and fast on CPU** — Q8_0 keeps the on-disk and in-memory footprint manageable.
- **Stable cosine geometry** — the score distribution is consistent across sentence lengths, which makes the threshold-based gating in `mg_verify_score` predictable.
- **Permissive licence** (MIT) on the model itself; the GGUF re-release at `lm-kit/bge-m3-gguf` is also redistributable.

## Cosine math

Vectors are L2-normalised on the way in. That means **cosine similarity = dot product**, computed in `mg_cosine`:

```c
float mg_cosine(const mg_embedding_t a, const mg_embedding_t b) {
    float s = 0.f;
    for (int i = 0; i < MG_EMBEDDING_DIM; i++) s += a[i] * b[i];
    return s;
}
```

Range:

- `+1.0` — same direction (semantically nearly identical).
- ` 0.0` — orthogonal.
- `-1.0` — opposite direction (rare for natural text; BGE-M3 tends to keep similar topics in the same half-space).

The thresholds in `cache.*` and `edges.*` are all in cosine units, so values like `0.7` and `0.85` have intuitive meaning ("strong match" and "very strong match" respectively for BGE-M3).

## Configuration

Knobs in `config.yaml`:

```yaml
embedding:
  model_path:      "./models/bge-m3.gguf"  # absolute path on Homebrew builds
  threads:         4
  ctx_size:        8192
  hardware_accel:  false
```

| Key | Effect |
| --- | ------ |
| `model_path` | Where to load the GGUF from. The Homebrew formula rewrites this to the Cellar location at install time. |
| `threads` | OpenMP-style CPU pool used by llama.cpp. **More threads is not always faster** — graft's per-call workload is small. 4 is a strong default for laptops. Go up to your physical-core count if you're running concurrent clients (e.g. an integration on top of `/v1/match`). A value above the number of CPUs available to the daemon is lowered to that number: extra threads never help, and on macOS they made every call about 40 times slower. |
| `ctx_size` | Context window the embedding model is configured with. BGE-M3 honours up to ~8 K tokens; inputs exceeding the context return an embedding error. |
| `hardware_accel` | Offload all layers to GPU. Requires a GPU-enabled build. See "Local providers" below. |

## CPU performance baseline

Measured on a 2024 laptop (M2 Pro, macOS) with the default config:

| Operation               | Median latency | Notes |
| ----------------------- | -------------- | ----- |
| Embed a 50-token title  | ~38 ms         | Dominated by tokenizer + matmul. |
| Embed a 500-token body  | ~75 ms         | Linear-ish in tokens. |
| `mg_cosine` × 1000      | <1 µs          | Tight loop over 1024 floats. |
| `mg_storage_vector_topk` over 10 K nodes | ~3 ms | sqlite-vec brute force, no ANN yet. |

The whole `query` round-trip — embed + vector top-1 + verify + write JSON — comes in at **30–80 ms** warm.

## Local providers

All inference runs on this computer. Use the same GGUF across providers.
Changing the hardware can slightly change floating-point results, especially
near a ranking threshold. Keep the existing model, tokenizer and mean pooling
when using an existing store.

```yaml
embedding:
  model_path: "./models/bge-m3.gguf"
  backend: auto
  threads: 4
  ctx_size: 8192
  instances: 1
  cache_entries: 64
  lazy: true
  idle_seconds: 900
  batch_size: 1
  fallback_lexical: false
```

| Setting | Behaviour |
|---|---|
| `backend` | `cpu` forces CPU, `gpu` requires a GPU, `auto` tries a GPU then retries model initialization on CPU. Omit to keep the legacy `hardware_accel` setting. |
| `disabled` as backend | Opens no embedding model. Query returns MISS with lexical candidates, retrieve uses words and exact anchors, explore starts from text matches. Existing graph data stays intact. Insert and classify require an embedding provider. Other operations such as maintenance can still modify the store. |
| `lazy` | Delay loading until the first uncached request. Default false. With lazy loading, a missing model or unavailable GPU surfaces on first use. |
| `idle_seconds` | Unload the local model after this many seconds without inference (0–86400, default 0 disables unloading). Cache hits do not extend residency. |
| `cache_entries` | 0–1024, default 64. One daemon-local LRU keyed by BLAKE3 of the exact input. Each entry holds a digest and a normalized vector, about 4 KiB total. Entries survive idle unloading and disappear at exit. Concurrent identical requests share successful work. Zero disables both caching and coalescing. |
| `batch_size` | 1–8, default 1. Above 1 requires one instance. Group distinct requests already waiting behind a running inference. Sequences have separate positions and pooling. Oversized groups run individually. No deliberate delay for single requests. |
| `fallback_lexical` | Opt into text search on embedding failures. Results include `mode: lexical` in the retrieval or exploration map. Writes never store placeholder vectors. |

### Diagnostics

- `graft embedding providers` lists the local devices visible to the sibling daemon executable.
- `graft status --resources` reads the running daemon's stats, including the selected backend, residency, cache hits, misses, model loads, batches and failures. It does not start a daemon.
- `graft benchmark embedding` starts a separate process using the resolved config. Set `GRAFT_CONFIG` to an absolute path for controlled comparisons. It opens no database. Output is JSON Lines. Startup includes the warm-up. The two samples each time 12 synthetic prompts, first distinct and then repeated. Compare CPU time per request as well as elapsed time. Windows also reports process CPU cycles and working set. Short runs can be below the CPU timer resolution. The repeat pass needs at least 12 cache slots for a fully warm cache.

### Vulkan on Windows

Use a Vulkan-capable driver and a MinGW64 toolchain with glslc, Vulkan
headers and loader, and SPIRV-Headers. For an isolated build from the repo
root in PowerShell, with the other Graft build dependencies on PATH:

```powershell
cmake -S third_party/llama.cpp -B build/llama-vk -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DGGML_VULKAN=ON -DGGML_OPENMP=OFF -DGGML_NATIVE=OFF -DLLAMA_BUILD_EXAMPLES=OFF -DLLAMA_BUILD_TOOLS=OFF -DLLAMA_BUILD_TESTS=OFF
cmake --build build/llama-vk --target llama -j 6
cmake -S . -B build/gpu-eval -G Ninja -DCMAKE_BUILD_TYPE=Release -DGRAFT_STATIC_VULKAN=ON "-DGRAFT_LLAMA_BUILD=$PWD/build/llama-vk"
cmake --build build/gpu-eval --target graft graftd test_embed_runtime -j 4
build/gpu-eval/graft.exe embedding providers
```

Use a dedicated config with `backend: gpu` for the first benchmark to catch
driver issues. Set `GRAFT_TEST_MODEL` to the GGUF path and `GRAFT_TEST_GPU=1`
for the runtime and provider tests. A CPU-only build can use `auto` but will
run on CPU. A plain release binary does not acquire Vulkan support from a
configuration change alone.

The shared-library source build also accepts `GRAFT_GPU=vulkan`, `cuda` or
`hip` with the corresponding toolchain. Use a fresh llama.cpp build directory
when changing backend. Startup and inference time depend on the driver,
model, context and workload. The first run may compile shaders.

### Backend lifecycle

`mg_embed_init` calls `mg_llama_backend_acquire`, which:

- initialises the global llama.cpp backend exactly once,
- loads the model with the requested context size,
- offloads all layers to GPU when `hardware_accel` is true,
- returns an `mg_embed_ctx_t` the daemon keeps for its lifetime.

On shutdown, `mg_embed_shutdown` frees the model and `mg_llama_backend_release` decrements the reference count; the global backend is freed when the last context goes away.

## How embeddings are used downstream

| Caller | What it does with the embedding |
| ------ | --------------------------------- |
| **insert** | Stores the **title's** embedding in `node_vec`. Computes per-keyword and global top-k to build keyword/semantic edges via MMR. |
| **query**  | Embeds the input, runs `vector_topk(10)`, picks the best candidate via the verify pipeline, gates STRONG / WEAK / MISS. |
| **retrieve** | Same as `query` but keeps top-50 from the vector list and fuses with FTS5 BM25 via RRF. |
| **explore** | Seeds the beam, scores each step's "how relevant to the query" signal at traversal time. |
| **classify** | `vector_topk(50)` on the **title**, then counts the keywords reachable through KEYWORD edges of those nearest neighbours. |

Note that graft **embeds the title, not the body**. The title is the retrieval anchor. The body adds depth (and lexical signal via BM25), but does not get its own vector. This is a deliberate trade-off:

- titles are short → cheaper to embed,
- BGE-M3 handles short queries well (the typical agent question is a sentence),
- it forces users to write retrieval-shaped titles (the actual "what does this memory answer?" question).

If you violate this — e.g. paste a paragraph into the title — retrieval suffers. The skills (`/memoryze`, `/learn`) enforce title shape on the way in.

## Troubleshooting

| Symptom | Likely cause |
| ------- | ------------ |
| `embed init failed: MG_ERR_CONFIG` | `hardware_accel: true` but the binary was built CPU-only. Rebuild with `GRAFT_GPU=cuda` (or `hip`), or set `hardware_accel: false`. |
| `embed init failed: MG_ERR_IO` | Model file not found or unreadable. Check `embedding.model_path` and the BGE-M3 download. |
| Very high cold-start latency | First model load on a cold OS page cache. The second invocation is usually <500 ms. |
| All queries MISS even on the exact phrase | The model isn't loaded (check the daemon stderr / `~/.graft/memgraphd.err.log`). |
| Score distribution very narrow (`p25 ≈ p99`) | The corpus is dominated by near-duplicates, or every node uses the same title shape. Run `graft consolidate` to inspect, and rewrite the titles to be more retrieval-shaped. |

---

## What's missing and how to improve it

- **Pluggable embedding backends.** The implementation assumes BGE-M3 via llama.cpp. The function pointers in `mg_embed_ctx_t` would need to be virtualised to support a second backend (e.g. an OpenAI client, or a `nomic-embed-text` GGUF). Doing this would also need a per-row "which model generated this vector" tag in `node_vec` so a mixed-corpus is safe.
- **Cross-encoder reranker.** `cross_encoder_enabled` exists in config; `src/verify/crossencoder.c` is a wired-up stub returning `-1` from `mg_ce_score_pair`. Hooking up BGE-reranker-v2-m3 as a second GGUF model would close the loop and let `cache.strong_hit_min_ce` actually gate.
- **Approximate top-k**. `sqlite-vec` currently does brute-force scoring. For graphs above ~50 K nodes a proper ANN index (HNSW, IVF-PQ) would matter. Out of scope for now — the typical agent graph is much smaller — but a clean place to swap in a different vector backend.
- **Per-language tokenizer hints.** BGE-M3 handles Italian / English well, but corpora dominated by source code or extremely short titles (1–2 words) tend to bunch up in the score distribution. A small input normaliser (lowercase code, strip surrounding quotes, fold CamelCase) would tighten the distribution.
- **Embedding cache for repeat texts**. The same query embedded twice in a row is computed twice. A tiny LRU keyed by `hash(text)` would shave the cost for high-fan-out workloads.
