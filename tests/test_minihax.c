/* SPDX-License-Identifier: MIT */
#if !defined(__PSP__)
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#endif
#include "internal.h"

#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks, g_fails;

#define CHECK(cond, msg)                                                                          \
    do {                                                                                          \
        g_checks++;                                                                               \
        if (!(cond)) {                                                                            \
            g_fails++;                                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                         \
        }                                                                                         \
    } while (0)

static int contains(const char *s, const char *sub)
{
    return s && sub && strstr(s, sub) != NULL;
}

/* ---- dynamic test string (plain malloc, not the core's tracked pool) ---- */
typedef struct {
    char *p;
    size_t len, cap;
} Str;

static void st_add(Str *s, const char *d, size_t n)
{
    if (s->len + n + 1 > s->cap) {
        size_t c = s->cap ? s->cap * 2 : 256;
        while (c < s->len + n + 1)
            c *= 2;
        s->p = realloc(s->p, c);
        s->cap = c;
    }
    memcpy(s->p + s->len, d, n);
    s->len += n;
    s->p[s->len] = 0;
}

static void st_puts(Str *s, const char *d)
{
    st_add(s, d, strlen(d));
}

static void st_printf(Str *s, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    st_puts(s, tmp);
}

static void free_str(Str *s)
{
    free(s->p);
    s->p = NULL;
    s->len = s->cap = 0;
}

static void json_escape(Str *s, const char *in)
{
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (*p == '"' || *p == '\\') {
            char t[2] = {'\\', (char)*p};
            st_add(s, t, 2);
        } else if (*p == '\n') {
            st_puts(s, "\\n");
        } else if (*p == '\r') {
            st_puts(s, "\\r");
        } else if (*p == '\t') {
            st_puts(s, "\\t");
        } else if (*p < 0x20) {
            st_printf(s, "\\u%04x", *p);
        } else {
            st_add(s, (const char *)p, 1);
        }
    }
}

static void sse_content_bytes(Str *b, const char *bytes, size_t n)
{
    st_puts(b, "data: {\"id\":\"x\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":"
               "0,\"delta\":{\"content\":\"");
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)bytes[i];
        if (c == '"' || c == '\\') {
            char t[2] = {'\\', (char)c};
            st_add(b, t, 2);
        } else if (c == '\n') {
            st_puts(b, "\\n");
        } else if (c < 0x20) {
            st_printf(b, "\\u%04x", c);
        } else {
            st_add(b, (const char *)&bytes[i], 1);
        }
    }
    st_puts(b, "\"},\"finish_reason\":null}]}\n\n");
}

static void sse_finish(Str *b, const char *reason)
{
    st_printf(b, "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"%s\"}]}\n\n",
              reason);
    st_puts(b, "data: [DONE]\n\n");
}

static char *sse_text_reply(const char *text, size_t chunk_bytes)
{
    Str b = {0};
    for (size_t i = 0; i < strlen(text); i += chunk_bytes <= 0 ? 1 : chunk_bytes) {
        size_t n = strlen(text) - i;
        if (n > chunk_bytes)
            n = chunk_bytes;
        sse_content_bytes(&b, text + i, n);
    }
    sse_finish(&b, "stop");
    return b.p;
}

static void sse_tool_event(Str *b, int idx, const char *id, const char *name, const char *args)
{
    st_printf(b, "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":%d,"
                 "\"id\":\"%s\",\"type\":\"function\",\"function\":{\"name\":\"%s\","
                 "\"arguments\":\"",
              idx, id, name);
    json_escape(b, args);
    st_puts(b, "\"}}]},\"finish_reason\":null}]}\n\n");
}

static void sse_tool_fragment(Str *b, int idx, const char *frag)
{
    st_printf(b, "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":%d,"
                 "\"function\":{\"arguments\":\"",
              idx);
    json_escape(b, frag);
    st_puts(b, "\"}}]},\"finish_reason\":null}]}\n\n");
}

/* ---- mock host ---- */
typedef struct {
    int status;
    char *body;
    size_t chunk;
} Resp;

typedef struct {
    Resp q[100];
    int nq, qi;
    int stop, stop_on_tool, stop_on_text, stop_after_chunks;
    int post_calls, wait_calls, wait_ms, run_calls, fail_run, run_big;
    char *last_body;
    int kinds[512];
    char *texts[512];
    int nevents;
    Str text_all;
    int note_count;
    char last_cmd[256];
} Mock;

static void push_resp(Mock *m, int status, const char *body, size_t chunk)
{
    if (m->nq >= 100) {
        CHECK(0, "mock queue full");
        return;
    }
    Resp *r = &m->q[m->nq++];
    r->status = status;
    r->body = body ? strdup(body) : NULL;
    r->chunk = chunk;
}

static void push_text(Mock *m, const char *text, size_t chunk)
{
    char *b = sse_text_reply(text, 24);
    push_resp(m, 200, b, chunk);
    free(b);
}

static void clear_events(Mock *m)
{
    for (int i = 0; i < m->nevents; i++)
        free(m->texts[i]);
    m->nevents = 0;
    m->note_count = 0;
    m->text_all.len = 0;
    if (m->text_all.p)
        m->text_all.p[0] = 0;
}

static void mock_reset(Mock *m)
{
    for (int i = 0; i < m->nq; i++)
        free(m->q[i].body);
    free(m->last_body);
    clear_events(m);
    free(m->text_all.p);
    memset(m, 0, sizeof(*m));
}

static int mock_post(void *user, const char *body, size_t n,
                     int (*sink)(void *s, const char *p, size_t n), void *sink_arg)
{
    Mock *m = user;
    m->post_calls++;
    free(m->last_body);
    m->last_body = malloc(n + 1);
    memcpy(m->last_body, body, n);
    m->last_body[n] = 0;
    if (m->qi >= m->nq)
        return -1;
    Resp *r = &m->q[m->qi++];
    if (r->body) {
        size_t len = strlen(r->body), off = 0;
        size_t cs = r->chunk ? r->chunk : (len ? len : 1);
        while (off < len) {
            size_t c = len - off < cs ? len - off : cs;
            int rc = sink(sink_arg, r->body + off, c);
            off += c;
            if (m->stop_after_chunks > 0) {
                m->stop_after_chunks--;
                if (m->stop_after_chunks == 0)
                    m->stop = 1;
            }
            if (rc != 0)
                break;
        }
    }
    return r->status;
}

static void mock_event(void *user, int kind, const char *text)
{
    Mock *m = user;
    if (m->nevents < 512) {
        int i = m->nevents++;
        m->kinds[i] = kind;
        m->texts[i] = strdup(text ? text : "");
    }
    if (kind == MINIHAX_TEXT)
        st_puts(&m->text_all, text ? text : "");
    if (kind == MINIHAX_NOTE)
        m->note_count++;
    if (kind == MINIHAX_TOOL && m->stop_on_tool)
        m->stop = 1;
    if (kind == MINIHAX_TEXT && m->stop_on_text)
        m->stop = 1;
}

static int mock_stop(void *user)
{
    return ((Mock *)user)->stop;
}

static void mock_wait(void *user, int ms)
{
    Mock *m = user;
    m->wait_calls++;
    m->wait_ms += ms;
}

static char *mock_run(void *user, const char *command, int *exit_code)
{
    Mock *m = user;
    m->run_calls++;
    snprintf(m->last_cmd, sizeof(m->last_cmd), "%s", command);
    if (m->fail_run)
        return NULL;
    *exit_code = 3;
    if (m->run_big) {
        char *big = malloc(100001);
        memset(big, 'r', 100000);
        big[100000] = 0;
        return big;
    }
    return strdup("mock output line\n");
}

static Minihax *make_hax(Mock *m, const char *root, const char *extra, int with_run)
{
    MinihaxHost host;
    memset(&host, 0, sizeof(host));
    host.root = root;
    host.model = "test-model";
    host.extra = extra;
    host.user = m;
    host.post = mock_post;
    host.event = mock_event;
    host.stop = mock_stop;
    host.wait = mock_wait;
    host.run = with_run ? mock_run : NULL;
    return minihax_new(&host);
}

static int count_kind(Mock *m, int kind)
{
    int n = 0;
    for (int i = 0; i < m->nevents; i++)
        if (m->kinds[i] == kind)
            n++;
    return n;
}

static const char *last_result(Mock *m)
{
    for (int i = m->nevents - 1; i >= 0; i--)
        if (m->kinds[i] == MINIHAX_TOOL_RESULT)
            return m->texts[i];
    return "";
}

static int any_event_contains(Mock *m, int kind, const char *sub)
{
    for (int i = 0; i < m->nevents; i++)
        if ((kind < 0 || m->kinds[i] == kind) && contains(m->texts[i], sub))
            return 1;
    return 0;
}

/* ---- test helpers ---- */
static char *new_root(char *buf, size_t cap)
{
    snprintf(buf, cap, "/tmp/haxcore_XXXXXX");
    return mkdtemp(buf);
}

static void put_bytes(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fwrite(data, 1, n, f);
    fclose(f);
}

static void put_str(const char *path, const char *s)
{
    put_bytes(path, s, strlen(s));
}

static char *get_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        *len = 0;
        return strdup("");
    }
    Str s = {0};
    char b[256];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), f)) > 0)
        st_add(&s, b, n);
    fclose(f);
    if (len)
        *len = s.len;
    if (!s.p)
        return strdup("");
    return s.p;
}

static int exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int utf8_ok(const char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        size_t need;
        if (c < 0x80) {
            i++;
            continue;
        } else if (c >= 0xC2 && c <= 0xDF) {
            need = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 4;
        } else {
            return 0;
        }
        if (i + need > n)
            return 0;
        for (size_t k = 1; k < need; k++)
            if (((unsigned char)s[i + k] & 0xC0) != 0x80)
                return 0;
        if (need == 3) {
            unsigned char b1 = (unsigned char)s[i + 1];
            if (c == 0xE0 && b1 < 0xA0)
                return 0;
            if (c == 0xED && b1 > 0x9F)
                return 0;
        }
        if (need == 4) {
            unsigned char b1 = (unsigned char)s[i + 1];
            if (c == 0xF0 && b1 < 0x90)
                return 0;
            if (c == 0xF4 && b1 > 0x8F)
                return 0;
        }
        i += need;
    }
    return 1;
}

static cJSON *parse_saved(Minihax *h, const char *root, const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", root, name);
    if (minihax_save(h, path) != 0)
        return NULL;
    size_t len = 0;
    char *text = get_file(path, &len);
    cJSON *arr = cJSON_Parse(text);
    free(text);
    return arr;
}

