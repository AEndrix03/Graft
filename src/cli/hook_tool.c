/* graft CLI — `graft hook tool`: recall by context, around tool calls.
 *
 * One command for three Claude Code events, told apart by hook_event_name:
 *
 *   PreToolUse (Read, Edit, Write, MultiEdit, NotebookEdit)
 *       Looks up the notes anchored to the file about to be touched (an
 *       indexed equality match in the daemon, no embedding) and injects
 *       their titles, once per session per note. An edit of a file no note
 *       covers is counted in the gap ledger; from the second time on, the
 *       agent is told so, because it is the one who can fill the gap.
 *
 *   PostToolUseFailure (Bash)
 *       Looks up the notes anchored to what the error mentions (an error
 *       code, a symbol, a file) and remembers which command failed.
 *
 *   PostToolUse (Bash)
 *       When a command that failed earlier in the session now succeeds,
 *       says so once: a fix that took a detour is what the next session
 *       will hit again, and the agent holds the answer right now.
 *
 * Like the other hooks: never starts the daemon, never blocks or changes a
 * tool call, prints nothing when there is nothing to say, exits 0 whatever
 * goes wrong. Session memory (what was already shown or asked) is a small
 * file under <GRAFT_HOME>/sessions/, pruned after a week.
 *
 * Opt-out: GRAFT_HOOK_TOOL=0 (or GRAFT_HOOKS=0 for every hook). */

#include "hook.h"
#include "client.h"
#include "profile.h"
#include "graft/anchor.h"
#include "graft/source.h"
#include "mpack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <direct.h>
#  define hook_mkdir(p) _mkdir(p)
#else
#  include <dirent.h>
#  include <sys/stat.h>
#  include <unistd.h>
#  define hook_mkdir(p) mkdir((p), 0700)
#endif

#define TOOL_TEXT_CAP     2048
#define TOOL_MAX_NOTES    3
#define TOOL_ERROR_MAX    2000   /* bytes of an error message scanned for anchors */
#define TOOL_GAP_NUDGES   2      /* gap reminders per session, at most */
#define TOOL_GAP_MIN_MISS 2      /* a file missed once may just be new */
#define SESSION_MAX_AGE   (7 * 24 * 3600)

/* ---------- session memory ---------- */

/* One line per fact: "<tag>\t<value>\n". Tags: n = note shown, r = file
 * looked up, e = edit looked up, g = gap reminder given, x = command
 * failed, y = failed-then-fixed reminder given. */

int mg_hook_session_path(const char *session_id, char *out, size_t cap) {
    char home[2048], dir[2200], id[80];
    size_t n = 0;
    if (!session_id || !*session_id) return -1;
    for (const char *p = session_id; *p && n + 1 < sizeof(id); p++) {
        char c = *p;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            c == '-' || c == '_') id[n++] = c;
    }
    id[n] = '\0';
    if (n == 0 || mg_profile_home(home, sizeof(home)) != 0) return -1;
    if (snprintf(dir, sizeof(dir), "%s/sessions", home) >= (int)sizeof(dir)) return -1;
    (void)hook_mkdir(dir);
    return snprintf(out, cap, "%s/%s.tsv", dir, id) < (int)cap ? 0 : -1;
}

int mg_hook_session_has(const char *path, char tag, const char *value) {
    char line[1200];
    size_t vn = strlen(value);
    FILE *f = fopen(path, "rb");
    int found = 0;
    if (!f) return 0;
    while (!found && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        found = n == vn + 2 && line[0] == tag && line[1] == '\t' && !memcmp(line + 2, value, vn);
    }
    fclose(f);
    return found;
}

int mg_hook_session_count(const char *path, char tag) {
    char line[1200];
    FILE *f = fopen(path, "rb");
    int n = 0;
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) n += line[0] == tag && line[1] == '\t';
    fclose(f);
    return n;
}

