# pixelgo HTTP API — contract

**Contract version: 2**

This is the written contract for pixelgo's HTTP API: every route, what it
accepts, what it returns, and how large the answer can be. It exists for two
readers:

- **the embedded web UI**, which ships in the same binary and changes with it;
- **pixelgo-ops**, which talks to pixelgo inside a VM and has to decide, for
  every request, whether the route is allowed and whether the response is
  acceptable. Everything coming out of the VM is treated as hostile, so ops
  checks responses against this document rather than trusting them.

The routes are defined once in code, in the table at the end of
`src/web/web_api.c` (see `include/web_api.h`). `tests/t_api_contract.c` checks
that the index below and that table list exactly the same routes, with the same
content type and maximum size, so a route cannot be added, removed or changed
on one side only.

## Rules that apply to every route

- **Exact paths.** A path is served only if it matches a route below exactly.
  Anything else is `404 {"error":"no such route"}`. A path that matches a route
  but with another method is `405 {"error":"method not allowed"}`. There is no
  prefix or substring matching.
- **`{id}`** in a path is one job id: 1 to 31 letters or digits. Generated ids
  are lowercase hex.
- **Query strings** are not part of the path; parameters are listed per route.
- **Request bodies** are JSON, UTF-8, and at most `http_max_body()` bytes:
  64 KB by default, configurable with `PIXELGO_HTTP_MAX_BODY` up to 4 MB
  (`GET /api/limits` reports the value in effect). A larger body is currently
  truncated at the cap, not refused: the route then usually sees invalid JSON
  and answers `400`. Clients should not send more than the cap; a proper `413`
  is a separate change.
- **Errors** are always `application/json; charset=utf-8`, shaped
  `{"error":"<message>"}`, with a 4xx or 5xx status — including on routes whose
  successful response is not JSON. An error body is at most about 1.2 KB and is
  always valid JSON.
- **No redirects, ever.** No route answers with a 3xx status. A client must not
  follow a redirect from this API: a proxy that does (pixelgo-ops, standing
  between a browser on the host and pixelgo inside a VM) would be made to fetch
  whatever URL the guest names, which is an outbound request from the host on
  the guest's behalf. A 3xx is a contract violation and must be refused, not
  passed on.
- **The status codes listed per route are exhaustive**, with one exception
  below. Any other status is a contract violation. Together with the rule above
  this means: 2xx as documented, or 4xx/5xx with a JSON error body, and nothing
  else.
- **403 is answered before routing and applies to every route.** A request
  whose `Host` header does not name this server, or whose `Origin` on a
  state-changing method names someone else, is refused with
  `403 {"error": "..."}` without reaching a handler. It is therefore not
  listed per route. A caller that sets `Host` correctly never sees it; the
  check exists to stop a browser being used by a third-party page to drive
  this API, and to defeat DNS rebinding. Accepted names are `localhost` and
  `127.0.0.1` on the bound port, plus anything in `PIXELGO_ALLOWED_HOSTS`.
- **401 is answered before routing and applies to every route except** `/`,
  `/index.html`, `/healthz` and `/readyz`. Every other request must carry
  `Authorization: Bearer <access code>`, over TCP and over the unix socket
  alike. Without it, or with a wrong one, the answer is `401 {"error": "..."}`
  and nothing was done. The server makes a new code at every start; see
  "The access link" in `DOCS.md`. Like 403, it is not listed per route.
- **Maximum size** is a hard cap on the response body, errors included. The
  server enforces it for every route in one place; a response that would exceed
  it is replaced by `500 {"error":"response exceeds the contract maximum"}`.
  A client may treat anything larger as a protocol violation.

## Index

Status `implemented` means the route exists in this version. `planned` means it
is defined here so both sides can build against it, but is not implemented yet;
a client must not rely on it until its status changes.