static int history_valid(cJSON *arr, const char **why)
{
    int n = cJSON_GetArraySize(arr);
    for (int i = 0; i < n; i++) {
        cJSON *m = cJSON_GetArrayItem(arr, i);
        const char *role = jstr(m, "role");
        if (role && strcmp(role, "tool") == 0) {
            *why = "orphan tool message";
            return 0;
        }
        if (!(role && strcmp(role, "assistant") == 0))
            continue;
        cJSON *tcs = cJSON_GetObjectItemCaseSensitive(m, "tool_calls");
        if (!cJSON_IsArray(tcs) || cJSON_GetArraySize(tcs) == 0)
            continue;
        int tn = cJSON_GetArraySize(tcs);
        int j = i + 1;
        while (j < n) {
            const char *r = jstr(cJSON_GetArrayItem(arr, j), "role");
            if (!(r && strcmp(r, "tool") == 0))
                break;
            j++;
        }
        if (j - i - 1 != tn) {
            *why = "tool message count mismatch";
            return 0;
        }
        for (int k = 0; k < tn; k++) {
            cJSON *call = cJSON_GetArrayItem(tcs, k);
            const char *id = jstr(call, "id");
            int cnt = 0;
            for (int t = i + 1; t < j; t++) {
                const char *tid = jstr(cJSON_GetArrayItem(arr, t), "tool_call_id");
                if (id && tid && strcmp(id, tid) == 0)
                    cnt++;
            }
            if (cnt != 1) {
                *why = "tool call without exactly one result";
                return 0;
            }
        }
        for (int t = i + 1; t < j; t++) {
            const char *tid = jstr(cJSON_GetArrayItem(arr, t), "tool_call_id");
            int found = 0;
            for (int k = 0; k < tn; k++) {
                const char *id = jstr(cJSON_GetArrayItem(tcs, k), "id");
                if (id && tid && strcmp(id, tid) == 0)
                    found++;
            }
            if (!found) {
                *why = "tool result without a matching call";
                return 0;
            }
        }
        i = j - 1;
    }
    return 1;
}

static int do_tool(Mock *m, Minihax *h, const char *name, const char *args)
{
    Str b = {0};
    sse_tool_event(&b, 0, "call_t", name, args);
    sse_finish(&b, "tool_calls");
    push_resp(m, 200, b.p, 37);
    free_str(&b);
    push_text(m, "ok", 64);
    return minihax_ask(h, "do it");
}

/* ---- tests ---- */

static void test_paths(void)
{
    char root[256];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp root");
    char p[512];
    snprintf(p, sizeof(p), "%s/inside.txt", root);
    put_str(p, "hello inside\n");
    char outside[] = "/tmp/haxcore_out_XXXXXX";
    int fd = mkstemp(outside);
    CHECK(fd >= 0, "mkstemp outside");
    if (fd >= 0) {
        write(fd, "secret\n", 7);
        close(fd);
    }
    char link[512];
    snprintf(link, sizeof(link), "%s/link.txt", root);
    CHECK(symlink(outside, link) == 0, "symlink created");

    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 0);
    CHECK(h != NULL, "minihax_new paths");
    if (!h)
        return;

    const char *bad_paths[] = {"../outside.txt", "/etc/passwd", "ms0:/foo", "a\\b", "link.txt"};
    for (int i = 0; i < 5; i++) {
        Str args = {0};
        st_puts(&args, "{\"path\":\"");
        json_escape(&args, bad_paths[i]);
        st_puts(&args, "\"}");
        int rc = do_tool(&m, h, "read", args.p);
        CHECK(rc == 0, "path refusal is a tool result, not an ask failure");
        const char *r = last_result(&m);
        CHECK(contains(r, "error:"), "refused path gives error tool result");
        CHECK(contains(r, "escapes") || contains(r, "absolute") || contains(r, "drive") ||
                  contains(r, "backslash"),
              "refusal explains why");
        free_str(&args);
    }
    CHECK(do_tool(&m, h, "list", "{\"path\":\"..\"}") == 0, "list .. runs");
    CHECK(contains(last_result(&m), "error:"), "list .. refused");
    CHECK(do_tool(&m, h, "search", "{\"pattern\":\"x\",\"path\":\"../\"}") == 0, "search .. runs");
    CHECK(contains(last_result(&m), "error:"), "search .. refused");
    CHECK(do_tool(&m, h, "write", "{\"path\":\"../evil_haxcore.txt\",\"content\":\"x\"}") == 0,
          "write .. runs");
    CHECK(contains(last_result(&m), "error:"), "write .. refused");
    CHECK(!exists("/tmp/evil_haxcore.txt"), "outside file not written");

    CHECK(do_tool(&m, h, "read", "{\"path\":\"inside.txt\"}") == 0, "read inside");
    CHECK(contains(last_result(&m), "hello inside"), "read inside content");
    CHECK(do_tool(&m, h, "write", "{\"path\":\"made/ok.txt\",\"content\":\"abc\\n\"}") == 0,
          "write inside");
    CHECK(contains(last_result(&m), "wrote"), "write inside result");
    char made[512];
    snprintf(made, sizeof(made), "%s/made/ok.txt", root);
    CHECK(exists(made), "write created parent folders");
    minihax_free(h);
    mock_reset(&m);
    unlink(outside);
}

static void test_recovery(void)
{
    char root[256];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp recovery");
    char p[512], tmp[600], old[600];
    snprintf(p, sizeof(p), "%s/a.txt", root);
    put_str(p, "old\n");
    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 0);
    CHECK(h != NULL, "minihax_new recovery");

    /* crash before old file was moved: keep old, discard tmp */
    snprintf(tmp, sizeof(tmp), "%s.hax.tmp", p);
    put_str(tmp, "new\n");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"a.txt\"}") == 0, "read recover A");
    {
        size_t len = 0;
        char *c = get_file(p, &len);
        CHECK(strcmp(c, "old\n") == 0, "state A keeps old");
        free(c);
    }
    CHECK(!exists(tmp), "state A removes tmp");

    /* crash after old moved, before tmp moved: recover new */
    remove(p);
    snprintf(old, sizeof(old), "%s.hax.old", p);
    put_str(old, "old\n");
    put_str(tmp, "new\n");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"a.txt\"}") == 0, "read recover B");
    {
        size_t len = 0;
        char *c = get_file(p, &len);
        CHECK(strcmp(c, "new\n") == 0, "state B recovers new");
        free(c);
    }
    CHECK(!exists(tmp) && !exists(old), "state B cleans sidecars");

    /* crash after swap, before old removed: keep new, remove old */
    remove(tmp);
    put_str(p, "new\n");
    put_str(old, "old\n");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"a.txt\"}") == 0, "read recover C");
    {
        size_t len = 0;
        char *c = get_file(p, &len);
        CHECK(strcmp(c, "new\n") == 0, "state C keeps new");
        free(c);
    }
    CHECK(!exists(old), "state C removes old");

    /* old saved but target gone */
    remove(p);
    put_str(old, "old\n");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"a.txt\"}") == 0, "read recover D");
    {
        size_t len = 0;
        char *c = get_file(p, &len);
        CHECK(strcmp(c, "old\n") == 0, "state D restores old");
        free(c);
    }
    CHECK(!exists(old), "state D cleans old");

    CHECK(do_tool(&m, h, "write", "{\"path\":\"w.txt\",\"content\":\"w1\"}") == 0, "write atomic");
    snprintf(tmp, sizeof(tmp), "%s/w.txt.hax.tmp", root);
    CHECK(!exists(tmp), "write leaves no tmp");
    CHECK(do_tool(&m, h, "edit",
                  "{\"path\":\"w.txt\",\"old_string\":\"w1\",\"new_string\":\"w2\"}") == 0,
          "edit atomic");
    CHECK(!exists(tmp) && !exists(old), "edit leaves no sidecars");
    CHECK(minihax_save(h, p) == 0, "save atomic");
    CHECK(!exists(tmp) && !exists(old), "save leaves no sidecars");
    minihax_free(h);
    mock_reset(&m);
}

static void test_bad_input(void)
{
    char root[256];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp bad input");
    char p[512];
    snprintf(p, sizeof(p), "%s/binary.bin", root);
    const char bin[] = {'a', 0, 'b', '\n'};
    put_bytes(p, bin, sizeof(bin));
    snprintf(p, sizeof(p), "%s/empty.txt", root);
    put_bytes(p, "", 0);
    snprintf(p, sizeof(p), "%s/lines.txt", root);
    put_str(p, "one\ntwo\nthree\n");

    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 0);
    CHECK(h != NULL, "minihax_new bad input");

    CHECK(do_tool(&m, h, "bogus", "{}") == 0, "unknown tool runs");
    CHECK(contains(last_result(&m), "unknown tool"), "unknown tool error text");

    Str b = {0};
    sse_tool_event(&b, 0, "call_bad", "read", "not json");
    sse_finish(&b, "tool_calls");
    push_resp(&m, 200, b.p, 13);
    free_str(&b);
    push_text(&m, "ok", 64);
    CHECK(minihax_ask(h, "bad json") == 0, "invalid JSON args handled");
    CHECK(contains(last_result(&m), "arguments must be a JSON object"), "invalid JSON error");

    CHECK(do_tool(&m, h, "read", "{\"path\":123}") == 0, "wrong path type");
    CHECK(contains(last_result(&m), "error:"), "wrong path type error");
    CHECK(do_tool(&m, h, "write", "{\"path\":\"x.txt\",\"content\":5}") == 0, "wrong content");
    CHECK(contains(last_result(&m), "error:"), "wrong content error");
    CHECK(do_tool(&m, h, "edit",
                  "{\"path\":\"lines.txt\",\"old_string\":1,\"new_string\":\"a\"}") == 0,
          "wrong old type");
    CHECK(contains(last_result(&m), "error:"), "wrong old type error");
    CHECK(do_tool(&m, h, "edit",
                  "{\"path\":\"lines.txt\",\"old_string\":\"one\",\"new_string\":\"a\","
                  "\"replace_all\":\"yes\"}") == 0,
          "wrong replace_all type");
    CHECK(contains(last_result(&m), "error:"), "wrong replace_all error");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"lines.txt\",\"offset\":\"abc\"}") == 0,
          "wrong offset type");
    CHECK(contains(last_result(&m), "error:"), "wrong offset error");
    CHECK(do_tool(&m, h, "list", "{\"path\":5}") == 0, "wrong list type");
    CHECK(contains(last_result(&m), "error:"), "wrong list type error");

    CHECK(do_tool(&m, h, "read", "{\"path\":\"lines.txt\",\"offset\":999999999}") == 0,
          "huge offset");
    CHECK(contains(last_result(&m), "error:"), "huge offset error");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"lines.txt\",\"offset\":100}") == 0, "past eof");
    CHECK(contains(last_result(&m), "past EOF"), "past eof message");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"lines.txt\",\"offset\":-1}") == 0, "neg offset");
    CHECK(contains(last_result(&m), "error:"), "neg offset error");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"lines.txt\",\"offset\":1.5}") == 0, "float offset");
    CHECK(contains(last_result(&m), "error:"), "float offset error");

    CHECK(do_tool(&m, h, "read", "{\"path\":\"binary.bin\"}") == 0, "read binary");
    CHECK(contains(last_result(&m), "binary"), "binary read error");
    CHECK(do_tool(&m, h, "edit",
                  "{\"path\":\"binary.bin\",\"old_string\":\"a\",\"new_string\":\"b\"}") == 0,
          "edit binary");
    CHECK(contains(last_result(&m), "binary"), "binary edit error");
    CHECK(do_tool(&m, h, "search", "{\"pattern\":\"a\",\"path\":\"binary.bin\"}") == 0,
          "search binary file");
    CHECK(contains(last_result(&m), "binary"), "binary search error");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"empty.txt\"}") == 0, "read empty");
    CHECK(contains(last_result(&m), "empty"), "empty file error");

    /* tool arguments over the cap, split across SSE events to stay under the line cap */
    char *frag = malloc(12001);
    memset(frag, 'x', 12000);
    frag[12000] = 0;
    Str b2 = {0};
    sse_tool_event(&b2, 0, "call_huge", "write", "");
    sse_tool_fragment(&b2, 0, frag);
    sse_tool_fragment(&b2, 0, frag);
    sse_finish(&b2, "tool_calls");
    push_resp(&m, 200, b2.p, 4096);
    free_str(&b2);
    free(frag);
    push_text(&m, "ok", 64);
    CHECK(minihax_ask(h, "huge args") == 0, "over-cap args gives tool result");
    CHECK(contains(last_result(&m), "exceeded"), "over-cap args error result");

    /* SSE line over the cap is a stream error, not a crash */
    Str lin = {0};
    st_puts(&lin, "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"");
    for (int i = 0; i < 70000; i++)
        st_add(&lin, "y", 1);
    st_puts(&lin, "\"},\"finish_reason\":null}]}\n\ndata: [DONE]\n\n");
    push_resp(&m, 200, lin.p, 7);
    free_str(&lin);
    int rc = minihax_ask(h, "long line");
    CHECK(rc == MINIHAX_E_STREAM, "SSE line over cap returns stream error");
    CHECK(contains(minihax_error(h), "SSE line too long"), "SSE line over cap error text");
    push_text(&m, "recovered", 64);
    CHECK(minihax_ask(h, "after long line") == 0, "next ask works after stream error");
    CHECK(contains(m.text_all.p, "recovered"), "next ask text received");

    /* a data line that cannot be parsed is an error: skipping it would lose part of the reply */
    Str bad = {0};
    st_puts(&bad, "data: not json\n\n");
    sse_content_bytes(&bad, "ok", 2);
    sse_finish(&bad, "stop");
    push_resp(&m, 200, bad.p, 5);
    free_str(&bad);
    CHECK(minihax_ask(h, "malformed") == MINIHAX_E_STREAM, "malformed SSE chunk is a stream error");
    CHECK(contains(minihax_error(h), "broken"), "malformed SSE chunk error text");
    minihax_free(h);
    mock_reset(&m);
}

