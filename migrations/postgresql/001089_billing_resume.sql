-- requires-table: billing_requests
-- Resuming a subscription may ask for the paused periods to be billed. Every
-- earlier resume billed them without asking; nothing is backfilled.
SELECT bill_paused FROM billing_requests WHERE 1 = 0;
