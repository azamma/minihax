/* SPDX-License-Identifier: MIT */
#if !defined(__PSP__)
#define _POSIX_C_SOURCE 200809L
#endif
#include "internal.h"
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__PSP__)
#define lstat stat /* FAT has no links */
#endif
static char *errf(const char *fmt, ...)
{
    char b[300];
    va_list ap;
    va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    return hx_strdup(b);
}
static int num(cJSON *o, const char *k, long hi, long *out)
{
    cJSON *v = jget(o, k);
    if (!v) return 0;
    if (!cJSON_IsNumber(v) || v->valuedouble < 1 || v->valuedouble > hi || v->valuedouble != (double)(long)v->valuedouble)
        return -1;
    *out = (long)v->valuedouble;
    return 1;
}
static int reg_file(const char *p)
{
    struct stat st;
    return !lstat(p, &st) && S_ISREG(st.st_mode);
}
int hx_file_recover(const char *path)
{
    char tmp[MINIHAX_PATH_MAX + 16], old[MINIHAX_PATH_MAX + 16], part[MINIHAX_PATH_MAX + 16];
    struct stat st;
    snprintf(tmp, sizeof(tmp), "%s.hax.tmp", path);
    snprintf(old, sizeof(old), "%s.hax.old", path);
    snprintf(part, sizeof(part), "%s.hax.prt", path);
    remove(part);
    if (reg_file(tmp)) {
        if (!stat(path, &st)) remove(tmp);
        else if (!rename(tmp, path)) { remove(old); return 0; }
    }
    if (reg_file(old)) { if (!stat(path, &st)) remove(old); else rename(old, path); }
    return 0;
}
int hx_file_write_atomic(const char *path, const char *data, size_t n)
{
    char tmp[MINIHAX_PATH_MAX + 16], old[MINIHAX_PATH_MAX + 16], part[MINIHAX_PATH_MAX + 16];
    struct stat st;
    if (snprintf(tmp, sizeof(tmp), "%s.hax.tmp", path) >= (int)sizeof(tmp) ||
        snprintf(old, sizeof(old), "%s.hax.old", path) >= (int)sizeof(old) ||
        snprintf(part, sizeof(part), "%s.hax.prt", path) >= (int)sizeof(part)) {
        errno = ENAMETOOLONG; return -1;
    }
    FILE *f = fopen(part, "wb");
    if (!f) return -1;
    int bad = n && fwrite(data, 1, n, f) != n;
#if !defined(__PSP__)
    if (!bad) bad = fflush(f) || fsync(fileno(f));
#endif
    if (fclose(f) || bad || rename(part, tmp)) { remove(part); remove(tmp); return -1; }
    remove(old);
    if (!stat(path, &st) && rename(path, old)) { remove(tmp); return -1; }
    if (rename(tmp, path)) {
        if (!stat(old, &st)) rename(old, path);
        remove(tmp); return -1;
    }
    remove(old);
    return 0;
}
#if !defined(__PSP__)
int hx_escapes(Minihax *h, const char *full)
{
    if (!h->real_root || !*h->real_root) return 0;
    char probe[MINIHAX_PATH_MAX];
    if (strlen(full) >= sizeof(probe)) return 1;
    snprintf(probe, sizeof(probe), "%s", full);
    for (;;) {
        char *rp = realpath(probe, NULL), *slash = strrchr(probe, '/');
        if (rp) {
            size_t rl = strlen(h->real_root);
            int ok = !strncmp(rp, h->real_root, rl) && (rp[rl] == 0 || rp[rl] == '/');
            free(rp); return !ok;
        }
        if (!slash || slash == probe) return 0;
        *slash = 0;
    }
}
#else
int hx_escapes(Minihax *h, const char *full) { (void)h; (void)full; return 0; }
#endif
/* .git, in any case, and the short name FAT may give it: its files are git's, and a changed one can send work elsewhere */
static int is_git(const char *s, size_t n)
{
    return (n == 4 && !strncasecmp(s, ".git", 4)) || (n > 4 && !strncasecmp(s, "git~", 4));
}
static const char *resolve(Minihax *h, const char *raw, char *out, size_t cap)
{
    if (!raw || !*raw) return "error: missing 'path' argument";
    if (raw[0] == '/' || raw[0] == '\\') return "error: absolute paths are not allowed";
    if (strchr(raw, '\\')) return "error: backslashes are not allowed";
    if (strchr(raw, ':')) return "error: drive prefixes are not allowed";
    size_t rl = strlen(h->root);
    if (!rl || rl >= cap) return "error: path too long";
    memcpy(out, h->root, rl + 1);
    if (rl > 1 && out[rl - 1] == '/') out[--rl] = 0;
    for (const char *p = raw; *p;) {
        while (*p == '/') p++;
        const char *q = p;
        while (*q && *q != '/') q++;
        size_t cl = (size_t)(q - p);
        if (cl == 2 && p[0] == '.' && p[1] == '.') return "error: path escapes project";
        if (is_git(p, cl)) return "error: the .git folder is off limits";
        if (cl && !(cl == 1 && p[0] == '.')) {
            /* FAT may drop these at the end of a name, and ".. " would become ".." */
            if (q[-1] == '.' || q[-1] == ' ') return "error: a name cannot end in a dot or a space";
            for (size_t k = 0; k < cl; k++)
                if ((unsigned char)p[k] < 0x20) return "error: bad path character";
            size_t cur = strlen(out), sep = out[cur - 1] == '/' ? 0 : 1;
            if (cur + sep + cl >= cap) return "error: path too long";
            if (sep) out[cur++] = '/';
            memcpy(out + cur, p, cl);
            out[cur + cl] = 0;
        }
        p = q;
    }
    return hx_escapes(h, out) ? "error: path escapes project (symlink)" : NULL;
}
/* Read and check the "path" argument; on 1, *err is the refusal (NULL if there is no memory). */
static int path_arg(Minihax *h, cJSON *a, const char *dflt, const char **raw, char *full, char **err)
{
    *raw = jstr(a, "path");
    if (!*raw && jget(a, "path")) { *err = errf("error: 'path' must be a string"); return 1; }
    if (!*raw || !**raw) *raw = dflt;
    const char *e = resolve(h, *raw, full, MINIHAX_PATH_MAX);
    /* the project folder itself is not a file: its sidecars would be outside the project */
    if (!e && !dflt && strlen(full) <= strlen(h->root)) e = "error: not a regular file";
    if (e) *err = errf("%s", e);
    return e != NULL;
}
/* The line at p without its newline; returns where the next one starts. */
static const char *next_line(const char *p, const char *end, size_t *n)
{
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    *n = (size_t)((nl ? nl : end) - p);
    return nl ? nl + 1 : end;
}
static int sidecar(const char *s)
{
    size_t n = strlen(s);
    return n >= 8 && (!strcmp(s + n - 8, ".hax.tmp") || !strcmp(s + n - 8, ".hax.old") ||
                     !strcmp(s + n - 8, ".hax.prt"));
}
static int hidden(const char *s)
{
    return !strcmp(s, ".") || !strcmp(s, "..") || sidecar(s) || is_git(s, strlen(s));
}
int hx_read_text(const char *path, HxBuf *out, size_t max)
{
    FILE *f = fopen(path, "rb"); if (!f) return -2;
    char b[256]; size_t n; int rc = 1;
    while (rc == 1 && (n = fread(b, 1, sizeof(b), f)) > 0)
        rc = memchr(b, 0, n) ? 0 : out->len + n > max ? -1 : hx_buf_append(out, b, n) ? -3 : 1;
    if (rc == 1 && ferror(f)) rc = -2;
    fclose(f);
    return rc;
}
static char *load_text(const char *full, const char *raw, HxBuf *buf)
{
    struct stat st; hx_file_recover(full);
    if (stat(full, &st)) return errf("error: cannot read %s", raw);
    if (!S_ISREG(st.st_mode)) return errf("error: not a regular file");
    int rc = hx_read_text(full, buf, MINIHAX_EDIT_FILE_MAX);
    if (rc == 1) return (char *)1;
    hx_buf_free(buf);
    return rc == -3 ? NULL : rc == 0 ? errf("error: binary file") : rc == -1 ? errf("error: file too large") : errf("error: cannot read %s", raw);
}
static char *tool_list(Minihax *h, cJSON *a)
{
    const char *raw; char full[MINIHAX_PATH_MAX], *er;
    if (path_arg(h, a, ".", &raw, full, &er)) return er;
    DIR *d = opendir(full); if (!d) return errf("error: cannot list %s: %s", raw, strerror(errno));
    HxBuf out = {0}; struct dirent *de;
    while ((de = readdir(d))) {
        if (hidden(de->d_name)) continue;
        char child[MINIHAX_PATH_MAX], line[MINIHAX_PATH_MAX + 64];
        struct stat cs;
        if (snprintf(child, sizeof(child), "%s/%s", full, de->d_name) >= (int)sizeof(child)) continue;
        int ok = !lstat(child, &cs) && !S_ISLNK(cs.st_mode); /* a link shows only its name */
        int ln = ok && S_ISDIR(cs.st_mode) ? snprintf(line, sizeof(line), "%s/\n", de->d_name)
               : ok ? snprintf(line, sizeof(line), "%s (%ld bytes)\n", de->d_name, (long)cs.st_size)
                    : snprintf(line, sizeof(line), "%s\n", de->d_name);
        if (ln > 0 && hx_buf_append(&out, line, (size_t)ln)) { closedir(d); hx_buf_free(&out); return NULL; }
    }
    closedir(d);
    return out.p ? out.p : hx_strdup("");
}
static char *tool_read(Minihax *h, cJSON *a)
{
    const char *raw; char full[MINIHAX_PATH_MAX], *er;
    if (path_arg(h, a, NULL, &raw, full, &er)) return er;
    long offset = 1, limit = MINIHAX_READ_MAX_LINES;
    if (num(a, "offset", 100000000, &offset) < 0) return errf("error: offset must be a positive integer");
    if (num(a, "limit", 100000000, &limit) < 0) return errf("error: limit must be a positive integer");
    if (limit > MINIHAX_READ_MAX_LINES) limit = MINIHAX_READ_MAX_LINES;
    HxBuf buf = {0};
    if ((er = load_text(full, raw, &buf)) != (char *)1) return er;
    if (!buf.len) return errf("error: file is empty");
    HxBuf out = {0};
    const char *p = buf.p, *end = buf.p + buf.len;
    size_t n;
    for (long no = 1; p < end && no < offset + limit; no++) {
        const char *next = next_line(p, end, &n);
        char prefix[32];
        int pl = snprintf(prefix, sizeof(prefix), "%6ld\xE2\x86\x92", no);
        if (no >= offset && (hx_buf_append(&out, prefix, (size_t)pl) || hx_buf_append(&out, p, n) ||
                             hx_buf_append(&out, "\n", 1))) {
            hx_buf_free(&buf); hx_buf_free(&out); return NULL;
        }
        p = next;
    }
    hx_buf_free(&buf);
    return out.p ? out.p : errf("error: offset %ld past EOF", offset);
}
/* AGENTS.md goes into the prompt of every later chat, so with the web on a hostile page could plant itself there. */
static int is_guarded(Minihax *h, const char *full)
{
    size_t n = strlen(full);
    return h->host.web && n >= 10 && !strcasecmp(full + n - 10, "/AGENTS.md");
}
static char *tool_write(Minihax *h, cJSON *a)
{
    const char *raw, *content = jstr(a, "content"); char full[MINIHAX_PATH_MAX], *er;
    if (path_arg(h, a, NULL, &raw, full, &er)) return er;
    if (is_guarded(h, full)) return errf("error: only the person can change AGENTS.md while the web is on");
    if (!content) return errf("error: missing or invalid 'content' argument");
    struct stat st; hx_file_recover(full);
    if (!stat(full, &st) && !S_ISREG(st.st_mode)) return errf("error: target is not a regular file");
    size_t base = strlen(h->root);
    if (base > 1 && h->root[base - 1] == '/') base--;
    char dir[MINIHAX_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", full);
    for (size_t i = base; dir[i]; i++) {
        if (dir[i] != '/') continue;
        dir[i] = 0;
        if (strlen(dir) > base && mkdir(dir, 0777) && errno != EEXIST)
            return errf("error: cannot create folder %s: %s", dir, strerror(errno));
        dir[i] = '/';
    }
    if (hx_file_write_atomic(full, content, strlen(content)))
        return errf("error: cannot write %s: %s", raw, strerror(errno));
    return errf("wrote %s (%zu bytes)", raw, strlen(content));
}
static char *tool_edit(Minihax *h, cJSON *a)
{
    const char *raw, *old_s = jstr(a, "old_string"), *new_s = jstr(a, "new_string");
    char full[MINIHAX_PATH_MAX], *er;
    if (path_arg(h, a, NULL, &raw, full, &er)) return er;
    if (is_guarded(h, full)) return errf("error: only the person can change AGENTS.md while the web is on");
    if (!old_s || !new_s) return errf("error: missing or invalid edit arguments");
    cJSON *ra = jget(a, "replace_all");
    if (ra && !cJSON_IsBool(ra)) return errf("error: bad replace_all");
    int all = ra && cJSON_IsTrue(ra);
    size_t ol = strlen(old_s), nl = strlen(new_s);
    if (!ol) return errf("error: old_string is empty");
    HxBuf buf = {0};
    if ((er = load_text(full, raw, &buf)) != (char *)1) return er;
    const char *data = hx_buf_cstr(&buf);
    size_t len = buf.len, matches = 0, last = 0;
    HxBuf out = {0};
    int bad = 0;
    for (size_t i = 0; !bad && i + ol <= len;) {
        if (memcmp(data + i, old_s, ol)) { i++; continue; }
        matches++;
        bad = hx_buf_append(&out, data + last, i - last) || hx_buf_append(&out, new_s, nl);
        last = i += ol;
        if (out.len > MINIHAX_EDIT_FILE_MAX) bad = 3;
    }
    if (!bad) bad = hx_buf_append(&out, data + last, len - last);
    if (!bad && out.len > MINIHAX_EDIT_FILE_MAX) bad = 3;
    hx_buf_free(&buf);
    if (matches != 1 && !(matches && all)) {
        hx_buf_free(&out);
        return !matches ? errf("error: old_string not found")
                        : errf("error: old_string matches %zu places; set replace_all=true", matches);
    }
    if (!bad && hx_file_write_atomic(full, hx_buf_cstr(&out), out.len)) bad = 2;
    hx_buf_free(&out);
    if (bad == 3) return errf("error: edited result too large");
    if (bad) return bad == 2 ? errf("error: cannot write %s", raw) : NULL;
    return errf("edited %s (%zu replacement%s)", raw, matches, matches == 1 ? "" : "s");
}
static int match_ci(const char *line, size_t len, const char *pat, size_t pl)
{
    for (size_t i = 0; i + pl <= len; i++)
        if (!strncasecmp(line + i, pat, pl)) return 1;
    return 0;
}
static int search_file(const char *full, const char *rel, const char *pat, HxBuf *out)
{
    HxBuf buf = {0};
    int rc = hx_read_text(full, &buf, MINIHAX_EDIT_FILE_MAX);
    if (rc != 1) { hx_buf_free(&buf); return rc == -3 ? -1 : rc == 0 ? -2 : 0; }
    const char *p = hx_buf_cstr(&buf), *end = p + buf.len;
    size_t n;
    for (long no = 1; p < end; no++) {
        const char *next = next_line(p, end, &n);
        char num[32];
        int nl = snprintf(num, sizeof(num), ":%ld: ", no);
        if (match_ci(p, n, pat, strlen(pat)) &&
            (hx_buf_append(out, rel, strlen(rel)) || hx_buf_append(out, num, (size_t)nl) ||
             hx_buf_append(out, p, n) || hx_buf_append(out, "\n", 1))) {
            hx_buf_free(&buf); return -1;
        }
        p = next;
    }
    hx_buf_free(&buf);
    return 0;
}
static int search_dir(Minihax *h, const char *full, const char *rel, const char *pat,
                      HxBuf *out, int depth)
{
    if (depth > 12) return 0;
    DIR *d = opendir(full);
    if (!d) return 0;
    int rc = 0; struct dirent *de;
    while (!rc && !hx_stopped(h) && (de = readdir(d))) {
        if (hidden(de->d_name)) continue;
        char child[MINIHAX_PATH_MAX], crel[MINIHAX_PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", full, de->d_name) >= (int)sizeof(child) ||
            snprintf(crel, sizeof(crel), "%s%s%s", rel, *rel ? "/" : "", de->d_name) >=
                (int)sizeof(crel))
            continue;
        struct stat st;
        if (lstat(child, &st) || S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) rc = search_dir(h, child, crel, pat, out, depth + 1);
        else if (S_ISREG(st.st_mode)) {
            rc = search_file(child, crel, pat, out);
            if (rc == -2) rc = 0;
        }
    }
    closedir(d);
    return rc;
}
static char *tool_search(Minihax *h, cJSON *a)
{
    const char *pat = jstr(a, "pattern"), *raw; char full[MINIHAX_PATH_MAX], *er;
    if (!pat || !*pat) return errf("error: missing or invalid 'pattern' argument");
    if (strlen(pat) > MINIHAX_PATTERN_MAX) return errf("error: pattern too long");
    if (path_arg(h, a, ".", &raw, full, &er)) return er;
    struct stat st;
    if (stat(full, &st)) return errf("error: cannot search %s: %s", raw, strerror(errno));
    HxBuf out = {0};
    const char *rel = !strcmp(raw, ".") ? "" : raw;
    int rc = 0;
    if (S_ISDIR(st.st_mode)) rc = search_dir(h, full, rel, pat, &out, 0);
    else if (S_ISREG(st.st_mode)) rc = search_file(full, rel, pat, &out);
    else rc = -3;
    if (rc) {
        hx_buf_free(&out);
        return rc == -2 ? errf("error: binary file") : rc == -3 ? errf("error: bad path") : NULL;
    }
    return out.p ? out.p : hx_strdup("");
}
static char *tool_run(Minihax *h, cJSON *a)
{
    const char *cmd = jstr(a, "command");
    if (!cmd || !*cmd) return errf("error: missing or invalid 'command' argument");
    if (!h->host.run) return errf("error: run tool is not available");
    int code = 0; char *raw = h->host.run(h->host.user, cmd, &code);
    if (!raw) return errf("error: command failed to run");
    HxBuf out = {0}; char head[48];
    int hl = snprintf(head, sizeof(head), "exit code: %d\n", code);
    int bad = hx_buf_append(&out, head, (size_t)hl) || hx_buf_append(&out, raw, strlen(raw));
    free(raw);
    if (bad) { hx_buf_free(&out); return NULL; }
    return out.p;
}
/* A web reply on its way to the model: its JSON as it comes, with long strings cut, so a page of any size fits. */
typedef struct { Minihax *h; HxBuf out; size_t max, len, seen; int str, esc, cut, bad; } Web;
static int web_sink(void *arg, const char *p, size_t n)
{
    Web *w = arg;
    if (hx_stopped(w->h) || (w->seen += n) > MINIHAX_WEB_MAX) return 1;
    for (; n; n--, p++) {
        int was = w->cut;
        if (!w->str) { w->str = *p == '"'; w->len = 0; }
        else if (w->esc) w->esc = w->esc == 5 ? (*p == 'u' ? 4 : 0) : w->esc - 1; /* \n, or \u and four digits */
        else if (*p == '"') w->str = w->cut = 0;
        else {
            if (*p == '\\') w->esc = 5;
            if (((unsigned char)*p & 0xC0) != 0x80) w->cut = w->len >= w->max; /* never inside a letter */
        }
        w->len++;
        if (w->cut && was) continue;
        int full = w->out.len > MINIHAX_TOOL_RESULT_MAX - 64;
        w->bad = w->cut || full ? hx_buf_append(&w->out, "[...]", 5) : hx_buf_append(&w->out, p, 1);
        if (w->bad || full) return 1;
    }
    return 0;
}
static char *tool_web(Minihax *h, const char *name, cJSON *a)
{
    int fetch = !strcmp(name, "web_fetch");
    const char *key = fetch ? "url" : "query", *v = jstr(a, key);
    if (!v || !*v) return errf("error: missing or invalid '%s' argument", key);
    cJSON *b = cJSON_CreateObject();
    char *body = cJSON_AddStringToObject(b, key, v) &&
                 (fetch || cJSON_AddNumberToObject(b, "max_results", MINIHAX_WEB_RESULTS)) ? cJSON_PrintUnformatted(b) : NULL;
    cJSON_Delete(b);
    if (!body) return NULL;
    Web w = {.h = h, .max = fetch ? 12000 : 2500};
    int st = h->host.web(h->host.user, name, body, strlen(body), web_sink, &w);
    hx_free(body);
    if (!w.bad && st >= 200 && st <= 299) return w.out.p ? w.out.p : hx_strdup("");
    hx_buf_free(&w.out);
    return w.bad ? NULL : st > 0 ? errf("error: the web service answered HTTP %d", st) : errf("error: no answer from the web");
}
static char *cap_result(char *r)
{
    if (!r) return NULL;
    char *clean = hx_utf8_clean(r, strlen(r));
    hx_free(r);
    if (!clean) return NULL;
    size_t clen = strlen(clean);
    if (clen <= MINIHAX_TOOL_RESULT_MAX) return clean;
    size_t keep = MINIHAX_TOOL_RESULT_MAX - 64;
    while (keep > 0 && ((unsigned char)clean[keep] & 0xC0) == 0x80) keep--;
    size_t omitted = clen - keep;
    char *n = hx_alloc(MINIHAX_TOOL_RESULT_MAX + 1);
    if (!n) { hx_free(clean); return NULL; }
    memcpy(n, clean, keep);
    if (snprintf(n + keep, 65, "\n[... %zu bytes left out]", omitted) < 0) n[keep] = 0;
    hx_free(clean);
    return n;
}
char *hx_tool_run(Minihax *h, const char *name, const char *args_json)
{
    if (!name) name = "";
    int web = h->host.web && (!strcmp(name, "web_search") || !strcmp(name, "web_fetch"));
    if (!h->root && !web) return errf("error: this chat has no tools for files or commands");
    cJSON *args = hx_parse(args_json && *args_json ? args_json : "{}");
    if (!cJSON_IsObject(args)) { cJSON_Delete(args); return errf("error: arguments must be a JSON object"); }
    char *r = web ? tool_web(h, name, args)
            : !strcmp(name, "list") ? tool_list(h, args)
            : !strcmp(name, "read") ? tool_read(h, args)
            : !strcmp(name, "write") ? tool_write(h, args)
            : !strcmp(name, "edit") ? tool_edit(h, args)
            : !strcmp(name, "search") ? tool_search(h, args)
            : !strcmp(name, "run") ? tool_run(h, args)
            : errf("error: unknown tool '%.80s'", name);
    cJSON_Delete(args);
    return cap_result(r);
}
#define TOOLS_JSON \
    "{\"type\":\"function\",\"function\":{\"name\":\"list\",\"description\":\"List one folder with sizes.\"," \
    "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}}}}}," \
    "{\"type\":\"function\",\"function\":{\"name\":\"read\",\"description\":\"Read text file with numbered lines.\"," \
    "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}," \
    "\"offset\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"path\"]}}}," \
    "{\"type\":\"function\",\"function\":{\"name\":\"write\",\"description\":\"Write a file, replacing it.\"," \
    "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}," \
    "\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}}}," \
    "{\"type\":\"function\",\"function\":{\"name\":\"edit\",\"description\":\"Replace exact string; unique unless " \
    "replace_all.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}," \
    "\"old_string\":{\"type\":\"string\"},\"new_string\":{\"type\":\"string\"}," \
    "\"replace_all\":{\"type\":\"boolean\"}},\"required\":[\"path\",\"old_string\",\"new_string\"]}}}," \
    "{\"type\":\"function\",\"function\":{\"name\":\"search\",\"description\":\"Recursive case-insensitive text search.\"," \
    "\"parameters\":{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\"}," \
    "\"path\":{\"type\":\"string\"}},\"required\":[\"pattern\"]}}}"
#define RUN_TOOL_JSON \
    "{\"type\":\"function\",\"function\":{\"name\":\"run\",\"description\":\"Run command on host; returns output and exit code.\"," \
    "\"parameters\":{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"}}," \
    "\"required\":[\"command\"]}}}"
#define WEB_TOOLS_JSON \
    "{\"type\":\"function\",\"function\":{\"name\":\"web_search\",\"description\":\"Search the web; returns title, URL and " \
    "text of a few pages.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"}}," \
    "\"required\":[\"query\"]}}}," \
    "{\"type\":\"function\",\"function\":{\"name\":\"web_fetch\",\"description\":\"Read the text and links of one web page.\"," \
    "\"parameters\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}}}"
int hx_tools_add_schemas(Minihax *h, cJSON *body)
{
    if (!h->root && !h->host.web) return 0;
    char *t = hx_alloc(sizeof(TOOLS_JSON RUN_TOOL_JSON WEB_TOOLS_JSON) + 4);
    if (!t) return -1;
    sprintf(t, "[%s%s%s%s]", h->root ? TOOLS_JSON : "", h->root && h->host.run ? "," RUN_TOOL_JSON : "",
            h->root && h->host.web ? "," : "", h->host.web ? WEB_TOOLS_JSON : "");
    int ok = cJSON_AddRawToObject(body, "tools", t) != NULL;
    hx_free(t);
    return ok ? 0 : -1;
}