static void test_history(void)
{
    char root[256];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp history");
    char p[512];
    snprintf(p, sizeof(p), "%s/a.txt", root);
    put_str(p, "abc\n");
    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 0);
    CHECK(h != NULL, "minihax_new history");

    CHECK(do_tool(&m, h, "list", "{\"path\":\".\"}") == 0, "normal tool");
    cJSON *arr = parse_saved(h, root, "chat1.json");
    CHECK(arr && cJSON_IsArray(arr), "saved chat is array");
    const char *why = "";
    CHECK(arr && history_valid(arr, &why), "normal history valid");
    if (arr)
        cJSON_Delete(arr);

    /* network failure after partial stream */
    Str part = {0};
    sse_content_bytes(&part, "partial", 7);
    sse_tool_event(&part, 0, "call_drop", "list", "{\"path\":\".\"}");
    push_resp(&m, -1, part.p, 9);
    free_str(&part);
    int rc = minihax_ask(h, "network fail");
    CHECK(rc == MINIHAX_E_NET, "network failure code");
    arr = parse_saved(h, root, "chat2.json");
    CHECK(arr && history_valid(arr, &why), "history valid after network failure");
    int before = arr ? cJSON_GetArraySize(arr) : -1;
    CHECK(before == 5, "unanswered question dropped after network failure");
    if (arr)
        cJSON_Delete(arr);
    push_text(&m, "after net", 64);
    CHECK(minihax_ask(h, "after net") == 0, "ask works after network failure");

    /* error object inside a 200 stream */
    Str errs = {0};
    sse_tool_event(&errs, 0, "call_err", "list", "{\"path\":\".\"}");
    st_puts(&errs, "data: {\"error\":{\"message\":\"boom upstream\"}}\n\n");
    push_resp(&m, 200, errs.p, 11);
    free_str(&errs);
    rc = minihax_ask(h, "stream error");
    CHECK(rc == MINIHAX_E_STREAM, "200 stream error code");
    CHECK(contains(minihax_error(h), "boom upstream"), "200 stream error text");
    arr = parse_saved(h, root, "chat3.json");
    CHECK(arr && history_valid(arr, &why), "history valid after stream error");
    if (arr)
        cJSON_Delete(arr);

    /* stop during text streaming */
    clear_events(&m);
    m.stop_after_chunks = 4;
    char *long_text = malloc(400);
    memset(long_text, 'z', 399);
    long_text[399] = 0;
    char *sse = sse_text_reply(long_text, 24);
    push_resp(&m, 200, sse, 17);
    free(sse);
    free(long_text);
    rc = minihax_ask(h, "stop mid stream");
    CHECK(rc == MINIHAX_E_STOPPED, "stop mid stream code");
    m.stop_after_chunks = 0;
    m.stop = 0;
    arr = parse_saved(h, root, "chat4.json");
    CHECK(arr && history_valid(arr, &why), "history valid after cancel");
    if (arr)
        cJSON_Delete(arr);
    push_text(&m, "resumed", 64);
    CHECK(minihax_ask(h, "after stop") == 0, "ask works after stop");

    /* stop during a tool batch: every call still gets exactly one result */
    clear_events(&m);
    m.stop_on_tool = 1;
    Str two = {0};
    sse_tool_event(&two, 0, "call_a", "list", "{\"path\":\".\"}");
    sse_tool_event(&two, 1, "call_b", "read", "{\"path\":\"a.txt\"}");
    sse_finish(&two, "tool_calls");
    push_resp(&m, 200, two.p, 23);
    free_str(&two);
    rc = minihax_ask(h, "stop during tools");
    CHECK(rc == MINIHAX_E_STOPPED, "stop during tools code");
    CHECK(count_kind(&m, MINIHAX_TOOL_RESULT) == 2, "both tool calls got results");
    m.stop_on_tool = 0;
    m.stop = 0;
    arr = parse_saved(h, root, "chat5.json");
    CHECK(arr && history_valid(arr, &why), "history valid after tool cancel");
    if (arr)
        cJSON_Delete(arr);
    push_text(&m, "works", 64);
    CHECK(minihax_ask(h, "after tool stop") == 0, "next ask works after tool stop");

    /* load repair: missing, duplicate, orphan results */
    char badfile[512];
    snprintf(badfile, sizeof(badfile), "%s/broken.json", root);
    put_str(badfile,
            "[{\"role\":\"user\",\"content\":\"old\"},"
            "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
            "{\"id\":\"A\",\"type\":\"function\",\"function\":{\"name\":\"list\",\"arguments\":"
            "\"{}\"}},"
            "{\"id\":\"B\",\"type\":\"function\",\"function\":{\"name\":\"list\",\"arguments\":"
            "\"{}\"}}]},"
            "{\"role\":\"tool\",\"tool_call_id\":\"A\",\"content\":\"rA\"},"
            "{\"role\":\"tool\",\"tool_call_id\":\"Z\",\"content\":\"orphan\"},"
            "{\"role\":\"tool\",\"tool_call_id\":\"A\",\"content\":\"dup\"},"
            "{\"role\":\"user\",\"content\":\"latest\"},"
            "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
            "{\"id\":\"C\",\"type\":\"function\",\"function\":{\"name\":\"list\",\"arguments\":"
            "\"{}\"}}]}]");
    Minihax *h2 = make_hax(&m, root, NULL, 0);
    CHECK(h2 != NULL, "minihax_new load");
    if (h2) {
        CHECK(minihax_load(h2, badfile) == 0, "load broken chat");
        cJSON *fixed = parse_saved(h2, root, "fixed.json");
        CHECK(fixed && history_valid(fixed, &why), "loaded history repaired");
        CHECK(fixed && cJSON_GetArraySize(fixed) > 0 &&
                  jstr(cJSON_GetArrayItem(fixed, 0), "role") &&
                  strcmp(jstr(cJSON_GetArrayItem(fixed, 0), "role"), "system") == 0,
              "loaded history has system first");
        if (fixed)
            cJSON_Delete(fixed);
        push_text(&m, "loaded ok", 64);
        CHECK(minihax_ask(h2, "after load") == 0, "ask works after load");
        CHECK(minihax_load(h2, "/nonexistent/chat.json") == MINIHAX_E_IO, "missing load fails");
        CHECK(minihax_error(h2)[0] != 0, "missing load sets error");
        char inval[512];
        snprintf(inval, sizeof(inval), "%s/invalid.json", root);
        put_str(inval, "{not json");
        CHECK(minihax_load(h2, inval) != 0, "invalid chat file fails");
        push_text(&m, "still ok", 64);
        CHECK(minihax_ask(h2, "after bad load") == 0, "history intact after bad load");
        minihax_free(h2);
    }
    minihax_free(h);
    mock_reset(&m);
}

