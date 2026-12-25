#ifndef GRAFT_EMBED_H
#define GRAFT_EMBED_H

#include <stdbool.h>

#include "graft/types.h"
#include "graft/error.h"
#include "graft/config.h"

typedef struct mg_embed_ctx mg_embed_ctx_t;

/* Legacy API: immediate load without a cache. GPU requires a matching
 * llama.cpp build (Vulkan, CUDA or HIP). */
mg_err_t mg_embed_init(const char *model_path, int threads, int ctx_size,
                       bool hardware_accel, int instances, mg_embed_ctx_t **out);
typedef struct {
  const char *backend;
  bool loaded;
  unsigned long long hits, misses, loads, failures, batches;
} mg_embed_stats_t;
mg_err_t mg_embed_open(const mg_config_t *cfg, mg_embed_ctx_t **out);
void mg_embed_trim(mg_embed_ctx_t *ctx);
void mg_embed_stats(mg_embed_ctx_t *ctx, mg_embed_stats_t *stats);
bool mg_embed_lexical(const mg_config_t *cfg, mg_err_t error);
void     mg_embed_shutdown(mg_embed_ctx_t *ctx);

/* Calcola embedding di testo. out e' L2-normalized. Thread-safe. */
mg_err_t mg_embed_text(mg_embed_ctx_t *ctx, const char *text, mg_embedding_t out);

/* Cosine similarity tra due vettori L2-normalized = dot product */
float mg_cosine(const mg_embedding_t a, const mg_embedding_t b);

#endif
