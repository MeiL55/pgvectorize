-- Setup: Baseline mixed join (pure PG tables, 1M rows)
SET max_parallel_workers_per_gather = 0;
SET enable_mergejoin = off;

CREATE TABLE bench_mixed_main AS SELECT * FROM generate_test_table(400, 1000000, false);

-- Local PG table with same data
CREATE TABLE bench_mixed_local AS SELECT * FROM generate_test_table(400, 1000000, false);

-- Pure PG copy for correctness checks
CREATE TABLE pg_copy AS SELECT * FROM generate_test_table(400, 1000000, false);

-- EXCEPT correctness check: both PG joins should match
SELECT 'mixed_vs_pg_diff' AS check_name, count(*) AS diff_rows FROM (
    (SELECT a.col_int4, b.col_int4 FROM bench_mixed_main a JOIN bench_mixed_local b ON a.col_int4 = b.col_int4
     EXCEPT
     SELECT a.col_int4, b.col_int4 FROM pg_copy a JOIN bench_mixed_local b ON a.col_int4 = b.col_int4)
    UNION ALL
    (SELECT a.col_int4, b.col_int4 FROM pg_copy a JOIN bench_mixed_local b ON a.col_int4 = b.col_int4
     EXCEPT
     SELECT a.col_int4, b.col_int4 FROM bench_mixed_main a JOIN bench_mixed_local b ON a.col_int4 = b.col_int4)
) diffs;