void mg_hook_session_add(const char *path, char tag, const char *value) {
    FILE *f = fopen(path, "ab");
    if (!f) return;
    fputc(tag, f);
    fputc('\t', f);
    for (const char *p = value; *p; p++) {
        if (*p != '\n' && *p != '\r' && *p != '\t') fputc(*p, f);
    }
    fputc('\n', f);
    fclose(f);
}

void mg_hook_sessions_prune(void) {
    char home[2048], dir[2200], path[2600];
    time_t now = time(NULL);
    if (mg_profile_home(home, sizeof(home)) != 0) return;
    if (snprintf(dir, sizeof(dir), "%s/sessions", home) >= (int)sizeof(dir)) return;
#ifdef _WIN32
    {
        WIN32_FIND_DATAA fd;
        HANDLE h;
        if (snprintf(path, sizeof(path), "%s\\*.tsv", dir) >= (int)sizeof(path)) return;
        h = FindFirstFileA(path, &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            ULARGE_INTEGER t;
            t.LowPart = fd.ftLastWriteTime.dwLowDateTime;
            t.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            /* FILETIME: 100 ns ticks since 1601 */
            if ((long long)now - (long long)(t.QuadPart / 10000000ULL - 11644473600ULL) > SESSION_MAX_AGE &&
                snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName) < (int)sizeof(path)) {
                (void)DeleteFileA(path);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    {
        DIR *d = opendir(dir);
        struct dirent *e;
        if (!d) return;
        while ((e = readdir(d)) != NULL) {
            struct stat st;
            size_t n = strlen(e->d_name);
            if (n < 5 || strcmp(e->d_name + n - 4, ".tsv") != 0) continue;
            if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) continue;
            if (stat(path, &st) == 0 && now - st.st_mtime > SESSION_MAX_AGE) (void)unlink(path);
        }
        closedir(d);
    }
#endif
}

/* ---------- pure pieces (tested) ---------- */

/* What a shell command is, for "it failed, now it works": its first two
 * words after any leading `cd dir &&`, without a path on the program. */
void mg_hook_command_key(const char *cmd, char *out, size_t cap) {
    const char *p = cmd ? cmd : "";
    size_t o = 0;
    int words = 0;
    if (cap == 0) return;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\n') p++;
        if (!strncmp(p, "cd ", 3)) {
            const char *q = strstr(p, "&&");
            const char *s = strchr(p, ';');
            if (s && (!q || s < q)) q = s - 1;
            if (!q) break;
            p = q + 2;
            continue;
        }
        break;
    }
    while (*p && words < 2 && o + 1 < cap) {
        const char *start = p, *base;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != ';' && *p != '|' && *p != '&') p++;
        base = start;
        if (words == 0) {
            for (const char *q = start; q < p; q++) {
                if (*q == '/' || *q == '\\') base = q + 1;
            }
        }
        /* an option or a path is not part of what the command is */
        if (words == 1 && (*start == '-' || memchr(start, '/', (size_t)(p - start)) ||
                           memchr(start, '\\', (size_t)(p - start)) || *start == '"' || *start == '\'')) {
            break;
        }
        if (p == base) break;
        if (words == 1 && o + 1 < cap) out[o++] = ' ';
        for (const char *q = base; q < p && o + 1 < cap; q++) out[o++] = *q;
        words++;
        if (*p != ' ' && *p != '\t') break;
        while (*p == ' ' || *p == '\t') p++;
    }
    out[o] = '\0';
}

size_t mg_hook_notes_text(const char *what, const char *const *ids, const char *const *titles,
                          const char *const *states, size_t n, char *buf, size_t cap) {
    int k;
    size_t len;
    if (n == 0 || cap == 0) return 0;
    k = snprintf(buf, cap,
                 "graft memory: stored notes mention %s. Matched by exact key, not proven "
                 "current: read one with `graft get <id>` if it fits what you are doing.", what);
    if (k < 0) return 0;
    len = (size_t)k < cap ? (size_t)k : cap - 1;
    for (size_t i = 0; i < n && len + 1 < cap; i++) {
        k = snprintf(buf + len, cap - len, "\n[%s]%s %s", ids[i],
                     states[i] && !strcmp(states[i], "stale") ? " (stale)" : "", titles[i]);
        if (k < 0) break;
        len = len + (size_t)k < cap ? len + (size_t)k : cap - 1;
    }
    return len;
}

