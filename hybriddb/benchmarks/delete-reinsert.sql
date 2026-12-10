\set id random(1, :rows)
WITH removed AS (DELETE FROM users WHERE id = :id RETURNING *)
INSERT INTO users SELECT * FROM removed;
