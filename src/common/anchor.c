/* Anchor extraction: see include/graft/anchor.h. */

#include "graft/anchor.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static int is_alnum(char c) { return isalnum((unsigned char)c) != 0; }
static int is_ident(char c) { return is_alnum(c) || c == '_'; }

int mg_anchor_list_add(mg_anchor_list_t *l, const char *s, size_t len) {
  char *copy;
  if (!l || !s || len == 0u || len > MG_ANCHOR_MAX_LEN) return 0;
  if (l->n >= MG_ANCHOR_MAX_PER_TEXT) return 0;
  for (size_t i = 0u; i < l->n; ++i) {
    size_t j = 0u;
    const char *it = l->items[i];
    while (j < len && it[j] && it[j] == (char)tolower((unsigned char)s[j])) j++;
    if (j == len && it[j] == '\0') return 0;
  }
  if (l->n == l->cap) {
    size_t cap = l->cap ? l->cap * 2u : 16u;
    char **items = (char **)realloc(l->items, cap * sizeof(*items));
    if (!items) return -1;
    l->items = items;
    l->cap = cap;
  }
  copy = (char *)malloc(len + 1u);
  if (!copy) return -1;
  for (size_t i = 0u; i < len; ++i) copy[i] = (char)tolower((unsigned char)s[i]);
  copy[len] = '\0';
  l->items[l->n++] = copy;
  return 0;
}

void mg_anchor_list_free(mg_anchor_list_t *l) {
  if (!l) return;
  for (size_t i = 0u; i < l->n; ++i) free(l->items[i]);
  free(l->items);
  l->items = NULL;
  l->n = 0u;
  l->cap = 0u;
}

/* Extensions that make "name.ext" a file name rather than a version, a
 * domain or an abbreviation ("1.4.1", "claude.ai", "e.g."). */
static int known_ext(const char *e, size_t n) {
  static const char *const exts[] = {
    "c", "h", "cc", "cpp", "hpp", "cs", "java", "kt", "kts", "dart", "ts", "tsx", "js", "jsx",
    "mjs", "cjs", "vue", "py", "rb", "go", "rs", "swift", "m", "mm", "php", "sh", "ps1", "bat",
    "cmd", "sql", "json", "jsonl", "yaml", "yml", "toml", "xml", "html", "css", "scss", "md",
    "txt", "gradle", "properties", "cfg", "ini", "conf", "lock", "env", "proto", "graphql",
    "tf", "cmake", "gguf", "db", "log", "tsv", "csv", "svg", "arb", "plist", "exe", "dll"
  };
  char low[12];
  if (n == 0u || n >= sizeof(low)) return 0;
  for (size_t i = 0u; i < n; ++i) low[i] = (char)tolower((unsigned char)e[i]);
  low[n] = '\0';
  for (size_t i = 0u; i < sizeof(exts) / sizeof(exts[0]); ++i) {
    if (!strcmp(low, exts[i])) return 1;
  }
  return 0;
}

/* [A-Za-z_][A-Za-z0-9_]* */
static int plain_ident(const char *s, size_t n) {
  if (n == 0u || !(isalpha((unsigned char)s[0]) || s[0] == '_')) return 0;
  for (size_t i = 1u; i < n; ++i) {
    if (!is_ident(s[i])) return 0;
  }
  return 1;
}

/* An identifier nobody writes as an ordinary word: snake_case, camelCase,
 * or PascalCase with at least two humps. */
static int code_ident(const char *s, size_t n) {
  int humps = 0;
  if (n < 4u || !plain_ident(s, n)) return 0;
  for (size_t i = 0u; i < n; ++i) {
    if (s[i] == '_' && i > 0u && i + 1u < n && is_alnum(s[i - 1u]) && is_alnum(s[i + 1u])) return 1;
    if (i > 0u && isupper((unsigned char)s[i]) && islower((unsigned char)s[i - 1u])) return 1;
    if (isupper((unsigned char)s[i]) && i + 1u < n && islower((unsigned char)s[i + 1u])) humps++;
  }
  return humps >= 2;
}

static int has_alpha(const char *s, size_t n) {
  for (size_t i = 0u; i < n; ++i) {
    if (isalpha((unsigned char)s[i])) return 1;
  }
  return 0;
}

/* "name.ext" with a known extension; returns the offset of the base name. */
static int file_name(const char *s, size_t n) {
  size_t dot = n;
  for (size_t i = n; i > 0u; --i) {
    if (s[i - 1u] == '.') { dot = i - 1u; break; }
    if (!is_alnum(s[i - 1u])) return 0;
  }
  if (dot == n || dot == 0u || !known_ext(s + dot + 1u, n - dot - 1u)) return 0;
  for (size_t i = 0u; i < dot; ++i) {
    if (!(is_ident(s[i]) || s[i] == '.' || s[i] == '-')) return 0;
  }
  return has_alpha(s, dot);
}

