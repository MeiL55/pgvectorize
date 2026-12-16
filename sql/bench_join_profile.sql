-- Profile: Vectorized join operations (1M rows)
SET max_parallel_workers_per_gather = 0;

-- Join count
EXPLAIN ANALYZE SELECT count(*) AS join_count
FROM bench_join_a a JOIN bench_join_b b ON a.col_int4 = b.col_int4;

-- Join sum
EXPLAIN ANALYZE SELECT sum(a.col_int4) AS join_sum
FROM bench_join_a a JOIN bench_join_b b ON a.col_int4 = b.col_int4;
