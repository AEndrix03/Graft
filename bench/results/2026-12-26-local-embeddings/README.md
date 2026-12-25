# Local embeddings on Windows, 2026-12-26

Hardware: Ryzen 7 2700, Radeon RX 6600, 32 GiB RAM. Windows 11 x64,
MinGW64 Release, BGE-M3 Q8_0, 8192 tokens, four threads, one instance.
No production store was opened for testing. All prompts were synthetic.

## Inference only

The same Vulkan-capable executable ran with `backend: cpu` and `backend: gpu`.
The CPU setting disables GPU model placement and operator offload. Run
`graft benchmark embedding` with `GRAFT_CONFIG` pointing to each config.
Each trial loads the model and warms up once before timing 12 distinct
prompts followed by the same 12 again. Cache capacity was 64.

| Backend | Startup + warm-up (ms) | Mean ms per new prompt, three trials | Median of means |
|---|---|---|---|
| CPU | 1169, 1170, 1148 | 186.319, 154.300, 151.429 | 154.300 |
| Vulkan | 1611, 1790, 1473 | 20.943, 20.312, 19.924 | 20.312 |

Cache reads averaged about 0.002 ms in-process. CLI startup, database
access and retrieval are excluded from these numbers. The CPU/GPU cosine
for the Italian control prompt was 0.99988711. One probe does not establish
identical rankings on every corpus.

## Whole CLI comparison

Two runs used the private daemon harness in `bench/run.py` with separate
temporary stores, the installed 0.3.1 CPU executable and the development
Vulkan executable. Each store received the same three notes about Flutter,
Vulkan and CPU performance. Each pass launched `graft query` 24 times with
the benchmark prompt numbered 0–23. The second pass repeated those inputs.

| Median elapsed time per CLI call (ms) | Run 1 new | Run 1 repeat | Run 2 new | Run 2 repeat |
|---|---:|---:|---:|---:|
| Installed CPU | 183.87 | 187.76 | 253.29 | 248.51 |
| Vulkan + cache | 63.22 | 39.79 | 58.53 | 38.29 |

In run 2, Windows QueryProcessCycleTime measured about 2662 million
cycles per new query for the installed daemon and 39 million for the
Vulkan daemon. These are daemon cycles only, excluding the CLI, GPU and
other applications. Short samples can round process CPU time to zero.

Process working set was about 450 MiB on the installed build and 826–841 MiB
with Vulkan loaded. In run 2 the five-second idle setting reduced the latter
to 97 MiB after 6.5 seconds. A further cache hit kept the model unloaded.
Working set includes shared pages and excludes dedicated GPU memory.

These measurements include normal desktop activity and different build
flags for the two CLI versions. They describe this small workload, not
overall PC performance or a general speed guarantee.
