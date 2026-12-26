#ifndef CREDENTIALS_H
#define CREDENTIALS_H

#include <stddef.h>

/*
 * Credentials for the send tool: what a service wants to see before it accepts
 * something from us.
 *
 * They live in a file of their own, credentials.conf:
 *
 *   # name   host             header
 *   blog     example.com      Authorization: Bearer abc123
 *   notes    api.example.org  Authorization: Bearer xyz
 *   notes    api.example.org  Notes-Version: 2026-01-01
 *
 * WHY not .env, where the provider keys are: .env is loaded into the
 * environment, and every command an agent runs inherits the environment. This
 * file is opened by the send tool at the moment it sends, and by nothing else.
 *
 * WHY each one names its host: an agent may be allowed to send to two places.
 * Without this it could be talked into sending the credential of one to the
 * other.
 *
 * The agent knows only the names.
 */

#define CREDENTIAL_HEADERS_MAX 8
#define CREDENTIAL_HEADER_LEN  2048

typedef struct {
    char header[CREDENTIAL_HEADERS_MAX][CREDENTIAL_HEADER_LEN];
    int  count;
} credential_t;

/*
 * Finds the file: PIXELGO_CREDENTIALS_FILE, else ./credentials.conf, else
 * ~/.config/pixelgo/credentials.conf. Called once at start, because an agent
 * works in another directory: looked up later, "./credentials.conf" would be a
 * file the agents can write.
 */
void credentials_init(void);

/*
 * Reads the credential `name` for `host` ("example.com" or "example.com:8443").
 * Returns 1 and fills out, or 0 and says why, in words that carry no value from
 * the file. A file other users can read is refused.
 */
int credential_load(const char *name, const char *host, credential_t *out,
                    char *why, size_t why_size);

/* Overwrites the values. */
void credential_erase(credential_t *c);

/* Replaces every appearance of the values in text, in place. A server may
   repeat what it was sent, and the answer goes to the agent. */
void credential_redact(const credential_t *c, char *text);

#endif
