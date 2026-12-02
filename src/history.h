#ifndef QQ_HISTORY_H
#define QQ_HISTORY_H

#include <stddef.h>

struct cJSON;

/* Tool calls already answered in this run, so a model that repeats one can't
 * make qq ask the user the same question twice, or spin on a call that changes
 * nothing. Reads are marked, because anything that alters the machine makes
 * them stale. Used by the chat loop in openai.c and by the tool server that a
 * claude_code gateway's claude talks to. Start from {0}. */
struct history {
	char **sig;
	char **result;
	int *is_read;
	size_t n, cap;
};

/* "name\x1farguments" for an OpenAI-style tool call, or NULL if it has no
 * name. malloc'd. */
char *history_sig(const struct cJSON *tool_call);

/* The result remembered for sig, or NULL. */
const char *history_find(const struct history *h, const char *sig);

void history_add(struct history *h, const char *sig, const char *result, int is_read);

/* Drop the remembered reads, so a read that follows a change is really done
 * again. Called whenever a write, edit or command was carried out. */
void history_forget_reads(struct history *h);

/* The result for a repeated call: what happened the first time, and a note that
 * qq did not do it again. malloc'd. */
char *history_replay(const char *name, const char *earlier);

void history_free(struct history *h);

#endif