<!-- routes:begin -->
| Method | Path | Success content type | Max bytes | Status |
| --- | --- | --- | --- | --- |
| GET | `/` | `text/html; charset=utf-8` | 1048576 | implemented |
| GET | `/index.html` | `text/html; charset=utf-8` | 1048576 | implemented |
| GET | `/api/logs` | `application/json; charset=utf-8` | 131072 | implemented |
| GET | `/healthz` | `application/json; charset=utf-8` | 4096 | implemented |
| GET | `/readyz` | `application/json; charset=utf-8` | 4096 | implemented |
| GET | `/api/workspaces` | `application/json; charset=utf-8` | 16384 | implemented |
| POST | `/api/workspaces` | `application/json; charset=utf-8` | 4096 | implemented |
| GET | `/api/agents` | `application/json; charset=utf-8` | 32768 | implemented |
| POST | `/api/agents` | `application/json; charset=utf-8` | 4096 | implemented |
| POST | `/api/chat` | `application/json; charset=utf-8` | 4096 | implemented |
| GET | `/api/history` | `application/json; charset=utf-8` | 131072 | implemented |
| POST | `/api/history/reset` | `application/json; charset=utf-8` | 4096 | implemented |
| GET | `/api/limits` | `application/json; charset=utf-8` | 4096 | implemented |
| GET | `/api/metrics` | `application/json; charset=utf-8` | 65536 | implemented |
| GET | `/api/flows` | `application/json; charset=utf-8` | 8192 | implemented |
| POST | `/api/flows` | `application/json; charset=utf-8` | 4096 | implemented |
| POST | `/api/flow/diagram` | `application/json; charset=utf-8` | 16384 | implemented |
| POST | `/api/flow/graph` | `application/json; charset=utf-8` | 32768 | implemented |
| POST | `/api/flow/run` | `application/json; charset=utf-8` | 4096 | implemented |
| GET | `/api/jobs` | `application/json; charset=utf-8` | 131072 | implemented |
| GET | `/api/jobs/{id}` | `application/json; charset=utf-8` | 264192 | implemented |
| GET | `/api/jobs/{id}/events` | `application/json; charset=utf-8` | 131072 | implemented |
| GET | `/api/jobs/{id}/data-edit-source` | `text/plain; charset=utf-8` | 4194304 | implemented |
| POST | `/api/jobs/{id}/approve` | `application/json; charset=utf-8` | 4096 | implemented |
| POST | `/api/jobs/{id}/data-edit` | `application/json; charset=utf-8` | 4096 | implemented |
<!-- routes:end -->

Callers: every implemented route is used by the embedded UI, and pixelgo-ops
forwards all of them, since it serves the same UI. The planned routes are for
pixelgo-ops.

## Routes

### `GET /healthz`

Liveness, for `pixelgo-ops status` and for the version check ops performs
before serving its own copy of the UI. No parameters.

Depends on nothing: no state, no filesystem, no locks. A server in trouble has
to be able to answer "are you alive", so anything this route consulted would be
something that could make it lie.

- `200` — `{"status": "ok", "version": string, "contract": number}`, where
  `contract` is this document's contract version.

### `GET /readyz`

Whether the server takes new work. No parameters.

- `200` — `{"ready": boolean, "reason": string}`. `reason` is `""` when ready,
  and otherwise a short fixed phrase saying what is wrong.

Answers `200` in both cases, by design. A draining server is in a correct
state, not an erroring one, and `503` would be the wrong word for it; clients
read the field.

`ready` is false when:

- the server is shutting down and draining running work — but see below,
- the jobs directory is missing or cannot be written to. Every chat and every
  flow run starts by writing a file there, so this is a server that is healthy,
  reachable, and unable to do the only thing it is for. Nothing else reports it.

**A refused connection is the main draining signal, not this route.** Shutdown
closes the listening sockets before it starts draining, so a connection opened
after that point is refused by the kernel and never reaches any route. For a
client, "connection refused" means stopped or draining, and it is unambiguous.
The draining branch here covers the narrower case where the signal reached the
server process before the connection was forked, which is what a terminal
`Ctrl+C` does to the whole process group.

### `GET /api/logs`

The end of `pixelgo.log`, for `pixelgo-ops logs`.

- Query: `lines` (optional, default 200, at most 1000). A value that is not a
  positive integer is a `400` rather than a silent fallback to the default: a
  client that asked for something specific should be told it did not arrive.
- `200` — `{"lines": [string], "truncated": boolean}`, oldest first.

`truncated` is true when what is returned is not the whole tail that was asked
for — because the line count was reached, because the byte budget was, or
because the route read a window of the file rather than all of it.

