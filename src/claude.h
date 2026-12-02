#ifndef QQ_CLAUDE_H
#define QQ_CLAUDE_H

#include "config.h"

#include <stddef.h>

/* Ask through the Claude Code CLI, for a gateway with "claude_code": true. Runs
 * `claude -p` with the profile's model and the system prompt, the user prompt
 * on its stdin, and Claude Code's own tools, MCP servers, slash commands and
 * session saving turned off, so it answers like any other model. claude signs
 * in however it is already signed in. Returns the malloc'd reply, or NULL with
 * a message in err. */
char *claude_ask(const struct profile *p, const char *system, const char *user,
		 long timeout, char *err, size_t errlen);

#endif
