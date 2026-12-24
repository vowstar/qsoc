= Configuration Overview
<config-overview>
Configuration comes from layered `qsoc.yml` files and a short list of
environment variables. This chapter lists the layers, the keys, and what
each key does.

== Configuration Files
<config-files>
QSoC resolves configuration, skills, and memory across four layered roots.
User-level and project-level roots are identical on all platforms; only the
system-level root follows platform conventions.

#figure(
  align(center)[#table(
    columns: (0.3fr, 1fr),
    align: (auto, left),
    table.header([Layer], [Root (all platforms)]),
    table.hline(),
    [Env], [`$QSOC_HOME` (when set)],
    [Project], [`<projectPath>/.qsoc`],
    [User], [`~/.config/qsoc`],
    [System], [platform-specific, see @config-files],
  )],
  caption: [RESOURCE ROOTS PER LAYER],
  kind: table,
)

#figure(
  align(center)[#table(
    columns: (0.3fr, 1fr),
    align: (auto, left),
    table.header([Platform], [System root]),
    table.hline(),
    [Linux], [`/etc/qsoc`],
    [macOS], [`/Library/Application Support/qsoc`],
    [Windows], [`%PROGRAMDATA%\qsoc`],
  )],
  caption: [SYSTEM ROOT BY PLATFORM],
  kind: table,
)

Config files live at `<root>/qsoc.yml` in every layer, except the project
layer which uses the legacy `<projectPath>/.qsoc.yml` filename. Skills live
at `<root>/skills/` in every layer. Memory lives at `<root>/memory/` in the
project and user layers only.

`$XDG_CONFIG_HOME` is honored on every platform: if set, the user root
becomes `$XDG_CONFIG_HOME/qsoc` instead of `~/.config/qsoc`. The user root
also holds the prompt history (`history.jsonl`), the user host catalog
(`host.yml`), and user sub-agent definitions (`agents/`).

State that is not configuration lives in the user data root: `qsoc` under
the platform data directory, which is `~/.local/share/qsoc` on Linux
(`$XDG_DATA_HOME/qsoc` when set), `~/Library/Application Support/qsoc` on
macOS, and `%LOCALAPPDATA%\qsoc` on Windows. It holds remembered remote
workspaces (`host-bindings/`), sub-agent tool output (`tool-artifacts/`),
and recovery claims (`recovery-claims/`).

Releases up to 2.15.0 kept these files in directories named `QSoC`, such as
`~/.config/QSoC` and `~/.local/share/QSoC` on Linux. QSoC moves them to the
roots above on start when the new location does not have them yet.

Same-name skills in higher layers shadow lower ones. Listings and
`skill_find` with the default `scope: "all"` show the effective (unshadowed)
set; pass `scope: "system"` / `"user"` / `"project"` to inspect a specific
layer for debugging.

== Configuration Priority
<config-priority>
QSoC applies configuration settings in the following order of precedence (highest to lowest):

#figure(
  align(center)[#table(
    columns: (0.3fr, 1fr),
    align: (auto, left),
    table.header([Priority], [Source]),
    table.hline(),
    [1 (Highest)], [Environment variables, see @config-env],
    [2], [Project-level configuration (`.qsoc.yml` in project directory)],
    [3], [Environment root (`$QSOC_HOME/qsoc.yml` when set)],
    [4], [User-level configuration (`~/.config/qsoc/qsoc.yml`)],
    [5 (Lowest)], [System-level configuration (platform-specific)],
  )],
  caption: [CONFIGURATION PRIORITY ORDER],
  kind: table,
)

=== Environment Variables
<config-env>
Only the names below are read. `QSOC_*` is not a general mapping onto
configuration keys, so an invented name such as `QSOC_AGENT_EFFORT` is ignored.

