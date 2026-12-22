# Database client costs

The programs behind the `pg` and `mysql` cost notes in the README. They
expect disposable servers in Docker:

```sh
docker run -d --name slangpg -e POSTGRES_PASSWORD=bench -p 55432:5432 postgres:16
docker run -d --name slangmy -e MYSQL_ROOT_PASSWORD=bench -e MYSQL_DATABASE=bench -p 53306:3306 mysql:8.4
./slangc bench/db/pg_big/main.sl -o /tmp/pg_big && /tmp/pg_big
./slangc bench/db/mysql_rows/main.sl -o /tmp/mysql_rows && /tmp/mysql_rows
```

`pg_prepared` is the statement-cache claim: `SETUP=1` once, then a run
with the default url and one with `?statement_cache_capacity=0`, reading
the database's CPU around each (on Docker,
`docker exec slangpg grep usage_usec /sys/fs/cgroup/cpu.stat`).
`PG_URL` and `MYSQL_URL` point them elsewhere. The mysql default url sets
`allow_public_key_retrieval=true`, which is for a local test server only.
