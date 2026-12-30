/* requires llama built */
#include "graft/embed.h"
#include "graft/cpu.h"
#include "graft/llama_backend.h"
#include "graft/llama_exec.h"

#include <limits.h>
#include <pthread.h>
#include <time.h>
#include "blake3.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <llama.h>
#include <ggml-backend.h>

#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
typedef SRWLOCK mg_mutex_t;
#define MG_MUTEX_INITIALIZER SRWLOCK_INIT
static int mg_mutex_init(mg_mutex_t *lock) {
  InitializeSRWLock(lock);
  return 0;
}
static int mg_mutex_destroy(mg_mutex_t *lock) {
  (void)lock;
  return 0;
}
static int mg_mutex_lock(mg_mutex_t *lock) {
  AcquireSRWLockExclusive(lock);
  return 0;
}
static int mg_mutex_unlock(mg_mutex_t *lock) {
  ReleaseSRWLockExclusive(lock);
  return 0;
}
#else
typedef pthread_mutex_t mg_mutex_t;
#define MG_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
static int mg_mutex_init(mg_mutex_t *lock) {
  return pthread_mutex_init(lock, NULL);
}
static int mg_mutex_destroy(mg_mutex_t *lock) {
  return pthread_mutex_destroy(lock);
}
static int mg_mutex_lock(mg_mutex_t *lock) {
  return pthread_mutex_lock(lock);
}
static int mg_mutex_unlock(mg_mutex_t *lock) {
  return pthread_mutex_unlock(lock);
}
#endif

struct mg_embed_instance {
  struct llama_context *ctx;
  mg_llama_exec_t      *exec;  /* fixed thread for llama_encode/decode */
  mg_mutex_t            lock;
  int                   n_ctx;
};

typedef struct local_model {
  struct llama_model       *model;
  struct mg_embed_instance *inst;
  int                       n_inst;
  int                       locks_init;
  atomic_uint               pick;
} local_model;

static void mg_embed_ctx_free_partial(local_model *ctx, int lock_initialized) {
  if (!ctx) {
    return;
  }
  if (ctx->inst) {
    for (int i = 0; i < ctx->n_inst; i++) {
      struct mg_embed_instance *it = &ctx->inst[i];
      mg_llama_exec_stop(it->exec);
      if (it->ctx) {
        llama_free(it->ctx);
      }
      if (lock_initialized && i < ctx->locks_init) {
        (void)mg_mutex_destroy(&it->lock);
      }
    }
    free(ctx->inst);
  }
  if (ctx->model) {
    llama_model_free(ctx->model);
  }
  free(ctx);
}

static mg_err_t mg_normalize(const float *src, int dim, mg_embedding_t out) {
  double sum = 0.0;

  if (!src || !out || dim != MG_EMBEDDING_DIM) {
    return MG_ERR_INVALID_ARG;
  }

  for (int i = 0; i < dim; i++) {
    sum += (double)src[i] * (double)src[i];
  }

  if (!isfinite(sum) || sum <= 0.0) {
    return MG_ERR_EMBED;
  }

  const float inv_norm = (float)(1.0 / sqrt(sum));
  for (int i = 0; i < dim; i++) {
    out[i] = src[i] * inv_norm;
  }

  return MG_OK;
}

