# CLAUDE.md

Guidance for AI coding assistants working on `qq`, a minimal C CLI that sends
a prompt to an OpenAI-compatible endpoint and prints the answer as plain text.
The README has user-facing documentation, and docs/TESTING.md has test results
recorded for an earlier release.

## Build and test

```sh
sudo apt install build-essential libcurl4-openssl-dev libcjson-dev   # once; Debian/Ubuntu example
make            # ./qq
make test       # build/unit + tests/run.sh (needs python3, util-linux script/setsid)
make debug      # same tests, ASan + UBSan, built in build/debug/
```

Before calling any change done:

- `make test` and `make debug` both pass.
- The build has **zero warnings** under `-Wall -Wextra -Wpedantic -Wshadow`.
- For memory-related changes, also run the suite under valgrind. The wrapper
  script for that is in docs/TESTING.md.

Report actual test output. Don't claim a result you didn't run.

## Scope

- `qq` has two ways to ask: OpenAI-compatible `/chat/completions` over
  libcurl (`openai.c`), and, for a gateway with `"claude_code": true`, the
  Claude Code CLI as `claude -p` (`claude.c`). The owner asked for the second
  explicitly. Don't add other backends that shell out to a vendor's
  command-line assistant without being asked.
- There is no `backend` config key; `claude_code` is a gateway switch, not a
  general backend selector. Do not resurrect a `backend` key without being
  asked.

## Installing, branches and versioning

- `make install` honors `DESTDIR`, `PREFIX` and `INSTALL_STRIP`. Set
  `INSTALL_STRIP` empty to install unstripped, for packaging tools that strip
  separately. It installs `bin/qq` and `share/man/man1/qq.1`.
- `main` is the platform-agnostic upstream branch. Keep distribution-specific
  files (packaging, distro CI) off it. Debian packaging lives on the `debian`
  branch, which merges `main`.
- When bumping the version, keep these in sync:
  - `QQ_VERSION` in `src/qq.h`
  - the version assertion in `tests/run.sh`
  - the `.TH` line in `docs/qq.1`
  - the `.deb` filename in the README's download example
- The man page `docs/qq.1` documents options, local tools, config keys and
  exit codes. Update it whenever any of those change.

## Layout

| File | Responsibility |
|---|---|
| `src/qq.c` | getopt (`"+hlvcrwxyd:p:s:t:L:"`), orchestration, output, exit codes |
| `src/config.c` | config path lookup, cJSON parse and validation of gateways and their models, the tools/mcp_servers/allow_danger narrowing rules, `config_profile` (selection), `config_list` (`-l`), `config_set_default` (mkstemp, fsync, rename; follows symlinks, keeps file mode; saves the qualified `gateway/model`) |
| `src/prompt.c` | system-prompt layering, `-c` environment line, `<stdin>` wrapping, reply cleanup (`<think>` block, trimming) |
| `src/openai.c` | builds the chat request and runs the tool loop (at most `QQ_MAX_TOOL_ROUNDS`). Local tool calls go to `tools_call`, others to `mcp_call`. Time spent at approval prompts extends the deadline. Keeps a `struct history` of local calls already answered, so repeats are replayed instead of redone. |
| `src/claude.c` | `claude_ask` for `claude_code` gateways: runs `claude -p` through `proc_run_watch` with Claude Code's tools, MCP, slash commands and sessions off, prompt on stdin, `--output-format json`, and turns `result`/`is_error`/`errors`, stderr or the exit status into the answer or the error. With `-r`/`-w`/`-x` it also sets up the FIFOs and the `--mcp-config` for the tool server. |
| `src/toolserver.c` | `qq --tool-server`: `tools_call` as a line-delimited JSON-RPC MCP server for `claude` (initialize, ping, tools/list from `tools_add_defs`, tools/call through the history) |
| `src/history.c` | `struct history` of tool calls already answered, shared by `openai.c` and `toolserver.c` |
| `src/http.c` | one reused libcurl handle, JSON POST, one deadline for the whole call, error-message extraction |
| `src/mcp.c` | LiteLLM MCP: `tools` array, `<server>-<tool>` name mapping, `POST /mcp-rest/tools/call`, result text |
| `src/tools.c` | local tools for `-r`/`-w`/`-x`: OpenAI function definitions, the prompt note, dispatch, `tools_inside_cwd` confinement, `/dev/tty` approval, previews with control characters scrubbed, stderr log |
| `src/proc.c` | child processes for `run_command` and `claude -p`: pipes, `fork`/`execvp`, `poll` loop, per-stream output cap, deadline, SIGTERM then SIGKILL; `proc_now_ms` monotonic clock. `proc_run_watch` also polls up to two extra fds whose handlers may move the deadline. |
| `src/log.c` | the `-L` debug log: one timestamped line per event, escaping, flushed per entry. A no-op until `log_open` succeeds, which is what lets the logging calls sit anywhere without a guard. |
| `src/buf.c` | growable NUL-terminated buffer; out of memory is fatal |
| `src/qq.h` | version, limits, default timeout, round cap |
| `tests/unit.c` | CHECK/STREQ unit tests for buf, prompt, config, URLs, MCP, tool and log helpers |
| `tests/run.sh` | integration tests against the real binary |
| `tests/mock_claude.py` | stand-in `claude`, linked into `$T/bin` at the front of `PATH`; `--model` picks the behavior: `cc-error`, `cc-junk`, `cc-slow`, `cc-empty`, `cc-maxturns`, `cc-tool` (an MCP client of the real tool server, driven by `LIST` and `CALL name {json}` steps in the prompt, separated by ` ;; `), anything else replies `claude says <model>`. Each run's argv and stdin go to `$QQ_MOCK_CLAUDE_LOG`. |
| `tests/mock_openai.py` | chat and MCP mock; `model` (the id qq sends, not a config key) picks the behavior: `empty`, `unauthorized`, `garbage`, `thinker`, `slow`, `tooler`, `twotools`, `looper`, `writeloop`, `readloop`, `mixloop`, `rereader`, the local-tool callers in `LOCAL`, anything else replies `hello from <model>`. Every request is appended to a JSON-lines log. |