**There is a byte budget as well as a line count**, and it is the reason this
route cannot fail the way `/api/history` does. The response cap in the table is
enforced for every route by replacing an over-size body with a `500`, and no
line count can keep a response under it: a single logged tool result can be
larger than a thousand ordinary lines. So the budget is in bytes, it is well
under the cap, and reaching it sets `truncated`.

**A single line larger than the budget comes back cut**, from its beginning,
with `truncated` set — not dropped. In a crash that one enormous line is usually
the thing being looked for, and an empty array with a flag would be the least
useful honest answer available. The cut does not split a UTF-8 sequence.

**A server started without `--daemon` writes no log file**: its output went to
the terminal. The route then answers `{"lines": [], "truncated": false}`, which
is the truthful answer — there is no log here — and not an error.

Lines are returned as logged. Stripping control characters is the client's job,
and it is not optional: a log line can carry terminal escape sequences, written
there by an agent's output or by a page it fetched, and printing one to a
terminal unfiltered is how that becomes the agent's problem to exploit. The
server does not strip them because its copy of the record should be the record.

Note that this route makes log content remotely readable, which turns "never log
a secret" from hygiene into a security boundary. The provider key already must
never reach a log line; after this route, that rule is load-bearing.

### `GET /` and `GET /index.html`

The embedded web UI, a single self-contained HTML page. No parameters.

- `200` — the page.

### `GET /api/workspaces`

The workspaces under `workspaces/` that have a `workspace.conf`.

- `200` — array of `{"name": string, "agent_count": number}`.

### `POST /api/workspaces`

Creates a workspace.

- Body: `{"name": string}` (required, non-empty).
- `201` — `{"ok": true}`.
- `400` — missing or invalid name. `500` — could not be created.

### `GET /api/agents`

The agents in a workspace.

- Query: `ws` (required).
- `200` — array of agents. Every agent has `"id": string` and
  `"type": "ai" | "worker"`. An `ai` agent also has `"provider": string`,
  `"model": string`, `"system_prompt": string`, `"tools": [string]`,
  `"allowlist": [string]` (commands `run_command` may run),
  `"fetch_hosts": [string]` (hosts `fetch` may read; empty = any public host),
  `"send_hosts": [string]` (hosts `send` may send to; empty = nowhere) and
  `"approval": [string]` (tools that ask before running). With an iteration
  limit of its own it also has `"max_iterations": number`, and with a budget of
  its own `"budget_micro_usd": number` (0 = explicitly no limit). A `worker` agent has
  `"command": string`.
- `400` — missing `ws`. `404` — no such workspace.

### `POST /api/agents`

Creates an agent in a workspace.

- Body: `{"ws": string, "id": string, "type": "ai" | "worker", ...}`.
  For `ai`: `provider` and `model` (required), `system_prompt`, `tools`,
  `allowlist`, `fetch_hosts`, `approval` (optional; arrays of strings).
  `fetch_hosts` takes at most 16 plain host names; anything else in it is `400`,
  because an empty list means any public host. `send_hosts` (optional) takes at
  most 16 entries, `host` or `host:port`. An agent with the `send` tool gets
  `send` added to its `approval` unless the body has `"send_unattended": true`.
  `max_iterations` (optional,
  number, 1 to 500) is this agent's own limit; without it the common one
  applies. `budget` (optional, string like `"0.05"`, `"5c"` or `"off"`) is what
  one run of this agent may cost. For `worker`:
  `command` (required).
- `201` — `{"ok": true}`.
- `400` — invalid body or fields. `404` — no such workspace. `500` — could not
  be saved.

### `POST /api/chat`

Sends a message to an agent. The reply is produced by a background job.

- Body: `{"ws": string, "agent": string, "message": string}` (all required).
- `202` — `{"ok": true, "job_id": string}`. Poll `GET /api/jobs/{id}`.
- `400` — missing fields, or the agent is not an `ai` agent. `404` — no such
  workspace or agent. `500` — the job could not be started.

### `GET /api/history`

An agent's saved conversation history — the chat it has with a person, which
is a different conversation from the ones it holds inside a graph run.

