/* SPDX-License-Identifier: MIT */
#if !defined(__PSP__)
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#endif
#include "minihax.h"

#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

typedef struct {
    const char *url;
    const char *key;
} Cli;

/* Body and headers go through private files, so the key never shows in the process list. */
static int cli_send(Cli *c, const char *url, const char *body, size_t n,
                    int (*sink)(void *s, const char *p, size_t n), void *sink_arg)
{
    char hdr[] = "/tmp/minihax_XXXXXX", data[] = "/tmp/minihax_XXXXXX", at[40];
    int hfd = mkstemp(hdr), dfd = mkstemp(data), out[2] = {-1, -1};
    FILE *in = tmpfile();
    pid_t pid = -1;
    if (hfd >= 0 && dfd >= 0 && in && write(dfd, body, n) == (ssize_t)n && !pipe(out)) {
        fprintf(in, "Content-Type: application/json\n");
        if (c->key && *c->key)
            fprintf(in, "Authorization: Bearer %s\n", c->key);
        rewind(in);
        snprintf(at, sizeof(at), "@%s", data);
        char *argv[] = {"curl", "-sSN", "--max-time", "180", "-D", hdr, "-H", "@-",
                        "--data-binary", at, (char *)url, NULL};
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, fileno(in), STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&fa, out[0]);
        if (posix_spawn(&pid, "/usr/bin/curl", &fa, NULL, argv, environ))
            pid = -1;
        posix_spawn_file_actions_destroy(&fa);
        close(out[1]);
        char buf[1024];
        ssize_t r;
        while (pid > 0 && (r = read(out[0], buf, sizeof(buf))) > 0)
            if (sink(sink_arg, buf, (size_t)r)) {
                kill(pid, SIGTERM);
                break;
            }
        close(out[0]);
        if (pid > 0)
            waitpid(pid, NULL, 0);
    }
    if (in)
        fclose(in);
    close(hfd);
    close(dfd);
    unlink(data);
    int status = -1;
    FILE *hf = fopen(hdr, "rb");
    if (hf) {
        char line[256];
        while (fgets(line, sizeof(line), hf)) {
            if (strncmp(line, "HTTP/", 5) == 0) {
                char *spc = strchr(line, ' ');
                if (spc)
                    status = atoi(spc + 1);
            }
        }
        fclose(hf);
    }
    unlink(hdr);
    return status;
}

static int cli_post(void *user, const char *body, size_t n,
                    int (*sink)(void *s, const char *p, size_t n), void *s)
{
    return cli_send(user, ((Cli *)user)->url, body, n, sink, s);
}
static int cli_web(void *user, const char *tool, const char *body, size_t n,
                   int (*sink)(void *s, const char *p, size_t n), void *s)
{
    char url[64];
    snprintf(url, sizeof(url), "https://ollama.com/api/%s", tool);
    return cli_send(user, url, body, n, sink, s);
}

/* The model must not drive the terminal: control bytes other than newline and tab show as '?'. */
static void put_clean(FILE *f, const char *s, size_t max)
{
    for (; *s && max; s++, max--)
        fputc(((unsigned char)*s < 0x20 && *s != '\n' && *s != '\t') || *s == 0x7f ? '?' : *s, f);
}
static void cli_event(void *user, int kind, const char *text)
{
    (void)user;
    if (kind == MINIHAX_TEXT) {
        put_clean(stdout, text, (size_t)-1);
        fflush(stdout);
    } else if (kind == MINIHAX_NOTE) {
        fprintf(stderr, "[%s]\n", text);
    } else if (kind == MINIHAX_TOOL) {
        fputs("[tool ", stderr);
        put_clean(stderr, text ? text : "", (size_t)-1);
        fputs("]\n", stderr);
    } else if (kind == MINIHAX_TOOL_RESULT) {
        fputs("[result] ", stderr);
        put_clean(stderr, text ? text : "", 160);
        fputc('\n', stderr);
    }
}

static void cli_wait(void *user, int ms)
{
    (void)user;
    nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000L}, NULL);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: minihax <project folder> [question]\n");
        return 2;
    }
    Cli cli;
    cli.url = getenv("MINIHAX_URL");
    if (!cli.url || !*cli.url)
        cli.url = "http://127.0.0.1:11434/v1/chat/completions";
    cli.key = getenv("MINIHAX_KEY");
    MinihaxHost host;
    memset(&host, 0, sizeof(host));
    host.root = argv[1];
    host.model = getenv("MINIHAX_MODEL");
    if (!host.model || !*host.model)
        host.model = "deepseek-v4.1-flash:1214-cloud";
    host.extra = getenv("MINIHAX_EXTRA");
    host.user = &cli;
    host.post = cli_post;
    host.event = cli_event;
    host.wait = cli_wait;
    if (cli.key && !strncmp(cli.url, "https://ollama.com/", 19)) /* the key is Ollama's */
        host.web = cli_web;
    Minihax *h = minihax_new(&host);
    if (!h) {
        fprintf(stderr, "cannot create agent\n");
        return 1;
    }
    int rc = 0;
    if (argc > 2) {
        int r = minihax_ask(h, argv[2]);
        if (r != 0) {
            fprintf(stderr, "error: %s\n", minihax_error(h));
            rc = 1;
        }
        printf("\n");
    } else {
        char *line = NULL;
        size_t cap = 0;
        ssize_t n;
        while ((n = getline(&line, &cap, stdin)) > 0) {
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
                line[--n] = 0;
            if (n == 0)
                continue;
            int r = minihax_ask(h, line);
            if (r != 0) {
                fprintf(stderr, "error: %s\n", minihax_error(h));
                rc = 1;
                break;
            }
            printf("\n");
        }
        free(line);
    }
    minihax_free(h);
    return rc;
}
