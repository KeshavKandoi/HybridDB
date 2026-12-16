\set age random(18, 85)
SELECT id, age FROM users WHERE age BETWEEN :age AND :age + 1 ORDER BY age LIMIT 20;
