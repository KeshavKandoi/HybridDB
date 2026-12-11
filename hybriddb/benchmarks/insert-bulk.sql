INSERT INTO users
SELECT id, 'Alex Shah', 'alex.shah.' || id || '@example.test', 31,
       'Mumbai', 'India', '2020-01-01 UTC', '2020-01-01 UTC', 'active'
FROM (SELECT nextval('insert_ids') AS id FROM generate_series(1, 32)) AS ids;
