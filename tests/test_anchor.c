/* Anchor extraction (src/common/anchor.c): which tokens of a note become
 * exact keys, and which ordinary words do not. */

#include "graft/anchor.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;

#define CHECK(cond, msg) do { \
  if (!(cond)) { \
    fprintf(stderr, "test_anchor: %s\n", msg); \
    g_fail++; \
  } \
} while (0)

static int has(const mg_anchor_list_t *l, const char *key) {
  for (size_t i = 0u; i < l->n; ++i) {
    if (!strcmp(l->items[i], key)) return 1;
  }
  return 0;
}

static void expect(const char *text, const char *key, int want) {
  mg_anchor_list_t l = {0};
  char msg[512];
  CHECK(mg_anchors_from_text(text, &l) == 0, "extraction succeeds");
  snprintf(msg, sizeof(msg), "\"%s\" %s contain \"%s\"", text, want ? "should" : "should not", key);
  CHECK(has(&l, key) == want, msg);
  mg_anchor_list_free(&l);
}

static void test_identifiers(void) {
  expect("call mg_verify_score before the gate", "mg_verify_score", 1);
  expect("the handleSubmit callback", "handlesubmit", 1);
  expect("a UserRepository bean", "userrepository", 1);
  expect("see mg_op_about(args) for it", "mg_op_about", 1);
  expect("Graft::Config is parsed first", "graft", 0);
  expect("set verification.cross_encoder_enabled to true", "verification.cross_encoder_enabled", 1);
  expect("set verification.cross_encoder_enabled to true", "cross_encoder_enabled", 1);
  /* ordinary words, however capitalised */
  expect("The daemon refuses the Socket on Windows", "daemon", 0);
  expect("The daemon refuses the Socket on Windows", "socket", 0);
  expect("The daemon refuses the Socket on Windows", "windows", 0);
  expect("uses PostgreSQL, e.g. version 1.4.1 of claude.ai", "e.g", 0);
  expect("uses PostgreSQL, e.g. version 1.4.1 of claude.ai", "1.4.1", 0);
  expect("uses PostgreSQL, e.g. version 1.4.1 of claude.ai", "claude.ai", 0);
}

static void test_files_and_paths(void) {
  expect("fixed in src/verify/verify.c today", "src/verify/verify.c", 1);
  expect("fixed in src/verify/verify.c today", "verify.c", 1);
  expect("fixed in src\\verify\\verify.c:120.", "src/verify/verify.c", 1);
  expect("edit CMakeLists.txt, then rebuild", "cmakelists.txt", 1);
  expect("under ./plugins/graft/hooks/hooks.json", "plugins/graft/hooks/hooks.json", 1);
  expect("read https://example.com/src/main.c first", "src/main.c", 0);
  expect("turn on sound/vibration/warning and/or both", "sound/vibration/warning", 0);
  expect("turn on sound/vibration/warning and/or both", "and/or", 0);
  expect("the `core/engine` module", "core/engine", 1);
}

static void test_flags_codes_marks(void) {
  expect("pass --explain to query", "--explain", 1);
  expect("pass --top-k=5 to it", "--top-k", 1);
  expect("exits with 0xC0000139 on Windows", "0xc0000139", 1);
  expect("annotated with @Transactional there", "@transactional", 1);
  expect("a -- b", "--", 0);
}

static void test_backticks(void) {
  expect("the `margin` gate", "margin", 1);
  expect("the margin gate", "margin", 0);
  expect("run `graft about` first", "graft", 0);
  expect("the `apply-safe` step", "apply-safe", 1);
  /* an unterminated span does not turn the rest of the text into code */
  expect("a stray ` tick and then margin", "margin", 0);
}

static void test_list(void) {
  mg_anchor_list_t l = {0};
  char longtok[MG_ANCHOR_MAX_LEN + 8];
  CHECK(mg_anchors_from_text("mg_verify_score and MG_VERIFY_SCORE and mg_verify_score.", &l) == 0 &&
        l.n == 1u, "keys are unique, case folded");
  mg_anchor_list_free(&l);
  CHECK(l.n == 0u && l.items == NULL, "free resets the list");

  memset(longtok, 'a', sizeof(longtok) - 1u);
  longtok[3] = '_';
  longtok[sizeof(longtok) - 1u] = '\0';
  CHECK(mg_anchors_from_text(longtok, &l) == 0 && l.n == 0u, "an over-long token is no anchor");
  CHECK(mg_anchors_from_text(NULL, &l) == 0 && l.n == 0u, "NULL text is empty");
  mg_anchor_list_free(&l);

  {
    char many[4096];
    size_t o = 0u;
    for (int i = 0; i < 100; ++i) o += (size_t)snprintf(many + o, sizeof(many) - o, "sym_bol_%d ", i);
    CHECK(mg_anchors_from_text(many, &l) == 0 && l.n == MG_ANCHOR_MAX_PER_TEXT, "capped per text");
    mg_anchor_list_free(&l);
  }
}

static void test_paths(void) {
  mg_anchor_list_t l = {0};
  char rel[256];

  CHECK(mg_anchors_from_path("C:\\repo\\src\\verify\\verify.c", &l) == 0, "from path");
  CHECK(has(&l, "verify.c") && has(&l, "verify/verify.c") && has(&l, "src/verify/verify.c") &&
        has(&l, "repo/src/verify/verify.c"), "base name and its suffixes");
  mg_anchor_list_free(&l);
  CHECK(mg_anchors_from_path("Makefile", &l) == 0 && l.n == 1u && has(&l, "makefile"), "bare name");
  mg_anchor_list_free(&l);

  mg_anchor_rel_path("C:\\repo", "c:/repo/src/a.c", rel, sizeof(rel));
  CHECK(!strcmp(rel, "src/a.c"), "relative to the root, separators and case aside");
  mg_anchor_rel_path("/repo/", "/repo/src/a.c", rel, sizeof(rel));
  CHECK(!strcmp(rel, "src/a.c"), "trailing slash on the root");
  mg_anchor_rel_path("/repo", "/repository/a.c", rel, sizeof(rel));
  CHECK(!strcmp(rel, "/repository/a.c"), "a longer sibling is not inside the root");
  mg_anchor_rel_path("", "./src/a.c", rel, sizeof(rel));
  CHECK(!strcmp(rel, "src/a.c"), "no root: leading ./ dropped");
  mg_anchor_rel_path(NULL, "src\\a.c", rel, 6);
  CHECK(!strcmp(rel, "src/a"), "truncated, terminated");
}

int main(void) {
  test_identifiers();
  test_files_and_paths();
  test_flags_codes_marks();
  test_backticks();
  test_list();
  test_paths();
  if (g_fail) {
    fprintf(stderr, "test_anchor: %d failure(s)\n", g_fail);
    return 1;
  }
  printf("test_anchor: ok\n");
  return 0;
}