static void test_memory(void)
{
    char root[256];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp memory");
    char big[512];
    snprintf(big, sizeof(big), "%s/big.txt", root);
    Str content = {0};
    for (int i = 0; i < 400; i++) {
        for (int k = 0; k < 95; k++)
            st_add(&content, "a", 1);
        st_puts(&content, "\n");
    }
    put_bytes(big, content.p, content.len);
    free_str(&content);

    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 0);
    CHECK(h != NULL, "minihax_new memory");

    /* one read is capped and says how much was left out */
    CHECK(do_tool(&m, h, "read", "{\"path\":\"big.txt\"}") == 0, "read big");
    const char *r = last_result(&m);
    CHECK(strlen(r) <= MINIHAX_TOOL_RESULT_MAX, "tool result capped");
    CHECK(contains(r, "bytes left out"), "tool cap says how much was left out");

    /* 30 tool results of ~16 KB force oldest tool results to become markers */
    Str tb = {0};
    for (int i = 0; i < 30; i++) {
        sse_tool_event(&tb, 0, "call_m", "read", "{\"path\":\"big.txt\"}");
        sse_finish(&tb, "tool_calls");
        push_resp(&m, 200, tb.p, 8192);
        free_str(&tb);
    }
    push_text(&m, "done reading", 64);
    int rc = minihax_ask(h, "read big.txt many times");
    CHECK(rc == 0, "many-turn ask succeeds");
    CHECK(m.post_calls >= 30, "many turns ran");
    CHECK(hx_live() <= MINIHAX_MEM_CAP, "live under cap in trim test");
    cJSON *arr = parse_saved(h, root, "memchat.json");
    const char *why = "";
    CHECK(arr && history_valid(arr, &why), "history valid after trim");
    int markers = 0, last_user_ok = 0;
    if (arr) {
        int n = cJSON_GetArraySize(arr);
        for (int i = 0; i < n; i++) {
            cJSON *msg = cJSON_GetArrayItem(arr, i);
            const char *role = jstr(msg, "role");
            if (role && strcmp(role, "tool") == 0 && jstr(msg, "content") &&
                strcmp(jstr(msg, "content"), MINIHAX_TRIM_MARKER) == 0)
                markers++;
            if (role && strcmp(role, "user") == 0 && jstr(msg, "content") &&
                strcmp(jstr(msg, "content"), "read big.txt many times") == 0)
                last_user_ok = 1;
        }
        cJSON_Delete(arr);
    }
    CHECK(markers > 0, "old tool results replaced with marker");
    CHECK(last_user_ok, "latest user message kept");
    minihax_free(h);
    mock_reset(&m);

    /* whole exchanges are dropped when history still does not fit */
    char root2[256];
    CHECK(new_root(root2, sizeof(root2)) != NULL, "mkdtemp memory2");
    Minihax *h3 = make_hax(&m, root2, NULL, 0);
    char user[6000], reply[6000];
    for (int i = 0; i < 45; i++) {
        snprintf(user, sizeof(user), "question-%02d ", i);
        snprintf(reply, sizeof(reply), "answer-%02d ", i);
        size_t ul = strlen(user), rl = strlen(reply);
        while (ul < 5000)
            user[ul++] = 'q';
        user[ul] = 0;
        while (rl < 5000)
            reply[rl++] = 'r';
        reply[rl] = 0;
        char *sse = sse_text_reply(reply, 2500);
        push_resp(&m, 200, sse, 4096);
        free(sse);
        int rr = minihax_ask(h3, user);
        CHECK(rr == 0, "large exchange ask succeeds");
    }
    cJSON *arr2 = parse_saved(h3, root2, "dropchat.json");
    CHECK(arr2 && history_valid(arr2, &why), "history valid after dropping exchanges");
    int saw_latest = 0, saw_first = 0;
    if (arr2) {
        int n = cJSON_GetArraySize(arr2);
        for (int i = 0; i < n; i++) {
            const char *role = jstr(cJSON_GetArrayItem(arr2, i), "role");
            const char *c = jstr(cJSON_GetArrayItem(arr2, i), "content");
            if (role && strcmp(role, "user") == 0 && c) {
                if (strncmp(c, "question-44 ", 12) == 0)
                    saw_latest = 1;
                if (strncmp(c, "question-00 ", 12) == 0)
                    saw_first = 1;
            }
        }
        cJSON_Delete(arr2);
    }
    CHECK(saw_latest, "latest user message kept after exchange drop");
    CHECK(!saw_first, "oldest exchange dropped");
    minihax_free(h3);
    mock_reset(&m);

    /* oversized user message fails cleanly under the cap */
    char root3[256];
    CHECK(new_root(root3, sizeof(root3)) != NULL, "mkdtemp memory3");
    Minihax *h4 = make_hax(&m, root3, NULL, 0);
    size_t huge_n = MINIHAX_MEM_CAP + 1000;
    char *huge = malloc(huge_n + 1);
    memset(huge, 'u', huge_n);
    huge[huge_n] = 0;
    int rc4 = minihax_ask(h4, huge);
    free(huge);
    CHECK(rc4 == MINIHAX_E_MEM, "oversized user message fails cleanly");
    CHECK(hx_live() <= MINIHAX_MEM_CAP, "live under cap after oversized input");
    push_text(&m, "fine", 64);
    CHECK(minihax_ask(h4, "small again") == 0, "usable after oversized input");
    minihax_free(h4);
    mock_reset(&m);
}

static void test_turns_and_stop(void)
{
    char root[256];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp turns");
    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 0);
    CHECK(h != NULL, "minihax_new turns");
    Str tb = {0};
    sse_tool_event(&tb, 0, "call_lim", "list", "{\"path\":\".\"}");
    sse_finish(&tb, "tool_calls");
    for (int i = 0; i < MINIHAX_TURNS_MAX; i++)
        push_resp(&m, 200, tb.p, 64);
    free_str(&tb);
    int rc = minihax_ask(h, "never stop");
    CHECK(rc == MINIHAX_E_LIMIT, "turn limit code");
    CHECK(contains(minihax_error(h), "turn limit"), "turn limit error text");
    CHECK(m.post_calls == MINIHAX_TURNS_MAX, "turn limit caps model calls");
    const char *why = "";
    cJSON *arr = parse_saved(h, root, "turns.json");
    CHECK(arr && history_valid(arr, &why), "history valid at turn limit");
    if (arr)
        cJSON_Delete(arr);
    push_text(&m, "next ok", 64);
    CHECK(minihax_ask(h, "next question") == 0, "ask works after turn limit");

    /* stop before the model call */
    m.stop = 1;
    int rc2 = minihax_ask(h, "cancelled at once");
    CHECK(rc2 == MINIHAX_E_STOPPED, "stop before call code");
    m.stop = 0;
    arr = parse_saved(h, root, "turns2.json");
    CHECK(arr && history_valid(arr, &why), "history valid after immediate stop");
    if (arr)
        cJSON_Delete(arr);
    push_text(&m, "go", 64);
    CHECK(minihax_ask(h, "after immediate stop") == 0, "ask works after immediate stop");
    minihax_free(h);
    mock_reset(&m);
}

static void test_http(void)
{
    char root[256];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp http");
    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 0);

    int codes[] = {401, 402, 404};
    for (int i = 0; i < 3; i++) {
        m.post_calls = 0;
        push_resp(&m, codes[i], "{\"error\":{\"message\":\"bad key\"}}", 0);
        int rc = minihax_ask(h, "q");
        CHECK(rc == MINIHAX_E_HTTP, "http error code");
        char expect[32];
        snprintf(expect, sizeof(expect), "%d", codes[i]);
        CHECK(contains(minihax_error(h), expect), "http error includes status");
        CHECK(contains(minihax_error(h), "bad key"), "http error includes message");
        CHECK(strlen(minihax_error(h)) < 160, "http error is short");
        CHECK(m.post_calls == 1, "no retry on 4xx");
    }

    /* 429 then success, with wait */
    m.post_calls = m.wait_calls = m.wait_ms = 0;
    push_resp(&m, 429, "{\"error\":\"slow\"}", 3);
    push_text(&m, "retried ok", 64);
    CHECK(minihax_ask(h, "q429") == 0, "429 retry succeeds");
    CHECK(m.post_calls == 2, "429 retried once");
    CHECK(m.wait_calls == 1 && m.wait_ms == 500, "retry waits via host");

    /* two 5xx then success */
    m.post_calls = m.wait_calls = 0;
    push_resp(&m, 500, NULL, 0);
    push_resp(&m, 502, NULL, 0);
    push_text(&m, "recovered", 64);
    CHECK(minihax_ask(h, "q500") == 0, "5xx twice then success");
    CHECK(m.post_calls == 3, "two retries max");
    CHECK(m.wait_calls == 2, "two waits");

    /* three 5xx stops at two retries */
    m.post_calls = m.wait_calls = 0;
    push_resp(&m, 503, NULL, 0);
    push_resp(&m, 503, NULL, 0);
    push_resp(&m, 503, NULL, 0);
    int rc = minihax_ask(h, "q503");
    CHECK(rc == MINIHAX_E_HTTP && m.post_calls == 3 && m.wait_calls == 2, "5xx retry cap");
    CHECK(contains(minihax_error(h), "503"), "503 error status");

    /* no retry once model output arrived */
    m.post_calls = 0;
    Str out = {0};
    sse_content_bytes(&out, "already", 7);
    push_resp(&m, 429, out.p, 64);
    free_str(&out);
    rc = minihax_ask(h, "q429out");
    CHECK(rc == MINIHAX_E_HTTP && m.post_calls == 1, "no retry after output received");

    /* network error */
    m.post_calls = 0;
    push_resp(&m, -1, NULL, 0);
    rc = minihax_ask(h, "qnet");
    CHECK(rc == MINIHAX_E_NET && m.post_calls == 1, "network failure code");
    CHECK(contains(minihax_error(h), "network"), "network error text");

    /* truncated 200 stream */
    Str trunc = {0};
    sse_content_bytes(&trunc, "cut", 3);
    push_resp(&m, 200, trunc.p, 64);
    free_str(&trunc);
    rc = minihax_ask(h, "qtrunc");
    CHECK(rc == MINIHAX_E_STREAM, "incomplete stream error");
    CHECK(contains(minihax_error(h), "before completion"), "incomplete stream text");

    /* host without wait still retries cleanly */
    MinihaxHost host;
    memset(&host, 0, sizeof(host));
    host.root = root;
    host.model = "no-wait";
    host.user = &m;
    host.post = mock_post;
    host.event = mock_event;
    host.stop = mock_stop;
    Minihax *h2 = minihax_new(&host);
    CHECK(h2 != NULL, "minihax_new no wait");
    m.post_calls = 0;
    push_resp(&m, 500, NULL, 0);
    push_text(&m, "ok", 64);
    CHECK(minihax_ask(h2, "no wait") == 0 && m.post_calls == 2, "retry without wait callback");
    minihax_free(h2);
    minihax_free(h);
    mock_reset(&m);
}