#figure(
  align(center)[#table(
    columns: (0.75fr, 1fr),
    align: (auto, left),
    table.header([Variable], [Sets],),
    table.hline(),
    [`QSOC_HOME`], [Environment root searched for `qsoc.yml` and skills],
    [`QSOC_LLM_MODEL`], [`llm.model`],
    [`QSOC_AGENT_TEMPERATURE`], [`agent.temperature`],
    [`QSOC_AGENT_MAX_TOKENS`], [`agent.max_tokens`],
    [`QSOC_AGENT_SYSTEM_PROMPT`], [`agent.system_prompt`],
    [`QSOC_AGENT_AUTO_LOAD_MEMORY`], [`agent.auto_load_memory`],
    [`QSOC_AGENT_MEMORY_MAX_CHARS`], [`agent.memory_max_chars`],
    [`QSOC_WEB_SEARCH_API_URL`], [`web.search_api_url`],
    [`QSOC_WEB_SEARCH_API_KEY`], [`web.search_api_key`],
    [`QSOC_SKILLS_PATH`], [Extra skill search roots],
    [`QSOC_MAX_CONCURRENT_SUBAGENTS`], [Sub-agent concurrency ceiling],
    [`QSOC_AUTO_BACKGROUND_MS`], [`agent.auto_background_ms`: delay before a foreground sub-agent moves to the background],
    [`QSOC_NO_IMAGE_GRAPHICS`], [Shows only metadata text for images when set to any non-empty value],
    [`QSOC_NO_TABLE_CHARTS`], [Stops charts under numeric tables when set to any value],
    [`QSOC_IMAGE_PROTOCOL`], [Selects the image preview: `kitty`, `iterm2`, `sixel`, `cells`, or `none`],
    [`XDG_CONFIG_HOME`], [Moves the user configuration root off `~/.config`],
    [`XDG_DATA_HOME`], [Moves the user data root off `~/.local/share` on Linux],
  )],
  caption: [ENVIRONMENT VARIABLES],
  kind: table,
)

== LLM Configuration
<llm-config>
Each model is an entry under `llm.models` and selects a wire protocol with its `api` field. QSoC supports Chat Completions, Responses and Anthropic Messages.
`llm.model` names the entry in use, and `/model` switches between entries
and writes the choice back.

Each entry needs a unique key. The menu shows `name` and adds the key
only when names are identical. Without a name, it shows the key.
`/model` accepts an exact key or a unique full name, including spaces.
An exact key takes precedence. The server receives `model`, which
defaults to the key.
For two providers serving the same model, use different keys and set
`model` to the same value in both entries. QSoC reports repeated keys
and excludes those entries from the menu and sub-agent dispatch.

=== Configuration Options
<llm-options>
#figure(
  align(center)[#table(
    columns: (0.55fr, 1fr),
    align: (auto, left),
    table.header([Option], [Description]),
    table.hline(),
    [llm.model], [Key of the `llm.models` entry to use],
    [llm.models], [Per-model entries, see @llm-models-registry],
    [llm.vision_model],
    [`llm.models` key that describes images for a model without image input
     (empty = no description)],
    [llm.cost_input_per_mtok],
    [Input price per million tokens (used by `/cost`)],
    [llm.cost_output_per_mtok],
    [Output price per million tokens (used by `/cost`)],
    [llm.cost_currency], [Currency label for cost display (default: USD)],
  )],
  caption: [LLM CONFIGURATION OPTIONS],
  kind: table,
)

=== Compatible Protocol Endpoints

A provider can expose more than one API protocol. Configure each endpoint as a separate entry, using the same wire model when comparing protocols. Select the entry with `/model`.

DeepSeek supports function calls over Chat Completions and also exposes Responses and Messages endpoints. The Messages URL below is the complete HTTP endpoint, including `/v1/messages`.

```yaml
llm:
  model: deepseek-chat
  models:
    deepseek-chat:
      model: deepseek-v4-pro
      api: openai-chat
      url: https://api.deepseek.com/chat/completions
      key: YOUR_API_KEY
      reasoning: true
      effort: high
    deepseek-messages:
      model: deepseek-v4-pro
      api: anthropic-messages
      url: https://api.deepseek.com/anthropic/v1/messages
      key: YOUR_API_KEY
      reasoning: true
      effort: high
```

Use a DeepSeek API key in both entries. Image and tool features follow the selected model and endpoint. Check the provider's #link("https://api-docs.deepseek.com/guides/anthropic_api/")[compatibility reference].

=== Per-Model Fields
<llm-models-registry>
Every key under an entry is optional except `url`.
The URL must be an absolute HTTP or HTTPS endpoint. `timeout` and
`context` must be positive. `max_output_tokens` must be zero or positive.
Invalid entries are skipped with the entry name and invalid field in the warning.
If `llm.model` names an unavailable entry, select a valid entry with `/model`.
qsoc leaves requests disabled until then.