An agent can have several conversations at once: its chat (`_history.json`) and
one per graph run it is taking part in (`_history-<run_id>.json`). This route
returns the chat. A run's conversation belongs to that run, is deleted when the
graph finishes successfully, and is kept when a node failed so there is
something to read afterwards.

- Query: `ws`, `agent` (both required).
- `200` — array of messages in the provider-neutral format used internally.
  If the history does not fit the maximum size, `[]`.
- `400` — missing parameters. `404` — no such workspace or agent.

### `POST /api/history/reset`

Clears an agent's chat history. A graph run's conversation is not reachable
from here and is not affected.

- Body: `{"ws": string, "agent": string}` (both required).
- `200` — `{"ok": true}`.
- `400` — missing fields. `404` — no such workspace or agent.

### `GET /api/limits`

Limits in effect for this server.

- `200` — `{"http_max_body": number}`: the effective request body cap, in bytes.

### `GET /api/metrics`

Counters, as numbers, for something that polls while nobody is watching. A run
that has gone wrong looks from outside exactly like one that has not; this is
where the difference is readable. The same facts are in the log as sentences,
and a watcher that had to grep them would break the first time somebody
reworded a message.

Monotonic since the server started. Two reads and a subtraction give a rate —
there is no history here, by design.

- `200` — an object:
  - `enabled` (boolean) — **read this first.** `false` means every number
    below is a zero that was never counted, which is not the same as a zero
    that was. It is `false` when the shared counters could not be mapped, or
    when something other than `serve` answered.
  - `started_unix` (number), `uptime_seconds` (number) — when counting began.
  - `totals` — `tool_calls`, `tool_errors`, `sandbox_refusals`,
    `repeated_calls`, all numbers, for the whole server:
    - `tool_calls` — every call that reached the dispatcher. On its own it says
      nothing; it is the denominator for the rest.
    - `tool_errors` — of those, the ones that came back as a failure. The same
      tool failing twenty times is a run that is not progressing.
    - `sandbox_refusals` — a path that resolved outside the agent's sandbox.
      Counted at each refusal, including a directory component refused while
      creating a path.
    - `repeated_calls` — the same tool with the same input, seen again within
      the last 16 calls of that agent. This is what a loop looks like in
      numbers.
    - `tool_ms` — wall time spent inside tool calls, in milliseconds. Not the
      run's duration: an agent waiting on the provider, or on somebody to
      approve something, is not counted. This is time spent doing, and
      comparing it against how long a run has actually taken is how a slow
      tool is told apart from a slow model.
    - `approval_waits` — times an agent stopped to ask a person.
    - `approvals_denied` — of those, the ones that came back refused. This
      includes the case where there was nobody to ask: an agent configured to
      need approval is denied rather than let through when neither the browser
      nor a terminal is available. Correct, and otherwise invisible.
    - `approval_wait_ms` — wall time spent waiting for answers. An agent
      blocked on a decision nobody is making looks, from outside, exactly like
      an agent doing slow work: no errors, no refusals, and the clock running.
      These three are what tell the two apart.
  - `agents_dropped` (number) — agents that asked for a per-agent slot and did
    not get one. Their calls are in `totals`. A breakdown that does not add up
    says so here rather than looking like a counting error.
  - `agent_slots` (number) — how many agents are tracked separately.
  - `agents` — array, at most `agent_slots` long: `id` (string) plus
    `tool_calls`, `tool_errors`, `sandbox_refusals`, `repeated_calls`,
    `tool_ms`, `approval_waits`, `approvals_denied` and `approval_wait_ms`
    for that agent.
  - `tools_dropped` (number) — tools that asked for a slot and did not get one,
    same meaning as `agents_dropped`.
  - `tool_slots` (number) — how many tools are tracked separately.
  - `tools` — array, at most `tool_slots` long. The same calls as `agents`,
    counted by tool instead: `name` (string), `calls`, `errors`, `tool_ms`.
    The two breakdowns answer different questions — `agents` says which part of
    a graph is in trouble, `tools` says what kind. Twenty `run_command` errors
    is a build that will not build; twenty `read_file` errors is an agent
    looking for something that is not there.
  - `usage` — tokens and cost, or `null`. See below.

