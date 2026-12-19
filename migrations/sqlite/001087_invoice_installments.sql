-- requires-table: invoices
-- VENTURE #663: an invoice paid in parts. invoice_installments is a new
-- table of the receivables module (invoice_id, position, due_at, amount,
-- reminded_on), made by reconciliation from its field table. It holds a
-- schedule only: nothing posts from it and no balance is stored on it, so
-- there is nothing to backfill.
SELECT id FROM invoices WHERE 1 = 0;
