\set id random(1, :rows)
UPDATE users SET name = CASE name WHEN 'Benchmark A' THEN 'Benchmark B' ELSE 'Benchmark A' END
WHERE id = :id;
