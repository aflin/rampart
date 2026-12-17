# Chat

A web chat for a local or remote LLM server, written in rampart: streaming
replies with thinking and tool sections, MCP servers, web search, images and
documents, markdown with math and diagrams, and user accounts.

## Start

1. Run a model server.  The default configuration expects one with an
   OpenAI-compatible API at `127.0.0.1:8080` (for example
   `llama-server --jinja`; `--jinja` is needed for tools).
2. Create an administrator, then start the server:

        rampart web_server_conf.js adduser yourname --admin
        rampart web_server_conf.js start

3. Open <http://localhost:8190/>.

`rampart web_server_conf.js stop` stops it.

## Configure

- **Models** – `lib/studio-models.js`: servers, system prompt, sampling,
  thinking and reasoning-effort controls.  Image support and context size are
  read from the model server.
- **Settings in the page** (administrators): MCP servers, whether web search
  is offered, and where conversations are kept (each user's browser, or this
  server).
- **Users** – *Settings → Administration → Manage users and sessions*, or
  `adduser` as above.

## MCP servers

Servers are turned on and off from the **MCP** menu below the message box;
each user's choice is saved on the server, and nothing is on until they turn it
on.  Administrators add shared servers there (or under *Settings →
Administration*) and choose who each is for.  A separate setting decides
whether **users may add their own** (off by default).

Shared servers, added by administrators:

- **HTTP** (streamable HTTP): a URL and any headers, such as
  `Authorization: Bearer …`.  OAuth sign-in is not supported.
- **stdio**: a program run on this machine, with this server's permissions
  (needs `rampart.utils.forkpipe`).  Each connected browser tab gets its own
  copy of it.  Add only programs you trust.

Each can be limited to administrators (the default) and can ask before every
tool call (the default), only before calls not marked read-only, or never.
Single tools can be switched off.

A user's **own** servers are private to that user, and can only be HTTP
servers at public addresses.  Their headers are stored in this server's
database.

## Adding models

The model menu at the top of the page lists the models in `lib/studio-models.js`
and those added with **+ Add model**: any server with an OpenAI-compatible API,
given by URL, with an API key (sent as a Bearer token) and other headers if it
needs them.  Each user's choice is saved on the server.

* A model an administrator adds may be at any address, and is for
  administrators or for all users.  Users never see its URL, key or headers.
* **Users may add their own models** (off by default, under *Settings →
  Administration*).  A user's own model is private to them and must be at a
  public address, which is checked on every request.

Keys are stored unencrypted in `data/`, and travel from the browser over
whatever the page is served on: use https if that is not this machine.

## Before others can reach it

The server listens on this machine only.  To open it up, serve it over HTTPS
(`secure`, `sslKeyFile`/`sslCertFile` or `letsencrypt` in
`web_server_conf.js`), set `cookieFlags` to `{}` in `auth-conf.js`, and then
widen `ipAddr`.

Things to know:

- Web search and page fetching block the server thread they run on, so other
  chats on that thread pause until they finish.
- Attached documents (PDF, Word, …) are read with `rampart-totext`; scanned
  pages and images inside documents are not OCRed.
- The page loads markdown-it, DOMPurify, KaTeX, Prism and Mermaid from public
  CDNs.

## Files

| File | Purpose |
|---|---|
| `web_server_conf.js`, `auth-conf.js` | server and account settings |
| `wsapps/llmchat.js` | the chat websocket |
| `lib/studio-agent.js` | the model and tool loop |
| `lib/studio-mcp.js` | MCP client |
| `lib/studio-webtools.js` | web search and page fetch |
| `lib/studio-store.js` | server-side storage (LMDB) |
| `lib/studio-models.js` | model list |
| `lib/studio-rampartdocs.js` | the `rampart_docs` tool: Rampart's documentation for the model (an administrator setting) |
| `lib/studio-sandbox.js`, `lib/studio-sandboxtools.js`, `lib/studio-sandbox-fs.js`, `lib/studio-sandbox-supervisor.py` | the code sandbox and code tools (off until an administrator turns them on; see below) |
| `lib/studio-images.js`, `lib/studio-imagetools.js`, `lib/studio-llamaserver.js`, `lib/studio-modelstore.js`, `lib/studio-model-download.js` | Rampart Studio's image tools and Models page (shared code; inactive here) |
| `html/css/studio-theme.css`, `html/js/studio-theme.js`, `html/css/skin.css` | the look (light, dark, automatic) and your changes to it (`skin.css`) |
| `apps/chat.js` | conversations and document text over HTTP |
| `apps/auth.js` | rampart's login and user pages |
| `html/` | the page |

## Code tools

With an administrator's permission (*Settings → Administration → Code sandbox*), the model can
write and run code in a sandbox of its own per chat: a shell, file tools and background
processes, with no network and with time, memory and disk limits.  It needs, on Linux,
bubblewrap (`bwrap`; Ubuntu 24.04 and later also need its AppArmor profile, from the
`apparmor-profiles` package: `bwrap-userns-restrict`), and on macOS Apple's command line tools
(`xcode-select --install`; the sandbox is macOS's own, with no system change).  The settings
page says whether it works here, and why not.
