-- requires-table: sequence_steps
-- VENTURE #657: an email step carries documents, an enrollment carries the
-- prospect's own, and a delivery keeps what went. sequence_steps,
-- sequence_enrollments and sequence_deliveries each gain attachments, a
-- JSON list of document references, added by reconciliation from the
-- field tables. No backfill: NULL is no attachments, which is what every
-- step and enrollment had.
SELECT attachments FROM sequence_steps WHERE 1 = 0;