size_t mg_hook_gap_text(const char *file, long long misses, char *buf, size_t cap) {
    int k = snprintf(buf, cap,
                     "graft: no stored note covers %s, and it has been worked on %lld times. If "
                     "this work turns up something a later session would have to rediscover (a "
                     "decision and its reason, a trap, how the pieces fit), save it with "
                     "/memoryze before you finish, with `--source file:%s`. If nothing here is "
                     "worth keeping: `graft gaps dismiss %s`.", file, misses, file, file);
    return k < 0 ? 0 : ((size_t)k < cap ? (size_t)k : cap - 1);
}

size_t mg_hook_fixed_text(const char *command, char *buf, size_t cap) {
    int k = snprintf(buf, cap,
                     "graft: `%s` failed earlier in this session and works now. If the cause was "
                     "not obvious, a later session will hit it again and you hold the answer "
                     "right now: save the symptom, the cause and the fix with /memoryze. Skip it "
                     "if it was a plain typo.", command);
    return k < 0 ? 0 : ((size_t)k < cap ? (size_t)k : cap - 1);
}

/* ---------- daemon lookup ---------- */

typedef struct {
    char *ids[TOOL_MAX_NOTES + 5];
    char *titles[TOOL_MAX_NOTES + 5];
    char *states[TOOL_MAX_NOTES + 5];
    size_t n;
    long long gap_misses;   /* 0 when no miss was recorded */
} about_t;

static void about_free(about_t *a) {
    for (size_t i = 0; i < a->n; i++) {
        free(a->ids[i]);
        free(a->titles[i]);
        free(a->states[i]);
    }
    a->n = 0;
}

/* One `about` call to a daemon that is already running. file / text: what to
 * look up (either may be NULL). gap_key non-NULL records a miss. */
static int about_call(const char *file, const char *text, const char *project,
                      const char *gap_key, about_t *out) {
    char *args = NULL;
    size_t args_len = 0;
    mpack_writer_t w;
    mpack_tree_t tree;
    void *resp = NULL;
    int rc = -1;

    memset(out, 0, sizeof(*out));
    mpack_writer_init_growable(&w, &args, &args_len);
    mpack_start_map(&w, (uint32_t)(1 + (file ? 1 : 0) + (text ? 1 : 0) + (project && *project ? 1 : 0) +
                                   (gap_key ? 2 : 0)));
    mpack_write_cstr(&w, "top_k");
    mpack_write_int(&w, TOOL_MAX_NOTES + 5);
    if (file) {
        mpack_write_cstr(&w, "files");
        mpack_start_array(&w, 1);
        mpack_write_cstr(&w, file);
        mpack_finish_array(&w);
    }
    if (text) { mpack_write_cstr(&w, "text"); mpack_write_cstr(&w, text); }
    if (project && *project) { mpack_write_cstr(&w, "project"); mpack_write_cstr(&w, project); }
    if (gap_key) {
        mpack_write_cstr(&w, "gap_key");  mpack_write_cstr(&w, gap_key);
        mpack_write_cstr(&w, "gap_kind"); mpack_write_cstr(&w, "file");
    }
    mpack_finish_map(&w);
    if (mpack_writer_destroy(&w) != mpack_ok) {
        free(args);
        return -1;
    }
    if (mg_cli_call_opts("about", args, args_len, &tree, &resp,
                         MG_CLI_NO_AUTOSTART | MG_CLI_QUIET) == 0) {
        mpack_node_t r = mpack_node_map_cstr_optional(mpack_tree_root(&tree), "result");
        if (mpack_node_type(r) == mpack_type_map) {
            mpack_node_t list = mpack_node_map_cstr_optional(r, "results");
            mpack_node_t gap = mpack_node_map_cstr_optional(r, "gap");
            size_t n = mpack_node_type(list) == mpack_type_array ? mpack_node_array_length(list) : 0;
            for (size_t i = 0; i < n && out->n < TOOL_MAX_NOTES + 5; i++) {
                mpack_node_t it = mpack_node_array_at(list, i);
                mpack_node_t id = mpack_node_map_cstr_optional(it, "id_hex");
                mpack_node_t ti = mpack_node_map_cstr_optional(it, "title");
                mpack_node_t st = mpack_node_map_cstr_optional(it, "state");
                if (mpack_node_type(id) != mpack_type_str || mpack_node_type(ti) != mpack_type_str) continue;
                out->ids[out->n] = mpack_node_cstr_alloc(id, 128);
                out->titles[out->n] = mpack_node_cstr_alloc(ti, 4096);
                out->states[out->n] = mpack_node_type(st) == mpack_type_str
                                          ? mpack_node_cstr_alloc(st, 32) : NULL;
                if (out->ids[out->n] && out->titles[out->n]) out->n++;
            }
            if (mpack_node_type(gap) == mpack_type_map) {
                mpack_node_t m = mpack_node_map_cstr_optional(gap, "misses");
                if (mpack_node_type(m) == mpack_type_int || mpack_node_type(m) == mpack_type_uint) {
                    out->gap_misses = (long long)mpack_node_i64(m);
                }
            }
            rc = 0;
        }
    }
    if (resp) {
        mpack_tree_destroy(&tree);
        free(resp);
    }
    free(args);
    return rc;
}

