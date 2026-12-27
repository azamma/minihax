/* SPDX-License-Identifier: MIT */
#include "internal.h"
char *hx_utf8_clean(const char *in, size_t n)
{
    HxBuf b = {0};
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)in[i];
        size_t k = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : 0;
        if (c >= 0xF0 && c <= 0xF4) k = 4;
        int ok = c && k;
        for (size_t j = 1; ok && j < k; j++)
            if (i + j >= n || ((unsigned char)in[i + j] & 0xC0) != 0x80) ok = 0;
        if (ok && k == 3 && ((c == 0xE0 && (unsigned char)in[i + 1] < 0xA0) ||
                             (c == 0xED && (unsigned char)in[i + 1] > 0x9F))) ok = 0;
        if (ok && k == 4 && ((c == 0xF0 && (unsigned char)in[i + 1] < 0x90) ||
                             (c == 0xF4 && (unsigned char)in[i + 1] > 0x8F))) ok = 0;
        const char *src = ok ? in + i : "\xEF\xBF\xBD";
        if (hx_buf_append(&b, src, ok ? k : 3)) { hx_buf_free(&b); return NULL; }
        i += ok ? k : 1;
    }
    return b.p ? b.p : hx_strdup("");
}
#define EMIT(s, k, t) ((s)->h->host.event ? (s)->h->host.event((s)->h->host.user, (k), (t)) : (void)0)
static void fail(HxStream *s, const char *msg)
{
    if (!s->error) snprintf(s->err, sizeof(s->err), "%s", msg);
    s->error = s->aborted = 1;
}
/* Show the text that arrived, holding back a character whose bytes are not all here yet. */
static void emit_text(HxStream *s, int last)
{
    const char *p = s->text.p;
    size_t end = s->text.len, b = end;
    while (b > s->sent && end - b < 3 && ((unsigned char)p[b - 1] & 0xC0) == 0x80) b--;
    if (!last && b > s->sent) {
        unsigned char c = (unsigned char)p[b - 1];
        if ((c >= 0xF0 ? 4u : c >= 0xE0 ? 3u : c >= 0xC0 ? 2u : 1u) > end - b + 1) end = b - 1;
    }
    if (end <= s->sent) return;
    char *t = hx_utf8_clean(p + s->sent, end - s->sent);
    if (!t) return fail(s, "out of memory");
    EMIT(s, MINIHAX_TEXT, t);
    hx_free(t);
    s->sent = end;
}
static void tool_delta(HxStream *s, cJSON *tc)
{
    cJSON *iv = jget(tc, "index"); int idx = 0;
    if (iv) {
        if (!cJSON_IsNumber(iv) || iv->valuedouble < 0 || iv->valuedouble >= MINIHAX_TOOL_CALLS_MAX ||
            iv->valuedouble != (double)(int)iv->valuedouble) return fail(s, "bad tool call index");
        idx = (int)iv->valuedouble;
    }
    const char *id = jstr(tc, "id");
    HxCall *c = &s->calls[idx];
    if (!c->used) { memset(c, 0, sizeof(*c)); c->used = 1; }
    if (id && !c->id && !(c->id = hx_utf8_clean(id, strlen(id)))) return fail(s, "out of memory");
    cJSON *fn = jget(tc, "function");
    if (!cJSON_IsObject(fn)) return;
    const char *name = jstr(fn, "name");
    if (name && !c->name && !(c->name = hx_strdup(name))) return fail(s, "out of memory");
    cJSON *av = jget(fn, "arguments");
    if (av && !cJSON_IsString(av)) { c->bad_args = 1; return; }
    const char *a = cJSON_IsString(av) ? cJSON_GetStringValue(av) : NULL;
    size_t n = a ? strlen(a) : 0;
    if (!n) return;
    if (n > MINIHAX_TOOL_ARGS_TOTAL - s->args_total) return fail(s, "tool arguments too large");
    s->args_total += n;
    if (n > MINIHAX_TOOL_ARGS_MAX - c->args.len) c->overflow = 1;
    if (!c->overflow && hx_buf_append(&c->args, a, n)) fail(s, "out of memory");
}
static void delta(HxStream *s, cJSON *d)
{
    const char *r = jstr(d, "reasoning"), *text = jstr(d, "content");
    if (!r || !*r) r = jstr(d, "reasoning_content");
    if (r && *r) {
        s->has_output = 1;
        if (!s->thinking_noted) { s->thinking_noted = 1; EMIT(s, MINIHAX_NOTE, "thinking"); }
    }
    if (text && *text) {
        s->has_output = 1;
        if (s->text.len + strlen(text) > MINIHAX_TEXT_MAX) return fail(s, "reply text too large");
        if (hx_buf_append(&s->text, text, strlen(text))) return fail(s, "out of memory");
        emit_text(s, 0);
        if (s->aborted) return;
    }
    cJSON *tcs = jget(d, "tool_calls");
    if (cJSON_IsArray(tcs)) {
        s->has_output = 1;
        for (int i = 0; i < cJSON_GetArraySize(tcs) && !s->aborted; i++)
            tool_delta(s, cJSON_GetArrayItem(tcs, i));
    }
}
/* cJSON goes one call deeper per level, up to 1000: too much for a PSP thread stack.
 * Real replies and chats use about 7. */
