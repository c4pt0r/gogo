# agents: LLM agents as actors

Three LLM "agents", each a gogo actor, work on one task together. They talk
to each other only through actor messages, and each one calls an
OpenAI-compatible chat completions API (`POST {base}/chat/completions`,
non-streaming) with `gogo/http` and `gogo/json`. The same program runs on
an M5Stack Cardputer (type the task on its keyboard, read the exchange on
its screen), an M5StickS3, and on your computer in `gogo-sim`.

```text
task> Explain in three short points when a microcontroller program should use actors instead of a main loop.
agents> round 1 of 2
researcher> Use actors instead of a main loop when:
researcher> 1. **Multiple independent stateful activities** must react to asynchronous events ...
skeptic> - It omits MCU constraints: RAM/flash, stack, scheduler overhead, ISR latency, and determinism ...
editor> REVISE:
editor> 1. Define "actors" for MCUs (e.g., RTOS tasks or event-driven message-passing components) ...
agents> round 2 of 2
...
final> ...
agents> done: 7 calls, 5187 tokens
```

## The scenario

- The **coordinator** (an actor) gives the task to the **researcher**
  (drafts an answer) and the **skeptic** (lists objections) at the same
  time, then gives the draft and the objections to the **editor**, who
  answers `FINAL: ...` (done) or `REVISE: ...` with notes. The notes go
  back to the researcher, the draft to the skeptic, and the next round
  starts. After the last round without a `FINAL`, the editor is asked once
  more for a final answer.
- **Concurrency.** Each request to an agent is an `actor.Call` made by a
  short-lived *waiter* actor, so the researcher's and the skeptic's calls,
  and their HTTP requests, are in flight together. The coordinator
  meanwhile watches its agents.
- **State in the actor.** Each agent keeps its own conversation (its
  prompts and replies) and sends it with each request, so it remembers
  its earlier draft. Nobody else can touch it. It is cut, oldest turns
  first, to `agents.history` bytes.
- **Supervision.** The coordinator spawns each agent with the memory it
  needs (`actor.SpawnOpt`); the agent links itself to the coordinator,
  which traps exits. An agent that gets a reply breaking the API's
  contract (status 200 with a body that is not JSON or has no
  `choices[0].message`) crashes on purpose, `actor.Fail(errors.BadFormat)`
  (reason 90); the coordinator gets its `ExitMsg`, restarts it (with an
  empty conversation, at most 3 times) and asks it again, with the draft
  it lost. An API error (401, 429, 500...) or a
  timeout is not a crash: the agent answers with the error, the
  coordinator prints it and carries on with the others (a round without
  any draft stops the run). The links work the other way too: if the
  coordinator crashes, its agents, the gate and the waiters end with it,
  so a crash and a new run on a Cardputer leave nothing behind.
- **Bounds.** At most `agents.rounds` rounds (1 to 5), `max_tokens` per
  reply (`agents.tokens`), a token budget for the run (`agents.budget`,
  from the replies' `usage.total_tokens`), and a timeout per call
  (`agents.timeout`). The run cannot loop forever: at most 3 calls a
  round, plus one.
- **A gate** actor limits how many API calls run at once: one over https
  (a board has one TLS connection at a time), `agents.parallel` over
  http. An agent takes a slot with an `actor.Call` and returns it with a
  message; the gate monitors the holders, so a crashed agent's slot comes
  back by itself.

The agents run on one device. Spreading them over several devices with
`gogo/node` would only add a hub and a shared token: the bottleneck is the
API, not the CPU, so the example stays on one node.

| File | What is in it |
|---|---|
| `main.gg` | settings (config keys and arguments), the memory limits, the key's redaction |
| `coordinator.gg` | the rounds, the waiters, the supervision of the agents |
| `agent.gg` | the roles and an agent's actor: its conversation and one API call per request |
| `llm.gg` | the gate, the chat completions request (`http.DoAuth`, `json.Encode`) and the reply (`json.Parse`, `Get`) |
| `screen.gg` | the network and clock at start, the task editor, the transcript on the screen and the console |

## Settings and the API key

Every setting is a config key (`gogo config set KEY VALUE`); on a
computer, also an argument `KEY=VALUE` after the program, without the
`agents.` prefix.

| Key | Default | |
|---|---|---|
| `agents.key` | | the API key; required by hosted APIs |
| `agents.base` | `https://api.openai.com/v1` | the API's base URL |
| `agents.model` | `gpt-4o-mini` | the model |
| `agents.task` | typed on a Cardputer, else a canned one | the task |
| `agents.rounds` | 2 | rounds at most (1 to 5) |
| `agents.tokens` | 600 | `max_tokens` of each reply |
| `agents.budget` | 20000 | tokens for the whole run |
| `agents.timeout` | 60000 | ms for one API call |
| `agents.parallel` | 3 | calls at once over http (https: 1) |
| `agents.history` | 3000 | bytes of conversation an agent keeps |
| `agents.log` | | `1`: print the transcript to the console too |
| `agents.ntp` | `pool.ntp.org` | the time server (TLS needs the date) |

**The key** is yours: it is never in the source, the image, `gogo.toml` or
any file of the repository. Type it into the board's store, where it
stays (NVS) across reflashing:

```sh
gogo config set agents.key -        # reads the key from standard input
```

Only the coordinator reads it (not the screen actor), the program never
prints it, and errors from the server are shown carefully: a JSON error
message (some quote the key) has every occurrence of the key replaced by
`[redacted]` before it is cut to a line, and a body that is not JSON is
not shown at all, only its size. It is sent only
over https (`http.DoAuth` refuses a token with an `http://` URL), so a
local server on plain http gets no key. Note that `gogo config get
agents.key` shows it, as it does any key of a program's own (only
`wifi.password` and `node.token` are masked).