- **Debug log** (`src/log.c`, `-L`):
  - `log_open` appends, and every other entry point does nothing until it has
    succeeded, so call sites need no `if (logging)` guard. `log_on()` exists only
    to skip work the log alone would need, such as escaping a large body.
  - `log_command` opens the log with the command line as invoked, each argument
    shell-quoted only when it needs it, so a log read back later starts with
    what was asked for.
  - One event per line: `stamp()` writes a local timestamp to the millisecond
    plus the UTC offset, then the event name and its details. Keep it that way --
    the format's whole value is that `grep` and `cut` work on it.
  - Anything that came from the model, a file or a command goes through
    `log_escape`, which escapes backslashes, newlines and control characters.
    That keeps an entry on one line and stops escape sequences reaching the
    terminal the log is later read on, the same reason `tools.c` has
    `append_preview`.
  - Entries are flushed as they are written, so an interrupted run still has a
    usable log.
  - **Never log a request header.** The body is logged in full, and the API key
    is only ever a header, which is what keeps it out of the file. `http.c` logs
    `data` (the serialized body) and nothing else about the request.
  - The log is otherwise as sensitive as the conversation: prompts, file contents
    and command output are all in it verbatim. Say so wherever it is documented.

## Code conventions

- **The owner prefers plain C17 with standard libc/POSIX calls** (getopt,
  fork/execvp, pipe/poll, stdio) because they find it easiest to read. Don't
  add clever macros, new layers of abstraction, extra dependencies or
  non-POSIX extensions. Readability beats brevity.
- Kernel/BSD style: tabs, declarations at the top of each block, braces on
  their own line for functions, short comments that explain *why*.
- Errors: functions take `char *err, size_t errlen` and return 0 or non-zero
  (or NULL). `main` prints `qq: <err>`. Cleanup goes through a single `out:`
  label.
- Exit codes are part of the interface and the tests assert them: `0` ok,
  `1` endpoint/runtime error, `2` usage or config error.
- Error message text is also asserted by the tests. If you change a message,
  update `tests/run.sh` or `tests/unit.c` too.
- `struct profile` and `struct config` strings point **into the cJSON tree**
  (or into argv for overrides). Nothing is copied, so the tree must outlive
  every use. Optional strings are `NULL` when absent or `""`. `struct profile`
  is now the result of resolving one model on one gateway with everything it
  inherits already applied -- there is no other struct for "the config entry
  as written"; `parse_gateway`/`parse_model` in `config.c` do the resolving.
- `buf` functions never return an allocation failure; they print and exit.
  `buf.data` is always NUL-terminated once it's non-NULL.
- Keep the binary small and startup fast.
- Run child processes through `proc_run`. Don't add another fork/poll loop.

## Behavior worth knowing before changing things

- **getopt `+`**: parsing stops at the first word that isn't an option, so
  `qq how do I use ls -la` keeps `-la` in the prompt.
