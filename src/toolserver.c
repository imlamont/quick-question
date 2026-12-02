#include "toolserver.h"
#include "buf.h"
#include "config.h"
#include "history.h"
#include "log.h"
#include "proc.h"
#include "qq.h"
#include "tools.h"

#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char usage[] =
	"usage: qq --tool-server -p gateway/model [-rwxy] [-t secs] [-L file] [-F dir]\n";

struct server {
	int tools;              /* TOOLS_* offered */
	long long deadline_ms;  /* for run_command, moved on by approval time */
	int wait_fd;            /* dir/wait, which tools.c reports approvals on, or -1 */
	struct history h;
};

/* Open the FIFO dir/name for writing to qq. O_NONBLOCK makes the open fail
 * rather than hang if qq is already gone; writes block again after that. */
static int open_channel(const char *dir, const char *name)
{
	struct buf path = {0};
	int fd;

	buf_appendf(&path, "%s/%s", dir, name);
	fd = open(path.data, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	buf_free(&path);
	if (fd >= 0)
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	return fd;
}

/* Load the config again and check the flags against the model qq resolved.
 * qq has already done this; doing it here too means running the server by
 * hand can't grant a tool or -y that the config doesn't. */
static int check(const char *sel, int tools, int yes, long *timeout, char *err, size_t errlen)
{
	struct config c = {0};
	struct profile p;
	char *path = config_path();
	int r = -1;

	if (!path) {
		snprintf(err, errlen, "cannot locate config: set $QQ_CONFIG or $HOME");
		goto out;
	}
	if (config_load(&c, path, err, errlen) || config_profile(&c, sel, &p, err, errlen))
		goto out;
	if (!p.claude_code)
		snprintf(err, errlen, "%s/%s is not on a \"claude_code\" gateway", p.gateway, p.name);
	else if (tools & ~p.tools)
		snprintf(err, errlen, "%s/%s is not allowed the tools asked for", p.gateway, p.name);
	else if (yes && !p.allow_danger)
		snprintf(err, errlen, "-y cannot be used with %s/%s: \"allow_danger\" is not true for it",
			 p.gateway, p.name);
	else
		r = 0;
	if (!*timeout)
		*timeout = p.timeout;
out:
	config_free(&c);
	free(path);
	return r;
}

/* One JSON-RPC message per line on stdout, which carries nothing else. */
static void send_msg(cJSON *msg)
{
	char *text = cJSON_PrintUnformatted(msg);

	if (text) {
		fputs(text, stdout);
		fputc('\n', stdout);
		fflush(stdout);
		cJSON_free(text);
	}
	cJSON_Delete(msg);
}

static void reply(const cJSON *id, cJSON *result)
{
	cJSON *m = cJSON_CreateObject();

	cJSON_AddStringToObject(m, "jsonrpc", "2.0");
	cJSON_AddItemToObject(m, "id", id ? cJSON_Duplicate(id, 1) : cJSON_CreateNull());
	cJSON_AddItemToObject(m, "result", result);
	send_msg(m);
}

static void reply_error(const cJSON *id, int code, const char *message)
{
	cJSON *m = cJSON_CreateObject(), *e;

	cJSON_AddStringToObject(m, "jsonrpc", "2.0");
	cJSON_AddItemToObject(m, "id", id ? cJSON_Duplicate(id, 1) : cJSON_CreateNull());
	e = cJSON_AddObjectToObject(m, "error");
	cJSON_AddNumberToObject(e, "code", code);
	cJSON_AddStringToObject(e, "message", message);
	send_msg(m);
}

static cJSON *initialize(const cJSON *params)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(params, "protocolVersion");
	cJSON *r = cJSON_CreateObject(), *info;

	/* Agree to the client's version: initialize, tools/list and tools/call,
	 * all qq uses, are the same in every version so far. */
	cJSON_AddStringToObject(r, "protocolVersion",
				cJSON_IsString(v) ? v->valuestring : "2024-11-05");
	cJSON_AddObjectToObject(cJSON_AddObjectToObject(r, "capabilities"), "tools");
	info = cJSON_AddObjectToObject(r, "serverInfo");
	cJSON_AddStringToObject(info, "name", "qq");
	cJSON_AddStringToObject(info, "version", QQ_VERSION);
	return r;
}

/* The OpenAI definitions tools.c already writes, reshaped as MCP tools, so the
 * two never describe the tools differently. */
static cJSON *list_tools(int enabled)
{
	cJSON *req = cJSON_CreateObject(), *r = cJSON_CreateObject(), *list, *t;

	tools_add_defs(req, enabled);
	list = cJSON_AddArrayToObject(r, "tools");
	cJSON_ArrayForEach(t, cJSON_GetObjectItemCaseSensitive(req, "tools")) {
		const cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function");
		cJSON *tool = cJSON_CreateObject();

		cJSON_AddItemToObject(tool, "name",
				      cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(fn, "name"), 1));
		cJSON_AddItemToObject(tool, "description",
				      cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(fn, "description"), 1));
		cJSON_AddItemToObject(tool, "inputSchema",
				      cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(fn, "parameters"), 1));
		cJSON_AddItemToArray(list, tool);
	}
	cJSON_Delete(req);
	return r;
}

/* Run one call the way the chat loop in openai.c does: a repeat is answered
 * from the history, a change makes remembered reads stale, and approval time
 * moves the deadline. tools.c tells qq about the approvals itself. */