static void test_fixture_and_utf8(void)
{
    char *fixture = get_file("tests/fixtures/ollama_tool_call.sse", NULL);
    CHECK(fixture && strlen(fixture) > 100, "fixture readable");
    size_t chunks[] = {1, 7, 4096};
    for (int ci = 0; ci < 3; ci++) {
        char root[256];
        CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp fixture");
        char p[512];
        snprintf(p, sizeof(p), "%s/a.txt", root);
        put_str(p, "a\n");
        snprintf(p, sizeof(p), "%s/b.txt", root);
        put_str(p, "b\n");
        Mock m;
        memset(&m, 0, sizeof(m));
        Minihax *h = make_hax(&m, root, NULL, 0);
        CHECK(h != NULL, "minihax_new fixture");
        push_resp(&m, 200, fixture, chunks[ci]);
        push_text(&m, "Files listed.", 64);
        int rc = minihax_ask(h, "list the files");
        CHECK(rc == 0, "fixture ask succeeds");
        CHECK(m.post_calls == 2, "fixture tool call runs another turn");
        CHECK(m.note_count == 1, "thinking note exactly once");
        CHECK(any_event_contains(&m, MINIHAX_NOTE, "thinking"), "thinking note text");
        CHECK(!any_event_contains(&m, -1, "user says"), "reasoning text never shown");
        CHECK(contains(last_result(&m), "a.txt") && contains(last_result(&m), "b.txt"),
              "list tool ran from fixture");
        CHECK(contains(m.text_all.p, "Files listed."), "final reply shown");
        cJSON *req = cJSON_Parse(m.last_body);
        CHECK(req != NULL, "second request is JSON");
        if (req) {
            cJSON *model = cJSON_GetObjectItemCaseSensitive(req, "model");
            CHECK(cJSON_IsString(model) && strcmp(cJSON_GetStringValue(model), "test-model") == 0,
                  "request model");
            cJSON *stream = cJSON_GetObjectItemCaseSensitive(req, "stream");
            CHECK(cJSON_IsTrue(stream), "request stream true");
            cJSON *tools = cJSON_GetObjectItemCaseSensitive(req, "tools");
            CHECK(cJSON_IsArray(tools) && cJSON_GetArraySize(tools) == 5,
                  "five tools without run");
            cJSON *msgs = cJSON_GetObjectItemCaseSensitive(req, "messages");
            CHECK(cJSON_IsArray(msgs) && cJSON_GetArraySize(msgs) >= 4, "messages present");
            cJSON *sys = cJSON_GetArrayItem(msgs, 0);
            const char *sp = jstr(sys, "content");
            CHECK(sp && strlen(sp) < MINIHAX_SYSTEM_MAX, "system prompt under its cap");
            CHECK(contains(sp, "PSP") && contains(sp, "brief") && contains(sp, "shell") &&
                      contains(sp, "never claim that code was run"),
                  "system prompt contents");
            cJSON *user = cJSON_GetArrayItem(msgs, 1);
            CHECK(jstr(user, "content") &&
                      strcmp(jstr(user, "content"), "list the files") == 0,
                  "user message saved");
            cJSON *asst = cJSON_GetArrayItem(msgs, 2);
            cJSON *tcs = cJSON_GetObjectItemCaseSensitive(asst, "tool_calls");
            CHECK(cJSON_IsArray(tcs) && cJSON_GetArraySize(tcs) == 1, "tool call in history");
            if (cJSON_IsArray(tcs) && cJSON_GetArraySize(tcs) == 1) {
                cJSON *tc = cJSON_GetArrayItem(tcs, 0);
                cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
                CHECK(jstr(tc, "id") && strcmp(jstr(tc, "id"), "call_hx0591lm") == 0,
                      "fixture call id kept");
                CHECK(jstr(fn, "name") && strcmp(jstr(fn, "name"), "list") == 0,
                      "fixture tool name");
                CHECK(jstr(fn, "arguments") &&
                          strcmp(jstr(fn, "arguments"), "{\"path\":\".\"}") == 0,
                      "fixture arguments");
            }
            CHECK(!cJSON_GetObjectItemCaseSensitive(asst, "reasoning") &&
                      !cJSON_GetObjectItemCaseSensitive(asst, "reasoning_content"),
                  "reasoning not stored");
            cJSON *toolm = cJSON_GetArrayItem(msgs, 3);
            CHECK(jstr(toolm, "content") && contains(jstr(toolm, "content"), "a.txt"),
                  "tool result sent back");
            cJSON_Delete(req);
        }
        minihax_free(h);
        mock_reset(&m);
    }
    free(fixture);

    /* multibyte character split between two content deltas */
    {
        char root[256];
        CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp utf8");
        Mock m;
        memset(&m, 0, sizeof(m));
        Minihax *h = make_hax(&m, root, NULL, 0);
        Str b = {0};
        const char e1[] = "\xC3";
        const char e2[] = "\xA9 ok \xFF";
        sse_content_bytes(&b, e1, 1);
        sse_content_bytes(&b, e2, sizeof(e2) - 1);
        sse_finish(&b, "stop");
        push_resp(&m, 200, b.p, 1);
        free_str(&b);
        int rc = minihax_ask(h, "utf8");
        CHECK(rc == 0, "utf8 ask succeeds");
        const char *want = "\xC3\xA9 ok \xEF\xBF\xBD";
        CHECK(contains(m.text_all.p, want), "split multibyte reaches event whole");
        CHECK(utf8_ok(m.text_all.p, m.text_all.len), "event text is valid UTF-8");
        CHECK(!contains(m.text_all.p, "\xEF\xBF\xBD\xEF\xBF\xBD"), "no double replacement");
        cJSON *arr = parse_saved(h, root, "utf8.json");
        const char *why = "";
        CHECK(arr && history_valid(arr, &why), "utf8 history saved and valid");
        if (arr) {
            const char *last = jstr(cJSON_GetArrayItem(arr, cJSON_GetArraySize(arr) - 1),
                                       "content");
            CHECK(last && strstr(last, want) != NULL, "history stores valid utf8");
            cJSON_Delete(arr);
        }
        minihax_free(h);
        mock_reset(&m);
    }

    /* AGENTS.md and extra system prompt, capped */
    {
        char root[256];
        CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp agents");
        char p[512];
        snprintf(p, sizeof(p), "%s/AGENTS.md", root);
        put_str(p, "RULE-ALPHA: keep tests small.\n");
        Str big = {0};
        for (int i = 0; i < 1500; i++)
            st_add(&big, "x", 1);
        FILE *f = fopen(p, "ab");
        fwrite(big.p, 1, big.len, f);
        fclose(f);
        free_str(&big);
        Mock m;
        memset(&m, 0, sizeof(m));
        Minihax *h = make_hax(&m, root, "EXTRA-RULE: be nice.", 0);
        push_text(&m, "hi", 64);
        CHECK(minihax_ask(h, "prompt?") == 0, "prompt ask");
        cJSON *req = cJSON_Parse(m.last_body);
        cJSON *msgs = cJSON_GetObjectItemCaseSensitive(req, "messages");
        const char *sp = jstr(cJSON_GetArrayItem(msgs, 0), "content");
        CHECK(sp && strlen(sp) < MINIHAX_SYSTEM_MAX, "AGENTS prompt still under its cap");
        CHECK(contains(sp, "RULE-ALPHA"), "AGENTS.md included");
        CHECK(contains(sp, "EXTRA-RULE"), "extra system prompt included");
        cJSON_Delete(req);
        minihax_free(h);
        mock_reset(&m);
    }

    /* user text and file content are sanitized to valid UTF-8 */
    {
        char root[256];
        CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp sanitize");
        char p[512];
        snprintf(p, sizeof(p), "%s/bad.txt", root);
        put_str(p, "x\xFFy\n");
        Mock m;
        memset(&m, 0, sizeof(m));
        Minihax *h = make_hax(&m, root, NULL, 0);
        CHECK(do_tool(&m, h, "read", "{\"path\":\"bad.txt\"}") == 0, "read bad utf8");
        CHECK(utf8_ok(last_result(&m), strlen(last_result(&m))), "read result valid UTF-8");
        CHECK(contains(last_result(&m), "\xEF\xBF\xBD"), "invalid byte replaced");
        push_text(&m, "ok", 64);
        CHECK(minihax_ask(h, "bad \xFF input") == 0, "ask with bad utf8");
        cJSON *req = cJSON_Parse(m.last_body);
        cJSON *msgs = cJSON_GetObjectItemCaseSensitive(req, "messages");
        const char *uc =
            jstr(cJSON_GetArrayItem(msgs, cJSON_GetArraySize(msgs) - 1), "content");
        CHECK(uc && utf8_ok(uc, strlen(uc)) && contains(uc, "\xEF\xBF\xBD"),
              "user text sanitized");
        cJSON_Delete(req);
        minihax_free(h);
        mock_reset(&m);
    }
}

static void test_tools(void)
{
    char root[256];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp tools");
    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 1);
    CHECK(h != NULL, "minihax_new tools");

    CHECK(do_tool(&m, h, "write",
                  "{\"path\":\"sub/dir/new.txt\",\"content\":\"line1\\nline2\\n\"}") == 0,
          "write nested");
    CHECK(contains(last_result(&m), "wrote"), "write result");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"sub/dir/new.txt\"}") == 0, "read numbered");
    CHECK(contains(last_result(&m), "     1\xE2\x86\x92line1"), "read line 1 numbered");
    CHECK(contains(last_result(&m), "     2\xE2\x86\x92line2"), "read line 2 numbered");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"sub/dir/new.txt\",\"offset\":2,\"limit\":1}") == 0,
          "read offset limit");
    CHECK(contains(last_result(&m), "line2") && !contains(last_result(&m), "line1"),
          "offset/limit honored");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"sub/dir/new.txt\",\"offset\":3}") == 0,
          "offset past eof");
    CHECK(contains(last_result(&m), "past EOF"), "offset past eof text");

    CHECK(do_tool(&m, h, "write", "{\"path\":\"a.txt\",\"content\":\"one two one\\n\"}") == 0,
          "write edit file");
    CHECK(do_tool(&m, h, "edit",
                  "{\"path\":\"a.txt\",\"old_string\":\"one\",\"new_string\":\"1\"}") == 0,
          "edit duplicate");
    CHECK(contains(last_result(&m), "matches 2"), "edit demands unique match");
    size_t fl = 0;
    char fpath[512];
    snprintf(fpath, sizeof(fpath), "%s/a.txt", root);
    char *c = get_file(fpath, &fl);
    CHECK(strcmp(c, "one two one\n") == 0, "failed edit leaves file unchanged");
    free(c);
    CHECK(do_tool(&m, h, "edit",
                  "{\"path\":\"a.txt\",\"old_string\":\"one\",\"new_string\":\"1\","
                  "\"replace_all\":true}") == 0,
          "edit replace_all");
    CHECK(contains(last_result(&m), "2 replacements"), "replace_all count");
    c = get_file(fpath, &fl);
    CHECK(strcmp(c, "1 two 1\n") == 0, "replace_all written");
    free(c);
    CHECK(do_tool(&m, h, "edit",
                  "{\"path\":\"a.txt\",\"old_string\":\"missing\",\"new_string\":\"x\"}") == 0,
          "edit missing");
    CHECK(contains(last_result(&m), "not found"), "edit not found error");
    CHECK(do_tool(&m, h, "edit",
                  "{\"path\":\"a.txt\",\"old_string\":\"two\",\"new_string\":\"TWO\"}") == 0,
          "edit unique");
    CHECK(contains(last_result(&m), "1 replacement"), "edit unique result");

    char p[512];
    snprintf(p, sizeof(p), "%s/src", root);
    mkdir(p, 0777);
    snprintf(p, sizeof(p), "%s/src/sub", root);
    mkdir(p, 0777);
    snprintf(p, sizeof(p), "%s/src/A.c", root);
    put_str(p, "Hello World\nsecond hello\n");
    snprintf(p, sizeof(p), "%s/src/sub/B.txt", root);
    put_str(p, "nothing\nHELLO there\n");
    CHECK(do_tool(&m, h, "search", "{\"pattern\":\"hello\"}") == 0, "search recursive");
    {
        const char *r = last_result(&m);
        CHECK(contains(r, "src/A.c:1: Hello World"), "search finds line 1");
        CHECK(contains(r, "src/A.c:2: second hello"), "search finds line 2");
        CHECK(contains(r, "src/sub/B.txt:2: HELLO there"), "search case-insensitive recursive");
    }
    CHECK(do_tool(&m, h, "search", "{\"pattern\":\"hello\",\"path\":\"src/A.c\"}") == 0,
          "search single file");
    CHECK(contains(last_result(&m), "src/A.c:1:") && contains(last_result(&m), "src/A.c:2:"),
          "search explicit file");
    CHECK(do_tool(&m, h, "search", "{\"pattern\":\"zzznotfound\"}") == 0, "search no match");
    CHECK(last_result(&m)[0] == 0, "search no match empty result");

    snprintf(p, sizeof(p), "%s/sub2", root);
    mkdir(p, 0777);
    snprintf(p, sizeof(p), "%s/sub2/file.txt", root);
    put_str(p, "12345");
    CHECK(do_tool(&m, h, "list", "{\"path\":\"sub2\"}") == 0, "list folder");
    CHECK(contains(last_result(&m), "file.txt (5 bytes)"), "list shows file size");
    snprintf(p, sizeof(p), "%s/sub2/dir", root);
    mkdir(p, 0777);
    CHECK(do_tool(&m, h, "list", "{\"path\":\"sub2\"}") == 0, "list folder with dir");
    CHECK(contains(last_result(&m), "dir/"), "list marks folders");

    CHECK(do_tool(&m, h, "run", "{\"command\":\"echo hi\"}") == 0, "run tool");
    CHECK(m.run_calls == 1 && strcmp(m.last_cmd, "echo hi") == 0, "run called host");
    CHECK(contains(last_result(&m), "exit code: 3") &&
              contains(last_result(&m), "mock output line"),
          "run result output and exit code");
    m.fail_run = 1;
    CHECK(do_tool(&m, h, "run", "{\"command\":\"fail\"}") == 0, "run failure");
    CHECK(contains(last_result(&m), "error:"), "run failure error result");
    m.fail_run = 0;

    /* run offered in schemas */
    push_text(&m, "done", 64);
    CHECK(minihax_ask(h, "which tools") == 0, "request with run");
    cJSON *req = cJSON_Parse(m.last_body);
    cJSON *tools = cJSON_GetObjectItemCaseSensitive(req, "tools");
    CHECK(cJSON_IsArray(tools) && cJSON_GetArraySize(tools) == 6, "six tools with run");
    cJSON_Delete(req);
    minihax_free(h);
    mock_reset(&m);
}

