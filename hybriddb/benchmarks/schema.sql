CREATE TABLE users (
    id bigint PRIMARY KEY,
    name text NOT NULL,
    email text NOT NULL,
    age int NOT NULL,
    city text NOT NULL,
    country text NOT NULL,
    created_at timestamptz NOT NULL,
    updated_at timestamptz NOT NULL,
    status text NOT NULL
) USING :am;
CREATE INDEX users_name_idx ON users USING btree (name);
CREATE INDEX users_email_idx ON users USING btree (email);
