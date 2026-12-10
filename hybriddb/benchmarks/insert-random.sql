INSERT INTO users
SELECT id, 'Alex Shah', 'alex.shah.' || id || '@example.test', 31,
       'Mumbai', 'India', '2020-01-01 UTC', '2020-01-01 UTC', 'active'
FROM (
    SELECT :rows + mod(nextval('insert_ids') * 48271, 2147483647) AS id
) AS ids;
