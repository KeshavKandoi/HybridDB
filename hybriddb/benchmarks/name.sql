\set id random(1, :rows)
SELECT id, email FROM users WHERE name = (SELECT name FROM users WHERE id = :id);