static mg_err_t local_open(const char *model_path, int threads, int ctx_size,
                       bool hardware_accel, int instances, int batch_size, local_model **out) {
  mg_err_t err;
  local_model *ctx;
  struct llama_model_params model_params;
  struct llama_context_params ctx_params;
  int n_embd;

  if (!model_path || !out || threads <= 0 || ctx_size <= 0 || instances <= 0) {
    return MG_ERR_INVALID_ARG;
  }

  *out = NULL;

  err = mg_llama_backend_acquire();
  if (err != MG_OK) {
    return err;
  }

  if (hardware_accel) {
    /* Enumerate ggml devices and require at least one real accelerator (GPU,
     * or iGPU). llama_supports_gpu_offload() is too permissive — it
     * can return true on CPU-only builds — so we check the device list
     * directly. */
    ggml_backend_dev_t accel_dev = NULL;
    size_t n_devs = ggml_backend_dev_count();
    for (size_t i = 0; i < n_devs; ++i) {
      ggml_backend_dev_t d = ggml_backend_dev_get(i);
      enum ggml_backend_dev_type t = ggml_backend_dev_type(d);
      if (t == GGML_BACKEND_DEVICE_TYPE_GPU ||
          t == GGML_BACKEND_DEVICE_TYPE_IGPU) {
        accel_dev = d;
        break;
      }
    }
    if (!accel_dev) {
      fprintf(stderr,
              "embed: hardware_accel=true but no GPU/accelerator device is "
              "available. Rebuild llama.cpp with -DGGML_VULKAN=ON, -DGGML_CUDA=ON (NVIDIA) or "
              "-DGGML_HIP=ON (ROCm 6/7), or set hardware_accel: false.\n");
      mg_llama_backend_release();
      return MG_ERR_CONFIG;
    }
    fprintf(stderr, "embed: hardware_accel=true, using device '%s'\n",
            ggml_backend_dev_name(accel_dev));
  }

  ctx = (local_model *)calloc(1, sizeof(*ctx));
  if (!ctx) {
    mg_llama_backend_release();
    return MG_ERR_OOM;
  }
  ctx->n_inst = instances;
  ctx->inst = (struct mg_embed_instance *)calloc((size_t)instances,
                                                 sizeof(*ctx->inst));
  if (!ctx->inst) {
    free(ctx);
    mg_llama_backend_release();
    return MG_ERR_OOM;
  }

  model_params = llama_model_default_params();
  /* Negative n_gpu_layers means "all layers". 0 forces CPU even if a GPU
   * backend is compiled in, which is the safer default for users who don't
   * opt in. */
  ggml_backend_dev_t cpu_only[] = { NULL };
  if (!hardware_accel) model_params.devices = cpu_only;
  model_params.n_gpu_layers = hardware_accel ? -1 : 0;
  ctx->model = llama_model_load_from_file(model_path, model_params);
  if (!ctx->model) {
    mg_embed_ctx_free_partial(ctx, 1);
    mg_llama_backend_release();
    return MG_ERR_EMBED;
  }

  n_embd = llama_model_n_embd_out(ctx->model);
  if (n_embd <= 0) {
    n_embd = llama_model_n_embd(ctx->model);
  }
  if (n_embd != MG_EMBEDDING_DIM) {
    mg_embed_ctx_free_partial(ctx, 1);
    mg_llama_backend_release();
    return MG_ERR_EMBED;
  }

  ctx_params = llama_context_default_params();
  ctx_params.embeddings = true;
  if (!hardware_accel) {
    ctx_params.offload_kqv = false;
    ctx_params.op_offload = false;
  }
  ctx_params.pooling_type = LLAMA_POOLING_TYPE_MEAN;
  ctx_params.n_ctx = (uint32_t)ctx_size;
  ctx_params.n_batch = (uint32_t)ctx_size;
  ctx_params.n_ubatch = (uint32_t)ctx_size;
  ctx_params.n_seq_max = (uint32_t)batch_size;
  if (batch_size > 1) ctx_params.kv_unified = true;
  int cpus = mg_cpu_available();
  if (mg_cpu_cap_threads(threads, cpus) != threads) {
    fprintf(stderr, "embed: embedding.threads is %d but only %d CPU(s) are "
            "available, using %d\n", threads, cpus, cpus);
    threads = cpus;
  }
  ctx_params.n_threads = threads;
  ctx_params.n_threads_batch = threads;

  /* Pool: N independent contexts sharing one model — concurrent decode is
   * safe (weights are read-only); each instance serializes its own decode. */
  for (int i = 0; i < ctx->n_inst; i++) {
    struct mg_embed_instance *it = &ctx->inst[i];
    it->n_ctx = ctx_size;
    if (mg_mutex_init(&it->lock) != 0) {
      mg_embed_ctx_free_partial(ctx, 1);
      mg_llama_backend_release();
      return MG_ERR_INTERNAL;
    }
    ctx->locks_init++;
    it->ctx = llama_init_from_model(ctx->model, ctx_params);
    if (!it->ctx || mg_llama_exec_start(&it->exec) != 0) {
      mg_embed_ctx_free_partial(ctx, 1);
      mg_llama_backend_release();
      return MG_ERR_EMBED;
    }
  }

  atomic_init(&ctx->pick, 0u);
  *out = ctx;
  return MG_OK;
}

