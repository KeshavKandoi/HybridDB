\set id random(1, :rows)
SELECT * FROM users WHERE id = :id;
