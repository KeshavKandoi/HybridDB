\set id random(:rows + 1, 2 * :rows)
SELECT * FROM users WHERE id = :id;
