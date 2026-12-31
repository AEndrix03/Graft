"""Checks the area model: rules by example, random sets, random git histories.

    python docs/design/areas/test_model.py [--git-steps N] [--seed S]
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import model as m


def visible(ops):
    return {n for n, s in m.fold(ops).items() if s["visible"]}


def flags(ops, n):
    return m.fold(ops)[n]["flags"]


def rules():
    n13, n15 = m.note("13", "a"), m.note("15", "a")
    base = [n13, n15]
    new13, new15 = m.note("13", "b"), m.note("15", "b")
    edit = [new13, m.mark("superseded", n13["id"], to=new13["id"]),
            new15, m.mark("superseded", n15["id"], to=new15["id"])]
    drop15 = m.mark("retired", n15["id"], seen=[])
    # one deletes 15, the other edits 13 and 15: the edit of 15 survives
    assert visible(base + edit + [drop15]) == {new13["id"], new15["id"]}
    # nobody touched it: gone
    assert visible(base + [drop15]) == {n13["id"]}
    # both edit 15: both kept, both flagged
    other = m.note("15", "c")
    ops = base + edit + [other, m.mark("superseded", n15["id"], to=other["id"])]
    assert {new15["id"], other["id"]} <= visible(ops)
    assert flags(ops, other["id"]) == {"concurrent-edit"} == flags(ops, new15["id"])
    # reconciling clears the flag
    ops.append(m.mark("superseded", other["id"], to=new15["id"]))
    assert other["id"] not in visible(ops) and not flags(ops, new15["id"])
    # same text on two branches: one note
    assert len(m.fold([m.note("t", "b", by="ann", at=1), m.note("t", "b", by="bob", at=2)])) == 1
    # each branch kept the other duplicate: neither may disappear
    a, b = n13["id"], n15["id"]
    ab, ba = m.mark("superseded", a, to=b), m.mark("superseded", b, to=a)
    assert visible(base + [ab, ba]) == {a, b} and flags(base + [ab, ba], a) == {"cycle"}
    # 13 replaced by 15 here, 15 retired there by someone unaware: 13 comes back
    assert visible(base + [ab, m.mark("retired", b, seen=[])]) == {a}
    # ... but not when who retired 15 knew it stood for 13 as well
    assert visible(base + [ab, m.mark("retired", b, seen=[m.op_id(ab)])]) == set()
    # undo cancels one decision, not somebody else's equal one
    d1, d2 = m.mark("retired", a, seen=[]), m.mark("retired", a, seen=[])
    assert a in visible(base + [d1, m.undo(m.op_id(d1))])
    assert a not in visible(base + [d1, d2, m.undo(m.op_id(d1))])
    # going back to an earlier text is not a cycle; saving a deleted note restores it
    v1, v2 = m.note("p", "v1"), m.note("p", "v2")
    ops = m.save([], v1)
    ops += m.save(ops, v2, replaces=v1["id"])
    ops += m.save(ops, v1, replaces=v2["id"])
    assert visible(ops) == {v1["id"]} and not flags(ops, v1["id"])
    ops += m.retire(ops, v1["id"])
    assert visible(ops) == set()
    assert visible(ops + m.save(ops, v1)) == {v1["id"]}
    # a file with conflict markers still reads as both sides
    text = "<<<<<<< HEAD\n%s\n=======\n%s\n>>>>>>> x\n" % (m.canon(n13), m.canon(n15))
    assert m.parse(text) == base


def act(rng, ops, who, step):
    """One plausible decision, taken on what `ops` shows."""
    live = sorted(visible(ops))
    by = {"by": who, "at": step}
    r = rng.random()
    # few titles and bodies, so branches often write the same text
    new = m.note(f"t{rng.randrange(12)}", f"v{rng.randrange(4)}", **by)
    if not live or r < 0.40:
        return m.save(ops, new, **by)
    n = rng.choice(live)
    if r < 0.65:
        return m.save(ops, new, replaces=n, **by)
    if r < 0.78 and len(live) > 1:
        return [m.mark("superseded", n, to=rng.choice([x for x in live if x != n]), **by)]
    if r < 0.92:
        return m.retire(ops, n, **by)
    marks = sorted(m.open_marks(ops))
    return [m.undo(rng.choice(marks), **by)] if marks else []


def random_sets(rng, rounds):
    for _ in range(rounds):
        base = []
        for i in range(rng.randrange(12)):
            base += act(rng, base, "base", i)
        sides = []
        for who in ("ann", "bob", "cat"):
            ops = list(base)
            for i in range(rng.randrange(10)):
                ops += act(rng, ops, who, i)
            sides.append(ops)
        union = [o for s in sides for o in s]
        want = m.fold(union)
        for _ in range(3):
            shuffled = union + rng.sample(union, len(union) // 2)
            rng.shuffle(shuffled)
            assert m.fold(shuffled) == want, "order or duplicates change the result"
        # nothing visible to everybody disappears
        seen = set.intersection(*[visible(s) for s in sides])
        assert seen <= {n for n, s in want.items() if s["visible"]}, "a note nobody hid is gone"


def git_history(seed, steps):
    """Several people, real git: branch, merge, squash, rebase, cherry-pick,
    pack. No text conflict may ever appear, and the final state must be the
    fold of every operation that reached the branch."""
    rng = random.Random(seed)
    tmp = Path(tempfile.mkdtemp(prefix="graft-area-"))
    env = {**os.environ, "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1",
           "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t", "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"}
    done = {}

    def git(*args, ok=True):
        r = subprocess.run(["git", *args], cwd=tmp, env=env, capture_output=True, text=True)
        if ok and r.returncode:
            conflicts = subprocess.run(["git", "ls-files", "-u"], cwd=tmp, env=env, capture_output=True, text=True).stdout
            raise AssertionError(f"git {' '.join(args)}: {r.stdout}{r.stderr}\n{conflicts}")
        return r.stdout.strip()

    def commit(msg):
        git("add", "-A")
        if git("status", "--porcelain"):
            git("commit", "-qm", msg)
    try:
        git("init", "-q", "-b", "main")
        (tmp / "code.txt").write_text("x\n")
        commit("init")
        writer, branches = m.Writer(tmp), ["main"]
        for step in range(steps):
            here = rng.choice(branches)
            git("switch", "-q", here)
            for i in range(rng.randrange(1, 4)):
                writer.write(*act(rng, m.read(tmp), here, step * 10 + i))
            commit(f"notes {step}")
            r = rng.random()
            if r < 0.30 and len(branches) < 6:
                b = f"b{step}"
                git("switch", "-qc", b)
                branches.append(b)
                continue
            others = [b for b in branches if b != here]
            if not others:
                continue
            o = rng.choice(others)
            before = {m.canon(x) for x in m.read(tmp)}
            incoming = {m.canon(m.json.loads(l)) for f in git("ls-tree", "-r", "--name-only", o, ".graft").splitlines()
                        for l in git("show", f"{o}:{f}").splitlines()} if git("ls-tree", o, ".graft") else set()
            if r < 0.60:
                kind = "merge"
                git("merge", "-q", "--no-edit", o)
            elif r < 0.75:
                kind = "squash"
                git("merge", "-q", "--squash", o)
                commit("squash")
            elif r < 0.85 and here != "main":
                kind = "rebase"
                git("rebase", "-q", o)
            elif r < 0.93:
                kind = "cherry-pick"
                incoming = set()
                sha = git("rev-parse", o)
                if len(git("rev-list", "--parents", "-n1", sha).split()) == 2:
                    git("cherry-pick", "--allow-empty", "--keep-redundant-commits", sha)
            else:
                kind = "pack"
                incoming = set()
                m.pack(tmp)
                commit("pack")
            done[kind] = done.get(kind, 0) + 1
            after = {m.canon(x) for x in m.read(tmp)}
            assert before | incoming <= after, f"{kind} lost operations"
        # merge everything both ways round: same state
        states = []
        for order in (branches, branches[::-1]):
            git("switch", "-qC", "all", order[0])
            for b in order[1:]:
                git("merge", "-q", "--no-edit", b)
            states.append(m.fold(m.read(tmp)))
        assert states[0] == states[1], "merge order changes the state"
        return done, len(states[0])
    finally:
        shutil.rmtree(tmp, onerror=lambda f, p, e: (os.chmod(p, 0o700), f(p)))


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--git-steps", type=int, default=15)
    ap.add_argument("--rounds", type=int, default=250)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    rules()
    print("rules ok")
    t = time.time()
    random_sets(random.Random(a.seed), a.rounds)
    print(f"random sets ok ({a.rounds} rounds, {time.time() - t:.1f}s)")
    t = time.time()
    done, n = git_history(a.seed, a.git_steps)
    print(f"git history ok (seed {a.seed}, {done}, {n} notes, {time.time() - t:.1f}s)")
