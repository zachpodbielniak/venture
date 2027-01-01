/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include "venture-http-limits-private.h"
#include "venture-tls-front-private.h"

/*
 * The TLS listener (VENTURE #1135).
 *
 * glib-networking runs an asynchronous handshake on GLib's shared GTask
 * pool, and libsoup's own listener starts one the moment it accepts. A
 * client that connects and says nothing therefore holds a worker, and with
 * enough of them every other g_task_run_in_thread() job in the process --
 * mail, bank feeds, forges -- waits behind strangers who never signed in.
 * libsoup has no public hook between its accept and its handshake.
 *
 * So VENTURE accepts for itself. A connection costs no worker until its
 * first byte arrives, a bounded number of handshakes run at once, every
 * step has a deadline, and libsoup is given the connection only when it is
 * encrypted. soup_server_accept_iostream() always speaks HTTP/1, which is
 * all VENTURE serves (venture_http_limits_validate() refuses HTTP/2).
 *
 * Everything here runs on the thread that started the listener; only
 * glib-networking's half of a handshake does not.
 */
#define FRONT_KEY "venture-tls-front"
#define FRONT_SOCKET_KEY "venture-tls-front-socket"
#define FRONT_ACCEPT_RETRY_MS (100)

typedef enum {
	FRONT_WAITING,
	FRONT_QUEUED,
	FRONT_HANDSHAKING
} FrontState;
typedef struct {
	grefcount refs;
	SoupServer *server; /* unowned; NULL once stopped */
	GMainContext *context;
	GTlsCertificate *certificate;
	GSocket *listener;
	GSource *accept;
	GQueue pending; /* FrontConnection, oldest first */
	guint handshakes, timeout;
} Front;
typedef struct {
	Front *front;
	GSocket *socket;
	GSocketAddress *remote;
	GIOStream *stream;
	GCancellable *cancel;
	GSource *readable, *deadline;
	FrontState state;
} FrontConnection;
static void front_accept_watch(Front *front);

static void front_unref(Front *front)
{
	if (!g_ref_count_dec(&front->refs)) return;
	g_clear_object(&front->listener); g_object_unref(front->certificate);
	g_main_context_unref(front->context); g_free(front);
}
static void front_source_clear(GSource **source)
{
	if (*source) { g_source_destroy(*source); g_source_unref(*source); *source = NULL; }
}
static void front_connection_free(FrontConnection *connection)
{
	front_source_clear(&connection->readable); front_source_clear(&connection->deadline);
	g_clear_object(&connection->stream); g_clear_object(&connection->cancel);
	g_clear_object(&connection->remote); g_clear_object(&connection->socket);
	front_unref(connection->front); g_free(connection);
}
/* Ends a connection that libsoup has not been given. One in a handshake is
 * freed by the handshake's own callback, which still has to arrive: the
 * shutdown and the cancel are what make it arrive now. */
static void front_connection_drop(FrontConnection *connection)
{
	g_socket_shutdown(connection->socket, TRUE, TRUE, NULL);
	if (connection->state == FRONT_HANDSHAKING)
	{
		front_source_clear(&connection->deadline);
		g_cancellable_cancel(connection->cancel);
		return;
	}
	g_queue_remove(&connection->front->pending, connection);
	g_socket_close(connection->socket, NULL);
	front_connection_free(connection);
}
static gboolean front_expired(gpointer data)
{
	FrontConnection *connection = data;
	front_connection_drop(connection);
	return G_SOURCE_REMOVE;
}
static void front_deadline_reset(FrontConnection *connection)
{
	front_source_clear(&connection->deadline);
	connection->deadline = g_timeout_source_new_seconds(connection->front->timeout);
	g_source_set_callback(connection->deadline, front_expired, connection, NULL);
	g_source_attach(connection->deadline, connection->front->context);
}
/* Whether two connections come from one client. An IPv6 client usually owns
 * its whole /64, so that is what is compared. */