- **stdin**: read whenever it isn't a TTY, capped at 1 MiB. A non-TTY stdin
  that never closes blocks `qq`. `-d NAME` with no prompt deliberately skips
  reading stdin.
- **Timeout** (`-t`, else the model's, else its gateway's, else the top-level
  `timeout`) is one deadline for the whole call: every chat request, every
  tool call, and `run_command`.
- **Gateways and models** (`config.c`): the config's `gateways` object holds
  named gateways, each with a `models` object of its own. `struct gateway` in
  `config.c` is the checked, in-memory form of one gateway (endpoint, key,
  tuning defaults, and what it grants); it is not part of the public header,
  only `struct profile` is, since only a fully-resolved model is ever handed
  to the rest of the program.
  - A gateway grants **nothing** it doesn't list: `tools` (an array of
    `"read"`, `"write"`, `"exec"`) and `mcp_servers` both default to none, and
    `allow_danger` defaults to false. This is the opposite of the old
    `profiles` format, where omitting `tools`/`mcp` meant "on".
  - A model may **narrow** what its gateway grants -- a subset of `tools`, a
    subset of `mcp_servers`, `allow_danger: false` to opt out -- but never
    widen it. Listing something the gateway doesn't grant is a config error
    (exit 2) caught by `parse_model`, not something silently dropped or
    silently ignored.
  - Validation is eager for structure: every gateway and every model is
    checked at load (`validate()` in `config.c`), so a mistake in a gateway
    that isn't selected is still reported. Only the *selected* model's
    `api_key_env` has to actually be set; other gateways' keys don't need to
    exist in the environment.
  - Selection (`-p`, `-d`, and the config's `default`) takes
    `[gateway/]model`. `select_model()` tries a qualified name first (splitting
    on the first `/` only when what precedes it is a real gateway name, so a
    model id like `meta/llama-3` still works bare), then a bare model name
    (unique across gateways, or it's an error naming the candidates) or a bare
    gateway name (its `default_model`, or the first model listed).
- **Claude Code gateways** (`"claude_code": true`):
  - No endpoint: `qq.c` calls `claude_ask` instead of `openai_ask`, and curl is
    never initialized. `struct profile` has `claude_code` set and `endpoint`
    NULL; the `-L` model line says `endpoint=claude-code`.
  - `claude -p` has no sampling flags and can't reach LiteLLM's MCP servers, so
    `check_claude_code` in `config.c` rejects `endpoint`, `api_key_env`,
    `temperature` and `max_tokens` on the gateway or its models, and
    `parse_gateway` rejects `mcp_servers`. `tools` and `allow_danger` are
    granted and narrowed as on any gateway.
  - Claude Code's own tools stay off (`--tools ""`, `--strict-mcp-config`).
    They would read, write and run things without qq's approval prompts.
    `-r`/`-w`/`-x` give claude qq's tools instead, through the tool server
    below. The one exception is `"web_search": true` (gateway grants, model
    may only set `false`, an error on any non-`claude_code` gateway), which
    passes `--tools WebSearch` and adds `WebSearch` to `--allowedTools`:
    WebSearch runs on Anthropic's side and touches nothing on this machine.
    The owner chose this one switch over a general list of Claude Code tools;
    don't widen it to other built-ins (WebFetch included: it runs locally and
    can reach the LAN) without being asked.
  - `"claude_md": false` (gateway or model, either way, an error on other
    gateways) makes `claude.c` `setenv` `CLAUDE_CODE_DISABLE_CLAUDE_MDS=1`
    before running claude. Undocumented, found in the claude binary and
    checked with 2.1.334. `--safe-mode` also skips CLAUDE.md but drops
    `--mcp-config` servers, killing the tool server, so don't switch to it.
    `--bare` would too, and also ignores the signed-in account. Claude only
    reads project CLAUDE.md files in folders it trusts, so a test of this
    from `/tmp` proves nothing; and a claude started from inside a Claude Code
    session (CLAUDECODE=1) is not a fair test either.
- **Tool server** (`qq --tool-server`, `src/toolserver.c`), for a
  `claude_code` model run with `-r`/`-w`/`-x`:
  - `claude.c` passes `--mcp-config` naming this qq (`self_path` in `qq.c`:
    `realpath` of argv[0], or the bare name found on PATH) with `--tool-server
    -p gateway/model -<flags> -t secs [-L log] -F dir`, plus `--allowedTools
    mcp__qq__*` (claude -p can't ask; qq's server does) and `--max-turns
    QQ_MAX_TOOL_ROUNDS+1`; `error_max_turns` becomes qq's usual "still calling
    tools" error.
  - `--tool-server` is checked in `main` before getopt. The server loads the
    config again and refuses (exit 2) a model that isn't `claude_code`, a tool
    flag the model isn't granted, or `-y` without `allow_danger`. Keep that
    check: it is what stops a hand-typed `--tool-server -y` getting round
    `allow_danger`.
  - claude closes inherited fds before starting MCP servers (checked with
    Claude Code 2.1.334), so the server reaches qq through two FIFOs in a
    `mkdtemp` directory: `err`, which the server `dup2`s onto its stderr
    (claude would otherwise swallow what `tools.c` prints there, including
    the `-y` notices), and `wait`. qq holds its own write end of each, so an
    idle FIFO never polls as hangup, and removes the directory afterwards.
  - On `wait`, `tools.c` (via `tools_report_approvals`) writes `ask` when it
    puts a question to the terminal and the milliseconds taken once answered.
    qq pushes its deadline out by `APPROVAL_TIMEOUT_MS` on `ask` and takes
    back the unused part on the answer. Reporting only the total afterwards
    is not enough: claude would be killed while the question is still open.
  - The server's `/dev/tty` prompts work because claude leaves its MCP
    servers in qq's session. It inherits qq's environment and working
    directory, so `tools_inside_cwd` and `run_command` behave as usual.
  - The `-L` log is opened again by the server in append mode, so its
    `tool-server`, `tool-call` and `approval` lines interleave with qq's.
  - It can't use `--bare`: that mode reads only `ANTHROPIC_API_KEY`, never the
    signed-in account, which is the whole point of the gateway.
  - The prompt goes on stdin, because piped input can be up to 1 MiB, past the
    kernel's per-argument limit. The system prompt is small and goes in argv.
  - With `--output-format json`, claude prints one object even on failure,
    with `is_error` set and the reason in `result`; that is shown as
    `claude: <reason>`. Exit 127 from `proc_run`'s child means not on PATH.
- **LiteLLM MCP loop**:
  - A model's effective `mcp_servers` (its own list if it set one, else its
    gateway's) are sent as
    `{"type":"mcp","server_label":S,"server_url":"litellm_proxy/mcp/S","require_approval":"always"}`.
  - **`require_approval` must stay `always`.** With `never` the gateway executes
    tool calls itself, and it does not stop at MCP tools: it also tried to run
    `write_file`, `read_file` and `run_command`, failed, and fed the model
    `Error executing tool: 'write_file'` for calls `qq` then carried out. The
    model reasoned from that phantom failure and changed its behaviour -- in one
    logged run it wrote different file content than it had first chosen. With
    `always` the gateway returns every call and `qq` runs it.
  - The gateway therefore runs no tool calls at all; every MCP call goes through
    `mcp_call` and `POST /mcp-rest/tools/call`, and through the repeat history
    on the way.
  - `qq` runs those via `POST <root>/mcp-rest/tools/call` with `{"server_id": S, "name": <bare tool>, "arguments": {...}}`. `server_id` is required, and the server name works as its value.
  - It appends the assistant turn with `tool_calls` and one `role: "tool"` message per call, then asks again.
  - Tool failures go back to the model as `error: ...` rather than aborting.
  - `arguments` arrives as a JSON string; `""` means `{}`.

- **Local tools** (`src/tools.c`):
  - The flags are `-r` (`read_file`, `list_directory`, `search_files`), `-w`
    (`write_file`, `edit_file`) and `-x` (`run_command`). They OR into a
    `TOOLS_*` mask and imply `-c`.
  - `qq.c` refuses a flag whose category isn't in the resolved model's
    effective `tools` (exit 2, before anything is sent), because the flag was
    typed on purpose. Keep that asymmetry with MCP: a model with no
    `mcp_servers` just gets none offered, but an explicit `-r`/`-w`/`-x` the
    model isn't allowed is a surprise worth erroring on.
  - Approval:
    - Reads inside the working directory are automatic.
    - Reads outside it (checked with `realpath`, so symlinks count), and every
      write, edit and command, need `y`/`yes` on `/dev/tty`.
    - With no terminal the action is refused, and so is a prompt left
      unanswered for `APPROVAL_TIMEOUT_MS` (120 s). Waiting doesn't count
      against `-t`, so without that limit an unattended run would hang.
    - `edit_file` checks that `old_text` occurs exactly once *before* asking.
    - An empty `"path"` is treated as no path at all, so `list_directory` and
      `search_files` fall back to `.` as their descriptions promise. Models do
      send `{"path":""}`, and it used to reach `opendir("")` as `cannot list :`.
    - `tools_call` sets `*refused` when a prompt was answered no, timed out or
      could not be shown, which is what `openai.c` keys its history on.
  - Repeated calls (`struct history` in `src/openai.c`): every call, local or
    MCP, is recorded under `name\x1farguments`, and an identical later call is
    answered from that record -- not run, not put to the user again -- so a
    looping model cannot write, read or run the same thing twice, cannot put the
    same query to an MCP server twice, and a refusal holds for the whole run. Entries for reads that succeeded are flagged, and
    `history_forget_reads` drops them as soon as a write, edit or command is
    carried out, so a read that follows a change is really redone; a refusal is
    never flagged, so it always sticks, and neither is an MCP result, which runs
    on the server and is not ours to invalidate from here. `run_tools` returns how many calls it
    really carried out, and a round of nothing but repeats ends the run with an
    error rather than spinning to `QQ_MAX_TOOL_ROUNDS`.
  - **Never add a way to approve without a terminal**, such as an environment
    variable, a config key or a "yes to all" flag, unless the owner explicitly
    asks. The tests answer prompts through a pseudo-terminal instead. The owner
    asked for exactly one, `-y`, and it is the only one: do not add a second, and
    do not loosen this one.
  - `-y` (`tools_skip_approval`) makes `confirm()` return yes without opening
    `/dev/tty`, which is also what lets a `-y` run work with no terminal at all.
    Two things guard it and both must stay: `qq.c` refuses the flag unless the
    resolved model's effective `allow_danger` is true (exit 2, before anything
    is sent -- a gateway grants it, and a model may only turn it back off, never
    on for itself), and the question is still printed to stderr so the run
    records what was done. `allow_danger`, `tools` and `mcp_servers` all default
    to **off/none** at the gateway; a model can only take them away, never add
    them.
  - Anything model-controlled that is shown on the terminal or stderr goes
    through `append_preview`, which turns control characters into `?`. Keep it
    that way; it stops escape-sequence injection.
  - Limits:
    - `read_file`: 256 KB
    - `edit_file`: 4 MB
    - `list_directory`: 1000 entries
    - `search_files`: 200 matches, files up to 1 MB, depth 16, hidden entries
      skipped
    - `run_command`: 32 KB per stream
