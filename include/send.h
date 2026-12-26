#ifndef SEND_H
#define SEND_H

#include "agent.h"

/*
 * The send tool: sends data to a service, and only to the ones named for this
 * agent. The opposite of fetch in every default:
 *
 *   - an agent without send_hosts can send nowhere
 *   - a host is matched exactly, port included; subdomains are not covered
 *   - a redirect is never followed, because the data would go with it
 *   - a person is asked before each request, unless that was turned off
 *
 * The agent chooses the method (POST, PUT or PATCH), the URL, the body, its
 * content type, and the NAME of a credential. It cannot set a header: those
 * come from the credentials file (credentials.h), and what they contain is
 * taken out of the answer before the agent sees it.
 *
 * A local address is allowed here when it is on the list. Somebody wrote it
 * there on purpose.
 */

#define SEND_TIMEOUT_SEC 60L

/* Is this "host" or "host:port", as it may appear in send_hosts? */
int send_host_valid(const char *entry);

/*
 * May this agent send to this URL? Returns 1 and writes the host as it is
 * matched ("example.com", "example.com:8443") and the URL as it will be
 * requested, or 0 and the reason.
 */
int send_check_url(const agent_t *agent, const char *url, char *clean, size_t clean_size,
                   char *host, size_t host_size, int *encrypted, char *why, size_t why_size);

/*
 * What a person needs to see to say yes: method, address, credential, size, and
 * as much of the body as fits.
 */
void send_describe(const char *input_json, char *out, size_t out_size);

#endif