On a computer, `key=...` as an argument shows in `ps` and in your
shell's history. Prefer the local store, which `gogo-sim` reads
(`$GOGO_CONFIG`, default `~/.gogo/config`, a file only you can read):
`gogo config -local set agents.key -`.

## On a Cardputer (or a StickS3)

Set up Wi-Fi once (book, chapter 11), then the key, and run it:

```sh
gogo config set wifi.ssid <network>
gogo config set wifi.password -
gogo config set agents.key -
gogo run examples/agents                    # gogo.toml: target = "cardputer"
```

The Cardputer asks for the task: type it and press Enter (Enter on an
empty line, or Esc, runs the example task). The exchange scrolls on the
screen, each agent in its colour; Fn+`;` and Fn+`.` (up and down) scroll
back. When it is done, Enter starts a new task. A StickS3 has no keyboard:
it runs `agents.task` (or the example task); button B pages back through
the exchange and button A runs the task again (`gogo run --target sticks3
examples/agents`).

To use another OpenAI-compatible service, set `agents.base` and
`agents.model`, for example a server on your LAN:

```sh
gogo config set agents.base http://192.168.1.20:8000/v1   # plain http: no key is sent
gogo config set agents.model llama-3.1-8b-instruct
```

**Memory.** A board has 160 KB for all actors and 16 KB per actor by
default, so the program raises the limit only where it is needed: each
agent gets room for one reply (`agents.tokens` decides how large it can
be: 4 KB plus 12 bytes a token, 11 KB for 600) plus its conversation
(45.8 KiB for the defaults), the coordinator four replies and 16 KB
(about 60 KiB), the screen 40 KB. `agents.tokens` is at most 1500 on a
board (an agent's limit is then about 67 KiB, the coordinator's 102 KiB).
These are limits, not reservations: what is used is the replies and
conversations of the moment, a few KB each. An https call adds the TLS
connection (about 23 KB, in the request's own actor; on the StickS3 it
comes from PSRAM). Calls over https run one at a time: a board has one TLS
connection, and the handshake (about 2.5 s; 200 to 300 ms of it in one
step, when nothing else runs) is paid by every call.

*Not yet run on a real board:* the Cardputer path (Wi-Fi, the clock, TLS
to api.openai.com, typing the task) has been built for the board and run
in `gogo-sim --board cardputer` against plain http only.

## On your computer

The board simulator runs the same image with a board's limits. Its host
network has TCP only (no DNS or TLS: `docs/known-issues.md`), so on a
computer the example talks to a local OpenAI-compatible server over
plain http, by numeric address: llama.cpp's `llama-server`, oMLX, vLLM,
Ollama (`/v1`)...

```sh
gogo build --target cardputer -o agents.ggb examples/agents
GOGO_NET=host gogo-sim --board cardputer --screen none agents.ggb \
    base=http://127.0.0.1:8000/v1 model=<a model the server has> \
    task="Explain in three points why actors suit microcontrollers."
```

With arguments the program runs once, prints the transcript and ends.
`curl -s http://127.0.0.1:8000/v1/models` lists the server's models.
Without `--screen none`, `gogo-sim` also draws the Cardputer's screen in
the terminal.

A reasoning model (one that returns `reasoning_content`, such as
DeepSeek's) spends part of `max_tokens` thinking: a reply cut there ends
in `[cut at max_tokens]`, and one with no answer left is reported as
`empty reply (finish_reason length: raise agents.tokens)`. Give it
`tokens=1500` or so.

## Tests

`tests/dist/agents_test.go` runs the example against a fake
OpenAI-compatible server in the Go test (no key, no network), with the
host's limits and under `--board cardputer`: a normal two-round run (the
researcher's and the skeptic's calls overlap; each agent remembers its
conversation), a 401 whose message quotes the key (redacted), a hung API
(timeouts reported, the run goes on), a reply without `choices` (the
agent crashes and is restarted), the bounds (rounds, token budget), a
crash of the coordinator (the argument `crash=N`, test only and never
read from the config store: none of its actors may be left) and typing the task. Error bodies that are not
JSON, long messages and short keys are covered too; every test checks
that no 8-byte part of the key shows in the output.
