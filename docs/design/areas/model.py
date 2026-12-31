"""Reference model of a Graft area: the log format, the writer rule, the fold.

Executable specification for the C implementation; not shipped. The state of
an area is a pure function of the SET of operations found under .graft/log/,
so git may deliver them in any order, more than once, or split over any
number of files, and every machine computes the same result.

BLAKE2 stands in for the BLAKE3 that Graft uses.
"""
import hashlib
import json
import os
import secrets
from pathlib import Path

LOG = Path(".graft") / "log"
MARKERS = ("<<<<<<<", "|||||||", "=======", ">>>>>>>")


def canon(op):
    return json.dumps(op, sort_keys=True, ensure_ascii=False, separators=(",", ":"))


def op_id(op):
    return hashlib.blake2b(canon(op).encode(), digest_size=16).hexdigest()


def note_id(title, body, keywords=()):
    """Same content, same note: two people saving it create one note."""
    return hashlib.blake2b("\0".join([title, body, ",".join(sorted(keywords))]).encode(),
                           digest_size=16).hexdigest()


# ---- operations: note, mark, undo ----

def note(title, body, by="", at=0, keywords=()):
    return {"op": "note", "id": note_id(title, body, keywords), "title": title, "body": body,
            "kw": sorted(keywords), "by": by, "at": at}


def mark(kind, of, at=0, by="", **extra):
    """kind: superseded (to=<note>), retired (seen=[marks]), stale, contradicts (to=<note>).
    `n` makes two equal decisions distinct, so undoing one leaves the other."""
    return {"op": "mark", "kind": kind, "of": of, "at": at, "by": by, "n": secrets.token_hex(4), **extra}


def undo(mark_id, at=0, by=""):
    return {"op": "undo", "of": mark_id, "at": at, "by": by}


# ---- decisions, taken on what the author sees ----

def open_marks(ops):
    undone = {o["of"] for o in ops if o["op"] == "undo"}
    return {op_id(o): o for o in ops if o["op"] == "mark" and op_id(o) not in undone}


def save(ops, new, replaces=None, **by):
    """Insert a note, optionally in place of another. Text that already exists
    but is hidden (deleted, or an older version somebody goes back to) comes
    back: the marks hiding it are undone, so no false cycle appears."""
    out = [new] + [undo(i, **by) for i, m in open_marks(ops).items()
                   if m["of"] == new["id"] and m["kind"] in ("retired", "superseded")]
    if replaces and replaces != new["id"]:
        out.append(mark("superseded", replaces, to=new["id"], **by))
    return out


def retire(ops, n, **by):
    """Delete, listing the replacements known to lead here."""
    seen = sorted(i for i, m in open_marks(ops).items() if m["kind"] == "superseded" and m["to"] == n)
    return [mark("retired", n, seen=seen, **by)]


# ---- fold ----

def fold(ops):
    """{note id: {"visible": bool, "why": str, "flags": set}}, from any iterable of ops."""
    by_id = {op_id(o): o for o in ops}
    undone = {o["of"] for o in by_id.values() if o["op"] == "undo"}
    notes = {o["id"] for o in by_id.values() if o["op"] == "note"}
    marks = {i: o for i, o in by_id.items()
             if o["op"] == "mark" and i not in undone and o["of"] in notes}

    retired, stale, next_of = {}, set(), {}
    flags = {n: set() for n in notes}
    for i, m in marks.items():
        if m["kind"] == "retired":
            retired.setdefault(m["of"], set()).update(m.get("seen", ()))
        elif m["kind"] == "stale":
            stale.add(m["of"])
        elif m["kind"] == "superseded" and m["to"] in notes and m["to"] != m["of"]:
            next_of.setdefault(m["of"], {})[i] = m["to"]
        elif m["kind"] == "contradicts" and m["to"] in notes:
            flags[m["of"]].add("contradicts")
            flags[m["to"]].add("contradicts")

    # Notes that replaced each other on two branches: hiding all of them would
    # lose the content, so none of the marks inside the cycle counts.
    comp = components(notes, {n: set(t.values()) for n, t in next_of.items()})
    for n, targets in next_of.items():
        inside = [i for i, t in targets.items() if comp[t] == comp[n]]
        for i in inside:
            flags[n].add("cycle")
            flags[targets[i]].add("cycle")
            del targets[i]

    def hidden_by_replacement(n):
        """A replacement hides n unless it was itself retired by someone who
        did not know it had replaced n (the retire does not list the mark)."""
        live = False
        for i, t in next_of.get(n, {}).items():
            if t in retired and i not in retired[t]:
                flags[n].add("replacement-retired")
            else:
                live = True
        return live

    out = {}
    for n in notes:
        replaced = hidden_by_replacement(n)
        why = "retired" if n in retired else "superseded" if replaced else "stale" if n in stale else "active"
        out[n] = {"visible": why in ("active", "stale"), "why": why, "flags": flags[n]}
    # Two visible notes that replace the same one: both kept, to reconcile.
    heirs = {}
    for n, targets in next_of.items():
        live = {t for t in targets.values() if out[t]["visible"]}
        if len(live) > 1:
            heirs[n] = live
    for live in heirs.values():
        for t in live:
            out[t]["flags"].add("concurrent-edit")
    return out


