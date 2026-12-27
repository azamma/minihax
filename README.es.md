[English](README.md) | Español

<p align="center">
  <img src="assets/readme/hero.es.svg" width="100%" alt="minihax: un agente de código que entra en una PSP. El dibujo de la consola muestra al agente creando dado.py.">
</p>

minihax es un agente que programa por vos y ocupa tan poco que entra en una PSP. Le pedís algo con tus palabras y va
leyendo, creando y corrigiendo archivos en una carpeta hasta terminarlo. Es una pieza para meter adentro de tu propio
programa en C, y nunca usa más de 1 MB de memoria.

**¿Ya anda en la PSP?** Todavía no lo probamos en una consola de verdad. En la Mac funciona con Ollama, y para la PSP
compila. La imagen de arriba es un dibujo, con una charla real de la Mac resumida.

<p align="center">
  <img src="assets/readme/how-it-works.es.svg" width="100%" alt="Cómo se conecta: el modelo habla con tu programa, tu programa habla con minihax, y minihax lee y escribe en la carpeta del proyecto.">
</p>

minihax se encarga de la charla con el modelo y de los archivos. Tu programa pone la conexión a internet y la pantalla,
así que tu clave nunca pasa por minihax.

Sale de recortar [hax](https://github.com/OleksandrChekhovskyi/hax), el agente para la terminal de Oleksandr
Chekhovskyi. Si lo que querés es programar desde la terminal, usá hax, que es mucho más completo.

## Probalo en tu compu

Necesitás un compilador de C, `make`, `curl` y un modelo que sepa usar herramientas. Si no configurás nada, busca un
[Ollama](https://ollama.com) en tu máquina. También sirve cualquier servidor compatible con Chat Completions de OpenAI.

```sh
git clone https://github.com/azamma/minihax.git
cd minihax
make
mkdir demo
MINIHAX_MODEL=<tu modelo> ./build/minihax demo "Creá dado.py, que tire un número al azar del 1 al 6"
```

Si no le pasás un pedido, los va leyendo de a uno por renglón y se acuerda de lo que venían hablando.

| Variable | Para qué es | Si no la ponés |
|---|---|---|
| `MINIHAX_MODEL` | El modelo que querés usar | `deepseek-v4.1-flash:1214-cloud` |
| `MINIHAX_URL` | La dirección completa del servidor | `http://127.0.0.1:11434/v1/chat/completions` |
| `MINIHAX_KEY` | Tu clave, si el servidor la pide | No manda ninguna |
| `MINIHAX_EXTRA` | Instrucciones tuyas para el modelo | No agrega nada |

## Metelo en tu programa

Le decís qué carpeta puede tocar, qué modelo usar, cómo salir a internet y cómo mostrar el texto. Después le pedís cosas:

```c
#include "minihax.h"
#include <stdio.h>

/* Mandá body al modelo y pasale a sink cada pedazo de la respuesta. Si sink no devuelve 0, cortá.
 * Devolvé el código HTTP, o un número negativo si falló la red. */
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
    host.root = "ms0:/PSP/minihax/demo"; /* la única carpeta que puede tocar */
    host.model = "mi-modelo";
    host.post = my_post;
    host.event = show;

    Minihax *h = minihax_new(&host);
    if (!h) return 1;
    if (minihax_ask(h, "Cambiá saludo.py para que diga Hola")) puts(minihax_error(h));
    minihax_save(h, "ms0:/PSP/minihax/chat.json"); /* con minihax_load la retomás */
    minihax_free(h);
    return 0;
}
```

En [`main.c`](main.c) tenés un ejemplo completo que sale a internet con `curl`. Todo lo que podés llamar está en
[`minihax.h`](minihax.h).

Con `post` y `event` ya funciona. Si querés más, podés sumar:

| Función | Qué ganás |
|---|---|
| `stop` | Poder cancelar un pedido por la mitad |
| `run` | Que el modelo pueda ejecutar comandos. Vos decidís dónde corren, por ejemplo en otra máquina |
| `wait` | Que espere un poco antes de reintentar si el servidor está ocupado |
| `web` | Que el modelo pueda buscar en la web y leer páginas, con la [API de Ollama](https://docs.ollama.com/capabilities/web-search) y su clave |

Si dejás `root` en `NULL`, tenés una charla común que no toca archivos.

**Ojo si tu programa también usa cJSON.** minihax le cambia el manejo de memoria a cJSON para todo el programa. Usalos
a los dos desde el mismo hilo, porque si no se pueden pisar.

### Para la PSP

Instalá [pspdev](https://github.com/pspdev/pspdev), que ya trae cJSON, y corré:

```sh
make psp PSPDEV=/ruta/a/pspdev
```

Después enlazá tu programa con `build/psp/libminihax.a` y `-lcjson`, en ese orden.

## Qué puede hacer el modelo

| Herramienta | Qué hace |
|---|---|
| `list` | Mira qué hay en una carpeta |
| `read` | Lee un archivo de texto |
| `write` | Crea un archivo o lo reemplaza entero |
| `edit` | Cambia una parte de un archivo |
| `search` | Busca un texto en todo el proyecto, sin importar las mayúsculas |
| `run` | Ejecuta un comando, solo si tu programa le da cómo |
| `web_search` | Busca en la web, solo si tu programa le da cómo |
| `web_fetch` | Lee el texto de una página, con la misma condición |

Con los archivos no puede salir de la carpeta que le diste: si lo intenta, minihax se lo rechaza. Con `run` es
distinto, porque ahí los límites los ponés vos.

Con la web activada, una página podría engañar al modelo para que mande afuera lo que hay en tus archivos. No la actives
en carpetas con cosas privadas. Mientras está activada, el modelo no puede cambiar `AGENTS.md`, así una página no puede
dejar ahí indicaciones para otras charlas.

Si el programa se corta mientras guarda un archivo, la próxima vez que lo use recupera la versión vieja o la nueva. En
la PSP, si lo que se corta es la batería, eso no está garantizado.

Si dejás un `AGENTS.md` en la carpeta con indicaciones, lo tiene en cuenta. Que sea corto, porque solo lee el principio.

## Hasta dónde llega

| Qué | Máximo |
|---|---|
| Memoria, contando cJSON | 1 MB |
| Idas y vueltas con el modelo por pedido | 40 |
| Herramientas por respuesta | 8 |
| Tamaño de un archivo para leerlo o editarlo | 64 KB |
| Tu mensaje, y cada respuesta | 32 KB |
| Lo que devuelve una herramienta, y lo que recibe | 16 KB |
| Charla guardada | 256 KB |

Si la charla se hace muy larga, se va olvidando de lo más viejo. Tu último mensaje no lo pierde nunca. Los números se
cambian en `minihax.h` y en `internal.h`.

## Si querés tocar el código

| Comando | Qué hace |
|---|---|
| `make test` | Corre las pruebas, sin internet |
| `make psp` | Compila para la PSP |
| `make e2e` | Lo prueba con un modelo de verdad. Te gasta cuota |

| Archivo | Qué tiene | De qué parte de hax viene |
|---|---|---|
| `agent.c` | La charla, los reintentos, guardar y retomar | `agent_loop.c`, `agent_core.c`, `turn.c`, `compact.c`, `providers/chat_body.c`, `system/fs.c` |
| `stream.c` | La lectura de la respuesta a medida que llega | `transport/sse.c`, `providers/chat_events.c`, `text/utf8_sanitize.c` |
| `tools.c` | Las herramientas y el control de la carpeta | `tools/{read,write,edit}.c`, `tools/output_cap.c`, `tools/path_preprocess.c` |

El hax original completo sigue en el historial de este repo, hasta el commit `8db3f4b`.

## Licencia

MIT, igual que hax: usalo para lo que quieras, dejando el aviso de [`LICENSE`](LICENSE). cJSON también es MIT y tiene
[su propio aviso](vendor/cjson/LICENSE).