static void local_close(local_model *ctx) {
  if (!ctx) {
    return;
  }

  mg_embed_ctx_free_partial(ctx, 1);
  mg_llama_backend_release();
}

/* Runs on the instance's executor thread, never on the connection thread:
 * see graft/llama_exec.h for why. */
struct embed_job {
  struct llama_context *ctx;
  struct llama_batch    batch;
  bool                  encoder;
};

static int embed_run_job(void *arg) {
  struct embed_job *job = (struct embed_job *)arg;
  if (job->encoder) {
    return llama_encode(job->ctx, job->batch) != 0 ? -1 : 0;
  }
  return llama_decode(job->ctx, job->batch) != 0 ? -1 : 0;
}

static mg_err_t embed_instance_text(struct mg_embed_instance *inst,
                                    struct llama_model *model,
                                    const char *text, mg_embedding_t out) {
  const struct llama_vocab *vocab;
  llama_token *tokens;
  int32_t text_len;
  int32_t n_tokens;
  struct embed_job job;
  float *embedding;
  mg_err_t err = MG_OK;

  if (!inst || !model || !text || !out) {
    return MG_ERR_INVALID_ARG;
  }

  if (strlen(text) > (size_t)INT32_MAX) {
    return MG_ERR_INVALID_ARG;
  }
  text_len = (int32_t)strlen(text);

  tokens = (llama_token *)calloc((size_t)inst->n_ctx, sizeof(*tokens));
  if (!tokens) {
    return MG_ERR_OOM;
  }

  if (mg_mutex_lock(&inst->lock) != 0) {
    free(tokens);
    return MG_ERR_INTERNAL;
  }

  llama_memory_clear(llama_get_memory(inst->ctx), true);

  vocab = llama_model_get_vocab(model);
  n_tokens = llama_tokenize(vocab, text, text_len, tokens, inst->n_ctx, true, false);
  if (n_tokens < 0 || n_tokens > inst->n_ctx) {
    err = MG_ERR_EMBED;
    goto done;
  }
  if (n_tokens == 0) {
    err = MG_ERR_INVALID_ARG;
    goto done;
  }

  job.ctx = inst->ctx;
  job.batch = llama_batch_get_one(tokens, n_tokens);
  job.encoder = llama_model_has_encoder(model);
  if (mg_llama_exec_run(inst->exec, embed_run_job, &job) != 0) {
    err = MG_ERR_EMBED;
    goto done;
  }

  embedding = llama_get_embeddings_seq(inst->ctx, 0);
  if (!embedding) {
    err = MG_ERR_EMBED;
    goto done;
  }

  err = mg_normalize(embedding, MG_EMBEDDING_DIM, out);

done:
  if (mg_mutex_unlock(&inst->lock) != 0 && err == MG_OK) {
    err = MG_ERR_INTERNAL;
  }
  free(tokens);
  return err;
}

/* Round-robin over the instance pool. Each instance owns its llama context
 * and lock, so concurrent callers embed in parallel. */
static mg_err_t local_text(local_model *ctx, const char *text, mg_embedding_t out) {
  if (!ctx || !ctx->inst || !text || !out || ctx->n_inst <= 0) {
    return MG_ERR_INVALID_ARG;
  }
  unsigned idx = atomic_fetch_add_explicit(&ctx->pick, 1u, memory_order_relaxed);
  struct mg_embed_instance *it = &ctx->inst[idx % (unsigned)ctx->n_inst];
  return embed_instance_text(it, ctx->model, text, out);
}