cJSON *hx_parse(const char *text)
{
    int depth = 0, str = 0;
    for (const char *p = text; *p; p++) {
        if (str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') str = 0;
        } else if (*p == '"') str = 1;
        else if (*p == '[' || *p == '{') { if (++depth > MINIHAX_JSON_DEPTH) return NULL; }
        else if (*p == ']' || *p == '}') depth--;
    }
    return cJSON_Parse(text);
}
static void data_line(HxStream *s, char *v, size_t n)
{
    if (!n || s->aborted) return;
    if (n == 6 && !memcmp(v, "[DONE]", 6)) { s->done = 1; return; }
    v[n] = 0;
    cJSON *root = hx_parse(v);
    if (!root) return fail(s, "reply line is broken or too big for the memory");
    cJSON *err = jget(root, "error");
    if (err && !cJSON_IsNull(err) && !cJSON_IsFalse(err) &&
        !(cJSON_IsString(err) && !*cJSON_GetStringValue(err)) &&
        !(cJSON_IsObject(err) && !cJSON_GetArraySize(err))) {
        cJSON *m = cJSON_IsObject(err) ? jget(err, "message") : err;
        const char *msg = cJSON_IsString(m) ? cJSON_GetStringValue(m) : "unknown";
        snprintf(s->err, sizeof(s->err), "stream error: %.120s", msg);
        s->error = s->aborted = 1;
        cJSON_Delete(root);
        return;
    }
    cJSON *ch = jget(root, "choices");
    if (cJSON_IsArray(ch) && cJSON_GetArraySize(ch)) ch = cJSON_GetArrayItem(ch, 0);
    cJSON *d = jget(ch, "delta");
    if (cJSON_IsObject(d)) delta(s, d);
    cJSON *fr = jget(ch, "finish_reason");
    if (cJSON_IsString(fr) && !s->aborted) {
        const char *r = cJSON_GetStringValue(fr);
        if (!strcmp(r, "error") || !strcmp(r, "network_error")) fail(s, "stream error: upstream");
        else s->done = 1;
    }
    cJSON_Delete(root);
}
static void line_done(HxStream *s)
{
    char *line = s->line.p ? s->line.p : "";
    size_t len = s->line.len;
    if (len && line[len - 1] == '\r') len--;
    if (len >= 5 && !memcmp(line, "data:", 5)) {
        char *v = line + 5; size_t vl = len - 5;
        if (vl && *v == ' ') { v++; vl--; }
        data_line(s, v, vl);
    }
    s->line.len = 0;
    if (s->line.p) s->line.p[0] = 0;
}
void hx_stream_init(HxStream *s, Minihax *h) { memset(s, 0, sizeof(*s)); s->h = h; }
int hx_stream_feed(HxStream *s, const char *p, size_t n)
{
    for (size_t i = 0; i < n && !s->aborted; i++) {
        if (s->raw_len < sizeof(s->raw) - 1) s->raw[s->raw_len++] = p[i];
        if (p[i] == '\n') line_done(s);
        else if (s->line.len >= MINIHAX_SSE_LINE_MAX) fail(s, "SSE line too long");
        else if (hx_buf_append(&s->line, p + i, 1)) fail(s, "out of memory");
    }
    return s->aborted;
}
void hx_stream_finish(HxStream *s)
{
    if (s->aborted) return;
    if (s->line.len) line_done(s);
    if (s->aborted) return;
    if (!s->done) return fail(s, "stream ended before completion");
    emit_text(s, 1);
    char *clean = hx_utf8_clean(hx_buf_cstr(&s->text), s->text.len);
    if (!clean) return fail(s, "out of memory");
    hx_buf_free(&s->text);
    s->text.p = clean; s->text.len = strlen(clean); s->text.cap = s->text.len + 1;
}
void hx_stream_free(HxStream *s)
{
    hx_buf_free(&s->text); hx_buf_free(&s->line);
    for (int i = 0; i < MINIHAX_TOOL_CALLS_MAX; i++) {
        if (!s->calls[i].used) continue;
        hx_free(s->calls[i].id); hx_free(s->calls[i].name); hx_buf_free(&s->calls[i].args);
    }
}
