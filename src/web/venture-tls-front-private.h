/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_TLS_FRONT_PRIVATE_H
#define VENTURE_TLS_FRONT_PRIVATE_H
#include <venture.h>
/* Unfinished handshakes at once. Each one holds a worker of GLib's shared
 * GTask pool, which starts at ten, so this leaves the process's own jobs
 * room; the per-peer share keeps one address from taking every place. */
#define VENTURE_TLS_FRONT_MAX_HANDSHAKES (6)
#define VENTURE_TLS_FRONT_MAX_PEER_HANDSHAKES (3)
/* Seconds for each step: the first byte, the queue and the handshake. A
 * shorter server.request_timeout shortens it. */
#define VENTURE_TLS_FRONT_TIMEOUT (10)
gboolean venture_tls_front_start(SoupServer *server, GTlsCertificate *certificate, GSocketAddress *address, gint backlog, guint request_timeout, guint16 *port, GError **error);
void venture_tls_front_stop(SoupServer *server);
GSocket *venture_tls_front_message_socket(SoupServerMessage *message);
#endif
