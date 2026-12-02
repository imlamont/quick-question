#include "openai.h"
#include "buf.h"
#include "history.h"
#include "http.h"
#include "log.h"
#include "mcp.h"
#include "qq.h"
#include "tools.h"

#include <cjson/cJSON.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *openai_url(const char *endpoint)
{
	static const char suffix[] = "/chat/completions";
	const size_t sl = sizeof suffix - 1;
	size_t n = strlen(endpoint);
	struct buf b = {0};

	while (n && endpoint[n - 1] == '/')
		n--;
	buf_append(&b, endpoint, n);
	if (n < sl || memcmp(endpoint + n - sl, suffix, sl))
		buf_append(&b, suffix, sl);
	return buf_steal(&b);
}

static void add_message(cJSON *messages, const char *role, const char *content)
{
	cJSON *m = cJSON_CreateObject();

	cJSON_AddStringToObject(m, "role", role);
	cJSON_AddStringToObject(m, "content", content);
	cJSON_AddItemToArray(messages, m);
}

static cJSON *new_request(const struct profile *p, const char *system, const char *user,
			  int tools)
{
	cJSON *req = cJSON_CreateObject(), *messages;

	cJSON_AddStringToObject(req, "model", p->model);
	messages = cJSON_AddArrayToObject(req, "messages");
	add_message(messages, "system", system);
	add_message(messages, "user", user);
	cJSON_AddFalseToObject(req, "stream");
	if (!isnan(p->temperature))
		cJSON_AddNumberToObject(req, "temperature", p->temperature);
	if (p->max_tokens > 0)
		cJSON_AddNumberToObject(req, "max_tokens", p->max_tokens);
	if (p->mcp_servers)
		mcp_add_tools(req, p->mcp_servers);
	tools_add_defs(req, tools);
	return req;
}

/* Append the assistant's tool-call turn, then one tool message per call.
 * Local tools run here; anything else goes to the MCP gateway. Returns the
 * number of calls actually carried out, so a round of nothing but repeats can
 * be told apart from progress. */
static int run_tools(struct http *c, const char *url, const struct profile *p, int tools,
		     cJSON *messages, const cJSON *tool_calls, struct history *h, int turn)
{
	cJSON *assistant = cJSON_CreateObject();
	const cJSON *tc;
	int done = 0;

	cJSON_AddStringToObject(assistant, "role", "assistant");
	cJSON_AddNullToObject(assistant, "content");
	cJSON_AddItemToObject(assistant, "tool_calls", cJSON_Duplicate(tool_calls, 1));
	cJSON_AddItemToArray(messages, assistant);

	log_printf("tool-round %d calls=%d", turn, cJSON_GetArraySize(tool_calls));
	cJSON_ArrayForEach(tc, tool_calls) {
		const cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
		const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
		const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
		long long waited_ms = 0;
		char *result, *sig = NULL;
		const char *earlier;
		cJSON *m;

		int flag = cJSON_IsString(name) ? tools_flag(name->valuestring) : 0;
		int refused = 0;

		/* Local and MCP calls are remembered alike: a model that repeats
		 * itself is answered from the record either way, whether that
		 * spares the user a second approval or the search engine a
		 * second identical query. */
		sig = history_sig(tc);
		if (sig && (earlier = history_find(h, sig))) {
			log_printf("tool-repeat %s answered from history", name->valuestring);
			result = history_replay(name->valuestring, earlier);
		} else {
			if (flag) {
				result = tools_call(tc, tools, c->deadline_ms, &waited_ms,
						    &refused);
				/* A write, edit or command that actually ran invalidates
				 * every remembered read. */
				if (!refused && flag != TOOLS_READ)
					history_forget_reads(h);
			} else {
				result = mcp_call(c, url, p->mcp_servers, tc);
			}
			done++;
			/* Only a local read goes stale when the machine changes; an
			 * MCP result is not ours to second-guess. */
			if (sig)
				history_add(h, sig, result, !refused && flag == TOOLS_READ);
		}
		free(sig);
		/* Time spent at an approval prompt doesn't count against -t. */
		c->deadline_ms += waited_ms;

		m = cJSON_CreateObject();
		cJSON_AddStringToObject(m, "role", "tool");
		cJSON_AddStringToObject(m, "tool_call_id", cJSON_IsString(id) ? id->valuestring : "");
		cJSON_AddStringToObject(m, "content", result);
		cJSON_AddItemToArray(messages, m);
		free(result);
	}
	return done;
}

char *openai_ask(const struct profile *p, const char *system, const char *user,
		 int tools, long timeout, char *err, size_t errlen)
{
	const char *key = p->api_key_env ? getenv(p->api_key_env) : NULL;
	char *chat_url = openai_url(p->endpoint), *tool_url = mcp_call_url(p->endpoint);
	char *reply = NULL;
	cJSON *req = new_request(p, system, user, tools), *res = NULL;
	const cJSON *msg, *content, *tool_calls;
	struct history h = {0};
	struct buf resp = {0};
	struct http c;
	long status;

	if (http_init(&c, key, timeout, err, errlen))
		goto out;

	/* Ask; while the model answers with tool calls, run them and ask again. */
	for (int turn = 0;; turn++) {
		cJSON_Delete(res);
		if (http_post_json(&c, chat_url, req, &status, &resp, &res, err, errlen))
			goto out;
		if (status >= 400) {
			snprintf(err, errlen, "HTTP %ld: %.300s", status, http_error_message(res, &resp));
			goto out;
		}

		msg = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(res, "choices"), 0);
		msg = cJSON_GetObjectItemCaseSensitive(msg, "message");
		content = cJSON_GetObjectItemCaseSensitive(msg, "content");
		tool_calls = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");

		if (!cJSON_IsArray(tool_calls) || cJSON_GetArraySize(tool_calls) == 0) {
			if (!cJSON_IsString(content))
				snprintf(err, errlen, "unexpected response: %.200s",
					 resp.data ? resp.data : "(empty body)");
			else if (!(reply = strdup(content->valuestring)))
				snprintf(err, errlen, "out of memory");
			goto out;
		}
		if (turn == QQ_MAX_TOOL_ROUNDS) {
			snprintf(err, errlen, "model still calling tools after %d rounds",
				 QQ_MAX_TOOL_ROUNDS);
			goto out;
		}
		if (!run_tools(&c, tool_url, p, tools,
			       cJSON_GetObjectItemCaseSensitive(req, "messages"), tool_calls, &h,
			       turn)) {
			snprintf(err, errlen, "the model kept repeating tool calls it had already "
					      "made, so qq stopped");
			goto out;
		}
	}
out:
	history_free(&h);
	cJSON_Delete(res);
	cJSON_Delete(req);
	http_free(&c);
	buf_free(&resp);
	free(chat_url);
	free(tool_url);
	return reply;
}
