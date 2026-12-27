/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * venture-web-schema-private.h - How often the schema was built, for tests
 *
 * Copyright (C) 2026 Zach Podbielniak
 *
 * GET /api/v1/schema is built once and kept (venture-web-server.c); a test
 * reads here that a second request built nothing. Server code only,
 * outside the GIR.
 */

#ifndef VENTURE_WEB_SCHEMA_PRIVATE_H
#define VENTURE_WEB_SCHEMA_PRIVATE_H

#include <venture.h>

G_BEGIN_DECLS

/*
 * venture_web_server_get_schema_counts:
 * @self: the server
 * @out_builds: (out): times the whole schema was built
 * @out_sent: (out): answers that carried it
 * @out_not_modified: (out): answers of 304, to a client that had it
 *
 * What this server has done with GET /api/v1/schema so far. Main thread.
 */
void
venture_web_server_get_schema_counts(
	VentureWebServer	*self,
	guint			*out_builds,
	guint			*out_sent,
	guint			*out_not_modified
);

G_END_DECLS

#endif /* VENTURE_WEB_SCHEMA_PRIVATE_H */