def components(nodes, edges):
    """Strongly connected components (iterative Tarjan): node -> component."""
    index, low, comp, stack, on = {}, {}, {}, [], set()
    for root in sorted(nodes):
        if root in index:
            continue
        work = [(root, iter(sorted(edges.get(root, ()))))]
        index[root] = low[root] = len(index)
        stack.append(root)
        on.add(root)
        while work:
            v, it = work[-1]
            for w in it:
                if w not in index:
                    index[w] = low[w] = len(index)
                    stack.append(w)
                    on.add(w)
                    work.append((w, iter(sorted(edges.get(w, ())))))
                    break
                if w in on:
                    low[v] = min(low[v], index[w])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[v])
                if low[v] == index[v]:
                    while True:
                        w = stack.pop()
                        on.discard(w)
                        comp[w] = v
                        if w == v:
                            break
    return comp


# ---- files ----

def parse(text):
    """Lines are a set, so even a file left with conflict markers reads fine."""
    return [json.loads(l) for l in text.splitlines() if l.strip() and not l.startswith(MARKERS)]


def read(root):
    d = Path(root) / LOG
    return [o for f in sorted(d.glob("*.jsonl")) for o in parse(f.read_text("utf-8"))] if d.is_dir() else []


def head(root):
    """Commit of HEAD without running git (loose or packed ref, worktrees)."""
    g = Path(root) / ".git"
    if g.is_file():
        g = Path(root, g.read_text().split(":", 1)[1].strip())
    common = g / "commondir"
    shared = (g / common.read_text().strip()) if common.exists() else g
    h = (g / "HEAD").read_text().strip()
    if not h.startswith("ref: "):
        return h
    ref = h[5:]
    if (shared / ref).exists():
        return (shared / ref).read_text().strip()
    packed = shared / "packed-refs"
    for line in packed.read_text().splitlines() if packed.exists() else ():
        if line.endswith(" " + ref):
            return line.split()[0]
    return "unborn"


class Writer:
    """Appends to one file while HEAD stands still; once HEAD moves the file
    may be in a commit and is never written again. `sealed` and `current`
    live in the local cache, not in the repository."""

    def __init__(self, root):
        self.root, self.current, self.base = Path(root), None, None

    def write(self, *ops):
        d = self.root / LOG
        d.mkdir(parents=True, exist_ok=True)
        h = head(self.root)
        if self.current is None or h != self.base or not (d / self.current).exists():
            self.current, self.base = secrets.token_hex(8) + ".jsonl", h
        with open(d / self.current, "a", encoding="utf-8", newline="\n") as f:
            f.writelines(canon(o) + "\n" for o in ops)


def pack(root):
    """Rewrites all files as one, named by content. Loses nothing."""
    d = Path(root) / LOG
    lines = sorted({canon(o) for o in read(root)})
    if not lines:
        return
    text = "\n".join(lines) + "\n"
    name = "pack-" + hashlib.blake2b(text.encode(), digest_size=8).hexdigest() + ".jsonl"
    for f in d.glob("*.jsonl"):
        os.remove(f)
    (d / name).write_text(text, "utf-8", newline="\n")