/* Emits the notes not yet shown in this session, and remembers them. */
static void show_notes(const char *event, const char *what, about_t *a, const char *state_path) {
    static char text[TOOL_TEXT_CAP];
    const char *ids[TOOL_MAX_NOTES], *titles[TOOL_MAX_NOTES], *states[TOOL_MAX_NOTES];
    size_t n = 0;
    for (size_t i = 0; i < a->n && n < TOOL_MAX_NOTES; i++) {
        if (state_path && mg_hook_session_has(state_path, 'n', a->ids[i])) continue;
        ids[n] = a->ids[i];
        titles[n] = a->titles[i];
        states[n] = a->states[i];
        n++;
    }
    if (n == 0) return;
    if (mg_hook_notes_text(what, ids, titles, states, n, text, sizeof(text)) > 0) {
        mg_hook_emit(event, text);
        for (size_t i = 0; state_path && i < n; i++) mg_hook_session_add(state_path, 'n', ids[i]);
    }
}

/* ---------- events ---------- */

static int is_edit_tool(const char *t) {
    return !strcmp(t, "Edit") || !strcmp(t, "Write") || !strcmp(t, "MultiEdit") ||
           !strcmp(t, "NotebookEdit");
}

static void on_file(const char *event, const char *tool, const char *input, size_t input_len,
                    const char *cwd, const char *state_path) {
    static char text[TOOL_TEXT_CAP];
    char root[4096] = "", project[4096] = "", rel[1024];
    char *file = NULL;
    int edit = is_edit_tool(tool);
    about_t a;

    if (mg_hook_json_string(input, input_len, "file_path", &file) != 0 &&
        mg_hook_json_string(input, input_len, "notebook_path", &file) != 0) return;
    if (!file || !*file) { free(file); return; }
    if (mg_source_resolve_project(cwd && *cwd ? cwd : ".", root, sizeof(root),
                                  project, sizeof(project)) != 0) {
        root[0] = project[0] = '\0';
    }
    mg_anchor_rel_path(root, file, rel, sizeof(rel));

    /* once per session per file; an edit after a read still counts the miss */
    if (state_path && mg_hook_session_has(state_path, edit ? 'e' : 'r', rel)) { free(file); return; }
    if (about_call(file, NULL, project, edit ? rel : NULL, &a) != 0) { free(file); return; }
    if (state_path) {
        mg_hook_session_add(state_path, edit ? 'e' : 'r', rel);
        if (edit && !mg_hook_session_has(state_path, 'r', rel)) mg_hook_session_add(state_path, 'r', rel);
    }
    if (a.n > 0) {
        show_notes(event, rel, &a, state_path);
    } else if (edit && a.gap_misses >= TOOL_GAP_MIN_MISS && state_path &&
               mg_hook_session_count(state_path, 'g') < TOOL_GAP_NUDGES &&
               mg_hook_gap_text(rel, a.gap_misses, text, sizeof(text)) > 0) {
        mg_hook_emit(event, text);
        mg_hook_session_add(state_path, 'g', rel);
    }
    about_free(&a);
    free(file);
}

