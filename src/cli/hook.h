#ifndef GRAFT_CLI_HOOK_H
#define GRAFT_CLI_HOOK_H

#include "status.h"

#include <stddef.h>

/* `graft hook <session-start|prompt|tool>` (issue #6): the commands behind
 * the Claude Code plugin hooks. Each reads the hook's JSON on stdin and, when
 * there is something worth telling the agent, prints one
 * { "hookSpecificOutput": { "hookEventName", "additionalContext" } } object.
 * Otherwise it prints nothing. Whatever goes wrong at run time (daemon
 * down, bad input, old daemon) it stays silent and exits 0: a hook must
 * never get in the way of the prompt. None starts the daemon.
 *
 * `tool` serves PreToolUse, PostToolUse and PostToolUseFailure: recall by
 * the file being touched or the error just raised (src/cli/hook_tool.c).
 *
 * Opt-out: GRAFT_HOOKS=0 turns all off, GRAFT_HOOK_PROMPT=0 only the
 * per-prompt lookup, GRAFT_HOOK_TOOL=0 only the tool hooks. argv[1] is
 * "hook"; returns 2 only on a usage error. */
int mg_hook_cmd(int argc, char **argv);

/* ---- exposed for tests ---- */

/* The string value of a top-level key of a JSON object, decoded to UTF-8
 * in *out (free() it). Returns 0, 1 when the key is absent or not a
 * string, -1 on malformed JSON or allocation failure. */
int    mg_hook_json_string(const char *json, size_t len, const char *key, char **out);

/* Appends s as a JSON string literal (quotes included) to buf; returns the
 * new length, or cap when it did not fit (buf is then truncated). */
size_t mg_hook_json_escape(char *buf, size_t len, size_t cap, const char *s);

/* Whether a prompt is worth a graph lookup: at least 3 words and 12
 * characters, and not a slash command. */
int    mg_hook_prompt_worth(const char *prompt);

/* The one-line session hint for a plan; 0 when there is nothing to say. */
size_t mg_hook_session_text(const mg_status_step_t *steps, size_t n, char *buf, size_t cap);

/* The span of a top-level key whose value is an object, braces included
 * (it points into json). Returns like mg_hook_json_string. */
int    mg_hook_json_object(const char *json, size_t len, const char *key,
                           const char **out, size_t *out_len);

/* Prints one hook answer carrying `text` as additionalContext. */
void   mg_hook_emit(const char *event, const char *text);

/* How many bytes of a prompt are sent as the query: all of a short one, the
 * opening sentences of a long one. */
size_t mg_hook_query_len(const char *prompt);

/* The one-line hint injected for a WEAK hit: title and id, no body. */
size_t mg_hook_hint_text(const char *id, const char *title, const char *state,
                         char *buf, size_t cap);

/* ---- tool hooks (hook_tool.c) ---- */

void   mg_hook_tool(const char *in, size_t len);
void   mg_hook_sessions_prune(void);
int    mg_hook_session_path(const char *session_id, char *out, size_t cap);
int    mg_hook_session_has(const char *path, char tag, const char *value);
int    mg_hook_session_count(const char *path, char tag);
void   mg_hook_session_add(const char *path, char tag, const char *value);
void   mg_hook_command_key(const char *cmd, char *out, size_t cap);
size_t mg_hook_notes_text(const char *what, const char *const *ids, const char *const *titles,
                          const char *const *states, size_t n, char *buf, size_t cap);
size_t mg_hook_gap_text(const char *file, long long misses, char *buf, size_t cap);
size_t mg_hook_fixed_text(const char *command, char *buf, size_t cap);

/* The context injected for a STRONG hit; returns its length. `state` is
 * the note's lifecycle state ("stale" gets an explicit warning; NULL is
 * read as active). */
size_t mg_hook_prompt_text(const char *id, const char *title, const char *body,
                           const char *state, char *buf, size_t cap);

#endif
