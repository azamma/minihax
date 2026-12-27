# minihax

Smallest agent core extracted from [hax](https://github.com/OleksandrChekhovskyi/hax), under the same MIT licence
(`LICENSE`), small enough for a Sony PSP: one cJSON chat array in OpenAI Chat
Completions wire format, streamed tool calls, a small file toolset. It links
into a PSP app (or a Mac test host) and talks Ollama through a host callback.
The core never sees the API key or the network.

## Build

- `make` - `build/libminihax.a` and Mac CLI `build/minihax` (vendor cJSON 1.7.16)
- `make test` - ASan+UBSan tests, canned replies, no network
- `make psp` - `build/psp/libminihax.a` with `$(PSPDEV)/bin/psp-gcc`
- `make e2e` - `minihax` against local Ollama (costs quota)
- `make clean`

## Host usage

Fill `MinihaxHost` (`minihax.h`): `root` project folder, `model`, `post` (HTTP,
streams the reply body to `sink`), `event` (screen), `stop`, optional `run`,
optional `wait`. `post` owns URL, TLS, key and timeouts. Then:

    Minihax *h = minihax_new(&host);
    int rc = minihax_ask(h, "change greet.py to say Hi");
    if (rc) puts(minihax_error(h));
    minihax_save(h, "ms0:/PSP/minihax/chat.json");
    minihax_free(h);

`minihax <project folder> [question]` reads questions from stdin when none is
given. `MINIHAX_URL`, `MINIHAX_KEY` (optional) and `MINIHAX_MODEL` configure it. It starts
`curl` with `posix_spawn` and pipes; the body and the key go through private temporary files.

Tools: `list`, `read`, `write`, `edit`, `search`, and `run` when `host.run` is
set. Paths are relative to `root`; absolute, `..`, drive (`ms0:`), backslash
and escaping symlinks are refused as tool results. `write`/`edit` write
`<file>.hax.prt`, fsync (on POSIX), rename to `<file>.hax.tmp`, move the old
file to `<file>.hax.old`, then rename into place; the next access recovers old
or new content from those sidecars and drops a partial `.prt`.

## Limits (internal.h)

Memory cap `MINIHAX_MEM_CAP` = 1 MB for core + cJSON, enforced by the allocator.
`MINIHAX_TURNS_MAX` = 40 model turns per question. Tool result 16 KB (cut says how
many bytes were left out), tool arguments 16 KB per call / 64 KB total, max 8
tool calls per turn, SSE line 64 KB, reply text 32 KB, JSON nesting 16 levels, search pattern 256 bytes, user input 32 KB max,
read/edit file 64 KB, saved chat 256 KB, system prompt under 900 chars
(AGENTS.md capped into it). History too large replaces
oldest tool results with `[tool result omitted to save memory]`, never the
latest user message, then drops oldest exchanges. Reasoning is ignored except
one `MINIHAX_NOTE "thinking"` per model turn. Reply text is sent as
it arrives, in `MINIHAX_TEXT` events that are valid UTF-8: a character split
between two pieces waits until it is whole. A tool result that does not fit in
memory becomes an error the model can read. Retries: 429/5xx twice max, only when no model output was received,
optional `host.wait`.

## Where it comes from in hax

- `agent.c`: `src/agent_loop.c`, `src/turn.c`, `src/providers/chat_body.c`,
  `src/agent_core.c` (system prompt), `src/compact.c` (trim idea),
  `src/system/fs.c` (atomic write).
- `stream.c`: `src/transport/sse.c`, `src/providers/chat_events.c`,
  `src/text/utf8_sanitize.c`.
- `tools.c`: `src/tools/{read,write,edit}.c`, `src/tools/output_cap.c`,
  `src/tools/path_preprocess.c`, `src/text/utf8_sanitize.c`.
- `minihax.h`: new narrow surface for the PSP host.
