#ifndef ACCESS_H
#define ACCESS_H

#include "http_server.h"

/*
 * The access code: who may give this server orders.
 *
 * Everything the web interface does is a request to the API, and whoever can
 * make that request can create an agent and choose what it may run. Without a
 * code that includes the agents themselves: one allowed to run `make` could ask
 * for a second agent allowed to run `bash`.
 *
 * So the server makes a code at every start and refuses any API request that
 * does not carry it. The code is part of the link printed at start, after a
 * '#', which a browser never sends to a server and never writes to a log.
 *
 * Where the code lives, because that is the whole point:
 *   - in the memory of the server process, which is marked so that other
 *     processes of the same user cannot read it
 *   - not in the processes that run the agents: each one erases its copy
 *     before it does anything (access_forget)
 *   - not in the log, the environment, a workspace, or the PID file
 *   - in a file only when there is no terminal to print the link on (a
 *     service). Then it goes to the runtime directory, which is in memory, is
 *     readable by this user only, and is not among the paths an agent's
 *     commands may read. It is removed when the server stops.
 *
 * What this does not protect against: a program of the same user, started
 * outside pixelgo, that goes looking for it; and an agent's command on a system
 * where it runs unconfined (see confine.h). Those need the cage.
 */

/* Makes a new code. Returns 0 on success, -1 if the system gave no randomness. */
int access_init(void);

/*
 * Tells the person the link. On a terminal it is printed; otherwise it is
 * written to the runtime directory and only the way to read it is printed.
 * Does nothing the second time, so the daemon can call it before it detaches.
 * Returns -1 when there is neither a terminal nor a runtime directory, because
 * a server nobody can get into should not start.
 */
int access_announce(int port);

/* May this request reach a handler? The page itself and the two health checks
   need no code: they carry nothing about the user's work. Without a code -
   access_init() was never called - nothing else is allowed. */
int access_allowed(const http_req_t *req);

/* Erases the code from this process, and the copy the request carried. */
void access_forget(http_req_t *req);

/* Removes what access_announce wrote. */
void access_shutdown(void);

/* `pixelgo serve link`: prints the link of a server that has no terminal.
   Returns 0 if there is one. */
int access_print_link(void);

#endif