The response size cannot grow with how much work has happened, which is why
`agents_dropped` and `tools_dropped` exist. `totals` may read slightly ahead of
the sum of `agents` in a snapshot taken while work is happening: the totals are
read first, so the breakdown lags and never exceeds.

Not thresholds and not alerting. What counts as abnormal is a judgement, and it
belongs to whatever polls this.

#### `usage`: tokens and cost

These are keyed differently from everything above. The counters live in shared
memory and are keyed by agent id; usage is written to `<agent_dir>/_usage.json`
and is keyed by workspace *and* agent. Two workspaces may hold agents with the
same id, and the counters cannot tell them apart, so presenting the two as one
list would mean inventing a join that does not exist.

So usage is reported only when the caller names a workspace:

- `GET /api/metrics` — `usage` is `null`. Not absent and not empty: "you did
  not ask" and "there is none" are different answers, and a watcher polling a
  rising bill needs to know which one it got.
- `GET /api/metrics?ws=<name>` — `usage` is an object:
  - `workspace` (string) — the workspace named.
  - `error` (string) — present **instead of** the fields below when there is no
    such workspace. The counters above are still valid in that case, so the
    route answers `200` and says so in the field rather than failing.
  - `agents_reporting` (number) — how many agents had a `_usage.json`.
  - `agents_in_workspace` (number) — how many agents the workspace has. An
    agent that has not run yet has no file and is skipped, so these two differ
    and the difference is meaningful: it is the count of agents that have not
    run, which is not the same as agents that ran and cost nothing.
  - `totals` — `input_tokens`, `output_tokens`, `cache_write_tokens`,
    `cache_read_tokens`, `cost_micro_usd`, summed over the agents reporting.
  - `agents` — array: `id`, `provider`, `model`, `visits`, and the same five
    numbers for that agent.

The numbers cover each agent's **last run**. In a graph that is every visit made
to the agent in that run, added up, and `visits` says how many there were. When a
graph starts, the usage of all its nodes is cleared, so a node the run never
reaches is not reported with an older cost.

Cost is in micro-dollars (1 USD = 1,000,000), as integers, because summing
floating-point cents across a graph loses money that then has to be explained.

Cache tokens are **not** included in `input_tokens`: providers report and price
them separately, so folding them in would misprice every cached request.

Usage comes from disk, written at the end of each agent's loop. It therefore
lags the counters above, which are updated as calls happen. Within a run, a
tool call appears in `totals` before its tokens appear in `usage`.

### `GET /api/flows`

The `.flow` files under `demo/` and `examples/`.

- `200` — array of relative paths (strings).

### `POST /api/flows`

Saves a graph. A plain `name` is written as `demo/<name>.flow`; a name with a
`/` is used as a path, and must be under `demo/` or `examples/` (no `..`).
`.flow` is appended when missing. The content is parsed before it is written,
so a broken graph never replaces a working one.

- Body: `{"name": string, "content": string}` (both required).
- `200` — `{"saved": string}`, the path written.
- `400` — missing fields, invalid name or path, or invalid graph. `500` — could
  not be written.

### `POST /api/flow/diagram`

A graph rendered as Mermaid text.

- Body: `{"flow": string}`, a path under `demo/` or `examples/` (no `..`).
- `200` — `{"mermaid": string}`.
- `400` — missing or invalid path, or the graph cannot be loaded. `500` —
  rendering failed.

### `POST /api/flow/graph`

A graph's structure, for drawing it.

- Body: `{"flow": string}`, as above.
- `200` — `{"entry": string, "nodes": [string],
  "edges": [{"from": string, "to": string, "condition": string}]}`.
- `400` — missing or invalid path, or the graph cannot be loaded.

### `POST /api/flow/run`

Runs a graph in a workspace, as a background job.

- Body: `{"ws": string, "flow": string, "task": string, "budget": string}`;
  `ws` and `flow` required. `budget` is what the whole run may cost, written as
  for an agent.
- `202` — `{"ok": true, "job_id": string}`.
- `400` — invalid body, path or graph, or the graph does not validate against
  the workspace. `404` — no such workspace. `500` — the job could not be
  started.

### `GET /api/jobs`

What ran and how it ended, without knowing any id: the jobs on disk, newest
first, and a summary. Jobs are the runs started through this API (so also from
the page), not those started with `pixelgo flow run`. A record is kept for 14
days.

