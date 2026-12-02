#include "claude.h"
#include "buf.h"
#include "log.h"
#include "proc.h"

#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#define CLAUDE_OUTPUT_MAX (4 * 1024 * 1024)

static void log_text(const char *event, const char *text, size_t len)
{
	char *shown;

	if (!log_on())
		return;
	shown = log_escape(text, len);
	log_printf("%s %s", event, shown);
	free(shown);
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
		 long timeout, char *err, size_t errlen)
{
	/* The prompt goes on stdin rather than in argv: piped input can be up to
	 * 1 MiB, past the kernel's limit on a single argument. */
	const char *const argv[] = {
		"claude", "-p", "--model", p->model, "--system-prompt", system,
		"--tools", "", "--strict-mcp-config", "--disable-slash-commands",
		"--no-session-persistence", "--output-format", "json", NULL
	};
	const cJSON *result, *is_error;
	struct proc pr;
	struct buf reply = {0};
	cJSON *root = NULL;
	char *answer = NULL;
	int r;

	log_printf("claude-run claude -p --model %s", p->model);
	log_text("claude-system", system, strlen(system));
	log_text("claude-prompt", user, strlen(user));
	r = proc_run(argv, user, strlen(user), CLAUDE_OUTPUT_MAX,
		     proc_now_ms() + timeout * 1000LL, &pr, err, errlen);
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

	/* --output-format json prints one object even when the call fails, with the
	 * reason in "result" and "is_error" set, so that is the message to show. */
	root = cJSON_ParseWithLength(pr.out.data ? pr.out.data : "", pr.out.len);
	result = cJSON_GetObjectItemCaseSensitive(root, "result");
	is_error = cJSON_GetObjectItemCaseSensitive(root, "is_error");
	if (cJSON_IsString(result) && !cJSON_IsTrue(is_error) && WIFEXITED(pr.status) &&
	    WEXITSTATUS(pr.status) == 0) {
		buf_puts(&reply, result->valuestring);
		answer = buf_steal(&reply); /* "" too: qq reports an empty answer itself */
	} else if (cJSON_IsString(result) && cJSON_IsTrue(is_error) && *result->valuestring)
		snprintf(err, errlen, "claude: %s", result->valuestring);
	else
		describe_failure(&pr, err, errlen);
out:
	cJSON_Delete(root);
	proc_free(&pr);
	return answer;
}