float mg_cosine(const mg_embedding_t a, const mg_embedding_t b) {
  float sum = 0.0f;

  if (!a || !b) {
    return 0.0f;
  }

  for (int i = 0; i < MG_EMBEDDING_DIM; i++) {
    sum += a[i] * b[i];
  }

  return sum;
}

typedef struct {
  uint8_t digest[BLAKE3_OUT_LEN];
  mg_embedding_t vector;
  uint64_t stamp;
  bool pending;
} cache_entry;

/* Combine only work that was already queued behind another inference.
 * A solitary request never waits for a batching timer. Each sequence gets
 * its own positions, attention mask and mean-pooled output. */
typedef struct {
  const char *text;
  float *out;
  bool done;
  mg_err_t error;
} request;

static bool encode_group(local_model *model, request **group, int count) {
  struct mg_embed_instance *inst = &model->inst[0];
  const struct llama_vocab *vocab = llama_model_get_vocab(model->model);
  struct llama_batch b = llama_batch_init(inst->n_ctx, 0, 1);
  bool ok = false;
  for (int i = 0; i < count; ++i) {
    size_t len = strlen(group[i]->text);
    int left = inst->n_ctx - b.n_tokens;
    if (len > INT32_MAX || left <= 0) goto cleanup;
    int n = llama_tokenize(vocab, group[i]->text, (int)len, b.token + b.n_tokens,
                           left, true, false);
    if (n <= 0 || n > left) goto cleanup;
    for (int pos = 0; pos < n; ++pos) {
      int j = b.n_tokens++;
      b.pos[j] = pos;
      b.n_seq_id[j] = 1;
      b.seq_id[j][0] = i;
      b.logits[j] = 1;
    }
  }
  llama_memory_clear(llama_get_memory(inst->ctx), true);
  struct embed_job job = {inst->ctx, b, llama_model_has_encoder(model->model)};
  if (mg_llama_exec_run(inst->exec, embed_run_job, &job)) goto cleanup;
  for (int i = 0; i < count; ++i) {
    if (mg_normalize(llama_get_embeddings_seq(inst->ctx, i), MG_EMBEDDING_DIM,
                     group[i]->out)) goto cleanup;
  }
  ok = true;
cleanup:
  llama_batch_free(b);
  return ok;
}

struct mg_embed_ctx {
  request *queue[8];
  int waiting;
  bool running;
  mg_config_t cfg;
  local_model *local;
  pthread_mutex_t lock;
  pthread_cond_t ready;
  cache_entry *cache;
  uint64_t clock;
  unsigned active;
  time_t last_use;
  mg_embed_stats_t stats;
};

static time_t now_sec(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec;
}

static mg_err_t load_local(mg_embed_ctx_t *ctx) {
  if (ctx->local) return MG_OK;
  mg_config_t *c = &ctx->cfg;
  bool gpu = strcmp(c->embed_backend, "cpu") != 0;
  mg_err_t err = local_open(c->embed_model_path, c->embed_threads,
                            c->embed_ctx_size, gpu, c->embed_instances, c->embed_batch_size, &ctx->local);
  if (err && !strcmp(c->embed_backend, "auto")) {
    gpu = false;
    err = local_open(c->embed_model_path, c->embed_threads,
                     c->embed_ctx_size, false, c->embed_instances, c->embed_batch_size, &ctx->local);
  }
  if (!err) {
    ctx->stats.backend = gpu ? "gpu" : "cpu";
    ctx->stats.loads++;
    ctx->last_use = now_sec();
  }
  return err;
}

void mg_embed_shutdown(mg_embed_ctx_t *ctx) {
  if (!ctx) return;
  local_close(ctx->local);
  pthread_cond_destroy(&ctx->ready);
  pthread_mutex_destroy(&ctx->lock);
  free(ctx->cfg.embed_model_path);
  free(ctx->cache);
  free(ctx);
}