static void on_bash_failed(const char *event, const char *in, size_t len, const char *input,
                           size_t input_len, const char *cwd, const char *state_path) {
    char root[4096] = "", project[4096] = "", key[160];
    char *error = NULL, *command = NULL;
    about_t a;

    (void)mg_hook_json_string(in, len, "error", &error);
    (void)mg_hook_json_string(input, input_len, "command", &command);
    if (command && state_path) {
        mg_hook_command_key(command, key, sizeof(key));
        if (key[0] && !mg_hook_session_has(state_path, 'x', key)) mg_hook_session_add(state_path, 'x', key);
    }
    if (error && *error) {
        if (strlen(error) > TOOL_ERROR_MAX) error[TOOL_ERROR_MAX] = '\0';
        if (mg_source_resolve_project(cwd && *cwd ? cwd : ".", root, sizeof(root),
                                      project, sizeof(project)) != 0) project[0] = '\0';
        if (about_call(NULL, error, project, NULL, &a) == 0) {
            show_notes(event, "this error", &a, state_path);
            about_free(&a);
        }
    }
    free(error);
    free(command);
}

static void on_bash_ok(const char *event, const char *input, size_t input_len, const char *state_path) {
    static char text[TOOL_TEXT_CAP];
    char key[160];
    char *command = NULL;
    if (!state_path || mg_hook_session_count(state_path, 'x') == 0) return;   /* the usual case */
    if (mg_hook_json_string(input, input_len, "command", &command) != 0) return;
    mg_hook_command_key(command, key, sizeof(key));
    free(command);
    if (!key[0] || !mg_hook_session_has(state_path, 'x', key) ||
        mg_hook_session_has(state_path, 'y', key)) return;
    mg_hook_session_add(state_path, 'y', key);
    if (mg_hook_fixed_text(key, text, sizeof(text)) > 0) mg_hook_emit(event, text);
}

void mg_hook_tool(const char *in, size_t len) {
    char state_path[2800];
    char *event = NULL, *tool = NULL, *session = NULL, *cwd = NULL;
    const char *input = "{}";
    size_t input_len = 2;
    int has_state;

    if (mg_hook_json_string(in, len, "hook_event_name", &event) != 0 ||
        mg_hook_json_string(in, len, "tool_name", &tool) != 0) goto done;
    (void)mg_hook_json_string(in, len, "session_id", &session);
    (void)mg_hook_json_string(in, len, "cwd", &cwd);
    (void)mg_hook_json_object(in, len, "tool_input", &input, &input_len);
    has_state = session && mg_hook_session_path(session, state_path, sizeof(state_path)) == 0;

    if (!strcmp(event, "PreToolUse")) {
        if (is_edit_tool(tool) || !strcmp(tool, "Read")) {
            on_file(event, tool, input, input_len, cwd, has_state ? state_path : NULL);
        }
    } else if (!strcmp(event, "PostToolUseFailure")) {
        if (!strcmp(tool, "Bash")) {
            on_bash_failed(event, in, len, input, input_len, cwd, has_state ? state_path : NULL);
        }
    } else if (!strcmp(event, "PostToolUse")) {
        if (!strcmp(tool, "Bash")) on_bash_ok(event, input, input_len, has_state ? state_path : NULL);
    }
done:
    free(event);
    free(tool);
    free(session);
    free(cwd);
}
