-- requires-table: inventory_txns
-- A stock movement names the invoice it served and the engine movement it
-- mirrors, so a void can return the units to the lots they came from. The
-- issues of older invoices are matched when such an invoice is voided;
-- nothing is backfilled.
SELECT invoice_id, stock_movement_id FROM inventory_txns WHERE 1 = 0;
