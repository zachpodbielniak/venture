-- requires-table: invoice_lines
-- A line of a sales order's invoice names the order line it bills, so a void
-- gives the billed units back to it. Older lines name none; nothing is
-- backfilled.
SELECT sales_order_line_id FROM invoice_lines WHERE 1 = 0;
