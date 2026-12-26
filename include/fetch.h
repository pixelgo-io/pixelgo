#ifndef FETCH_H
#define FETCH_H

#include "agent.h"
#include <sys/socket.h>

/*
 * The fetch tool: reads one web page. Information comes in; as little as
 * possible goes out, and what does go out is decided here, not by the model.
 *
 * What a fetch sends, in full:
 *
 *   GET <path and query> HTTP/1.1 (or HTTP/2)
 *   Host: <the host in the URL>
 *   User-Agent: pixelgo/<version>
 *   Accept: the text types it can return
 *   Accept-Encoding: the compressions libcurl can undo
 *
 * The URL is the only thing the model chooses. There is no method, header,
 * cookie, credential or body to set, because the tool has no input for one.
 *
 * Where it may go:
 *   - http and https only. file:// would read past the sandbox.
 *   - public addresses only. The check is made on the address being connected
 *     to, after the name was resolved, so a public name that points at this
 *     machine or at the home network is refused as well.
 *   - only the agent's fetch_hosts, when it has any.
 * A redirect is a new request and goes through all of it again.
 *
 * What this does NOT do: the URL itself is a way out. An agent that knows a
 * secret can put it in a query string. That is why every URL is logged in full
 * and why fetch_hosts exists.
 */

#define FETCH_URL_MAX 2048
#define FETCH_REDIRECTS_MAX 5
#define FETCH_TIMEOUT_SEC 30L      /* for the whole fetch, redirects included */

/* Is this an address on the public internet - not this machine, not the local
   network, not a reserved range? */
int fetch_address_is_public(const struct sockaddr *sa);

/*
 * May this agent fetch this URL? Everything that can be decided before a
 * connection is made. On refusal returns 0 and writes the reason, worded for
 * the model, to why. On success, clean receives the URL as it will be requested
 * and host its host name.
 */
int fetch_check_url(const agent_t *agent, const char *url,
                    char *clean, size_t clean_size,
                    char *host, size_t host_size,
                    char *why, size_t why_size);

/* Is this a plain host name, as it may appear in fetch_hosts? "example.com",
   not "https://example.com/" or "*.example.com". */
int fetch_host_valid(const char *host);

/* Replaces every byte that is not part of valid UTF-8, and every control
   character except tab and newline. One bad byte in a page would otherwise make
   the whole request to the model invalid. Works in place, keeps the length. */
void fetch_clean_text(char *text, size_t len);

/* The proxy the operator configured for this URL, "" if none. */
const char *fetch_proxy_for(const char *url);

/* For the tests only, which need a server and have no public one. Nothing
   reads it from the environment or from a config file. */
extern int fetch_test_allow_local;

#endif
