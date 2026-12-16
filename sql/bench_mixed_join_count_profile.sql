-- Profile: Mixed vectorized join count (parquet + PG table, 1M rows)
SET max_parallel_workers_per_gather = 0;
SET enable_mergejoin = off;

EXPLAIN ANALYZE SELECT count(*) AS join_count
FROM bench_mixed_parquet a JOIN bench_mixed_local b ON a.col_int4 = b.col_int4;
