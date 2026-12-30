#ifndef GRAFT_ANCHOR_H
#define GRAFT_ANCHOR_H

/* Anchors: the exact keys a note can be recalled by.
 *
 * An anchor is a token that names one concrete thing in a codebase: a file
 * path or file name, a symbol (snake_case, camelCase, PascalCase, a dotted
 * member), a CLI flag, an annotation, a hex error code, or whatever the
 * author put between backticks. They are extracted from a note's title and
 * body with fixed rules, no model, and stored lowercase in `node_anchors`.
 *
 * A lookup by anchor is an indexed equality match: no embedding, so it is
 * the cheap path for "what do I know about the file / symbol / command the
 * agent is touching right now". Plain prose words are never anchors: they
 * are what the vector and BM25 lists are for.
 *
 * Bump MG_ANCHOR_RULES_VERSION whenever the rules change what is extracted:
 * storage re-indexes every node the next time the database is opened. */

#include <stddef.h>

#define MG_ANCHOR_RULES_VERSION 1
#define MG_ANCHOR_MAX_LEN       96   /* longer tokens are not anchors */
#define MG_ANCHOR_MAX_PER_TEXT  64   /* a note keeps its first 64 */

typedef struct {
  char  **items;   /* lowercase, NUL-terminated, unique */
  size_t  n;
  size_t  cap;
} mg_anchor_list_t;

/* Appends the anchors found in free text (a note, or a prompt). The list
 * must be zero-initialised before its first use; calling again accumulates.
 * Returns 0, or -1 on allocation failure. */
int  mg_anchors_from_text(const char *text, mg_anchor_list_t *out);

/* Appends the lookup keys of one file path: its base name and every suffix
 * of two to six segments ("verify.c", "verify/verify.c",
 * "src/verify/verify.c"), so an absolute path matches a note that wrote the
 * path relative to its project. Separators are normalised to '/'. */
int  mg_anchors_from_path(const char *path, mg_anchor_list_t *out);

/* A file path as a gap is recorded: '/' separators, relative to `root` when
 * it lies inside it (compared case-insensitively, as Windows paths need),
 * otherwise unchanged. root may be "" or NULL. Always NUL-terminates. */
void mg_anchor_rel_path(const char *root, const char *path, char *out, size_t cap);

/* Appends one already-normalised key (lowercased here). */
int  mg_anchor_list_add(mg_anchor_list_t *l, const char *s, size_t len);

void mg_anchor_list_free(mg_anchor_list_t *l);

#endif