/* Does the path start with a directory name code lives in? */
static int source_dir(const char *s) {
  static const char *const dirs[] = {
    "src", "lib", "test", "tests", "docs", "doc", "app", "apps", "include", "scripts", "packages",
    "services", "bin", "build", "tools", "cmd", "pkg", "internal", "android", "ios", "web",
    "assets", "config", "plugins", "integrations", "bench", "examples", "third_party", ".github",
    ".claude", "."
  };
  size_t n = 0u;
  while (s[n] && s[n] != '/' && s[n] != '\\') n++;
  for (size_t i = 0u; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
    size_t j = 0u;
    while (j < n && dirs[i][j] && dirs[i][j] == (char)tolower((unsigned char)s[j])) j++;
    if (j == n && dirs[i][j] == '\0') return 1;
  }
  return 0;
}

/* Adds a path with '/' separators, and its base name. */
static int add_path(mg_anchor_list_t *out, const char *s, size_t n) {
  char buf[MG_ANCHOR_MAX_LEN + 1];
  size_t base = 0u;
  if (n > MG_ANCHOR_MAX_LEN) return 0;
  while (n >= 2u && s[0] == '.' && (s[1] == '/' || s[1] == '\\')) { s += 2; n -= 2u; }
  for (size_t i = 0u; i < n; ++i) {
    buf[i] = s[i] == '\\' ? '/' : s[i];
    if (buf[i] == '/') base = i + 1u;
  }
  while (n > 0u && buf[n - 1u] == '/') n--;
  if (n == 0u) return 0;
  if (base >= n) base = 0u;
  if (mg_anchor_list_add(out, buf, n) != 0) return -1;
  if (base > 0u && n - base >= 3u) return mg_anchor_list_add(out, buf + base, n - base);
  return 0;
}

/* One token, already stripped of surrounding punctuation. in_code: it came
 * from a backtick span; alone: it is the whole span. */
static int classify(mg_anchor_list_t *out, const char *s, size_t n, int in_code, int alone) {
  size_t seps = 0u, dot = 0u, n_dots = 0u;
  int has_scheme = 0;
  if (n < 3u || n > MG_ANCHOR_MAX_LEN) return 0;

  /* --flag */
  if (s[0] == '-' && s[1] == '-' && n >= 4u && isalpha((unsigned char)s[2])) {
    size_t end = 2u;
    while (end < n && (is_alnum(s[end]) || s[end] == '-' || s[end] == '_')) end++;
    return mg_anchor_list_add(out, s, end);
  }
  /* 0xC0000139 */
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X') && n >= 6u) {
    size_t end = 2u;
    while (end < n && isxdigit((unsigned char)s[end])) end++;
    if (end == n) return mg_anchor_list_add(out, s, n);
  }
  /* @Annotation */
  if (s[0] == '@' && plain_ident(s + 1, n - 1u) && n >= 4u) {
    return mg_anchor_list_add(out, s, n);
  }

  for (size_t i = 0u; i < n; ++i) {
    if (s[i] == '/' || s[i] == '\\') seps++;
    if (s[i] == '.') { dot = i; n_dots++; }
    if (s[i] == ':' && i + 2u < n && s[i + 1u] == '/' && s[i + 2u] == '/') has_scheme = 1;
  }
  if (has_scheme) return 0;

  /* a::b -> each side on its own */
  for (size_t i = 0u; i + 1u < n; ++i) {
    if (s[i] == ':' && s[i + 1u] == ':') {
      if (classify(out, s, i, in_code, 0) != 0) return -1;
      return classify(out, s + i + 2u, n - i - 2u, in_code, 0);
    }
  }

  if (seps > 0u) {
    size_t base = 0u;
    int ok = 1;
    for (size_t i = 0u; i < n; ++i) {
      if (s[i] == '/' || s[i] == '\\') base = i + 1u;
      else if (!(is_ident(s[i]) || s[i] == '.' || s[i] == '-' || s[i] == ':' || s[i] == '@')) ok = 0;
    }
    /* "and/or", "sound/vibration/warning" are prose: a path has a file name
     * at the end, or is rooted, or starts in a source directory, or sits in
     * backticks. */
    if (ok && has_alpha(s, n) &&
        (in_code || s[0] == '/' || s[0] == '~' || (n > 2u && s[1] == ':') ||
         (seps >= 2u && source_dir(s)) || (base < n && file_name(s + base, n - base)))) {
      return add_path(out, s, n);
    }
    return 0;
  }

  if (file_name(s, n)) return mg_anchor_list_add(out, s, n);

  /* object.member, config.key: both sides identifiers, one of them code */
  if (n_dots >= 1u && dot > 0u && dot + 1u < n) {
    size_t start = 0u;
    int all = 1, any_code = 0;
    for (size_t i = 0u; i <= n; ++i) {
      if (i == n || s[i] == '.') {
        if (!plain_ident(s + start, i - start)) { all = 0; break; }
        if (code_ident(s + start, i - start)) any_code = 1;
        start = i + 1u;
      }
    }
    if (all && (any_code || in_code)) {
      if (mg_anchor_list_add(out, s, n) != 0) return -1;
      if (code_ident(s + dot + 1u, n - dot - 1u)) {
        return mg_anchor_list_add(out, s + dot + 1u, n - dot - 1u);
      }
      return 0;
    }
  }

  if (code_ident(s, n)) return mg_anchor_list_add(out, s, n);

  if (in_code) {
    int kebab = 0, ok = has_alpha(s, n);
    for (size_t i = 0u; i < n && ok; ++i) {
      if (s[i] == '-' && i > 0u && i + 1u < n) kebab = 1;
      else if (!(is_ident(s[i]) || s[i] == '.')) ok = 0;
    }
    /* a lone word in backticks was marked as a name by its author */
    if (ok && (alone || kebab)) return mg_anchor_list_add(out, s, n);
  }
  return 0;
}