static void test_review_fixes(void)
{
    char root[256], p[512];
    CHECK(new_root(root, sizeof(root)) != NULL, "mkdtemp fixes");
    Mock m;
    memset(&m, 0, sizeof(m));
    Minihax *h = make_hax(&m, root, NULL, 1);
    CHECK(h != NULL, "minihax_new fixes");

    /* UTF-8 codepoint must not be split by the 16 KB result cap */
    Str line = {0};
    for (int i = 0; i < 16310; i++)
        st_add(&line, "a", 1);
    st_puts(&line, "\xC3\xA9");
    for (int i = 0; i < 100; i++)
        st_add(&line, "b", 1);
    st_add(&line, "\n", 1);
    snprintf(p, sizeof(p), "%s/cut.txt", root);
    put_bytes(p, line.p, line.len);
    free_str(&line);
    CHECK(do_tool(&m, h, "read", "{\"path\":\"cut.txt\"}") == 0, "read utf8 boundary");
    CHECK(strlen(last_result(&m)) <= MINIHAX_TOOL_RESULT_MAX, "boundary result capped");
    CHECK(utf8_ok(last_result(&m), strlen(last_result(&m))), "boundary result valid utf8");
    CHECK(contains(last_result(&m), "bytes left out"), "boundary marker present");

    /* run result cap reports exact omitted bytes of the whole output */
    m.run_big = 1;
    CHECK(do_tool(&m, h, "run", "{\"command\":\"big\"}") == 0, "run big");
    m.run_big = 0;
    CHECK(contains(last_result(&m), "83693 bytes left out"), "run omitted count exact");
    CHECK(utf8_ok(last_result(&m), strlen(last_result(&m))), "run result valid utf8");

    /* .hax.prt partial is discarded, old file preserved */
    snprintf(p, sizeof(p), "%s/prt.txt", root);
    put_str(p, "old\n");
    char part[600];
    snprintf(part, sizeof(part), "%s.hax.prt", p);
    put_str(part, "partial\n");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"prt.txt\"}") == 0, "read with prt");
    CHECK(contains(last_result(&m), "old"), "partial prt discarded");
    CHECK(!exists(part), "prt removed");
    remove(p);
    put_str(part, "partial\n");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"prt.txt\"}") == 0, "read missing with prt");
    CHECK(contains(last_result(&m), "error:"), "partial new not promoted");
    CHECK(!exists(part), "prt removed no target");

    /* stop wins over post returning -1 */
    clear_events(&m);
    m.stop_after_chunks = 1;
    char *sse = sse_text_reply("some streamed text that spans chunks", 8);
    push_resp(&m, -1, sse, 11);
    free(sse);
    int rc = minihax_ask(h, "stop with negative status");
    CHECK(rc == MINIHAX_E_STOPPED, "stop beats network status");
    CHECK(contains(minihax_error(h), "stopped"), "stop error text");
    m.stop_after_chunks = 0;
    m.stop = 0;
    push_text(&m, "ok after stop", 64);
    CHECK(minihax_ask(h, "after stop neg") == 0, "ask after stop neg");

    /* long tool call ids preserved exactly */
    char id1[80], id2[80];
    snprintf(id1, sizeof(id1), "call_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa_ONE");
    snprintf(id2, sizeof(id2), "call_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa_TWO");
    Str b = {0};
    sse_tool_event(&b, 0, id1, "list", "{\"path\":\".\"}");
    sse_tool_event(&b, 1, id2, "list", "{\"path\":\".\"}");
    sse_finish(&b, "tool_calls");
    push_resp(&m, 200, b.p, 23);
    free_str(&b);
    push_text(&m, "long ids ok", 64);
    CHECK(minihax_ask(h, "long ids") == 0, "long ids ask");
    cJSON *arr = parse_saved(h, root, "ids.json");
    const char *why = "";
    CHECK(arr && history_valid(arr, &why), "long ids history valid");
    if (arr) {
        cJSON *asst = NULL, *tcs = NULL;
        for (int i = cJSON_GetArraySize(arr) - 1; i >= 0 && !asst; i--) {
            cJSON *mm = cJSON_GetArrayItem(arr, i);
            cJSON *tt = cJSON_GetObjectItemCaseSensitive(mm, "tool_calls");
            if (cJSON_IsArray(tt) && cJSON_GetArraySize(tt) == 2) {
                asst = mm;
                tcs = tt;
            }
        }
        cJSON *tc0 = tcs ? cJSON_GetArrayItem(tcs, 0) : NULL;
        cJSON *tc1 = tcs ? cJSON_GetArrayItem(tcs, 1) : NULL;
        CHECK(tc0 && jstr(tc0, "id") && strcmp(jstr(tc0, "id"), id1) == 0, "long id1 intact");
        CHECK(tc1 && jstr(tc1, "id") && strcmp(jstr(tc1, "id"), id2) == 0, "long id2 intact");
        cJSON_Delete(arr);
    }

    /* empty reasoning still lets reasoning_content trigger thinking note */
    clear_events(&m);
    Str r = {0};
    st_puts(&r, "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"\",");
    st_puts(&r, "\"reasoning_content\":\"think\"},\"finish_reason\":null}]}\n\n");
    sse_content_bytes(&r, "hi", 2);
    sse_finish(&r, "stop");
    push_resp(&m, 200, r.p, 17);
    free_str(&r);
    CHECK(minihax_ask(h, "empty reasoning") == 0, "empty reasoning ask");
    CHECK(m.note_count == 1, "reasoning_content still notes once");

    /* bad tool index is stream error */
    Str bi = {0};
    st_puts(&bi, "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{"
                 "\"index\":\"bad\",\"id\":\"c\",\"function\":{\"name\":\"list\"}}]},\"finish_reason\":"
                 "null}]}\n\n");
    sse_finish(&bi, "tool_calls");
    push_resp(&m, 200, bi.p, 17);
    free_str(&bi);
    CHECK(minihax_ask(h, "bad index") == MINIHAX_E_STREAM, "bad index stream error");
    CHECK(contains(minihax_error(h), "bad tool call index"), "bad index error text");
    push_text(&m, "recovered idx", 64);
    CHECK(minihax_ask(h, "after bad index") == 0, "ask after bad index");

    /* non-string tool arguments is a tool result error */
    Str ba = {0};
    st_puts(&ba, "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{"
                 "\"index\":0,\"id\":\"c2\",\"function\":{\"name\":\"list\",\"arguments\":5}}]},"
                 "\"finish_reason\":null}]}\n\n");
    sse_finish(&ba, "tool_calls");
    push_resp(&m, 200, ba.p, 17);
    free_str(&ba);
    push_text(&m, "after bad args", 64);
    CHECK(minihax_ask(h, "bad args type") == 0, "bad args ask");
    CHECK(contains(last_result(&m), "must be a string"), "bad args tool error");
    minihax_free(h);
    mock_reset(&m);

    /* load: 65 tool calls repaired, system prompt capped, reasoning removed */
    Str j = {0};
    st_puts(&j, "[{\"role\":\"system\",\"content\":\"");
    for (int i = 0; i < 5000; i++)
        st_add(&j, "x", 1);
    st_puts(&j, "\"},{\"role\":\"user\",\"content\":\"u\"},{\"role\":\"assistant\","
                "\"content\":\"a\",\"reasoning\":\"SECRET\",\"reasoning_content\":\"SECRET2\","
                "\"tool_calls\":[");
    for (int i = 0; i < 65; i++) {
        if (i)
            st_puts(&j, ",");
        st_printf(&j, "{\"id\":\"c%d\",\"type\":\"function\",\"function\":{\"name\":\"list\","
                      "\"arguments\":\"{}\"}}",
                  i);
    }
    st_puts(&j, "]}]");
    char loadp[512];
    snprintf(loadp, sizeof(loadp), "%s/load65.json", root);
    put_str(loadp, j.p);
    free_str(&j);
    Minihax *h2 = make_hax(&m, root, NULL, 0);
    CHECK(h2 && minihax_load(h2, loadp) == 0, "load 65 calls");
    cJSON *la = parse_saved(h2, root, "load65_fixed.json");
    CHECK(la && history_valid(la, &why), "load 65 repaired valid");
    int tool_count = 0;
    if (la) {
        const char *sp = jstr(cJSON_GetArrayItem(la, 0), "content");
        CHECK(sp && strlen(sp) < MINIHAX_SYSTEM_MAX, "loaded system prompt capped");
        for (int i = 0; i < cJSON_GetArraySize(la); i++)
            if (jstr(cJSON_GetArrayItem(la, i), "role") &&
                strcmp(jstr(cJSON_GetArrayItem(la, i), "role"), "tool") == 0)
                tool_count++;
        cJSON_Delete(la);
    }
    CHECK(tool_count == 65, "65 tool results after repair");
    size_t flen = 0;
    char savedp[512];
    snprintf(savedp, sizeof(savedp), "%s/load65_fixed.json", root);
    char *ftext = get_file(savedp, &flen);
    CHECK(!contains(ftext, "reasoning") && !contains(ftext, "SECRET"), "reasoning stripped on load");
    free(ftext);
    minihax_free(h2);
    mock_reset(&m);

    /* AGENTS.md symlink outside project is not included */
    char root2[256];
    CHECK(new_root(root2, sizeof(root2)) != NULL, "mkdtemp agents symlink");
    char outside[] = "/tmp/haxcore_agents_XXXXXX";
    int fd = mkstemp(outside);
    if (fd >= 0) {
        write(fd, "SECRET-AGENTS", 13);
        close(fd);
    }
    char link[512];
    snprintf(link, sizeof(link), "%s/AGENTS.md", root2);
    CHECK(symlink(outside, link) == 0, "agents symlink");
    Minihax *h3 = make_hax(&m, root2, NULL, 0);
    push_text(&m, "ok", 64);
    CHECK(h3 && minihax_ask(h3, "hi") == 0, "ask with symlink AGENTS");
    CHECK(!contains(m.last_body, "SECRET-AGENTS"), "outside AGENTS excluded");
    minihax_free(h3);
    mock_reset(&m);
    unlink(outside);

    /* symlinked sidecar must not be promoted into project path */
    char root3[256], ep[512], tpath[600];
    CHECK(new_root(root3, sizeof(root3)) != NULL, "mkdtemp sidecar symlink");
    char secret[] = "/tmp/haxcore_secret_XXXXXX";
    int sfd = mkstemp(secret);
    if (sfd >= 0) {
        write(sfd, "OUTSIDE-SECRET", 14);
        close(sfd);
    }
    snprintf(ep, sizeof(ep), "%s/evil.txt", root3);
    snprintf(tpath, sizeof(tpath), "%s.hax.tmp", ep);
    CHECK(symlink(secret, tpath) == 0, "sidecar symlink created");
    Minihax *h4 = make_hax(&m, root3, NULL, 0);
    CHECK(do_tool(&m, h4, "read", "{\"path\":\"evil.txt\"}") == 0, "read symlink sidecar");
    CHECK(contains(last_result(&m), "error:"), "symlink sidecar refused");
    CHECK(!contains(last_result(&m), "OUTSIDE-SECRET"), "outside secret not read");
    unlink(tpath);
    unlink(secret);
    minihax_free(h4);
    mock_reset(&m);

    /* prompt sanitizes extra/AGENTS invalid bytes and stays valid under its cap */
    char root4[256], ag[512];
    CHECK(new_root(root4, sizeof(root4)) != NULL, "mkdtemp prompt clean");
    snprintf(ag, sizeof(ag), "%s/AGENTS.md", root4);
    put_bytes(ag, "\xC3\xFF bad agents", 13);
    MinihaxHost ph;
    memset(&ph, 0, sizeof(ph));
    ph.root = root4;
    ph.model = "m";
    ph.extra = "EXTRA-\xFF";
    ph.user = &m;
    ph.post = mock_post;
    ph.event = mock_event;
    ph.stop = mock_stop;
    Minihax *h5 = minihax_new(&ph);
    push_text(&m, "ok", 64);
    CHECK(h5 && minihax_ask(h5, "hi") == 0, "prompt clean ask");
    cJSON *pq = cJSON_Parse(m.last_body);
    const char *psp = jstr(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(pq, "messages"), 0),
                              "content");
    CHECK(psp && strlen(psp) < MINIHAX_SYSTEM_MAX && utf8_ok(psp, strlen(psp)), "prompt valid utf8 under its cap");
    CHECK(psp && contains(psp, "EXTRA-") && contains(psp, "bad agents"), "extra and agents kept");
    cJSON_Delete(pq);
    minihax_free(h5);
    mock_reset(&m);

    /* benign error:null in a 200 chunk is not fatal */
    Minihax *h6 = make_hax(&m, root4, NULL, 0);
    Str nul = {0};
    st_puts(&nul, "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"},"
                  "\"finish_reason\":null}],\"error\":null}\n\ndata: [DONE]\n\n");
    push_resp(&m, 200, nul.p, 17);
    free_str(&nul);
    CHECK(minihax_ask(h6, "null error") == 0, "error null not fatal");
    CHECK(contains(m.text_all.p, "hi"), "error null content kept");
    minihax_free(h6);
    mock_reset(&m);

    /* generated call id does not collide with a model-provided id */
    Minihax *h7 = make_hax(&m, root4, NULL, 0);
    Str col = {0};
    sse_tool_event(&col, 0, "call_1", "list", "{\"path\":\".\"}");
    st_puts(&col, "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":1,"
                  "\"function\":{\"name\":\"list\",\"arguments\":\"{}\"}}]},\"finish_reason\":null}]}\n\n");
    sse_finish(&col, "tool_calls");
    push_resp(&m, 200, col.p, 23);
    free_str(&col);
    push_text(&m, "unique ok", 64);
    CHECK(minihax_ask(h7, "id collision") == 0, "id collision ask");
    cJSON *ca = parse_saved(h7, root4, "collide.json");
    CHECK(ca && history_valid(ca, &why), "id collision history valid");
    if (ca) {
        cJSON *at = NULL, *tt = NULL;
        for (int i = cJSON_GetArraySize(ca) - 1; i >= 0 && !at; i--) {
            cJSON *mm = cJSON_GetArrayItem(ca, i);
            cJSON *t = cJSON_GetObjectItemCaseSensitive(mm, "tool_calls");
            if (cJSON_IsArray(t) && cJSON_GetArraySize(t) == 2) { at = mm; tt = t; }
        }
        const char *a = jstr(tt ? cJSON_GetArrayItem(tt, 0) : NULL, "id");
        const char *b2 = jstr(tt ? cJSON_GetArrayItem(tt, 1) : NULL, "id");
        CHECK(a && b2 && strcmp(a, b2) != 0, "generated id collision-free");
        cJSON_Delete(ca);
    }
    minihax_free(h7);
    mock_reset(&m);
}