mg_err_t mg_embed_open(const mg_config_t *cfg, mg_embed_ctx_t **out) {
  if (!cfg || !out) return MG_ERR_INVALID_ARG;
  *out = NULL;
  const char *b = cfg->embed_backend[0] ? cfg->embed_backend :
                  (cfg->hardware_accel ? "gpu" : "cpu");
  bool disabled = !strcmp(b, "disabled");
  if (!disabled && strcmp(b,"cpu") && strcmp(b,"gpu") && strcmp(b,"auto"))
    return MG_ERR_CONFIG;
  if (cfg->embed_batch_size < 0 || cfg->embed_batch_size > 8 ||
      (cfg->embed_batch_size > 1 && cfg->embed_instances != 1)) return MG_ERR_CONFIG;
  if (cfg->embed_cache_entries < 0 || cfg->embed_cache_entries > 1024 ||
      cfg->embed_idle_seconds < 0 || cfg->embed_instances < 1 ||
      (!disabled && (!cfg->embed_model_path || cfg->embed_threads < 1 ||
                                cfg->embed_ctx_size < 1))) return MG_ERR_INVALID_ARG;
  mg_embed_ctx_t *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return MG_ERR_OOM;
  if (pthread_mutex_init(&ctx->lock, NULL)) { free(ctx); return MG_ERR_INTERNAL; }
  if (pthread_cond_init(&ctx->ready, NULL)) {
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
    return MG_ERR_INTERNAL;
  }
  ctx->cfg = *cfg;
  if (!ctx->cfg.embed_batch_size) ctx->cfg.embed_batch_size = 1;
  strcpy(ctx->cfg.embed_backend, b);
  ctx->cfg.embed_model_path = strdup(cfg->embed_model_path ? cfg->embed_model_path : "");
  if (!disabled && cfg->embed_cache_entries)
    ctx->cache = calloc(cfg->embed_cache_entries, sizeof(cache_entry));
  if (!ctx->cfg.embed_model_path || (!disabled && cfg->embed_cache_entries && !ctx->cache)) {
    mg_embed_shutdown(ctx);
    return MG_ERR_OOM;
  }
  ctx->stats.backend = disabled ? "disabled" : "unloaded";
  if (!disabled && !cfg->embed_lazy) {
    mg_err_t err = load_local(ctx);
    if (err) { mg_embed_shutdown(ctx); return err; }
  }
  *out = ctx;
  return MG_OK;
}

mg_err_t mg_embed_init(const char *path, int threads, int size, bool gpu,
                       int instances, mg_embed_ctx_t **out) {
  mg_config_t c = {.embed_model_path = (char *)path, .embed_threads = threads,
                   .embed_ctx_size = size, .hardware_accel = gpu, .embed_instances = instances};
  return mg_embed_open(&c, out);
}

void mg_embed_trim(mg_embed_ctx_t *ctx) {
  if (!ctx || !ctx->cfg.embed_idle_seconds || pthread_mutex_trylock(&ctx->lock)) return;
  if (ctx->local && !ctx->active &&
      now_sec() - ctx->last_use >= ctx->cfg.embed_idle_seconds) {
    local_close(ctx->local);
    ctx->local = NULL;
  }
  pthread_mutex_unlock(&ctx->lock);
}

void mg_embed_stats(mg_embed_ctx_t *ctx, mg_embed_stats_t *out) {
  pthread_mutex_lock(&ctx->lock);
  *out = ctx->stats;
  out->loaded = ctx->local != NULL;
  pthread_mutex_unlock(&ctx->lock);
}

bool mg_embed_lexical(const mg_config_t *cfg, mg_err_t error) {
  return cfg && (!strcmp(cfg->embed_backend, "disabled") ||
      (cfg->embed_fallback_lexical && (error == MG_ERR_EMBED || error == MG_ERR_IO)));
}

