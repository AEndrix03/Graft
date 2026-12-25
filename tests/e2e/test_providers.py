"""Local-only provider integration tests, with a private daemon and store."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))
from run import Graft


@contextmanager
def daemon(home, model, **settings):
    g = Graft(Path(sys.argv[1]).resolve(), Path(model), home)
    g.env["GRAFT_AUTO_UPDATE"] = "0"
    with g.config.open("a", encoding="utf-8") as file:
        file.write("".join(f"  {k}: {v}\n" for k, v in settings.items()))
    try:
        g.start()
        yield g
    finally:
        g.stop()


def reject_insert(g):
    proc = subprocess.run([g.graft, "insert", "--title", "new", "--body", "body"],
                          env=g.env, capture_output=True, timeout=10)
    assert json.loads(proc.stdout)["status"] != 0


def main(home):
    model = os.environ.get("GRAFT_TEST_MODEL")
    if model:
        backend = "gpu" if os.environ.get("GRAFT_TEST_GPU") else "cpu"
        with daemon(home, model, backend=backend, cache_entries=2, lazy="true") as g:
            assert not g.run("stats")[0]["embedding"]["loaded"]
            with ThreadPoolExecutor(4) as pool:
                list(pool.map(lambda _: g.run("retrieve", "parallel"), range(4)))
            st = g.run("status", "--resources")[0]["embedding"]
            assert st["cache_hits"] == 3 and st["cache_misses"] == 1
            assert st["backend"] == backend and st["loaded"]
            for title in ("zebracache persistence", "different note"):
                g.run("insert", "--title", title, "--body", title, "--keyword", "cache")
            g.run("retrieve", "parallel")
            assert g.run("stats")[0]["embedding"]["cache_misses"] == 4

        with daemon(home, "absent.gguf", backend="cpu", lazy="true", fallback_lexical="true") as g:
            assert g.run("retrieve", "zebracache")[0]["results"]
            reject_insert(g)

    with daemon(home, "absent.gguf", backend="disabled") as g:
        st = g.run("stats")[0]["embedding"]
        assert not st["loaded"] and st["backend"] == "disabled"
        reject_insert(g)
        r = g.run("query", "zebracache")[0]
        assert r["hit"] == "MISS" and r["fallback_retrieve"]["mode"] == "lexical"
        if model:
            assert r["fallback_retrieve"]["results"]
            assert g.run("explore", "zebracache", "--keyword", "cache")[0]["nodes"]
            assert g.run("stats")[0]["n_nodes"] == 2


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        main(Path(work))