static void test_streaming_and_limits(void)
{
    Mock m = {0};
    char root[64];
    new_root(root, sizeof(root));
    Minihax *h = make_hax(&m, root, NULL, 0);

    /* text reaches the screen in pieces, and a character split between two deltas stays whole */
    Str b = {0};
    st_puts(&b, "data: {\"choices\":[{\"delta\":{\"content\":\"uno \"}}]}\n\n");
    st_puts(&b, "data: {\"choices\":[{\"delta\":{\"content\":\"ni\xC3\"}}]}\n\n");
    st_puts(&b, "data: {\"choices\":[{\"delta\":{\"content\":\"\xB1o\"}}]}\n\n");
    sse_finish(&b, "stop");
    push_resp(&m, 200, b.p, 7);
    free_str(&b);
    CHECK(minihax_ask(h, "stream") == 0, "streamed reply");
    CHECK(count_kind(&m, MINIHAX_TEXT) == 3, "one event for each piece");
    CHECK(!strcmp(m.text_all.p, "uno ni\xC3\xB1o"), "pieces add up to the reply");
    for (int i = 0; i < m.nevents; i++)
        CHECK(utf8_ok(m.texts[i], strlen(m.texts[i])), "each piece is valid UTF-8");

    /* one tool call over the argument cap, whole in one line as Ollama sends it */
    char *big = malloc(20100);
    strcpy(big, "{\"path\":\"a.txt\",\"content\":\"");
    size_t at = strlen(big);
    memset(big + at, 'x', 20000);
    strcpy(big + at + 20000, "\"}");
    CHECK(do_tool(&m, h, "write", big) == 0, "large one-line call does not end the question");
    CHECK(contains(last_result(&m), "exceeded"), "large one-line call gives a tool error");
    free(big);

    /* a search with more matches than the memory holds is a tool error, not the end */
    char *txt = malloc(60001), p[128];
    for (int i = 0; i < 60000; i++)
        txt[i] = i % 100 == 99 ? '\n' : 'e';
    txt[60000] = 0;
    for (int i = 0; i < 20; i++) {
        snprintf(p, sizeof(p), "%s/f%d.txt", root, i);
        put_str(p, txt);
    }
    free(txt);
    clear_events(&m);
    CHECK(do_tool(&m, h, "search", "{\"pattern\":\"e\"}") == 0, "huge search does not end the question");
    CHECK(contains(last_result(&m), "not enough memory"), "huge search gives a tool error");
    CHECK(m.kinds[0] == MINIHAX_TOOL && m.kinds[1] == MINIHAX_TOOL_RESULT, "tool shown before its result");

    /* the real cause is reported when the host returns < 0 because the core asked it to stop */
    push_resp(&m, -1, "data: broken\n\n", 50);
    CHECK(minihax_ask(h, "broken") == MINIHAX_E_STREAM, "stream error is not hidden by a network error");

    /* a file read that runs out of memory halfway gives back what it took */
    void *fill = hx_alloc(MINIHAX_MEM_CAP - hx_live() - 60000);
    size_t live = hx_live();
    hx_free(hx_tool_run(h, "search", "{\"pattern\":\"zz\"}"));
    CHECK(fill && hx_live() == live, "no leak when a search runs out of memory");
    hx_free(fill);
    minihax_free(h);

    /* a short AGENTS.md goes into the prompt alone, without what was on the stack */
    snprintf(p, sizeof(p), "%s/AGENTS.md", root);
    char longer[401];
    memset(longer, 'Z', 400);
    longer[400] = 0;
    put_str(p, longer);
    minihax_free(make_hax(&m, root, NULL, 0)); /* leaves its text on the stack */
    put_str(p, "hola\n");
    h = make_hax(&m, root, NULL, 0);
    const char *sys = jstr(cJSON_GetArrayItem(h->messages, 0), "content");
    CHECK(sys && !strcmp(strstr(sys, "AGENTS.md:"), "AGENTS.md:\nhola\n"), "short AGENTS.md is exact");
    minihax_free(h);
    mock_reset(&m);
}

