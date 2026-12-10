\set id random(1, :rows)
UPDATE users SET age = CASE age WHEN 85 THEN 18 ELSE age + 1 END WHERE id = :id;