- **API keys** are never stored in config. `api_key_env` names an environment
  variable, set on a gateway. Don't add keys to example files, tests or docs.

## Adding tests

- Unit: add a `test_*` function in `tests/unit.c` using `CHECK` / `STREQ`, and
  call it from `main`.
- Integration: use `q ARGS` or `qin DATA ARGS`, then `expect_rc`, `out_is`,
  `out_has`, `err_has` or `true_that`. To check what the mock received, use
  `req 'EXPR'` (last chat request), `system` / `prompt` (its system and user
  messages) or `last /mcp-rest/tools/call 'EXPR'`, where `d` is the logged
  request. New mock behavior means a new model id in `tests/mock_openai.py`,
  and a config entry under some gateway's `models` giving that id (as `id`,
  or as the model's key when they're the same string) so a test can select it.
- Local tools: run inside the scratch workspace `$W` with one of:
  - `qws ARGS`: detached with `setsid`, so no approval is possible.
  - `qtty 'y\n' ARGS`: on a pseudo-terminal via `script` that types the
    answers. Its output mixes stdout, stderr and the prompt text.

  To make a mock model call a local tool, add an entry to `LOCAL` in
  `tests/mock_openai.py`.
- Claude Code gateway: select a model on the `cc` gateway in the test config,
  then check what `claude` was given with `claude_run 'EXPR'` (`d["argv"]`,
  `d["stdin"]`) or `claude_flag --model`. A new behavior is a new `--model` in
  `tests/mock_claude.py`. Tests never run the real `claude`.
- Tool server: use `cct/cc-tool` (or `ccd/cc-danger` for `-y`) with `qws` or
  `qtty`, and a prompt of steps such as `'CALL read_file {"path": "notes.txt"}'`.
  `qtty_late SECS ANSWERS ARGS` types the answers late, to test that approval
  time doesn't count against `-t`. `ts ARGS` runs `qq --tool-server` directly.
- Integration tests must not reach real services or touch files outside
  their temp directory. Use the mock. Real-endpoint checks are manual and
  recorded in docs/TESTING.md. Real LiteLLM runs may use up a daily upstream
  quota and return HTTP 429.
