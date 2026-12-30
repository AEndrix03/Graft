#include "graft/embed.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "failed: %s\n", #test); return 1; } } while (0)

#include <pthread.h>

typedef struct {
    mg_embed_ctx_t *ctx;
    const char *text;
    mg_embedding_t vector;
    mg_err_t error;
} sample;

static void *run_sample(void *p) {
    sample *s = p;
    s->error = mg_embed_text(s->ctx, s->text, s->vector);
    return NULL;
}

static int check_batch(mg_config_t *cfg) {
    mg_embed_ctx_t *ctx;
    cfg->embed_cache_entries = 0;
    cfg->embed_batch_size = 4;
    cfg->embed_lazy = false;
    CHECK(!mg_embed_open(cfg, &ctx));
    const char *texts[] = {"English text", "Italiano", "SQLite WAL", "Vulkan GPU"};
    pthread_t workers[12];
    sample cases[12];
    for (int i=0; i<12; ++i) {
        cases[i].ctx = ctx;
        cases[i].text = texts[i%4];
        CHECK(!pthread_create(&workers[i], NULL, run_sample, &cases[i]));
    }
    for (int i=0; i<12; ++i) CHECK(!pthread_join(workers[i], NULL));
    mg_embed_stats_t st;
    mg_embed_stats(ctx, &st);
    printf("combined batches %llu\n", st.batches);
    for (int i=0; i<4; ++i) {
        mg_embedding_t reference;
        CHECK(!mg_embed_text(ctx, texts[i], reference));
        for (int j=i; j<12; j+=4) {
            CHECK(!cases[j].error);
            CHECK(mg_cosine(reference, cases[j].vector) > 0.999f);
        }
    }
    mg_embed_shutdown(ctx);
    return 0;
}

int main(void) {
    mg_config_t cfg;
    mg_config_defaults(&cfg);
    mg_embed_ctx_t *ctx;
    mg_embed_stats_t st;
    mg_embedding_t cpu, other;
    strcpy(cfg.embed_backend, "disabled");
    CHECK(mg_embed_open(&cfg, &ctx) == MG_OK);
    CHECK(mg_embed_text(ctx, "test", cpu) == MG_ERR_EMBED);
    mg_embed_stats(ctx, &st);
    CHECK(!st.loaded && !st.loads);
    mg_embed_shutdown(ctx);
    strcpy(cfg.embed_backend, "cpu");
    cfg.embed_cache_entries = 1025;
    CHECK(mg_embed_open(&cfg, &ctx) == MG_ERR_INVALID_ARG);
    cfg.embed_cache_entries = 1;
    cfg.embed_lazy = true;
    cfg.embed_idle_seconds = 1;
    cfg.embed_ctx_size = 512;
    const char *path = getenv("GRAFT_TEST_MODEL");
    if (!path) { mg_config_free(&cfg); return 77; }
    free(cfg.embed_model_path);
    cfg.embed_model_path = strdup(path);
    CHECK(mg_embed_open(&cfg, &ctx) == MG_OK);
    mg_embed_stats(ctx, &st);
    CHECK(!st.loaded);
    const char *text = "Ridurre il consumo CPU durante la compilazione";
    CHECK(!mg_embed_text(ctx, text, cpu));
    struct timespec delay = {1, 100000000};
    nanosleep(&delay, NULL);
    mg_embed_trim(ctx);
    CHECK(!mg_embed_text(ctx, text, other));
    CHECK(!memcmp(cpu, other, sizeof(cpu)));
    mg_embed_stats(ctx, &st);
    CHECK(!st.loaded && st.hits == 1 && st.loads == 1);
    CHECK(!mg_embed_text(ctx, "cache eviction", other));
    mg_embed_stats(ctx, &st);
    CHECK(st.loaded && st.loads == 2 && st.misses == 2);
    mg_embed_shutdown(ctx);
    strcpy(cfg.embed_backend, getenv("GRAFT_TEST_GPU") ? "gpu" : "auto");
    CHECK(!mg_embed_open(&cfg, &ctx));
    CHECK(!mg_embed_text(ctx, text, other));
    mg_embed_stats(ctx, &st);
    printf("CPU vs %s cosine %.8f\n", st.backend, mg_cosine(cpu, other));
    CHECK(mg_cosine(cpu, other) > 0.999f);
    mg_embed_shutdown(ctx);
    CHECK(!check_batch(&cfg));
    mg_config_free(&cfg);
    return 0;
}