#figure(
  align(center)[#table(
    columns: (0.65fr, 1fr),
    align: (auto, left),
    table.header([Field], [Description]),
    table.hline(),
    [`name`], [Label shown in pickers; defaults to the key],
    [`model`], [Name sent in the request body; defaults to the key],
    [`url`],
    [Endpoint URL of the selected `api` (required). Cloud providers
     publish theirs; Ollama serves
     `http://localhost:11434/v1/chat/completions`],
    [`api`],
    [Wire protocol. Choose `openai-chat` (default), `openai-responses` (@llm-responses) or `anthropic-messages` (@llm-anthropic)],
    [`key`], [API key; empty for keyless local services],
    [`auth_header`],
    [Auth header name. Empty or `Authorization` sends
    `Bearer <key>` (default). Any other value sends the bare key
    under that header],
    [`timeout`], [Request timeout in milliseconds],
    [`context`], [Context window in tokens],
    [`response_limits`],
    [Local response ceilings: `bytes` (67108864), `event_bytes` (8388608),
     `argument_bytes` (4194304), `tool_calls` (1024), `json_depth` (64).
     Values must be positive. Event and argument limits cannot exceed bytes.
     Maximum bytes is 536870912, calls 65536, and depth 256.
     An exceeded limit ends the request before tools run],
    [`max_output_tokens`],
    [Reply cap for text and chat requests; `0` defers to the backend (`anthropic-messages`: see
     @llm-anthropic)],
    [`effort`],
    [Default effort when this entry is selected. Empty or `off` omits
     the effort parameter],
    [`effort_levels`],
    [Optional ordered list of accepted effort values. Drives the menu,
     completion, and request validation. The default must be in this list],
    [`reasoning`],
    [`false` marks a model without reasoning: no effort is sent, whatever
     `effort` or `/effort` says. Default `true`],
    [`raw_reasoning`],
    [Set `true` for an `openai-chat` endpoint that sends raw reasoning
     deltas. QSoC checks those deltas for long exact repetitions. Default
     `false`],
    [`chat_template_kwargs`],
    [Map sent unchanged as `chat_template_kwargs` in every `openai-chat`
     request to this entry. Servers that render a chat template (vLLM,
     SGLang) pass it to the template. Absent by default],
    [`tokenizer`],
    [How prompt tokens are counted between responses: `auto` (default),
     `o200k`, `bytes` or a count endpoint URL, see @llm-token-counting],
    [`modalities.image`], [`true` opts the model into image input],
    [`modalities.image_max_tokens`],
    [Reject the image when the client-side estimate exceeds this],
    [`modalities.image_max_dimension`],
    [Resize short edge to this many pixels before encoding],
    [`modalities.image_max_bytes`],
    [On-wire byte cap; `0` means no byte limit],
    [`modalities.image_provider_hint`],
    [Token-cost formula hint; it does not change the wire payload],
  )],
  caption: [PER-MODEL CONFIGURATION FIELDS],
  kind: table,
)

```yaml
llm:
  model: pro
  models:
    pro:
      name: Pro (thinking)
      model: vendor-pro-2026
      url: https://api.example.com/v1/chat/completions
      key: sk-xxx
      timeout: 180000
      context: 131072
      max_output_tokens: 32768
      effort: high
      effort_levels: [low, high, max]
    omni:
      name: Omni
      model: vendor-omni-2026
      url: https://api.example.com/v1/chat/completions
      key: sk-xxx
      auth_header: api-key
      context: 1048576
      modalities:
        image: true
        image_max_tokens: 4000
    omni-lab:
      name: Omni (lab server)
      model: vendor-omni-2026
      url: http://gpu-box.lab:8000/v1/chat/completions
      context: 1048576
      modalities:
        image: true
      chat_template_kwargs:
        clear_thinking: false
```

`omni` and `omni-lab` are the same served model on two servers; `/model`
picks the server, the request body carries `vendor-omni-2026` either way.
Only `omni-lab` requests carry `chat_template_kwargs`. Which keys a template
reads depends on the model; `clear_thinking: false`, for example, asks some
thinking templates to keep earlier reasoning in the prompt.

=== OpenAI Responses API
<llm-responses>
Use `api: openai-responses` with the full Responses endpoint. GPT-6.2 Astra and Sol require this protocol for function calls. QSoC runs its registered tools and sends each result with its call ID.

