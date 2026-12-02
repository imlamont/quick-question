#ifndef QQ_TOOLSERVER_H
#define QQ_TOOLSERVER_H

/* `qq --tool-server`: qq's local tools as an MCP server on stdin and stdout,
 * for the `claude -p` that a claude_code gateway runs when -r, -w or -x is
 * given. claude.c starts it through claude's --mcp-config; nobody types it.
 *
 * argv[0] is "--tool-server", then:
 *   -p gateway/model  the model qq resolved (required); its config is loaded
 *                     again and every flag below is checked against it
 *   -r -w -x -y       as for qq
 *   -t secs           the deadline for commands, before approval time
 *   -L file           append to qq's -L log
 *   -F dir            report to qq through dir/err (stderr) and dir/wait
 *                     (approval time, in ms, one number per line)
 *
 * Returns the exit status: 0 when claude closes stdin, 2 for a usage or config
 * error. */
int tool_server(int argc, char **argv);

#endif
