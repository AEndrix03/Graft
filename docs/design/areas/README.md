# Areas: Graft memory that lives in the repository

Status: design, not implemented. Discussion: [#31](https://github.com/AEndrix03/Graft/issues/31).
[`model.py`](./model.py) is the executable specification, [`test_model.py`](./test_model.py) checks it.

## In short

A folder with a `.graft/` holds an **area**: notes that belong to that folder and
travel with git. The personal profile is always active; areas are added to it.

What git carries is a **log of operations**, not the database. The database is a
local cache rebuilt from the log. Merging is done by git alone: no merge driver,
no hook, no script, nothing to install.

> You can only hide what you have seen.

That sentence is the whole conflict policy.

## Why not commit the database

- Two branches that both write give a binary conflict. A pull request is merged on
  the server, where no code of ours runs, so it would stay blocked.
- A search changes it: a strong hit updates `last_access` and `access_count`.
- Size: a real profile of 1,645 notes is 24 MB as a database, 1.5 MB as a log.

The same goes for a merge driver (hosted platforms do not run them) and for git
hooks (every clone must install and maintain them).

## Layout

```
.graft/
  area.json          name, format version, key settings; marks a real area
  .gitattributes     log/* -text linguist-generated
  log/<random>.jsonl one operation per line
```

- `area.json` tells an area from `~/.graft`, which is Graft's own home.
- `-text` stops git from changing line endings on Windows.
- The cache is in `~/.graft/areas/<hash of the area's path>/`, outside the
  repository: nothing to ignore, no plain text next to an encrypted log, and each
  clone and worktree has its own.

## Operations

Notes in Graft are already immutable: changing one means inserting a new note that
supersedes the old. So three kinds of line are enough:

| Op | Meaning |
| --- | --- |
| `note` | a note; its id is the hash of title, body and keywords |
| `mark` | a decision about a note: `superseded` (by which), `retired`, `stale`, `contradicts` |
| `undo` | cancels one specific mark |

The state is a pure function of the **set** of operations. Order, duplicates and how
they are split into files do not matter. No clocks are compared.

Not in the log: access counts, similarity edges, embeddings, gaps. They are local or
derived.

## Writing: a file is never changed after a commit

New operations are appended to one file while `HEAD` stands still. When `HEAD` moves,
that file may be in a commit, so it is sealed and the next operation starts a new
one. Two branches therefore never change the same file, and git has nothing to
resolve. This gives at most one file per commit that touched the memory.

`HEAD` is read from `.git` directly, without running git; `src/common/source.c`
already follows worktrees. Outside git the file changes once a day.

If a file still ends up with conflict markers, it is read as both sides, because
lines are a set. `graft area pack` rewrites many files as one, with nothing lost.

## Merge rules

| Case | Result |
| --- | --- |
| Both insert | both notes |
| Both insert the same text | one note |
| Both change the same note | both versions, flagged `concurrent-edit` |
| One deletes 15, the other changes 13 and 15 | the changed 13 and 15; the delete only covered the old 15 |
| One deletes 15, nobody else touched it | gone |
| Someone saves again a deleted note, or goes back to an older text | it returns: the marks they see on it are undone |
| A replaced by B here, B replaced by A there | both stay, flagged `cycle` |
| A replaced by B here, B deleted there by someone unaware | A comes back, flagged `replacement-retired` |

The last case is why a `retired` mark lists the replacements its author knew about.

Known limit: if two notes say the same and each side deletes a different one with a
plain delete, both go. Both are still in the log and `undo` brings them back.

Flags never block anything. They become candidates of `graft maintain`, as near
duplicates and contradictions are today, and any agent can settle them later. After
a merge, notes that arrived from others go through the same similarity check that
`insert` does.

## Reading

At each command the CLI finds the active areas and the daemon compares the list of
log files (name, size, time) with the cache. New files are added; if files vanished,
as on a branch switch, the state is folded again. So memory follows the checkout.

Embeddings are kept by content across areas and branches, so a switch computes
nothing. After a clone each title is embedded once; until then those notes are found
by text only.

## Which areas are active

- every `.graft/area.json` from the working directory up to the git root
- the same from the path of a file the agent opens, because agents rarely change
  directory (the tool hook already knows the path)
- the personal profile, always

Search runs over all of them and every result says where it comes from. Vector lists
from different areas are merged by cosine before ranking, since the scale is the
same.

`insert` writes to the nearest area; `--area personal` or `--area <name>` chooses.
`graft status` and the session hook tell the agent which areas are active.

## Encryption

Each line is encrypted on its own, so everything above works without the key: git
merges, `pack` works on lines, and a clone without the key only sees the area as
locked while the profile keeps working.

- The key comes from the environment, then from a `.env` next to `.graft/`, up to the
  git root. `area.json` can name the variable, so two repositories can use two keys.
- The CLI reads it and passes it to the daemon: the daemon's own environment is the
  one of whoever started it.
- `graft area key` generates a random key. A chosen password in a public repository
  can be attacked offline.
- Graft refuses to use a `.env` that git tracks, and to write plain text in an
  encrypted area.
- XChaCha20-Poly1305 with a random nonce, area id as associated data.

Still visible: how many operations, when, by which commit author, and their size.
Changing the key does not protect what is already in the git history. The existing
`GRAFT_DB_KEY` is separate: it covers the local database and needs SQLCipher.

## Safety

- An area is shared: `insert` scans for common secret formats before writing to an
  unencrypted one and refuses, with a flag to force it.
- The author is the git `user.name`, never `user@host`.
- Notes from a repository are text written by others. They are labelled with their
  area and passed as information, not instructions. The exposure is the same as an
  instruction file in the repository, and a pull request shows the change.

## What was checked

`test_model.py`: every rule above; random sets of decisions, shuffled and
duplicated; random git histories with merge, squash, rebase, cherry-pick and pack.
No text conflict, no lost operation, same state whatever the merge order.

On GitHub, through its merge API: two branches that change the same note merged
cleanly as logs; the same with a committed SQLite file got `409 Conflict` on the
second. The squash and rebase buttons of a pull request were not tried.

Not measured yet: search over several areas, time to embed a large area.

## Reading a pull request

A log is less pleasant to read than Markdown. That is the price of one small file
per commit instead of one file per note. `graft area diff <branch>` prints the change
as text (added, replaced, deleted, to reconcile), and a CI job can post it. It
belongs in the first release that teams use, and it is the only way to review an
encrypted area.

## Earlier work

- [git-bug](https://github.com/git-bug/git-bug/blob/trunk/doc/design/data-model.md)
  stores edits as operations with hash ids and folds them in a fixed order. It uses
  its own push and pull commands, so notes would not arrive with a pull request.
- [beads](https://github.com/steveyegge/beads) began with SQLite plus one JSONL file
  in git, then moved to Dolt. [Its users](https://github.com/gastownhall/beads/issues/158)
  report merge conflicts, a store out of step with the file, and JSON that is hard to
  review. This design avoids the first two; the third is the next section.

## Steps

1. Log, fold and cache in C, checked against `model.py`; `graft area init`,
   `status`, `pack`; search and insert with `--area`. Useful alone.
2. Activation from opened files, hooks and skills, flags in `graft maintain`,
   checks on notes that arrive from others, `graft area diff`.
3. Encryption.
4. `graft area share <id>` to move a personal note, a `confirmed` mark to rank
   solutions that worked.

A shared server stays a separate topic, for memory across repositories.
