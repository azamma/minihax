English | [Español](README.es.md)

<p align="center">
  <img src="assets/readme/hero.en.svg" width="100%" alt="minihax: a coding agent small enough for a PSP. A drawing of the console shows the agent creating dice.py.">
</p>

minihax is an agent that writes code for you and is small enough for a PSP. You ask for something in your own words, and
it reads, creates and fixes files in one folder until it is done. It is a part you put inside your own C program, and it
never uses more than 1 MB of memory.

**Does it run on the PSP yet?** We have not tried it on a real console. It works on a Mac with Ollama, and it compiles
for the PSP. The picture above is a drawing, with a real session from the Mac, shortened.

<p align="center">
  <img src="assets/readme/how-it-works.en.svg" width="100%" alt="How it connects: the model talks to your program, your program talks to minihax, and minihax reads and writes in the project folder.">
</p>

minihax takes care of the conversation with the model and of the files. Your program provides the internet connection
and the screen, so your key never goes through minihax.

It is a cut-down version of [hax](https://github.com/OleksandrChekhovskyi/hax), the terminal agent by Oleksandr
Chekhovskyi. If you want to code from a terminal, use hax: it does much more.

## Try it on your computer

You need a C compiler, `make`, `curl` and a model that can use tools. If you set nothing up, it looks for
[Ollama](https://ollama.com) on your machine. Any server compatible with OpenAI's Chat Completions also works.

```sh
git clone https://github.com/azamma/minihax.git
cd minihax
make
mkdir demo
MINIHAX_MODEL=<your model> ./build/minihax demo "Create dice.py, which prints a random number from 1 to 6"
```

If you don't give it a request, it reads them one per line and remembers what you were talking about.

| Variable | What it is for | If you leave it out |
|---|---|---|
| `MINIHAX_MODEL` | The model you want to use | `deepseek-v4.1-flash:1214-cloud` |
| `MINIHAX_URL` | The full address of the server | `http://127.0.0.1:11434/v1/chat/completions` |
| `MINIHAX_KEY` | Your key, if the server asks for one | Sends none |
| `MINIHAX_EXTRA` | Your own instructions for the model | Adds nothing |

## Put it in your program

You tell it which folder it may touch, which model to use, how to reach the internet and how to show text. Then you ask
for things:

```c
#include "minihax.h"
#include <stdio.h>

/* Send body to the model and pass each piece of the reply to sink. If sink does not return 0, stop.
 * Return the HTTP status, or a negative number if the network failed. */
int my_post(void *user, const char *body, size_t n,
            int (*sink)(void *s, const char *p, size_t n), void *s);

static void show(void *user, int kind, const char *text)
{
    (void)user;
    if (kind == MINIHAX_TEXT) fputs(text, stdout);
}

int main(void)
{
    MinihaxHost host = {0};
    host.root = "ms0:/PSP/minihax/demo"; /* the only folder it may touch */
    host.model = "my-model";
    host.post = my_post;
    host.event = show;

    Minihax *h = minihax_new(&host);
    if (!h) return 1;
    if (minihax_ask(h, "Change greet.py to say Hi")) puts(minihax_error(h));
    minihax_save(h, "ms0:/PSP/minihax/chat.json"); /* minihax_load picks it up again */
    minihax_free(h);
    return 0;
}
```

[`main.c`](main.c) is a complete example that reaches the internet with `curl`. Everything you can call is in
[`minihax.h`](minihax.h).

`post` and `event` are enough to get going. If you want more, you can add:

| Function | What you get |
|---|---|
| `stop` | Cancel a request halfway |
| `run` | Let the model run commands. You decide where they run, for example on another machine |
| `wait` | Wait a little before trying again when the server is busy |
| `web` | Let the model search the web and read pages, through [Ollama's API](https://docs.ollama.com/capabilities/web-search) and its key |

If you leave `root` as `NULL`, you get a plain chat that touches no files.

**Careful if your program also uses cJSON.** minihax changes how cJSON handles memory for the whole program. Use both
from the same thread, or they can step on each other.

### For the PSP

Install [pspdev](https://github.com/pspdev/pspdev), which already includes cJSON, and run:

```sh
make psp PSPDEV=/path/to/pspdev
```

Then link your program with `build/psp/libminihax.a` and `-lcjson`, in that order.

## What the model can do

| Tool | What it does |
|---|---|
| `list` | Looks at what is in a folder |
| `read` | Reads a text file |
| `write` | Creates a file, or replaces all of it |
| `edit` | Changes part of a file |
| `search` | Finds text anywhere in the project, ignoring case |
| `run` | Runs a command, only if your program gives it a way to |
| `web_search` | Searches the web, only if your program gives it a way to |
| `web_fetch` | Reads the text of a page, under the same condition |

With files, it cannot leave the folder you gave it: if it tries, minihax refuses. `run` is different, because there you
set the limits.

With the web on, a page could try to trick the model into sending what is in your files somewhere else. Leave it off for
folders with private things. While it is on, the model cannot change `AGENTS.md`, so a page cannot leave instructions
there for later chats.

If the program dies while saving a file, the next time it uses that file it recovers the old version or the new one. On
the PSP, if it is the battery that dies, that is not guaranteed.

If you leave an `AGENTS.md` with instructions in the folder, it takes them into account. Keep it short, because it only
reads the beginning.

## How far it goes

| What | Maximum |
|---|---|
| Memory, including cJSON | 1 MB |
| Round trips to the model per request | 40 |
| Tools per reply | 8 |
| Size of a file to read or edit | 64 KB |
| Your message, and each reply | 32 KB |
| What a tool returns, and what it receives | 16 KB |
| Saved chat | 256 KB |

If the chat gets very long, it starts forgetting the oldest parts. It never loses your last message. You can change the
numbers in `minihax.h` and `internal.h`.

## If you want to work on the code

| Command | What it does |
|---|---|
| `make test` | Runs the tests, without internet |
| `make psp` | Compiles for the PSP |
| `make e2e` | Tries it with a real model. Uses up your quota |

| File | What is in it | Which part of hax it comes from |
|---|---|---|
| `agent.c` | The chat, retries, saving and loading | `agent_loop.c`, `agent_core.c`, `turn.c`, `compact.c`, `providers/chat_body.c`, `system/fs.c` |
| `stream.c` | Reading the reply as it arrives | `transport/sse.c`, `providers/chat_events.c`, `text/utf8_sanitize.c` |
| `tools.c` | The tools and the folder checks | `tools/{read,write,edit}.c`, `tools/output_cap.c`, `tools/path_preprocess.c` |

The full original hax is still in this repo's history, up to commit `8db3f4b`.

## Licence

MIT, the same as hax: use it for whatever you want, keeping the notice in [`LICENSE`](LICENSE). cJSON is also MIT and
has [its own notice](vendor/cjson/LICENSE).
