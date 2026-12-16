-- Profile: Baseline join count (1M rows, pure PG tables)
SET max_parallel_workers_per_gather = 0;

EXPLAIN ANALYZE SELECT count(*) AS join_count
FROM bench_join_a a JOIN bench_join_b b ON a.col_int4 = b.col_int4;
