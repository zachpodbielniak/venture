/*
 * venture-ai-fetch.c - Fetching a page whose address a model chose
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "venture.h"
#include "ai/venture-ai-fetch-private.h"

#include <string.h>

#define VENTURE_AI_FETCH_TIMEOUT       (20)
/* A shop's short link takes two or three; more is a loop. */
#define VENTURE_AI_FETCH_MAX_REDIRECTS (5)

/*
 * Whether an address is one the server can reach but the operator did not
 * mean to expose.
 *
 * This is the heart of the fetch tool's safety. The model chooses the URL,
 * and a model can be talked into choosing one by anything it reads --
 * including the page it was just asked to summarise. Without this check,
 * "fetch this listing" reaches the cloud metadata endpoint, the PostgreSQL
 * port on the container network, or a router's admin page, and the reply
 * hands the contents straight back to whoever planted the link.
 *
 * Returns: %TRUE if the address must not be fetched
 */
static gboolean
venture_ai_address_is_private(GInetAddress *address)
{
	if (g_inet_address_get_is_loopback(address) ||
	    g_inet_address_get_is_link_local(address) ||
	    g_inet_address_get_is_site_local(address) ||
	    g_inet_address_get_is_any(address) ||
	    g_inet_address_get_is_multicast(address) ||
	    g_inet_address_get_is_mc_global(address) ||
	    g_inet_address_get_is_mc_link_local(address) ||
	    g_inet_address_get_is_mc_node_local(address) ||
	    g_inet_address_get_is_mc_org_local(address) ||
	    g_inet_address_get_is_mc_site_local(address))
		return TRUE;

	/*
	 * 169.254.169.254 is site-local and therefore already refused, but
	 * the carrier-grade NAT range 100.64.0.0/10 is not covered by any
	 * GLib predicate and is routable inside plenty of hosting networks.
	 */
	if (G_SOCKET_FAMILY_IPV4 == g_inet_address_get_family(address))
	{
		const guint8 *bytes;

		bytes = g_inet_address_to_bytes(address);

		if ((100 == bytes[0]) && (bytes[1] >= 64) && (bytes[1] <= 127))
			return TRUE;

		/* "This network": Linux routes some of it to the host. */
		if (0 == bytes[0])
			return TRUE;
	}
	else if (G_SOCKET_FAMILY_IPV6 == g_inet_address_get_family(address))
	{
		static const guint8 mapped[12] =
			{ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
		static const guint8 nat64[12] =
			{ 0, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0 };
		const guint8 *bytes;

		bytes = g_inet_address_to_bytes(address);

		/* Unique local, fc00::/7: what a container network uses.
		 * GLib's site-local test knows only the older fec0::/10. */
		if (0xfc == (bytes[0] & 0xfe))
			return TRUE;

		/* An IPv4 address written as IPv6 is judged as the IPv4 one:
		 * ::ffff:127.0.0.1 is this machine. */
		if ((0 == memcmp(bytes, mapped, sizeof(mapped))) ||
		    (0 == memcmp(bytes, nat64, sizeof(nat64))))
		{
			g_autoptr(GInetAddress) inner = NULL;

			inner = g_inet_address_new_from_bytes(bytes + 12,
			                                      G_SOCKET_FAMILY_IPV4);

			return venture_ai_address_is_private(inner);
		}
	}

	return FALSE;
}

/*
 * Resolves @host and refuses it if any address it answers to is private.
 *
 * Every address, not just the first: a name that resolves to both a public
 * and a private address would otherwise be fetchable by retrying until the
 * resolver returns the one that works.
 *
 * Returns: %TRUE if the host may be fetched
 */
static gboolean
venture_ai_host_is_public(
	const gchar	 *host,
	GError		**error
){
	g_autoptr(GResolver) resolver = NULL;
	g_autoptr(GError) local_error = NULL;
	GList *addresses;
	GList *l;
	gboolean allowed;

	resolver = g_resolver_get_default();
	addresses = g_resolver_lookup_by_name(resolver, host, NULL, &local_error);

	if (NULL == addresses)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NETWORK,
		            "Cannot resolve \"%s\": %s", host,
		            (NULL != local_error) ? local_error->message
		                                  : "unknown failure");
		return FALSE;
	}

	allowed = TRUE;

	for (l = addresses; NULL != l; l = l->next)
	{
		if (venture_ai_address_is_private(l->data))
		{
			allowed = FALSE;
			break;
		}
	}

	g_resolver_free_addresses(addresses);

	if (!allowed)
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
		            "\"%s\" resolves to a private address. Only public "
		            "web addresses can be fetched.", host);

	return allowed;
}

