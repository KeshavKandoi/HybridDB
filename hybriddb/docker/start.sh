#!/bin/sh
set -eu
if [ ! -s "$PGDATA/PG_VERSION" ]; then
    initdb --locale=C --encoding=UTF8 --auth-local=trust --auth-host=reject
fi
exec postgres -c listen_addresses='*' -c shared_buffers=256MB \
    -c fsync=on -c synchronous_commit=on -c full_page_writes=on
