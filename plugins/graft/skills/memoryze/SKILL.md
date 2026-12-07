---
name: memoryze
description: >-
  Distill the current conversation (or a specified excerpt) into N high-quality graft nodes and save them. Triggered by `/memoryze`, "save this to memory", "ricorda questo", "memorize this", or whenever the user explicitly wants the agent to commit knowledge to the persistent graph. The user can hint at granularity ("split into 3 atomic nodes", "one comprehensive node"), focus ("save the WHY, not the diff"), and target profile. Auto-classifies keywords. Prefer this over a raw `graft insert` whenever you're saving more than a one-liner.
---

# memoryze — Distill and persist conversation knowledge

You are about to commit something the user solved/decided to long-term memory. This skill is the **shape** of that act: pick the right granularity, write titles that future-you will actually find, and avoid garbage-in.

## Argument shape

The user invokes you with a free-form prompt that may include:

| Hint                                | Example                                                              | What it means                                                                |
| ----------------------------------- | -------------------------------------------------------------------- | ---------------------------------------------------------------------------- |
| **count / granularity**             | "3 nodi", "atomic", "one big node", "split per business rule"        | How many nodes to produce. Default: heuristic (see below).                   |
| **focus**                           | "the WHY, not the diff", "include the workaround", "skip syntax"     | What aspect of the solution to emphasize in `body`.                        |
| **scope**                           | "this conversation", "from the bug fix onwards", "only the SQL part" | Which slice of context to distill.                                           |
| **target profile**                  | "in the work profile", "in test"                                     | Switch via `GRAFT_PROFILE` for the inserts.                               |
| **enrichment**                      | "expand with the official docs link", "add the error message"        | Inject extra data the agent should look up before saving.                    |

Examples:

- `/memoryze the spring boot @Valid cascade fix, 1 node, focus on WHY`
- `/memoryze split this debugging session into atomic nodes per hypothesis tested`
- `/memoryze le ultime 10 messaggi su Angular signal reactivity, 3 nodi`

If hints are absent, ask **at most one** clarifying question, then proceed with the default heuristic.

## Default granularity heuristic

Count the **independent decisions** in the slice the user pointed at:

- 1 node when the slice is a single bug→fix, single design choice, single quirk.
- N nodes when the slice contains N orthogonal facts (e.g. multiple unrelated rules in one config refactor).
- Never more than ~5 nodes from one `/memoryze` invocation — beyond that, the user should narrow scope or run multiple invocations.

**Atomicity test**: each node should be retrievable on its own when future-you searches for it. If two prospective nodes would always co-occur in the answer, merge them.

## Per-node shape

Every saved node has three required fields plus 2-5 keywords. Quality of these fields *is* the skill — bad shape means future search misses.

### `title` (one line, ~80-120 chars)

Write the line **future-you will type into search**, not a heading.

- Bad: `"fixed the bug"` — useless.
- Bad: `"FIX-2024-12 spring boot cascade"` — search-by-ticket only.
- Good: `"Spring Boot DTO nested validation needs @Valid on field plus @Validated on controller"`
- Good: `"Angular signal-based form: canConfirm reattivo via computed(), non property"`

The title IS your retrieval anchor. Phrase it the way the problem appears, not the way the solution looks.

### `body` (Markdown, 1-20 lines, prose + code if relevant)

Include:
- **The WHY** — what made this non-obvious, what was tried first and didn't work.
- **The minimum reproducing context** — a code snippet or command, never a whole file.
- **The trap** — what about this would mislead someone who doesn't know it.
- **References** — issue numbers, PR URLs, official doc links the user mentions.
- **The exact names** — put file paths, symbols, flags and error codes between
  backticks (`` `src/verify/verify.c` ``, `` `mg_verify_score` ``, `` `--explain` ``,
  `` `0xc0000139` ``). graft indexes them as exact keys: the note is then found
  the moment a later session opens that file or hits that error, with no
  search at all.

Skip:
- Conversational chit-chat ("then we tried...", "ok perfect").
- Personal opinions unless they're the *decision* itself.
- Anything that's already obvious from the title.

### `keywords` (2-5)

Run `graft classify --title "<your title>"` first. The system suggests keywords from existing graph keywords when possible, infers when novel. Use the suggestions verbatim **unless** they miss a critical axis (e.g., classify gave you `[spring-boot, validation]` but the node is also a `gotcha` worth flagging — add it).

