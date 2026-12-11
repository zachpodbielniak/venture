-- requires-table: forge_repos
-- VENTURE #271: a linked ticket's done, cancelled and reopen are sent back
-- to its forge issue. forge_repos.sync_issue_state (follow, on, off) and
-- forge_repos.leave_open_on_cancel, and on ticket_links the sync record:
-- sync_state, sync_transition, sync_pending, sync_comment_key, sync_error,
-- sync_attempts, sync_retry_at. Reconciliation adds the columns from the
-- field tables. No backfill: NULL sync_issue_state is the enum's zero,
-- follow (on exactly where the repository accepts issues), and a link with
-- no sync record has sent nothing yet.
SELECT sync_issue_state, leave_open_on_cancel FROM forge_repos WHERE 1 = 0;