```yaml
llm:
  models:
    gpt-6.2-astra:
      api: openai-responses
      url: https://api.openai.com/v1/responses
      key: ""
      effort: medium
      context: 1050000
      modalities:
        image: true
```

Set `key` to your project API key. Reasoning models omit `temperature` and send the selected effort in `reasoning.effort`. QSoC sends `store: false` and keeps the conversation in its local session. For the same endpoint and model it replays the output items in order, including encrypted reasoning and message phases. A tool call runs only after the response completes and its arguments pass validation.

See the #link("https://developers.openai.com/api/docs/guides/migrate-to-responses")[OpenAI migration guide] and the #link("https://api-docs.deepseek.com/guides/responses_api/")[DeepSeek protocol compatibility table].

=== Anthropic Messages API
<llm-anthropic>
`api: anthropic-messages` sends requests to a Messages endpoint, such as
the Anthropic API or a vLLM or SGLang server. `url` is the full
`/v1/messages` URL. Sessions, compaction and tools work as with
`openai-chat`.

#figure(
  align(center)[#table(
    columns: (0.55fr, 1fr),
    align: (auto, left),
    table.header([Item], [Behavior]),
    table.hline(),
    [Headers],
    [`anthropic-version: 2023-06-01` on every request. The default is
     `Authorization: Bearer`. Set `auth_header: x-api-key` to send the
     raw key in that header],
    [`max_tokens`],
    [`max_output_tokens` when set. Otherwise the context window minus
     the request size, counted as one token per byte of the request body
     and `image_max_tokens` per image, and at least 1024. Servers with a
     lower output limit, such as the Anthropic API, need
     `max_output_tokens`],
    [Effort],
    [With an effort: `thinking: {type: adaptive}` and
     `output_config.effort` set to the effort, and no `temperature`.
     Without an effort: no thinking fields, and `temperature`],
    [Thinking],
    [Shown as reasoning and stored with its signature. Signed and
     redacted thinking is sent back unchanged in later requests.
     With adaptive thinking on the Anthropic API for Claude 5.5, the
     server skips blocks whose original conversation prefix has changed],
    [Prompt cache],
    [`cache_control` breakpoints on the last system block and on the
     last block of the last message],
    [JSON replies],
    [A system instruction asks for one JSON object; the API has no
     JSON mode],
    [Images],
    [Sent as `base64` image sources],
  )],
  caption: [ANTHROPIC MESSAGES API],
  kind: table,
)

Tool parameters must use an object schema without top-level `oneOf`, `allOf`,
or `anyOf`. Nested alternatives are preserved. An incompatible tool reports
its name before chat or token-count requests are sent. Use `catalog` tool
presentation when an external tool cannot provide a compatible schema.

For the Anthropic API, use a key scoped to the intended workspace.
QSoC has no configuration field for the `anthropic-workspace-id` header
required by unscoped keys. See the
#link("https://platform.claude.com/docs/en/manage-claude/authentication#select-a-workspace")[workspace authentication documentation].

```yaml
llm:
  models:
    lab-messages:
      name: Lab server (Messages API)
      model: vendor-omni-2026
      url: http://gpu-box.lab:8000/v1/messages
      api: anthropic-messages
      context: 1048576
      effort: high
    claude:
      model: claude-model-id
      url: https://api.anthropic.com/v1/messages
      api: anthropic-messages
      key: sk-xxx
      auth_header: x-api-key
      context: 200000
      max_output_tokens: 64000
```

`effort_levels` describes the model at this endpoint. QSoC does not infer
levels from the model name or query the provider for them. Values are sent
unchanged after whitespace and case normalization. Empty lists, duplicates,
and defaults outside the list make the entry unavailable. A model with
`reasoning: false` can declare only `[off]`.

Without `effort_levels`, request values remain unrestricted. The menu
offers `off`, `low`, `medium`, and `high`, plus the configured default if
it is another value. With a list, unsupported efforts fail before a network
request, including background work and token counting.

Requests without an explicit effort use the model's `effort` default.
An explicitly empty effort omits the parameter instead.

Use `off` only to omit the effort parameter. It does not force the provider
to disable thinking. Omit `off` from the list when that choice is not valid
for the model. The existing `api` field selects the request encoding.