Conventional axis keywords to consider adding:
- `gotcha` — non-obvious traps the docs don't mention.
- `standard` — "from now on we always do X" decisions worth reusing across projects.
- `incident` — links to a real production breakage.
- `workaround` — temporary fix while the real issue is open elsewhere.

## Workflow

For each node to be created (1 to N):

```bash
# 1. Suggest keywords
graft classify --title "<the title you drafted>"

# 2. Insert. Idempotent — duplicate hashes return the existing id_hex.
graft insert \
  --title "<final title>" \
  --body  "<final body, Markdown is fine>" \
  --keyword <kw1> --keyword <kw2> --keyword <kw3> \
  [--source file:<path>]   # when the node is derived from a file
```

When a node is derived from a file (code, docs, config), pass `--source file:<path>` (repeatable, path relative to the cwd or absolute): graft records the file and its fingerprint, and `graft sources diff` later flags the node when that file changes. Use `--source conversation` for knowledge that only exists in the chat. Re-inserting identical content with a new `--source` just attaches it to the existing node.

Each new node's result carries `similar`: existing notes close to it (`id_hex`, `title`, `state`, `similarity`). Check them right after the insert, while the conversation is still in front of you:
- the new node corrects an old one → `graft maintain resolve --node <old> --action supersede --by <new> --note "<why>"`;
- they conflict and you cannot tell which is right → `graft maintain resolve --node <new> --action contradicts --by <old> --note "<why>"` (records the conflict, changes no state);
- only related → nothing.

## Second pass: what else is worth keeping

What you were asked to save is rarely all that the session learned. After the
inserts above, and before you report, look at the session once more and ask:
**if a later session had to analyse this again from zero, what would it have to
rediscover that no note holds yet?** Go through this list; each line is a
candidate, most sessions have none or one, and "nothing else" is a valid answer.

- **A dead end.** Something tried that did not work, and why. The next session
  will try it first.
- **A cause found the slow way.** An error whose message pointed somewhere else.
- **A decision made on the way**, with the option it beat and the reason.
- **How the pieces fit**: which file, command or service does what, when working
  that out took reading or running things.
- **A number measured** (a latency, a threshold, a size) that a later change
  would want as its baseline, with the date and how it was measured.
- **An open question**: what is still unknown or unverified, saved as such
  ("not verified: ..."), so nobody mistakes it for a fact.
- **A place with no memory.** `graft gaps` lists the files and symbols of this
  project where a lookup found nothing. If this session worked on one of them,
  you are the one who can close it.

For each candidate, check that it is not already there (`graft about <symbol>`,
`graft about --file <path>` or `graft query "<short title>"`), then either save
it with the same shape rules as above, or drop it. Do not save a candidate that
only restates the code, the diff or the commit message: the repository already
holds those.

Keep this pass bounded: a minute of thought, at most three more notes. Tell the
user in the recap what the pass added and what it considered and left out, one
line each, so they can ask for a note you skipped.

After all inserts, **report back to the user**:
- The IDs (`id_hex`) created and which were duplicates of existing nodes.
- What you did with `similar`: the old notes superseded, the conflicts recorded with `contradicts` (the user may know which side is right).
- What the second pass added, and what it considered and left out.
- Suggest a follow-up `/recall` to verify the saved nodes are findable with the user's likely future queries.

## Refusals

Do NOT save:
- Secrets / credentials / tokens / internal URLs that look sensitive.
- The user's personal information (full name, email, phone) unless explicitly part of the knowledge.
- Conversation transcripts — distill, don't archive.
- Information the user said is "experimental / not committed" / "may be wrong".

If asked to save something refused, explain why in one line and propose a redacted version the user can confirm.

## Profile targeting

If the user said "in the X profile" / "nel profilo X":

```bash
GRAFT_PROFILE=X graft insert ...
```

Don't permanently switch the user's shell — pass the env var on the line. Tell the user which profile the inserts went into.

## Output format to the user

End with a compact, scannable recap:

```
Saved to profile=<name>:
  ✓ <id_hex_short> — <title>
  ✓ <id_hex_short> — <title>
  • <id_hex_short> — <title>      (duplicate, not re-saved)
  ↳ supersedes <id_hex_short> — <old title>
  ⚠ conflicts with <id_hex_short> — <old title>   (recorded as contradicts)
  + <id_hex_short> — <title>      (second pass: <why it is worth keeping>)
  - not saved: <candidate>        (<why not>)

Try: graft query "<one of the titles>"
```

Keep this terse. The user already knows what they asked you to save — they want confirmation, not an essay.
