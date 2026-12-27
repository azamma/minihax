/* SPDX-License-Identifier: MIT */
#ifndef MINIHAX_INTERNAL_H
#define MINIHAX_INTERNAL_H

#include "minihax.h"

#if defined(__PSP__)
#include <cjson/cJSON.h>
#else
#include "cJSON.h"
#endif

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MINIHAX_TOOL_RESULT_MAX (16 * 1024)
#define MINIHAX_TOOL_ARGS_MAX   (16 * 1024 - 1)
#define MINIHAX_TOOL_ARGS_TOTAL (64 * 1024 - 1)
#define MINIHAX_SSE_LINE_MAX    (64 * 1024 - 1) /* Ollama sends a whole tool call in one line */
#define MINIHAX_TEXT_MAX        (32 * 1024 - 1)
#define MINIHAX_TOOL_CALLS_MAX  8
#define MINIHAX_PATH_MAX        512
#define MINIHAX_SYSTEM_MAX      1100
#define MINIHAX_PATTERN_MAX     256
#define MINIHAX_JSON_DEPTH      16
#define MINIHAX_READ_MAX_LINES  2000
#define MINIHAX_EDIT_FILE_MAX   (64 * 1024)
#define MINIHAX_WEB_RESULTS     5
#define MINIHAX_WEB_MAX         (512 * 1024) /* bytes of one web reply to go through before hanging up */
#define MINIHAX_LOAD_MAX        (256 * 1024)
#define MINIHAX_STREAM_RESERVE  (384 * 1024)
#define MINIHAX_TRIM_MARKER     "[tool result omitted to save memory]"

struct Minihax {
    MinihaxHost host;
    char *root;
    char *real_root;
    cJSON *messages;
    char error[256];
    int stopped;
};

typedef struct {
    char *p; /* always NUL terminated when non-NULL */
    size_t len;
    size_t cap;
} HxBuf;

void *hx_alloc(size_t n);
void hx_free(void *p);
char *hx_strdup(const char *s);
size_t hx_live(void);
int hx_buf_append(HxBuf *b, const char *data, size_t n);
void hx_buf_free(HxBuf *b);
const char *hx_buf_cstr(const HxBuf *b);
void hx_set_error(Minihax *h, const char *fmt, ...);

static inline cJSON *jget(cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static inline const char *jstr(cJSON *o, const char *k) { return cJSON_GetStringValue(jget(o, k)); }

/* agent.c */
int hx_stopped(Minihax *h);

/* stream.c */
cJSON *hx_parse(const char *text); /* cJSON_Parse, NULL also when nested too deep */
char *hx_utf8_clean(const char *in, size_t n);
typedef struct {
    int used;
    char *id;
    char *name;
    HxBuf args;
    int overflow;
    int bad_args;
} HxCall;
typedef struct {
    Minihax *h;
    HxBuf text;
    size_t sent; /* bytes of text already given to the screen */
    HxBuf line;
    HxCall calls[MINIHAX_TOOL_CALLS_MAX];
    size_t args_total;
    int done;
    int has_output;
    int thinking_noted;
    int error;
    int aborted;
    char raw[256];
    size_t raw_len;
    char err[160];
} HxStream;
void hx_stream_init(HxStream *s, Minihax *h);
int hx_stream_feed(HxStream *s, const char *p, size_t n);
void hx_stream_finish(HxStream *s);
void hx_stream_free(HxStream *s);

/* tools.c */
/* 1 if read, 0 if binary, -1 if over max, -2 if unreadable, -3 if out of memory. */
int hx_read_text(const char *path, HxBuf *out, size_t max);
int hx_file_recover(const char *path);
int hx_file_write_atomic(const char *path, const char *data, size_t n);
int hx_escapes(Minihax *h, const char *full); /* non-zero: outside the project */
int hx_tools_add_schemas(Minihax *h, cJSON *tools);
char *hx_tool_run(Minihax *h, const char *name, const char *args_json);

#endif