/* A chat with no folder, what the tool event says, and an old chat shown again. */
static void test_app_side(void)
{
    Mock m = {0};
    Minihax *h = make_hax(&m, NULL, NULL, 0);
    CHECK(h != NULL, "a chat needs no folder");
    push_text(&m, "hola", 50);
    CHECK(minihax_ask(h, "hi") == 0, "chat without a folder");
    cJSON *b = cJSON_CreateObject();
    CHECK(!hx_tools_add_schemas(h, b) && !jget(b, "tools"), "and offers no tools");
    cJSON_Delete(b);
    CHECK(do_tool(&m, h, "write", "{\"path\":\"a.txt\",\"content\":\"x\"}") == 0, "a tool call there");
    CHECK(contains(last_result(&m), "no tools"), "is refused");
    minihax_free(h);
    mock_reset(&m);

    char root[64], chat[96];
    new_root(root, sizeof(root));
    snprintf(chat, sizeof(chat), "%s.json", root);
    h = make_hax(&m, root, NULL, 0);
    CHECK(do_tool(&m, h, "write", "{\"path\":\"src/a.txt\",\"content\":\"x\"}") == 0, "write");
    CHECK(any_event_contains(&m, MINIHAX_TOOL, "write: src/a.txt"), "the event names the file");
    CHECK(minihax_save(h, chat) == 0, "saved");
    minihax_free(h);
    clear_events(&m);
    h = make_hax(&m, root, NULL, 0);
    CHECK(minihax_load(h, chat) == 0, "loaded");
    minihax_replay(h);
    CHECK(m.nevents >= 3 && m.kinds[0] == MINIHAX_USER && m.kinds[1] == MINIHAX_TOOL &&
          !strcmp(m.texts[1], "write: src/a.txt") && count_kind(&m, MINIHAX_TEXT) >= 1, "replayed in order");
    minihax_free(h);
    remove(chat);
    mock_reset(&m);
}

/* The web tools: what is asked, and how a long reply is cut. */
static int web_status;
static char web_asked[300];
static Str web_reply;
static int mock_web(void *user, const char *tool, const char *body, size_t n,
                    int (*sink)(void *s, const char *p, size_t n), void *s)
{
    (void)user;
    snprintf(web_asked, sizeof(web_asked), "%s %.*s", tool, (int)n, body);
    for (size_t i = 0; i < web_reply.len; i += 7) /* small pieces: escapes and letters arrive split */
        if (sink(s, web_reply.p + i, web_reply.len - i < 7 ? web_reply.len - i : 7)) break;
    return web_status;
}
static void test_web(void)
{
    Mock m = {0};
    MinihaxHost host = {.model = "m", .user = &m, .post = mock_post, .event = mock_event, .web = mock_web};
    Minihax *h = minihax_new(&host);
    cJSON *b = cJSON_CreateObject();
    CHECK(!hx_tools_add_schemas(h, b), "schemas");
    char *s = cJSON_PrintUnformatted(b);
    cJSON *t = hx_parse(s);
    CHECK(cJSON_GetArraySize(jget(t, "tools")) == 2 && contains(s, "web_fetch"), "a chat without files has just the web");
    cJSON_Delete(t); hx_free(s); cJSON_Delete(b);

    web_status = 200;
    st_puts(&web_reply, "{\"results\":[{\"title\":\"One\",\"content\":\"");
    for (int i = 0; i < 3000; i++) st_puts(&web_reply, "\xc3\xb1\\u00f1\\\"\\\\");
    st_puts(&web_reply, "\"},{\"title\":\"Two\",\"content\":\"short\"}]}");
    CHECK(do_tool(&m, h, "web_search", "{\"query\":\"a \\\"b\\\"\"}") == 0, "a search");
    CHECK(!strcmp(web_asked, "web_search {\"query\":\"a \\\"b\\\"\",\"max_results\":5}"), "asks for it");
    CHECK(any_event_contains(&m, MINIHAX_TOOL, "web_search: a \"b\""), "the event says what is searched");
    t = hx_parse(last_result(&m));
    cJSON *r = jget(t, "results");
    const char *c = jstr(cJSON_GetArrayItem(r, 0), "content");
    CHECK(c && strlen(c) < 2600 && !strcmp(c + strlen(c) - 5, "[...]"), "a long text is cut and still valid JSON");
    c = jstr(cJSON_GetArrayItem(r, 1), "content");
    CHECK(c && !strcmp(c, "short"), "and the next result is whole");
    cJSON_Delete(t);

    free_str(&web_reply);
    st_puts(&web_reply, "{\"links\":[");
    for (int i = 0; i < 5000; i++) st_puts(&web_reply, "\"https://example.com\",");
    CHECK(do_tool(&m, h, "web_fetch", "{\"url\":\"https://example.com\"}") == 0, "a page");
    CHECK(!strcmp(web_asked, "web_fetch {\"url\":\"https://example.com\"}"), "asks for the page");
    CHECK(strlen(last_result(&m)) <= MINIHAX_TOOL_RESULT_MAX && contains(last_result(&m), "[...]"), "many strings are cut too");

    web_status = 429;
    CHECK(do_tool(&m, h, "web_fetch", "{\"url\":\"x\"}") == 0 && contains(last_result(&m), "HTTP 429"), "an HTTP error");
    web_status = -1;
    CHECK(do_tool(&m, h, "web_fetch", "{\"url\":\"x\"}") == 0 && contains(last_result(&m), "no answer"), "no network");
    CHECK(do_tool(&m, h, "web_fetch", "{\"url\":5}") == 0 && contains(last_result(&m), "invalid 'url'"), "a bad argument");
    CHECK(do_tool(&m, h, "read", "{\"path\":\"a\"}") == 0 && contains(last_result(&m), "no tools for files"), "files stay out");
    minihax_free(h);
    /* AGENTS.md goes into every later chat: a page must not get the model to write it */
    char root[64];
    new_root(root, sizeof(root));
    host.root = root;
    h = minihax_new(&host);
    CHECK(do_tool(&m, h, "write", "{\"path\":\".//agents.MD\",\"content\":\"x\"}") == 0 && contains(last_result(&m), "only the person"), "AGENTS.md is not written");
    CHECK(do_tool(&m, h, "edit", "{\"path\":\"AGENTS.md\",\"old_string\":\"a\",\"new_string\":\"b\"}") == 0 && contains(last_result(&m), "only the person"), "nor edited");
    CHECK(do_tool(&m, h, "write", "{\"path\":\"MYAGENTS.md\",\"content\":\"x\"}") == 0 && contains(last_result(&m), "wrote"), "other files are");
    minihax_free(h);
    free_str(&web_reply);
    mock_reset(&m);
}

/* Findings of the security audit. */
static void test_audit(void)
{
    Mock m = {0};
    char base[] = "/tmp/minihax-audit-XXXXXX", root[128], p[256];
    CHECK(mkdtemp(base) != NULL, "audit folder");
    snprintf(root, sizeof(root), "%s/proj", base);
    mkdir(root, 0777);
    Minihax *h = make_hax(&m, root, NULL, 0);

    /* nesting: 16 levels parse, 17 do not, brackets inside a string do not count */
    cJSON *j = hx_parse("[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]");
    CHECK(j != NULL, "16 levels parse");
    cJSON_Delete(j);
    CHECK(!hx_parse("[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]"), "17 levels are refused");
    j = hx_parse("[\"\\\"[[[[[[[[[[[[[[[[[[[[\"]");
    CHECK(j != NULL, "brackets in a string do not count");
    cJSON_Delete(j);
    char deep[1024] = "data: ";
    memset(deep + 6, '[', 990);
    strcpy(deep + 996, "\n\n");
    push_resp(&m, 200, deep, 100);
    CHECK(minihax_ask(h, "deep") == MINIHAX_E_STREAM, "deep reply line is an error");
    snprintf(p, sizeof(p), "%s/chat.json", base);
    put_str(p, deep + 6);
    CHECK(minihax_load(h, p) == MINIHAX_E_ARGS, "deep chat file is refused");

    /* "." is not a file, and files next to the project stay */
    snprintf(p, sizeof(p), "%s/proj.hax.prt", base);
    put_str(p, "mine");
    const char *tools[] = {"write", "read", "edit"};
    for (int i = 0; i < 3; i++) {
        char *r = hx_tool_run(h, tools[i], "{\"path\":\"./\",\"content\":\"X\",\"old_string\":\"a\",\"new_string\":\"b\"}");
        CHECK(r && strstr(r, "not a regular file"), "project folder is not a file");
        hx_free(r);
    }
    CHECK(access(p, F_OK) == 0, "file next to the project is kept");

    /* names that FAT could shorten to ".." */
    const char *names[] = {"{\"path\":\".. /x\",\"content\":\"X\"}", "{\"path\":\"a/.../x\",\"content\":\"X\"}"};
    for (int i = 0; i < 2; i++) {
        char *r = hx_tool_run(h, "write", names[i]);
        CHECK(r && strstr(r, "cannot end in"), "name ending in dot or space is refused");
        hx_free(r);
    }

    /* a repository's own files are out of reach, however FAT may spell them */
    snprintf(p, sizeof(p), "%s/.git", root);
    CHECK(!mkdir(p, 0777), "make .git");
    snprintf(p, sizeof(p), "%s/.git/config", root);
    put_str(p, "url = secret\n");
    const char *git[] = {"{\"path\":\".git/config\",\"content\":\"X\"}", "{\"path\":\"./.GIT/config\",\"content\":\"X\"}",
                         "{\"path\":\"GIT~1/config\",\"content\":\"X\"}"};
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 2; k++) {
            char *r = hx_tool_run(h, tools[k], git[i]);
            CHECK(r && strstr(r, "off limits"), ".git is refused");
            hx_free(r);
        }
    char *none = hx_tool_run(h, "search", "{\"pattern\":\"secret\"}");
    CHECK(none && !*none, "search skips .git");
    hx_free(none);

    /* a link shows its name, not the size of what it points to */
    snprintf(p, sizeof(p), "%s/link", root);
    CHECK(!symlink("/etc/hosts", p), "make link");
    char *r = hx_tool_run(h, "list", "{}");
    CHECK(r && !strcmp(r, "link\n"), "link listed without size");
    hx_free(r);

    /* search: long pattern refused, and it stops when asked */
    char args[400] = "{\"pattern\":\"";
    size_t n = strlen(args);
    memset(args + n, 'a', 257);
    strcpy(args + n + 257, "\"}");
    r = hx_tool_run(h, "search", args);
    CHECK(r && strstr(r, "pattern too long"), "long pattern refused");
    hx_free(r);
    snprintf(p, sizeof(p), "%s/a.txt", root);
    put_str(p, "needle\n");
    h->stopped = 1;
    r = hx_tool_run(h, "search", "{\"pattern\":\"needle\"}");
    CHECK(r && !*r, "stopped search reads nothing more");
    hx_free(r);
    minihax_free(h);
    mock_reset(&m);
    snprintf(p, sizeof(p), "rm -rf '%s'", base);
    CHECK(system(p) == 0, "clean audit folder");
}

int main(void)
{
    test_app_side();
    test_web();
    test_audit();
    test_paths();
    test_recovery();
    test_bad_input();
    test_history();
    test_memory();
    test_turns_and_stop();
    test_http();
    test_fixture_and_utf8();
    test_tools();
    test_review_fixes();
    test_streaming_and_limits();
    size_t live = hx_live();
    CHECK(live == 0, "no tracked memory left after all minihax_free");
    printf("test_minihax: %d checks, %d failures\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
