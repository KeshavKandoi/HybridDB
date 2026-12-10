\set ON_ERROR_STOP on
CREATE TEMP TABLE smoke_users (id bigint PRIMARY KEY, name text NOT NULL);
INSERT INTO smoke_users VALUES (1, 'Alex');
COPY smoke_users FROM STDIN WITH (FORMAT csv);
2,Priya
3,Alex
\.
BEGIN;
UPDATE smoke_users SET name = 'Sam' WHERE id = 2;
DELETE FROM smoke_users WHERE id = 3;
INSERT INTO smoke_users VALUES (4, 'Ravi');
ROLLBACK;
DO $$
BEGIN
    IF (SELECT array_agg(name ORDER BY id) FROM smoke_users)
          IS DISTINCT FROM ARRAY['Alex', 'Priya', 'Alex'] THEN
        RAISE EXCEPTION 'rollback or initial writes failed';
    END IF;
END
$$;
BEGIN;
UPDATE smoke_users SET name = 'Sam' WHERE id = 2;
DELETE FROM smoke_users WHERE id = 3;
COMMIT;
DO $$
BEGIN
    IF (SELECT array_agg(name ORDER BY id) FROM smoke_users)
          IS DISTINCT FROM ARRAY['Alex', 'Sam'] THEN
        RAISE EXCEPTION 'committed update or delete failed';
    END IF;
END
$$;
