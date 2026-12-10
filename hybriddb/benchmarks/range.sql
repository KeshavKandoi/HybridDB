\set id random(1, :rows - 99)
SELECT id, email FROM users WHERE id BETWEEN :id AND :id + 99 ORDER BY id;