=== Token Counting
<llm-token-counting>
After each response qsoc uses the input token count the server reports.
Content added after that response is counted locally. The status bar and
`/context` show `≈` before a number that includes locally counted tokens.

#figure(
  align(center)[#table(
    columns: (0.3fr, 1fr),
    align: (auto, left),
    table.header([`tokenizer`], [Local count]),
    table.hline(),
    [`auto`],
    [The o200k tokenizer (default). With `api: anthropic-messages`, also
     the `count_tokens` endpoint at `url` + `/count_tokens`. With `api: openai-responses`, the endpoint at `url` + `/input_tokens`],
    [`o200k`], [The o200k tokenizer],
    [`bytes`], [One token per four UTF-8 bytes],
    [URL], [The o200k tokenizer, plus the count endpoint at that URL],
  )],
  caption: [TOKENIZER VALUES],
  kind: table,
)

An invalid value prints a warning and uses `auto`. Compaction thresholds
allow a margin for locally counted tokens, so compaction can start before
the status bar reaches the threshold.

A URL value names a count endpoint for the same served model: a vLLM or
SGLang `/tokenize` endpoint, or a Messages `count_tokens` endpoint with
`api: anthropic-messages`, or a Responses `input_tokens` endpoint with `api: openai-responses`. qsoc asks a count endpoint only when the local
count cannot tell whether a threshold is crossed. The request carries the
same model, messages and tools as the chat request, and on the Messages API
also its system prompt and thinking settings. If the endpoint fails, or its count disagrees with the
usage the server then reports, qsoc prints one line and counts locally
until `/model` selects a model again. The API key is sent only when the
URL has the same scheme, host and port as `url`.

```yaml
llm:
  models:
    omni-lab:
      url: http://gpu-box.lab:8000/v1/chat/completions
      tokenizer: http://gpu-box.lab:8000/tokenize
```

Earlier versions estimated tokens from character counts. Set
`tokenizer: bytes` to keep a rough estimate of that kind.

== LSP Configuration
<lsp-config>
`lsp.servers` registers external language servers for the agent's `lsp` tool
(@agent-lsp). Each entry needs `command` and `extensions`; `args` is optional.
An entry replaces the built-in slang backend for the extensions it lists.

```yaml
lsp:
  servers:
    verible:
      command: verible-verilog-ls
      args: []
      extensions: [".v", ".sv"]
```

== Network Proxy Configuration
<proxy-config>
QSoC resolves the proxy used for every HTTP-based subsystem (LLM
endpoints, MCP HTTP transports, web tools) in three tiers, highest
priority first:

+ *Per-target spec* attached to a single endpoint or server, e.g. an
  MCP server's `proxy:` field.
+ *qsoc-wide* `proxy:` block at the top of the loaded config (the
  block below).
+ *System / environment* fallback, picked up via `libproxy` and the
  `http_proxy` / `https_proxy` env vars.

The qsoc-wide block accepts the legacy nested form:

#figure(
  align(center)[#table(
    columns: (0.3fr, 1fr),
    align: (auto, left),
    table.header([Option], [Description]),
    table.hline(),
    [proxy.type], [Proxy type: `system`, `none`, `http`, `socks5`],
    [proxy.host], [Proxy server hostname or IP address],
    [proxy.port], [Proxy server port number],
    [proxy.user], [Username for proxy authentication (optional)],
    [proxy.password], [Password for proxy authentication (optional)],
  )],
  caption: [QSOC-WIDE PROXY OPTIONS],
  kind: table,
)

```yaml
proxy:
  type: http
  host: 127.0.0.1
  port: 7890
```

Per-target specs use a flat string instead, accepted at the LLM
endpoint level and at every MCP server entry. The same vocabulary
applies in both places:

#figure(
  align(center)[#table(
    columns: (0.4fr, 1fr),
    align: (auto, left),
    table.header([Value], [Effect]),
    table.hline(),
    [empty / `system` / `default`], [Inherit the qsoc-wide tier (then
       system if that is also empty).],
    [`none` / `off` / `direct`], [Bypass every proxy, connect directly.],
    [`http://[user:pass@]host:port`], [Explicit HTTP proxy.],
    [`socks5://[user:pass@]host:port`], [Explicit SOCKS5 proxy.],
  )],
  caption: [PER-TARGET PROXY VALUES],
  kind: table,
)