gboolean
venture_ai_url_is_fetchable(
	const gchar	 *url,
	GError		**error
){
	g_autoptr(GUri) uri = NULL;
	const gchar *scheme;
	const gchar *host;

	if (venture_string_is_empty(url))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT,
		                    "A url is required");
		return FALSE;
	}

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);

	if (NULL == uri)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" is not a valid URL", url);
		return FALSE;
	}

	/* http and https only: file://, gopher:// and friends are not the
	 * web, and one of them reads the server's own disk. */
	scheme = g_uri_get_scheme(uri);

	if ((0 != g_strcmp0(scheme, "http")) && (0 != g_strcmp0(scheme, "https")))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
		            "Only http and https addresses can be fetched, not "
		            "\"%s\"", scheme);
		return FALSE;
	}

	host = g_uri_get_host(uri);

	if (venture_string_is_empty(host))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT,
		                    "That URL has no host");
		return FALSE;
	}

	return venture_ai_host_is_public(host, error);
}

/* What the connection guard needs to stop one request. */
typedef struct
{
	VentureAiFetchAddressFunc	 refused;
	GCancellable			*cancellable;
	gboolean			 private_address;
} VentureAiFetchGuard;

/*
 * Judges the address a connection is really being made to. The check of
 * the URL resolved the name once and the connection resolves it again, so
 * a name whose answer changes in between passes the first with a public
 * address and connects to a private one. This runs before a byte of the
 * request is sent. Behind a proxy the peer is the operator's proxy, which
 * may well be private and resolves the name itself.
 */
static void
venture_ai_fetch_on_network_event(
	SoupMessage		*message,
	GSocketClientEvent	 event,
	GIOStream		*connection,
	gpointer		 user_data
){
	VentureAiFetchGuard *guard = user_data;
	g_autoptr(GSocketAddress) remote = NULL;

	(void)message;

	if (((G_SOCKET_CLIENT_CONNECTING != event) &&
	     (G_SOCKET_CLIENT_CONNECTED != event)) ||
	    !G_IS_SOCKET_CONNECTION(connection))
		return;

	remote = g_socket_connection_get_remote_address(
		G_SOCKET_CONNECTION(connection), NULL);

	if ((NULL == remote) || G_IS_PROXY_ADDRESS(remote) ||
	    !G_IS_INET_SOCKET_ADDRESS(remote))
		return;

	if (guard->refused(g_inet_socket_address_get_address(
		G_INET_SOCKET_ADDRESS(remote))))
	{
		guard->private_address = TRUE;
		g_cancellable_cancel(guard->cancellable);
	}
}

static void
venture_ai_fetch_forward_cancel(
	GCancellable	*cancellable,
	gpointer	 user_data
){
	(void)cancellable;
	g_cancellable_cancel(G_CANCELLABLE(user_data));
}

