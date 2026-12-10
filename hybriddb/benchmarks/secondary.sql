\set id random(1, :rows)
SELECT * FROM users WHERE email = (SELECT email FROM users WHERE id = :id);
