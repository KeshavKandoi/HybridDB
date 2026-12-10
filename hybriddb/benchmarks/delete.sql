DELETE FROM users
WHERE id = (SELECT 1 + mod((nextval('delete_ids') - 1) * 48271, :rows));
