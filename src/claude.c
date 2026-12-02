#include "claude.h"
#include "buf.h"
#include "log.h"
#include "proc.h"
#include "qq.h"
#include "tools.h"

#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CLAUDE_OUTPUT_MAX (4 * 1024 * 1024)

/* One FIFO the tool server writes to while claude runs. claude does not pass
 * inherited descriptors on to its MCP servers, so a named FIFO in a private
 * directory is how the server reaches qq. */
struct channel {
	const char *name;    /* "err" or "wait" */
	int fd;              /* qq's read end, non-blocking */
	int keep;            /* qq's own write end, held open so the FIFO always has a
			      * writer: otherwise poll reports hangup after the server
			      * exits, and keeps reporting it */
	struct buf pending;  /* "wait": a line not yet complete */
};

static void log_text(const char *event, const char *text, size_t len)
{
	char *shown;

	if (!log_on())
		return;
	shown = log_escape(text, len);
	log_printf("%s %s", event, shown);
	free(shown);
}

/* dir/err: the tool server's stderr, passed straight on to ours. */
static void relay_stderr(int fd, long long *deadline_ms, void *arg)
{
	char b[4096];
	ssize_t n;

	(void)deadline_ms;
	(void)arg;
	while ((n = read(fd, b, sizeof b)) > 0)
		fwrite(b, 1, (size_t)n, stderr);
}

/* dir/wait: "ask" when an approval prompt is put to the user, then the
 * milliseconds it took. Waiting for the user doesn't count against -t, but the
 * answer only comes once it's over, and by then claude may have been killed;
 * so "ask" pushes the deadline out by the longest a prompt can wait, and the
 * answer takes back what wasn't used. */
static void add_wait(int fd, long long *deadline_ms, void *arg)
{
	struct buf *pending = arg;
	char b[512], *nl;
	ssize_t n;

	while ((n = read(fd, b, sizeof b)) > 0)
		buf_append(pending, b, (size_t)n);
	while (pending->data && (nl = strchr(pending->data, '\n'))) {
		size_t used = (size_t)(nl - pending->data) + 1;

		if (!strncmp(pending->data, "ask\n", 4)) {
			*deadline_ms += APPROVAL_TIMEOUT_MS;
		} else {
			long long ms = strtoll(pending->data, NULL, 10);

			*deadline_ms += ms - APPROVAL_TIMEOUT_MS;
			log_printf("claude-deadline extended %lldms for approval", ms);
		}
		memmove(pending->data, nl + 1, pending->len - used + 1);
		pending->len -= used;
	}
}

static void close_channels(struct buf *dir, struct channel ch[2])
{
	struct buf path = {0};

	for (int i = 0; i < 2; i++) {
		if (ch[i].fd >= 0)
			close(ch[i].fd);
		if (ch[i].keep >= 0)
			close(ch[i].keep);
		buf_free(&ch[i].pending);
		if (dir->data) {
			path.len = 0;
			buf_appendf(&path, "%s/%s", dir->data, ch[i].name);
			unlink(path.data);
		}
	}
	if (dir->data)
		rmdir(dir->data);
	buf_free(&path);
	buf_free(dir);
}

