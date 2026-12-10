\set id random(1, :rows)
BEGIN;
DELETE FROM users WHERE id = :id;
ROLLBACK;
