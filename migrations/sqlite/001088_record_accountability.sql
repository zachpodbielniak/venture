-- VENTURE #659: every record says who made it, who last changed it and
-- whose it is. Every table gains recorded_by, changed_by and assigned_to,
-- added by reconciliation from the entity spine. No backfill: who made a
-- record before this release is in the audit log, and guessing it from
-- there for every row of every table would write millions of rows on a
-- large install; an empty stamp says "made before stamping began".
SELECT recorded_by, changed_by, assigned_to FROM organizations WHERE 1 = 0;