static cJSON *call_tool(struct server *s, const cJSON *params)
{
	const cJSON *name = cJSON_GetObjectItemCaseSensitive(params, "name");
	const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
	const char *n = cJSON_IsString(name) ? name->valuestring : "";
	cJSON *tc = cJSON_CreateObject(), *fn, *r, *content, *item;
	char *argtext = args ? cJSON_PrintUnformatted(args) : NULL, *sig, *text;
	const char *earlier;
	long long waited_ms = 0;
	int refused = 0, flag = tools_flag(n);

	fn = cJSON_AddObjectToObject(tc, "function");
	cJSON_AddStringToObject(fn, "name", n);
	cJSON_AddStringToObject(fn, "arguments", argtext ? argtext : "");
	sig = history_sig(tc);
	if (sig && (earlier = history_find(&s->h, sig))) {
		log_printf("tool-repeat %s answered from history", n);
		text = history_replay(n, earlier);
	} else {
		text = tools_call(tc, s->tools, s->deadline_ms, &waited_ms, &refused);
		if (flag && !refused && flag != TOOLS_READ)
			history_forget_reads(&s->h);
		if (sig)
			history_add(&s->h, sig, text, !refused && flag == TOOLS_READ);
	}
	s->deadline_ms += waited_ms;

	r = cJSON_CreateObject();
	content = cJSON_AddArrayToObject(r, "content");
	item = cJSON_CreateObject();
	cJSON_AddStringToObject(item, "type", "text");
	cJSON_AddStringToObject(item, "text", text);
	cJSON_AddItemToArray(content, item);
	cJSON_AddBoolToObject(r, "isError", !strncmp(text, "error: ", 7));

	free(text);
	free(sig);
	cJSON_free(argtext);
	cJSON_Delete(tc);
	return r;
}

int tool_server(int argc, char **argv)
{
	struct server s = { .wait_fd = -1 };
	const char *sel = NULL, *logfile = NULL, *dir = NULL;
	char err[1024], *line = NULL, *end;
	size_t cap = 0;
	ssize_t n;
	long timeout = 0;
	int ch, fd, yes = 0, rc = 2;

	while ((ch = getopt(argc, argv, "+rwxyt:L:F:p:")) != -1) {
		switch (ch) {
		case 'r':
			s.tools |= TOOLS_READ;
			break;
		case 'w':
			s.tools |= TOOLS_WRITE;
			break;
		case 'x':
			s.tools |= TOOLS_EXEC;
			break;
		case 'y':
			yes = 1;
			break;
		case 't':
			errno = 0;
			timeout = strtol(optarg, &end, 10);
			if (errno || *end || timeout < 1 || timeout > QQ_TIMEOUT_MAX) {
				fputs(usage, stderr);
				return 2;
			}
			break;
		case 'L':
			logfile = optarg;
			break;
		case 'F':
			dir = optarg;
			break;
		case 'p':
			sel = optarg;
			break;
		default:
			fputs(usage, stderr);
			return 2;
		}
	}
	if (!sel || optind != argc) {
		fputs(usage, stderr);
		return 2;
	}

	/* claude keeps this process's stderr to itself, so what tools.c says
	 * there (what ran, what -y allowed) goes to qq to print instead. */
	signal(SIGPIPE, SIG_IGN);
	if (dir) {
		if ((fd = open_channel(dir, "err")) >= 0) {
			dup2(fd, STDERR_FILENO);
			close(fd);
		}
		s.wait_fd = open_channel(dir, "wait");
		tools_report_approvals(s.wait_fd);
	}
	if (logfile && log_open(logfile, err, sizeof err))
		fprintf(stderr, "qq: tool server: %s\n", err);

	if (check(sel, s.tools, yes, &timeout, err, sizeof err)) {
		log_printf("tool-server refused %s", err);
		fprintf(stderr, "qq: tool server: %s\n", err);
		goto out;
	}
	log_printf("tool-server start pid=%d model=%s tools=%s%s%s%s", (int)getpid(), sel,
		   s.tools & TOOLS_READ ? "r" : "", s.tools & TOOLS_WRITE ? "w" : "",
		   s.tools & TOOLS_EXEC ? "x" : "", yes ? " -y" : "");
	if (yes)
		tools_skip_approval();
	s.deadline_ms = proc_now_ms() + timeout * 1000LL;

	while ((n = getline(&line, &cap, stdin)) > 0) {
		cJSON *msg = cJSON_ParseWithLength(line, (size_t)n);
		const cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
		const cJSON *method = cJSON_GetObjectItemCaseSensitive(msg, "method");
		const cJSON *params = cJSON_GetObjectItemCaseSensitive(msg, "params");

		if (!msg) {
			reply_error(NULL, -32700, "parse error");
			continue;
		}
		/* Notifications, such as notifications/initialized, get no answer. */
		if (!id || cJSON_IsNull(id) || !cJSON_IsString(method)) {
			cJSON_Delete(msg);
			continue;
		}
		if (!strcmp(method->valuestring, "initialize"))
			reply(id, initialize(params));
		else if (!strcmp(method->valuestring, "ping"))
			reply(id, cJSON_CreateObject());
		else if (!strcmp(method->valuestring, "tools/list"))
			reply(id, list_tools(s.tools));
		else if (!strcmp(method->valuestring, "tools/call"))
			reply(id, call_tool(&s, params));
		else
			reply_error(id, -32601, "method not found");
		cJSON_Delete(msg);
	}
	log_printf("tool-server done");
	rc = 0;
out:
	free(line);
	history_free(&s.h);
	if (s.wait_fd >= 0)
		close(s.wait_fd);
	log_close();
	return rc;
}