/* A private directory holding the two FIFOs, both open at qq's end. */
static int open_channels(struct buf *dir, struct channel ch[2], char *err, size_t errlen)
{
	const char *tmp = getenv("TMPDIR");
	struct buf path = {0};
	int r = -1;

	ch[0] = (struct channel){ .name = "err", .fd = -1, .keep = -1 };
	ch[1] = (struct channel){ .name = "wait", .fd = -1, .keep = -1 };
	buf_appendf(dir, "%s/qq-XXXXXX", tmp && *tmp == '/' ? tmp : "/tmp");
	if (!mkdtemp(dir->data)) {
		snprintf(err, errlen, "cannot create %s: %s", dir->data, strerror(errno));
		buf_free(dir);
		return -1;
	}
	for (int i = 0; i < 2; i++) {
		path.len = 0;
		buf_appendf(&path, "%s/%s", dir->data, ch[i].name);
		if (mkfifo(path.data, 0600) ||
		    (ch[i].fd = open(path.data, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0 ||
		    (ch[i].keep = open(path.data, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0) {
			snprintf(err, errlen, "cannot set up %s: %s", path.data, strerror(errno));
			goto out;
		}
	}
	r = 0;
out:
	buf_free(&path);
	return r;
}

/* The --mcp-config that makes claude run this qq as the tool server, with the
 * same model, flags, timeout and log. malloc'd. */
static char *mcp_config(const struct profile *p, const struct claude_tools *t, long timeout,
			const char *dir)
{
	cJSON *root = cJSON_CreateObject(), *srv, *args;
	struct buf b = {0};
	char *text;

	srv = cJSON_AddObjectToObject(cJSON_AddObjectToObject(root, "mcpServers"), "qq");
	cJSON_AddStringToObject(srv, "command", t->self);
	args = cJSON_AddArrayToObject(srv, "args");
	cJSON_AddItemToArray(args, cJSON_CreateString("--tool-server"));
	cJSON_AddItemToArray(args, cJSON_CreateString("-p"));
	buf_appendf(&b, "%s/%s", p->gateway, p->name);
	cJSON_AddItemToArray(args, cJSON_CreateString(b.data));
	b.len = 0;
	buf_appendf(&b, "-%s%s%s%s", t->enabled & TOOLS_READ ? "r" : "",
		    t->enabled & TOOLS_WRITE ? "w" : "", t->enabled & TOOLS_EXEC ? "x" : "",
		    t->skip_approval ? "y" : "");
	cJSON_AddItemToArray(args, cJSON_CreateString(b.data));
	b.len = 0;
	buf_appendf(&b, "%ld", timeout);
	cJSON_AddItemToArray(args, cJSON_CreateString("-t"));
	cJSON_AddItemToArray(args, cJSON_CreateString(b.data));
	if (t->log) {
		cJSON_AddItemToArray(args, cJSON_CreateString("-L"));
		cJSON_AddItemToArray(args, cJSON_CreateString(t->log));
	}
	cJSON_AddItemToArray(args, cJSON_CreateString("-F"));
	cJSON_AddItemToArray(args, cJSON_CreateString(dir));

	text = cJSON_PrintUnformatted(root);
	b.len = 0;
	buf_puts(&b, text ? text : "{}");
	cJSON_free(text);
	cJSON_Delete(root);
	return buf_steal(&b);
}

/* Why claude failed when its stdout says nothing useful: the first line it
 * wrote to stderr, else how it exited. */
static void describe_failure(const struct proc *pr, char *err, size_t errlen)
{
	const char *s = pr->err.data ? pr->err.data : "";
	size_t n;

	s += strspn(s, " \t\r\n");
	n = strcspn(s, "\r\n");
	if (n)
		snprintf(err, errlen, "claude failed: %.*s", (int)n, s);
	else if (WIFSIGNALED(pr->status))
		snprintf(err, errlen, "claude was killed by signal %d", WTERMSIG(pr->status));
	else
		snprintf(err, errlen, "claude exited with status %d", WEXITSTATUS(pr->status));
}

char *claude_ask(const struct profile *p, const char *system, const char *user,
		 const struct claude_tools *t, long timeout, char *err, size_t errlen)
{
	/* The prompt goes on stdin rather than in argv: piped input can be up to
	 * 1 MiB, past the kernel's limit on a single argument. */
	const char *argv[24] = {
		"claude", "-p", "--model", p->model, "--system-prompt", system,
		/* Claude Code's own tools stay off, except WebSearch when the config
		 * asks for it: it runs on Anthropic's side and can't touch this
		 * machine, unlike the rest, which would bypass qq's approvals. */
		"--tools", p->web_search ? "WebSearch" : "",
		"--strict-mcp-config", "--disable-slash-commands",
		"--no-session-persistence", "--output-format", "json",
	};
	const cJSON *result, *is_error, *subtype, *errors;
	struct channel ch[2] = { { .fd = -1, .keep = -1 }, { .fd = -1, .keep = -1 } };
	struct proc_watch watch[2];
	struct buf reply = {0}, dir = {0};
	struct proc pr = {0};
	cJSON *root = NULL;
	char *answer = NULL, *config = NULL, turns[16];
	struct buf allowed = {0};
	size_t argc = 13, nwatch = 0;
	int r;

	if (t->enabled) {
		if (open_channels(&dir, ch, err, errlen))
			goto out;
		config = mcp_config(p, t, timeout, dir.data);
		/* Only qq's server, and its tools pre-approved: claude -p can't ask
		 * anyone, and qq's server does its own asking. A round of tool calls
		 * and the answer after it are a turn each. */
		snprintf(turns, sizeof turns, "%d", QQ_MAX_TOOL_ROUNDS + 1);
		argv[argc++] = "--mcp-config";
		argv[argc++] = config;
		buf_puts(&allowed, "mcp__qq__*");
		argv[argc++] = "--max-turns";
		argv[argc++] = turns;
		watch[0] = (struct proc_watch){ .fd = ch[0].fd, .ready = relay_stderr };
		watch[1] = (struct proc_watch){ .fd = ch[1].fd, .ready = add_wait, .arg = &ch[1].pending };
		nwatch = 2;
		log_text("claude-mcp-config", config, strlen(config));
	}
	/* claude -p can't ask, so whatever it may use is approved here. */
	if (p->web_search)
		buf_appendf(&allowed, "%sWebSearch", allowed.len ? "," : "");
	if (allowed.len) {
		argv[argc++] = "--allowedTools";
		argv[argc++] = allowed.data;
	}
	argv[argc] = NULL;

	/* "claude_md": false. claude has no flag for this that keeps MCP servers
	 * (--safe-mode drops qq's tool server too), only this variable, which is
	 * undocumented: checked with Claude Code 2.1.334. It goes into qq's own
	 * environment, which claude and the tool server inherit; qq exits soon
	 * after. An existing setting is left alone when claude_md is true. */
	if (!p->claude_md)
		setenv("CLAUDE_CODE_DISABLE_CLAUDE_MDS", "1", 1);

	log_printf("claude-run claude -p --model %s%s", p->model,
		   p->claude_md ? "" : " (CLAUDE.md off)");
	log_text("claude-system", system, strlen(system));
	log_text("claude-prompt", user, strlen(user));
	r = proc_run_watch(argv, user, strlen(user), CLAUDE_OUTPUT_MAX,
			   proc_now_ms() + timeout * 1000LL, watch, nwatch, &pr, err, errlen);
	/* Whatever the server wrote just before it exited. */
	for (size_t i = 0; i < nwatch; i++) {
		long long ignored = 0;

		watch[i].ready(watch[i].fd, &ignored, watch[i].arg);
	}
	if (r == PROC_TIMEOUT) {
		snprintf(err, errlen, "timed out after %lds", timeout);
		goto out;
	}
	if (r != PROC_OK)
		goto out;
	log_printf("claude-exit %d", WIFEXITED(pr.status) ? WEXITSTATUS(pr.status) : -1);
	log_text("claude-output", pr.out.data ? pr.out.data : "", pr.out.len);
	if (pr.err.len)
		log_text("claude-stderr", pr.err.data, pr.err.len);

	/* 127 is what proc_run's child exits with when execvp finds nothing. */
	if (WIFEXITED(pr.status) && WEXITSTATUS(pr.status) == 127) {
		snprintf(err, errlen, "claude not found: install Claude Code or put it on PATH");
		goto out;
	}
	if (pr.truncated) {
		snprintf(err, errlen, "claude's reply exceeds %d MiB", CLAUDE_OUTPUT_MAX >> 20);
		goto out;
	}

	/* --output-format json prints one object even when the call fails, with
	 * "is_error" set and the reason in "result", or in "errors" when there is
	 * no result, so that is the message to show. */
	root = cJSON_ParseWithLength(pr.out.data ? pr.out.data : "", pr.out.len);
	result = cJSON_GetObjectItemCaseSensitive(root, "result");
	is_error = cJSON_GetObjectItemCaseSensitive(root, "is_error");
	subtype = cJSON_GetObjectItemCaseSensitive(root, "subtype");
	errors = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "errors"), 0);
	if (cJSON_IsString(result) && !cJSON_IsTrue(is_error) && WIFEXITED(pr.status) &&
	    WEXITSTATUS(pr.status) == 0) {
		buf_puts(&reply, result->valuestring);
		answer = buf_steal(&reply); /* "" too: qq reports an empty answer itself */
	} else if (cJSON_IsString(subtype) && !strcmp(subtype->valuestring, "error_max_turns")) {
		snprintf(err, errlen, "model still calling tools after %d rounds", QQ_MAX_TOOL_ROUNDS);
	} else if (cJSON_IsString(result) && cJSON_IsTrue(is_error) && *result->valuestring) {
		snprintf(err, errlen, "claude: %s", result->valuestring);
	} else if (cJSON_IsTrue(is_error) && cJSON_IsString(errors) && *errors->valuestring) {
		snprintf(err, errlen, "claude: %s", errors->valuestring);
	} else {
		describe_failure(&pr, err, errlen);
	}
out:
	cJSON_Delete(root);
	proc_free(&pr);
	if (t->enabled)
		close_channels(&dir, ch);
	free(config);
	buf_free(&allowed);
	return answer;
}