/* Called and returned with lock held. The first caller owns the single
 * instance. Waiters keep their stack request alive until done is published. */
static mg_err_t queued_text(mg_embed_ctx_t *ctx, const char *text, float *out) {
  request mine = {.text = text, .out = out};
  ctx->queue[ctx->waiting++] = &mine;
  while (!mine.done && ctx->running)
    pthread_cond_wait(&ctx->ready, &ctx->lock);
  if (mine.done) return mine.error;
  request *group[8];
  int n = ctx->waiting;
  memcpy(group, ctx->queue, n * sizeof(*group));
  ctx->waiting = 0;
  ctx->running = true;
  pthread_mutex_unlock(&ctx->lock);
  bool batched = n > 1 && encode_group(ctx->local, group, n);
  if (!batched) {
    /* Oversized groups or unsupported backends still get individual results. */
    for (int i = 0; i < n; ++i)
      group[i]->error = local_text(ctx->local, group[i]->text, group[i]->out);
  }
  pthread_mutex_lock(&ctx->lock);
  if (batched) ctx->stats.batches++;
  ctx->running = false;
  for (int i = 0; i < n; ++i) group[i]->done = true;
  pthread_cond_broadcast(&ctx->ready);
  return mine.error;
}

/* Pending slots cannot be evicted. Recheck after each wakeup, including
 * failed inference. Never keep raw input strings in the cache. */
mg_err_t mg_embed_text(mg_embed_ctx_t *ctx, const char *text, mg_embedding_t out) {
  if (!ctx || !text || !*text || !out) return MG_ERR_INVALID_ARG;
  if (!strcmp(ctx->cfg.embed_backend, "disabled")) return MG_ERR_EMBED;
  uint8_t key[BLAKE3_OUT_LEN];
  if (ctx->cache) {
    blake3_hasher h;
    blake3_hasher_init(&h);
    blake3_hasher_update(&h, text, strlen(text));
    blake3_hasher_finalize(&h, key, sizeof(key));
  }
  pthread_mutex_lock(&ctx->lock);
  cache_entry *slot;
  for (;;) {
    slot = NULL;
    bool pending = false;
    for (int i = 0; i < ctx->cfg.embed_cache_entries; ++i) {
      cache_entry *e = &ctx->cache[i];
      if (e->stamp && !memcmp(e->digest, key, sizeof(key))) {
        if (e->pending) { pending = true; break; }
        e->stamp = ++ctx->clock;
        memcpy(out, e->vector, sizeof(mg_embedding_t));
        ctx->stats.hits++;
        pthread_mutex_unlock(&ctx->lock);
        return MG_OK;
      }
      if (!e->pending && (!slot || e->stamp < slot->stamp)) slot = e;
    }
    bool available = ctx->cfg.embed_batch_size > 1
        ? ctx->waiting < ctx->cfg.embed_batch_size
        : ctx->active < (unsigned)ctx->cfg.embed_instances;
    if (!pending && (!ctx->cache || slot) && available)
      break;
    pthread_cond_wait(&ctx->ready, &ctx->lock);
  }
  if (slot) {
    slot->pending = true;
    slot->stamp = ++ctx->clock;
    memcpy(slot->digest, key, sizeof(key));
  }
  ctx->active++;
  ctx->stats.misses++;
  mg_err_t err = load_local(ctx);
  if (!err && ctx->cfg.embed_batch_size > 1) {
    err = queued_text(ctx, text, out);
  } else if (!err) {
    pthread_mutex_unlock(&ctx->lock);
    err = local_text(ctx->local, text, out);
    pthread_mutex_lock(&ctx->lock);
  }
  if (slot) {
    slot->pending = false;
    if (err) slot->stamp = 0;
    else memcpy(slot->vector, out, sizeof(mg_embedding_t));
  }
  if (err) ctx->stats.failures++;
  ctx->active--;
  ctx->last_use = now_sec();
  pthread_cond_broadcast(&ctx->ready);
  pthread_mutex_unlock(&ctx->lock);
  return err;
}
