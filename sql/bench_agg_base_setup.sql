-- Setup: Baseline aggregation (1M rows, pure PG tables)

CREATE TABLE bench_agg AS SELECT * FROM generate_test_table(200, 1000000, false);
CREATE TABLE pg_copy AS SELECT * FROM generate_test_table(200, 1000000, false);

-- Correctness: aggregates should match PG
SELECT 'agg_sum_diff' AS check_name,
    (SELECT sum(col_int4) FROM bench_agg) - (SELECT sum(col_int4) FROM pg_copy) AS diff;

SELECT 'agg_min_diff' AS check_name,
    (SELECT min(col_int4) FROM bench_agg) - (SELECT min(col_int4) FROM pg_copy) AS diff;

SELECT 'agg_max_diff' AS check_name,
    (SELECT max(col_int4) FROM bench_agg) - (SELECT max(col_int4) FROM pg_copy) AS diff;