Each `llm.models.<id>.proxy` overrides the top-level proxy for that
model's requests, including streaming, background requests, and token
counting. Switching models or cloning a service preserves this choice.
An explicit proxy connection failure fails the request without a direct
connection fallback.
Invalid proxy settings reject the request before any connection is opened.
They never fall back to the system proxy or a direct connection. This also
applies to MCP HTTP servers and web tools. Unsupported schemes, missing hosts,
invalid ports, URL paths other than `/`, queries, and fragments are rejected.
Use `http://` or `socks5://` for proxy URLs. HTTPS destinations use an HTTP
proxy's CONNECT tunnel; `https://` is not a supported proxy URL scheme.
Omitted ports default to 8080 for HTTP and 1080 for SOCKS5. The nested global
block defaults an omitted host to `127.0.0.1`; an explicitly empty host or
port is an error. An invalid global proxy or an unreadable or malformed
configuration file blocks requests even when a model or MCP override is set.

```yaml
proxy:
  type: http
  host: 127.0.0.1
  port: 7890

llm:
  model: primary
  models:
    primary:
      url: https://api.example/v1/chat/completions
      proxy: socks5://127.0.0.1:1080
    inherited:
      url: https://api.example/v1/chat/completions
    local:
      url: http://127.0.0.1:8000/v1/chat/completions
      proxy: none
```

Example combining the tiers:

```yaml
# qsoc-wide default: route everything through a corporate HTTP proxy.
proxy:
  type: http
  host: proxy.internal
  port: 8080

mcp:
  servers:
    # Inherit the wide default.
    - name: cloud_search
      type: http
      url: https://cloud.example/mcp

    # Bypass the proxy for an internal service.
    - name: lan_docs
      type: http
      url: http://10.0.0.50/mcp
      proxy: none
```

== Agent Configuration
<agent-config>
Agent behavior can be configured in the YAML config file under the `agent` key.
These settings can also be overridden by command-line options (see @agent-command).

