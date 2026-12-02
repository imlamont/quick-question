#ifndef QQ_TOOLS_H
#define QQ_TOOLS_H

/* Local tools the model may use, enabled with -r, -w and -x.
 *
 * qq defines these tools for the model and runs them itself. Reads inside the
 * working directory run directly; writes, edits, commands and reads outside
 * it are confirmed on the terminal first. */

#include "buf.h"

struct cJSON;

enum {
	TOOLS_READ = 1,  /* -r: read_file, list_directory, search_files */
	TOOLS_WRITE = 2, /* -w: write_file, edit_file */
	TOOLS_EXEC = 4,  /* -x: run_command */
};

/* Add OpenAI function definitions for the enabled tools to req's "tools"
 * array, creating it if needed. */
void tools_add_defs(struct cJSON *req, int enabled);

/* System-prompt text telling the model it has tools and how approval works. */
void tools_describe(struct buf *out, int enabled);

/* The TOOLS_* flag that enables tool name, or 0 if it isn't a local tool. */
int tools_flag(const char *name);

/* Answer every approval prompt with yes, showing it on stderr instead of
 * asking. This is what -y does, and qq.c calls it only after checking that the
 * gateway has "allow_danger": true. Nothing else may call it: it is the one
 * route by which a write, an edit or a command happens unapproved, and it works
 * with no terminal at all, so a run in a script or a cron job is no longer
 * stopped by the absence of one. */
void tools_skip_approval(void);

/* The longest an approval prompt waits for an answer before counting it as no. */
#define APPROVAL_TIMEOUT_MS (120 * 1000)

/* Tell fd about every approval prompt put to the terminal: "ask" as it is put,
 * then, on a line of its own, the milliseconds it took to answer. Only qq's
 * tool server sets this, so that qq, which is waiting on claude, can stop
 * counting -t while the user decides. */
void tools_report_approvals(int fd);

enum { TOOLS_ANSWER_NO = 0, TOOLS_ANSWER_YES = 1, TOOLS_ANSWER_TIMEOUT = -2 };

/* Read one y/N answer from fd, waiting at most timeout_ms. End of input counts
 * as no, so an unattended prompt can't wait forever. */
int tools_read_answer(int fd, long long timeout_ms);

/* Run one assistant tool_call for a local tool. Time spent waiting for the
 * user's approval is added to *waited_ms; commands are killed at deadline_ms
 * plus that time. *refused is set when an approval prompt was answered no,
 * timed out, or could not be shown, so the caller can reuse that answer rather
 * than ask again. Always returns malloc'd text for the tool message, starting
 * with "error: " when nothing was done. */
char *tools_call(const struct cJSON *tool_call, int enabled, long long deadline_ms,
		 long long *waited_ms, int *refused);

/* 1 if path resolves inside the working directory, following symlinks. A path
 * that doesn't exist yet is judged by its parent directory. */
int tools_inside_cwd(const char *path);

/* text with its single occurrence of old_text replaced by new_text (malloc'd).
 * Returns NULL, with *count set to the number of occurrences, unless there is
 * exactly one. */
char *tools_replace_once(const char *text, const char *old_text, const char *new_text,
			 size_t *count);

#endif