/* One request, with no redirect followed. */
static GBytes *
venture_ai_fetch_hop(
	SoupSession			 *session,
	SoupMessage			 *message,
	VentureAiFetchAddressFunc	  refused,
	GCancellable			 *cancellable,
	GError				**error
){
	g_autoptr(GCancellable) stop = NULL;
	g_autoptr(GError) local_error = NULL;
	GBytes *body;
	VentureAiFetchGuard guard;
	gulong forward = 0;

	/* Its own cancellable: refusing one address must not cancel the
	 * caller's. */
	stop = g_cancellable_new();
	guard.refused = refused;
	guard.cancellable = stop;
	guard.private_address = FALSE;

	if (NULL != cancellable)
		forward = g_cancellable_connect(cancellable,
			G_CALLBACK(venture_ai_fetch_forward_cancel), stop, NULL);

	soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	g_signal_connect(message, "network-event",
	                 G_CALLBACK(venture_ai_fetch_on_network_event), &guard);

	body = soup_session_send_and_read(session, message, stop, &local_error);

	g_signal_handlers_disconnect_by_data(message, &guard);

	if (0 != forward)
		g_cancellable_disconnect(cancellable, forward);

	if (guard.private_address)
	{
		g_clear_pointer(&body, g_bytes_unref);
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
		            "\"%s\" connects to a private address. Only public "
		            "web addresses can be fetched.",
		            g_uri_get_host(soup_message_get_uri(message)));
		return NULL;
	}

	if (NULL == body)
		g_propagate_error(error, g_steal_pointer(&local_error));

	return body;
}

GBytes *
venture_ai_fetch_page(
	const gchar			 *url,
	VentureAiFetchUrlFunc		  allowed,
	VentureAiFetchAddressFunc	  refused,
	GCancellable			 *cancellable,
	SoupMessage			**out_message,
	GError				**error
){
	g_autoptr(SoupSession) session = NULL;
	g_autofree gchar *next = NULL;
	guint hops;

	g_return_val_if_fail(NULL != url, NULL);
	g_return_val_if_fail(NULL != out_message, NULL);

	if (NULL == allowed)
		allowed = venture_ai_url_is_fetchable;

	if (NULL == refused)
		refused = venture_ai_address_is_private;

	session = soup_session_new();
	soup_session_set_timeout(session, VENTURE_AI_FETCH_TIMEOUT);

	/*
	 * A real user agent. Some retailers serve a bot challenge to anything
	 * that looks automated, and a page of challenge HTML described as a
	 * product is worse than an honest failure.
	 */
	soup_session_set_user_agent(session,
		"Mozilla/5.0 (X11; Linux x86_64) VENTURE/1.0 ");

	next = g_strdup(url);

	for (hops = 0; hops <= VENTURE_AI_FETCH_MAX_REDIRECTS; hops++)
	{
		g_autoptr(SoupMessage) message = NULL;
		g_autoptr(GBytes) body = NULL;
		g_autoptr(GUri) target = NULL;
		const gchar *location;
		guint status;

		/* Every address is judged, not only the one the model named: a
		 * public page that answers with a redirect to 169.254.169.254
		 * is the same request in two steps. */
		if (!allowed(next, error))
			return NULL;

		message = soup_message_new(SOUP_METHOD_GET, next);

		if (NULL == message)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "Cannot request \"%s\"", next);
			return NULL;
		}

		body = venture_ai_fetch_hop(session, message, refused,
		                            cancellable, error);

		if (NULL == body)
			return NULL;

		status = soup_message_get_status(message);
		location = soup_message_headers_get_one(
			soup_message_get_response_headers(message), "Location");

		/* 300 and 304 carry no instruction to go anywhere. */
		if ((NULL == location) ||
		    ((SOUP_STATUS_MOVED_PERMANENTLY != status) &&
		     (SOUP_STATUS_FOUND != status) &&
		     (SOUP_STATUS_SEE_OTHER != status) &&
		     (SOUP_STATUS_TEMPORARY_REDIRECT != status) &&
		     (SOUP_STATUS_PERMANENT_REDIRECT != status)))
		{
			*out_message = g_steal_pointer(&message);
			return g_steal_pointer(&body);
		}

		target = g_uri_parse_relative(soup_message_get_uri(message),
		                              location, SOUP_HTTP_URI_FLAGS, NULL);

		if (NULL == target)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NETWORK,
			                    "It redirects to something that is not an "
			                    "address");
			return NULL;
		}

		g_free(next);
		next = g_uri_to_string(target);
	}

	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NETWORK,
	                    "It redirects too many times");

	return NULL;
}
