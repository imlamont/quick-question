#include "history.h"
#include "buf.h"

#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* "name\x1farguments" for a tool call, or NULL if it has no name. Models that
 * loop repeat their own output, so comparing the arguments as they arrive is
 * enough; qq doesn't try to normalize equivalent JSON. */
char *history_sig(const cJSON *tool_call)
{
	const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tool_call, "function");
	const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
	const cJSON *args = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
	struct buf b = {0};

	if (!cJSON_IsString(name))
		return NULL;
	buf_appendf(&b, "%s\x1f", name->valuestring);
	if (cJSON_IsString(args)) {
		buf_puts(&b, args->valuestring);
	} else if (args) {
		char *text = cJSON_PrintUnformatted(args);

		if (text) {
			buf_puts(&b, text);
			cJSON_free(text);
		}
	}
	return buf_steal(&b);
}

const char *history_find(const struct history *h, const char *sig)
{
	for (size_t i = 0; i < h->n; i++)
		if (!strcmp(h->sig[i], sig))
			return h->result[i];
	return NULL;
}

void history_add(struct history *h, const char *sig, const char *result, int is_read)
{
	if (h->n == h->cap) {
		h->cap = h->cap ? h->cap * 2 : 8;
		h->sig = realloc(h->sig, h->cap * sizeof *h->sig);
		h->result = realloc(h->result, h->cap * sizeof *h->result);
		h->is_read = realloc(h->is_read, h->cap * sizeof *h->is_read);
		if (!h->sig || !h->result || !h->is_read) {
			fputs("qq: out of memory\n", stderr);
			exit(1);
		}
	}
	if (!(h->sig[h->n] = strdup(sig)) || !(h->result[h->n] = strdup(result))) {
		fputs("qq: out of memory\n", stderr);
		exit(1);
	}
	h->is_read[h->n] = is_read;
	h->n++;
}

void history_forget_reads(struct history *h)
{
	size_t kept = 0;

	for (size_t i = 0; i < h->n; i++) {
		if (h->is_read[i]) {
			free(h->sig[i]);
			free(h->result[i]);
			continue;
		}
		h->sig[kept] = h->sig[i];
		h->result[kept] = h->result[i];
		h->is_read[kept] = h->is_read[i];
		kept++;
	}
	h->n = kept;
}

void history_free(struct history *h)
{
	for (size_t i = 0; i < h->n; i++) {
		free(h->sig[i]);
		free(h->result[i]);
	}
	free(h->sig);
	free(h->result);
	free(h->is_read);
	*h = (struct history){0};
}

char *history_replay(const char *name, const char *earlier)
{
	struct buf b = {0};

	buf_appendf(&b, "error: you already called %s with exactly these arguments, so qq did "
		       "not do it again. The earlier result was:\n%s", name, earlier);
	return buf_steal(&b);
}