- Query, all optional: `since` (unix time in seconds) leaves out what started
  earlier; `kind` (`chat` or `flow`); `limit` (1 to 100, default 50) and
  `before` (the `next` of the previous page) for the pages.
- `200` — `{"jobs": [object], "next": string, "summary": object}`.
  - A job: `id`, `kind`, `status`, `reason`, `error`, `ws`, `name` (the graph, or
    the agent of a chat), `task` (the beginning of what was asked; all strings),
    `started_ms` and `ended_ms` (unix time in milliseconds; 0 while it runs) and
    `cost_micro_usd` (numbers; 0 while it runs).
  - `status` is `running`, `done`, `stopped` or `failed`. **Stopped** means a
    limit was reached or the server was stopped: the job did what it was told.
    **Failed** means something went wrong.
  - `reason` is one word for a program: `budget`, `iterations`, `steps`, `time` or
    `shutdown` when stopped; `output_limit` or `error` when failed; otherwise `""`.
    `error` says the same to a person, with the agent and the numbers.
  - `next` is `""` on the last page. A page can have fewer jobs than `limit`,
    because it ends before the answer would exceed its maximum.
  - `summary`: `running`, `done`, `stopped`, `failed` (how many) and
    `total_cost_micro_usd` (numbers). It covers every job that matches `since` and
    `kind`, not only this page.
- `400` — an invalid parameter.

### `GET /api/jobs/{id}`

A job's state.

- `200` — `{"id": string, "kind": "chat" | "flow",
  "status": "running" | "done" | "failed", ...}`. When `done`: a `chat` job has
  `"reply": string`; a `flow` job has `"outputs": [...]` (one entry per node,
  with `output`, `output_bytes`, `output_cut`, `visits` and the cost of all its
  visits together) and the totals `total_input_tokens`, `total_output_tokens`,
  `total_cache_write_tokens`, `total_cache_read_tokens`,
  `total_cost_micro_usd`, `total_cost_no_cache_micro_usd` (numbers). When
  `failed`: `"error": string`; a `flow` job then has the same `outputs` and
  totals, for what ran until the failure, and an entry has `"error": string`
  when its agent said why it has no answer. It also has `"reason": string`, as in
  `GET /api/jobs`. A job that was stopped rather than failed has the status
  `failed` here, so a client that waits for the end does not miss it, and
  `"stopped": true`; so has the entry of the agent that was stopped. `output` is the node's whole text. If the texts
  of all nodes together do not fit in the response, the longest are shortened;
  `output_cut` is then `true` and `output_bytes` is the size of the whole.
- `400` — invalid id. `404` — no such job.

### `GET /api/jobs/{id}/events`

A batch of a job's live events, from its journal.

- Query: `from` (optional, default 0): index of the first event wanted.
- `200` — `{"events": [object], "next": number}`. Ask again with
  `from=next`. A batch is capped in count and size; an empty batch with the
  same `next` means nothing new yet. The event objects are those written by
  `events.c` (see `include/events.h`).
- `400` — invalid id.

### `GET /api/jobs/{id}/data-edit-source`

The text of a pending editable-approval request, for the data-edit dialog.

- `200` — `text/plain; charset=utf-8`, the text exactly as the agent sent it,
  at most 4194304 bytes (4 MB, the same ceiling as a request body, since the
  edited text has to come back through `POST .../data-edit`).
- `404` — no pending request. `400` — invalid id. `500` — the text cannot be
  read, or is larger than the maximum (the message says so).
- Clients must display this text as text, never interpret it as HTML.

### `POST /api/jobs/{id}/approve`

The human's decision for a pending tool approval.

- Body: `{"allow": boolean}`. Anything other than `true` denies.
- `200` — `{"allowed": boolean}`, the decision recorded.
- `400` — invalid id or body. `500` — the decision could not be recorded.

### `POST /api/jobs/{id}/data-edit`

The human's decision for a pending editable-approval request.

- Body: `{"allow": true, "text": string}` approves with the edited text;
  `{"allow": true}` without `text` approves unchanged; `{"allow": false}`
  denies.
- `200` — `{"allowed": boolean}`.
- `400` — invalid id or body. `500` — the decision could not be recorded.

