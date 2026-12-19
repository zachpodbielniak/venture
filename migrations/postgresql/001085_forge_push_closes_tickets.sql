-- requires-table: forge_repos
-- VENTURE #649: a pushed commit that names a ticket links to it, and a
-- closing keyword on a closing branch closes it. forge_repos gains
-- close_tickets_on_push and closing_branches, organizations gain
-- forge_ticket_prefix and forge_closing_keywords, and ticket_commits is a
-- new table of the forge module. Reconciliation adds all of them from the
-- field tables. No backfill: NULL close_tickets_on_push is off, which is
-- what every repository enrolled before it was, and an empty prefix or
-- keyword list reads as the default.
SELECT close_tickets_on_push, closing_branches FROM forge_repos WHERE 1 = 0;
