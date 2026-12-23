-- requires-table: quote_lines
-- Sending a quote freezes each line's tax. Lines sent before keep none and are
-- invoiced at the rate or percent they name; nothing is backfilled.
SELECT tax_amount_amount, tax_jurisdiction_id, tax_rate_scaled, tax_exempt FROM quote_lines WHERE 1 = 0;
