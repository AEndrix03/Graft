#include "graft/embed.h"
#include "internal.h"
#include <ggml-backend.h>
#include "graft/llama_backend.h"
#include <stdio.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
static unsigned long long cycles(void) {
    ULONG64 n = 0;
    QueryProcessCycleTime(GetCurrentProcess(), &n);
    return n;
}
static size_t resident_kib(void) {
    PROCESS_MEMORY_COUNTERS counters = {0};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) return 0;
    return counters.WorkingSetSize / 1024;
}
static double cpu_ms(void) {
    FILETIME a,b,k,u;
    GetProcessTimes(GetCurrentProcess(), &a,&b,&k,&u);
    return ((double)k.dwLowDateTime + u.dwLowDateTime +
            4294967296.0 * (k.dwHighDateTime + u.dwHighDateTime)) / 10000;
}
#else
static double cpu_ms(void) { return 1000.0 * clock() / CLOCKS_PER_SEC; }
#endif
static double wall_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static int measure(mg_embed_ctx_t *ctx) {
    mg_embedding_t v;
    for (int pass = 0; pass < 2; pass++) {
        double wall = wall_ms(), cpu = cpu_ms();
#ifdef _WIN32
        unsigned long long before = cycles();
#endif
        for (int i = 0; i < 12; i++) {
            char text[128];
            snprintf(text, sizeof(text), "How to reduce CPU usage during parallel Flutter builds in project %d", i);
            if (mg_embed_text(ctx, text, v)) return 1;
        }
        printf("{\"pass\":\"%s\",\"requests\":12,\"ms_per_call\":%.3f,\"cpu_ms_per_call\":%.3f",
               pass ? "repeat" : "unique", (wall_ms()-wall)/12, (cpu_ms()-cpu)/12);
#ifdef _WIN32
        unsigned long long after = cycles();
        if (before && after >= before)
            printf(",\"cpu_cycles_per_call\":%llu", (after-before)/12);
        printf(",\"working_set_kib\":%zu", resident_kib());
#endif
        puts("}");
    }
    return 0;
}


int mg_embedding_providers(void) {
    if (mg_llama_backend_acquire()) return 1;
    printf("disabled\ncpu\n");
    for (size_t i=0; i<ggml_backend_dev_count(); i++) {
        ggml_backend_dev_t d = ggml_backend_dev_get(i);
        enum ggml_backend_dev_type t = ggml_backend_dev_type(d);
        if (t == GGML_BACKEND_DEVICE_TYPE_GPU || t == GGML_BACKEND_DEVICE_TYPE_IGPU)
            printf("gpu %s %s\n", ggml_backend_dev_name(d), ggml_backend_dev_description(d));
    }
    mg_llama_backend_release();
    return 0;
}

int mg_benchmark_embedding(const mg_config_t *cfg) {
    mg_embed_ctx_t *ctx;
    double start = wall_ms();
    mg_err_t e = mg_embed_open(cfg, &ctx);
    if (e) {
        fprintf(stderr, "benchmark: %s\n", mg_strerror(e));
        return 1;
    }
    mg_embedding_t warm;
    e = mg_embed_text(ctx, "warmup", warm);
    mg_embed_stats_t st;
    mg_embed_stats(ctx, &st);
    printf("{\"backend\":\"%s\",\"startup_ms\":%.2f}\n", st.backend, wall_ms()-start);
    int rc = e ? 1 : measure(ctx);
    if (rc) fprintf(stderr, "benchmark: embedding unavailable\n");
    mg_embed_shutdown(ctx);
    return rc;
}
