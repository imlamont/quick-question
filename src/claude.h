#ifndef QQ_CLAUDE_H
#define QQ_CLAUDE_H

#include "config.h"

#include <stddef.h>

/* What -r, -w, -x, -y and -L asked for, so claude can be given qq's tools. */
struct claude_tools {
	int enabled;        /* TOOLS_* mask; 0 runs claude with no tools at all */
	int skip_approval;  /* -y, already checked against allow_danger */
	const char *self;   /* how to run this qq again, as the tool server */
	const char *log;    /* the -L file, or NULL */
};

/* Ask through the Claude Code CLI, for a gateway with "claude_code": true. Runs
 * `claude -p` with the profile's model and the system prompt, the user prompt
 * on its stdin, and Claude Code's own tools, MCP servers, slash commands and
 * session saving turned off, so it answers like any other model. claude signs
 * in however it is already signed in.
 *
 * When t->enabled is set, claude also gets qq's own tools by running
 * `qq --tool-server` (toolserver.c) as its only MCP server: approval, limits
 * and logging stay qq's, and time spent at approval prompts doesn't count
 * against timeout. Returns the malloc'd reply, or NULL with a message in err. */
char *claude_ask(const struct profile *p, const char *system, const char *user,
		 const struct claude_tools *t, long timeout, char *err, size_t errlen);

#endif