static gboolean front_same_peer(GSocketAddress *a, GSocketAddress *b)
{
	GInetAddress *first, *second;
	if (!G_IS_INET_SOCKET_ADDRESS(a) || !G_IS_INET_SOCKET_ADDRESS(b)) return FALSE;
	first = g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(a));
	second = g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(b));
	if (g_inet_address_get_family(first) != g_inet_address_get_family(second)) return FALSE;
	/* ::ffff:a.b.c.d puts every IPv4 client of a dual-stack listener in
	 * one /64, so those are compared whole. */
	if (g_inet_address_get_family(first) == G_SOCKET_FAMILY_IPV6 &&
	    memcmp(g_inet_address_to_bytes(first), "\0\0\0\0\0\0\0\0\0\0\377\377", 12))
		return !memcmp(g_inet_address_to_bytes(first), g_inet_address_to_bytes(second), 8);
	return g_inet_address_equal(first, second);
}
static gboolean front_peer_has_room(Front *front, FrontConnection *candidate)
{
	GList *item;
	guint count = 0;
	for (item = front->pending.head; item; item = item->next)
	{
		FrontConnection *other = item->data;
		if (other->state == FRONT_HANDSHAKING && front_same_peer(other->remote, candidate->remote)) count++;
	}
	return count < VENTURE_TLS_FRONT_MAX_PEER_HANDSHAKES;
}
/* The socket's peer as an object of this connection's own, carrying the
 * socket. libsoup reports no socket for a stream it was handed, but it gives
 * back this very object for every message on it. Not the socket's own
 * address object: the socket caches that one, and the two would keep each
 * other alive. */
static GSocketAddress *front_remote_address(GSocket *socket)
{
	g_autoptr(GSocketAddress) peer = g_socket_get_remote_address(socket, NULL);
	GSocketAddress *remote;
	GInetSocketAddress *inet;
	if (!peer || !G_IS_INET_SOCKET_ADDRESS(peer)) return NULL;
	inet = G_INET_SOCKET_ADDRESS(peer);
	remote = g_object_new(G_TYPE_INET_SOCKET_ADDRESS,
		"address", g_inet_socket_address_get_address(inet),
		"port", (guint)g_inet_socket_address_get_port(inet),
		"scope-id", g_socket_address_get_family(peer) == G_SOCKET_FAMILY_IPV6 ? g_inet_socket_address_get_scope_id(inet) : 0, NULL);
	g_object_set_data_full(G_OBJECT(remote), FRONT_SOCKET_KEY, g_object_ref(socket), g_object_unref);
	return remote;
}
static void front_dispatch(Front *front);
static void front_handshaken(GObject *object, GAsyncResult *result, gpointer data)
{
	FrontConnection *connection = data;
	Front *front = connection->front;
	g_autoptr(GSocketAddress) local = NULL;
	gboolean complete = g_tls_connection_handshake_finish(G_TLS_CONNECTION(object), result, NULL);
	g_ref_count_inc(&front->refs);
	front->handshakes--;
	g_queue_remove(&front->pending, connection);
	/* The deadline may have shut the socket after the last byte of a good
	 * handshake; that connection is gone all the same. */
	if (complete && front->server && !g_cancellable_is_cancelled(connection->cancel))
		local = g_socket_get_local_address(connection->socket, NULL);
	if (local)
	{
		g_main_context_push_thread_default(front->context);
		soup_server_accept_iostream(front->server, connection->stream, local, connection->remote, NULL);
		g_main_context_pop_thread_default(front->context);
	}
	else
	{
		g_socket_shutdown(connection->socket, TRUE, TRUE, NULL);
		g_socket_close(connection->socket, NULL);
	}
	front_connection_free(connection);
	front_dispatch(front);
	front_unref(front);
}
/* Takes the connection into its handshake, or frees it. */
static void front_handshake(FrontConnection *connection)
{
	static const gchar *const protocols[] = { "http/1.1", "http/1.0", NULL };
	Front *front = connection->front;
	g_autoptr(GSocketConnection) plain = g_socket_connection_factory_create_connection(connection->socket);
	g_autoptr(GError) error = NULL;
	g_socket_set_option(connection->socket, IPPROTO_TCP, TCP_NODELAY, 1, NULL);
	/* The worker reads with blocking calls; they end with the deadline. */
	g_socket_set_timeout(connection->socket, front->timeout);
	connection->stream = g_initable_new(g_tls_backend_get_server_connection_type(g_tls_backend_get_default()), NULL, &error,
		"base-io-stream", plain, "certificate", front->certificate,
		"require-close-notify", FALSE, "advertised-protocols", protocols, NULL);
	if (!connection->stream)
	{
		g_message("TLS connection refused: %s", error->message);
		front_connection_drop(connection);
		return;
	}
	connection->state = FRONT_HANDSHAKING; front->handshakes++;
	connection->cancel = g_cancellable_new();
	front_deadline_reset(connection);
	g_main_context_push_thread_default(front->context);
	g_tls_connection_handshake_async(G_TLS_CONNECTION(connection->stream), G_PRIORITY_DEFAULT,
		connection->cancel, front_handshaken, connection);
	g_main_context_pop_thread_default(front->context);
}
/* Starts what may start, oldest first. A connection whose address has its
 * share already is passed over, not waited for. */
