/* SPDX-License-Identifier: MIT */
#ifndef MINIHAX_CORE_H
#define MINIHAX_CORE_H
#include <stddef.h>
#define MINIHAX_MEM_CAP (1024 * 1024) /* ceiling for everything the core holds, in bytes */
#define MINIHAX_TURNS_MAX 40          /* model calls allowed for one question */
enum { MINIHAX_OK = 0, MINIHAX_E_ARGS, MINIHAX_E_MEM, MINIHAX_E_HTTP, MINIHAX_E_NET, MINIHAX_E_STREAM, MINIHAX_E_LIMIT,
       MINIHAX_E_STOPPED, MINIHAX_E_IO };
enum { MINIHAX_TEXT, MINIHAX_TOOL, /* "read: src/main.c" */ MINIHAX_TOOL_RESULT, MINIHAX_NOTE,
       MINIHAX_USER /* only from minihax_replay */ };
typedef struct Minihax Minihax;
typedef struct {
    const char *root; /* project folder; every tool path is relative to it. NULL: a chat with no files */
    const char *model;
    const char *extra; /* extra system prompt, may be NULL */
    void *user;
    /* POST a JSON body; sink gets reply-body chunks; returns the HTTP status or < 0. */
    int (*post)(void *user, const char *body, size_t n,
                int (*sink)(void *s, const char *p, size_t n), void *s);
    void (*event)(void *user, int kind, const char *text); /* for the screen */
    int (*stop)(void *user);                               /* non-zero: the person cancelled */
    /* Optional: run a command on a remote computer; malloc'd output or NULL (no run tool). */
    char *(*run)(void *user, const char *command, int *exit_code);
    void (*wait)(void *user, int ms); /* optional retry backoff */
    /* Optional: the web. POST a JSON body to Ollama's API (https://ollama.com/api/<tool>, where tool is "web_search" or
     * "web_fetch") or to one that takes and gives the same. Sink and result as in post. NULL: no web tools. */
    int (*web)(void *user, const char *tool, const char *body, size_t n,
               int (*sink)(void *s, const char *p, size_t n), void *s);
} MinihaxHost;
Minihax *minihax_new(const MinihaxHost *host);
int minihax_ask(Minihax *h, const char *text); /* 0 or a MINIHAX_E_* code */
const char *minihax_error(const Minihax *h);
int minihax_save(Minihax *h, const char *path);
int minihax_load(Minihax *h, const char *path);
void minihax_replay(Minihax *h); /* the chat so far, as events: what was asked, said and used */
void minihax_free(Minihax *h);
#endif