#figure(
  align(center)[#table(
    columns: (1.2fr, 1fr),
    align: (auto, left),
    table.header([Option], [Description]),
    table.hline(),
    [agent.temperature], [LLM temperature 0.0--1.0 (default: 0.2)],
    [agent.max_tokens], [Maximum context tokens (default: 128000)],
    [agent.effort], [Reasoning effort: off, low, medium, high],
    [agent.stream], [Enable streaming output: true/false (default: true)],
    [agent.prune_threshold],
    [Token ratio to trigger tool output pruning (default: 0.4)],
    [agent.compact_threshold],
    [Token ratio to trigger LLM compaction (default: 0.6)],
    [agent.compaction_model],
    [`llm.models` key for compaction (empty = the selected model)],
    [agent.auto_load_memory],
    [Auto-inject memory into the system prompt (default: true)],
    [agent.memory_max_chars],
    [Max characters of memory to inject (default: 24000)],
    [agent.memory_recall],
    [Rank and inject only relevant memories per turn (default: true)],
    [agent.memory_recall_model],
    [`llm.models` key for the recall selector (empty = the selected model)],
    [agent.memory_recall_max_files],
    [Max memory files selected per turn (default: 5)],
    [agent.memory_recall_per_file_cap],
    [Max bytes injected from one memory file (default: 4096)],
    [agent.memory_recall_turn_budget],
    [Max cumulative recall bytes per turn (default: 61440)],
    [agent.memory_extract],
    [Background-extract memory after each turn (default: true)],
    [agent.memory_extract_model],
    [`llm.models` key for the extraction child (empty = the selected model)],
    [agent.memory_extract_cadence],
    [Run extraction every N turns (default: 1)],
    [agent.memory_extract_min_messages],
    [Skip extraction below this many new messages (default: 2)],
    [agent.memory_dream],
    [Periodic memory consolidation pass (default: true)],
    [agent.memory_dream_model],
    [`llm.models` key for the consolidation child (empty = the selected model)],
    [agent.memory_dream_min_hours],
    [Minimum hours between consolidations (default: 24)],
    [agent.memory_dream_min_sessions],
    [Minimum sessions since last consolidation (default: 5)],
    [agent.session_title],
    [Auto-generate a session title after the first turn (default: true)],
    [agent.session_title_model],
    [`llm.models` key for the title call (empty = the selected model)],
    [agent.away_summary],
    [Show a "while you were away" recap after the terminal loses focus
     (default: true)],
    [agent.away_summary_model],
    [`llm.models` key for the recap call (empty = the selected model)],
    [agent.away_summary_delay_seconds],
    [Idle seconds of lost focus before the recap is generated (default: 300)],
    [agent.context_restore],
    [Re-inject recent files, skills, and running agents after a compaction
     (default: true)],
    [agent.context_restore_max_files],
    [Max files restored after a compaction (default: 5)],
    [agent.context_restore_file_budget],
    [Max cumulative tokens for restored files (default: 50000)],
    [agent.context_restore_max_tokens_per_file],
    [Files above this token count restore as a path-only pointer
     (default: 5000)],
    [agent.context_restore_max_tokens_per_skill],
    [Max tokens of each restored skill body (default: 5000)],
    [agent.context_restore_skill_budget],
    [Max cumulative tokens for restored skills (default: 25000)],
    [agent.background_wake],
    [An idle agent starts a turn for a background notification (default:
     true); see @agent-task-wake],
    [agent.background_wake_limit],
    [Turns in a row the user did not start before the agent stops starting
     them, goal continuations included (default: 50, 0 = no limit)],
    [agent.shell_command_context],
    [A `!` line's command and output enter the conversation and the session
     (default: true); `false` keeps them on screen only. See
     @agent-shell-context],
    [agent.dispatch.hosts],
    [Hosts a sub-agent may run on, by `~/.ssh/config` or host catalog alias,
     each with optional `workspace` and `model`; absent keeps every host
     catalog entry usable. See @agent-dispatch],
    [agent.dispatch.models],
    [List of `llm.models` keys a sub-agent may be asked to run on (default:
     none, a child runs on the main agent's model). See @agent-dispatch],
    [agent.system_prompt], [Custom system prompt override],
    [agent.predict_input],
    [Suggest the next input in interactive sessions using the selected model
     and effort (default `true`). Suggestions run only after you submit them.
     Single queries (`--query`) skip prediction.],
    [agent.status_line],
    [Shell command (or map with `command` and `timeout_ms`) whose stdout
     becomes an extra status row; see @agent-status-line. Read from the
     user/system config layers only, never from a project `.qsoc.yml`],
  )],
  caption: [AGENT CONFIGURATION OPTIONS],
  kind: table,
)

== Web Configuration
<web-config>
The agent can search the web via SearXNG and fetch URL content. Web search
requires a SearXNG instance URL to be configured; web fetch works without
configuration.

#figure(
  align(center)[#table(
    columns: (0.4fr, 1fr),
    align: (auto, left),
    table.header([Option], [Description]),
    table.hline(),
    [web.search_api_url],
    [SearXNG instance URL (e.g., `http://localhost:8080`). Required for `web_search`.],
    [web.search_api_key], [SearXNG API key (optional)],
  )],
  caption: [WEB CONFIGURATION OPTIONS],
  kind: table,
)

Environment variables: `QSOC_WEB_SEARCH_API_URL`, `QSOC_WEB_SEARCH_API_KEY`.

Example:
```yaml
web:
  search_api_url: http://localhost:8080
  search_api_key: my-secret-key
```

== Complete Configuration Example
<config-example>
Below is an example of a complete QSoC configuration file:

```yaml
# LLM Configuration
llm:
  model: pro
  models:
    pro:
      model: deepseek-v4-pro
      url: https://api.deepseek.com/chat/completions
      key: sk-xxx
      context: 131072

# Agent Configuration
agent:
  effort: high
  max_tokens: 128000

# Network Proxy (if needed)
proxy:
  type: http
  host: 127.0.0.1
  port: 7890

# Web Search (optional, requires SearXNG)
web:
  search_api_url: http://localhost:8080
```

== Troubleshooting
<troubleshooting>
1. QSoC writes a commented template to `~/.config/qsoc/qsoc.yml` on first
   start. Delete the file and restart to get a fresh one.
2. A YAML syntax error stops the whole file from loading; validate it
   before looking elsewhere.
3. `/status` shows the selected entry. If requests fail, `curl` the
   entry's `url` with its `key` and the `model` string from the same
   entry; the server must accept that exact name.