static void front_dispatch(Front *front)
{
	GList *item = front->pending.head;
	while (front->server && item && front->handshakes < VENTURE_TLS_FRONT_MAX_HANDSHAKES)
	{
		FrontConnection *connection = item->data;
		item = item->next;
		if (connection->state == FRONT_QUEUED && front_peer_has_room(front, connection)) front_handshake(connection);
	}
}
static gboolean front_readable(GSocket *socket, GIOCondition condition, gpointer data)
{
	FrontConnection *connection = data;
	gchar byte;
	gssize got = recv(g_socket_get_fd(socket), &byte, 1, MSG_PEEK | MSG_DONTWAIT);
	(void)condition;
	if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return G_SOURCE_CONTINUE;
	/* Readable is also how a hang-up looks. Only a byte earns a worker. */
	if (got <= 0)
	{
		front_connection_drop(connection);
		return G_SOURCE_REMOVE;
	}
	front_source_clear(&connection->readable);
	connection->state = FRONT_QUEUED;
	front_deadline_reset(connection);
	front_dispatch(connection->front);
	return G_SOURCE_REMOVE;
}
/* Makes a place under server.max_connections for one more. The oldest
 * client that has sent nothing gives way first: an honest one that only
 * connected early loses nothing it cannot open again. */
static gboolean front_make_room(Front *front)
{
	GList *item;
	if (venture_http_limits_has_room(front->server, front->pending.length)) return TRUE;
	for (item = front->pending.head; item; item = item->next)
	{
		FrontConnection *connection = item->data;
		if (connection->state != FRONT_WAITING) continue;
		front_connection_drop(connection);
		return venture_http_limits_has_room(front->server, front->pending.length);
	}
	return FALSE;
}
static gboolean front_accept_again(gpointer data)
{
	Front *front = data;
	front_source_clear(&front->accept);
	front_accept_watch(front);
	return G_SOURCE_REMOVE;
}
static gboolean front_accept(GSocket *listener, GIOCondition condition, gpointer data)
{
	Front *front = data;
	FrontConnection *connection;
	g_autoptr(GSocketAddress) remote = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocket) socket = g_socket_accept(listener, NULL, &error);
	(void)condition;
	if (!socket)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)) return G_SOURCE_CONTINUE;
		/* Out of descriptors, most likely. The listener stays readable, so
		 * trying again at once would spin; giving up would end HTTPS. */
		g_message("Cannot accept a TLS connection: %s", error->message);
		front_source_clear(&front->accept);
		front->accept = g_timeout_source_new(FRONT_ACCEPT_RETRY_MS);
		g_source_set_callback(front->accept, front_accept_again, front, NULL);
		g_source_attach(front->accept, front->context);
		return G_SOURCE_REMOVE;
	}
	remote = front_remote_address(socket);
	/* No address: the client is gone already. Dropping the last reference
	 * closes the socket, here and when there is no room. */
	if (!remote) return G_SOURCE_CONTINUE;
	if (!front_make_room(front)) return G_SOURCE_CONTINUE;
	connection = g_new0(FrontConnection, 1);
	connection->front = front; g_ref_count_inc(&front->refs);
	connection->socket = g_steal_pointer(&socket); connection->remote = g_steal_pointer(&remote);
	connection->state = FRONT_WAITING;
	g_queue_push_tail(&front->pending, connection);
	front_deadline_reset(connection);
	connection->readable = g_socket_create_source(connection->socket, G_IO_IN, NULL);
	g_source_set_callback(connection->readable, G_SOURCE_FUNC(front_readable), connection, NULL);
	g_source_attach(connection->readable, front->context);
	return G_SOURCE_CONTINUE;
}
static void front_accept_watch(Front *front)
{
	front->accept = g_socket_create_source(front->listener, G_IO_IN, NULL);
	g_source_set_callback(front->accept, G_SOURCE_FUNC(front_accept), front, NULL);
	g_source_attach(front->accept, front->context);
}
static void front_stop(Front *front)
{
	GList *item;
	front->server = NULL;
	front_source_clear(&front->accept);
	if (front->listener) g_socket_close(front->listener, NULL);
	item = front->pending.head;
	while (item)
	{
		FrontConnection *connection = item->data;
		item = item->next;
		front_connection_drop(connection);
	}
}
static void front_destroy(gpointer data)
{
	Front *front = data;
	front_stop(front); front_unref(front);
}