static int is_open(char c)  { return c == '(' || c == '[' || c == '{' || c == '<' || c == '"' || c == '\'' || c == '*'; }
static int is_close(char c) {
  return c == ')' || c == ']' || c == '}' || c == '>' || c == '"' || c == '\'' || c == '*' ||
         c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?';
}

static int token(mg_anchor_list_t *out, const char *s, size_t n, int in_code, int alone) {
  size_t i;
  while (n > 0u && is_open(s[0])) { s++; n--; }
  while (n > 0u && is_close(s[n - 1u])) n--;
  /* name(args) -> name ; file.c:120 -> file.c */
  for (i = 0u; i < n; ++i) {
    if (s[i] == '(') { n = i; break; }
  }
  for (i = n; i > 0u && isdigit((unsigned char)s[i - 1u]); --i) {}
  if (i > 1u && i < n && s[i - 1u] == ':') n = i - 1u;
  while (n > 0u && is_close(s[n - 1u])) n--;
  return classify(out, s, n, in_code, alone);
}

int mg_anchors_from_text(const char *text, mg_anchor_list_t *out) {
  const char *p = text;
  int in_code = 0;
  if (!text || !out) return 0;
  while (*p && out->n < MG_ANCHOR_MAX_PER_TEXT) {
    const char *start;
    int alone = 0;
    if (*p == '`') {
      in_code = !in_code;
      p++;
      if (in_code) {
        /* an unterminated span, or one that runs past the line, is not code */
        const char *q = p;
        while (*q && *q != '`' && *q != '\n') q++;
        if (*q != '`') in_code = 0;
      }
      continue;
    }
    if (isspace((unsigned char)*p)) {
      if (*p == '\n') in_code = 0;
      p++;
      continue;
    }
    start = p;
    while (*p && *p != '`' && !isspace((unsigned char)*p)) p++;
    if (in_code && start > text && start[-1] == '`' && *p == '`') alone = 1;
    if (token(out, start, (size_t)(p - start), in_code, alone) != 0) return -1;
  }
  return 0;
}

static char norm_sep(char c) { return c == '\\' ? '/' : c; }

void mg_anchor_rel_path(const char *root, const char *path, char *out, size_t cap) {
  size_t rn = root ? strlen(root) : 0u, i = 0u, o = 0u;
  if (!out || cap == 0u) return;
  out[0] = '\0';
  if (!path) return;
  while (rn > 0u && norm_sep(root[rn - 1u]) == '/') rn--;
  if (rn > 0u) {
    for (i = 0u; i < rn && path[i]; ++i) {
      if (tolower((unsigned char)norm_sep(root[i])) != tolower((unsigned char)norm_sep(path[i]))) break;
    }
    if (i == rn && norm_sep(path[i]) == '/') i++;
    else i = 0u;
  }
  while (path[i] == '.' && norm_sep(path[i + 1u]) == '/') i += 2u;
  for (; path[i] && o + 1u < cap; ++i) out[o++] = norm_sep(path[i]);
  out[o] = '\0';
}

int mg_anchors_from_path(const char *path, mg_anchor_list_t *out) {
  char buf[1024];
  size_t n, segs = 0u;
  if (!path || !out) return 0;
  n = strlen(path);
  if (n == 0u || n >= sizeof(buf)) return 0;
  for (size_t i = 0u; i < n; ++i) buf[i] = path[i] == '\\' ? '/' : path[i];
  while (n > 0u && buf[n - 1u] == '/') n--;
  buf[n] = '\0';
  for (size_t i = n; i > 0u && segs < 6u; --i) {
    if (buf[i - 1u] == '/') {
      segs++;
      if (n - i >= 3u && mg_anchor_list_add(out, buf + i, n - i) != 0) return -1;
    }
  }
  if (segs == 0u) return mg_anchor_list_add(out, buf, n);
  return 0;
}