/*
 * venture_tls_front_start:
 * @server: the server that answers the requests; its limits
 *   (venture_http_limits_install()) must be installed
 * @certificate: the certificate, with its private key
 * @address: where to listen; port 0 lets the kernel choose
 * @backlog: the listen backlog
 * @request_timeout: server.request_timeout, in seconds
 * @port: (out): the port that was bound
 * @error: return location for a #GError
 *
 * Listens for TLS in front of @server, on the caller's thread-default main
 * context. The listener lasts until venture_tls_front_stop() or @server's
 * end.
 *
 * Returns: %TRUE when it is listening
 */
gboolean venture_tls_front_start(SoupServer *server, GTlsCertificate *certificate, GSocketAddress *address, gint backlog, guint request_timeout, guint16 *port, GError **error)
{
	g_autoptr(GSocket) listener = NULL;
	g_autoptr(GSocketAddress) bound = NULL;
	Front *front;
	listener = g_socket_new(g_socket_address_get_family(address), G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, error);
	if (!listener) return FALSE;
	g_socket_set_blocking(listener, FALSE);
	g_socket_set_listen_backlog(listener, backlog);
	if (!g_socket_bind(listener, address, TRUE, error) || !g_socket_listen(listener, error)) return FALSE;
	bound = g_socket_get_local_address(listener, error);
	if (!bound) return FALSE;
	*port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
	front = g_new0(Front, 1);
	g_ref_count_init(&front->refs); g_queue_init(&front->pending);
	front->server = server; front->context = g_main_context_ref_thread_default();
	front->certificate = g_object_ref(certificate); front->listener = g_steal_pointer(&listener);
	front->timeout = MIN(request_timeout, (guint)VENTURE_TLS_FRONT_TIMEOUT);
	g_object_set_data_full(G_OBJECT(server), FRONT_KEY, front, front_destroy);
	front_accept_watch(front);
	return TRUE;
}

/*
 * venture_tls_front_stop:
 * @server: the server the listener was started for
 *
 * Stops listening and ends every connection @server was not given yet. It
 * does not wait for a handshake's worker. Nothing happens when @server has
 * no TLS listener.
 */
void venture_tls_front_stop(SoupServer *server)
{
	g_object_set_data(G_OBJECT(server), FRONT_KEY, NULL);
}

/*
 * venture_tls_front_message_socket:
 * @message: a message
 *
 * The socket @message came in on, whichever listener accepted it. Use this
 * and not soup_server_message_get_socket(), which has none for TLS here.
 *
 * Returns: (transfer none) (nullable): the socket
 */
GSocket *venture_tls_front_message_socket(SoupServerMessage *message)
{
	GSocket *socket = soup_server_message_get_socket(message);
	GSocketAddress *remote;
	if (socket) return socket;
	remote = soup_server_message_get_remote_address(message);
	return remote ? g_object_get_data(G_OBJECT(remote), FRONT_SOCKET_KEY) : NULL;
}
