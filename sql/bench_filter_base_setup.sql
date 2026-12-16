-- Setup: Baseline WHERE filtering (1M rows, pure PG tables)

CREATE TABLE bench_filter AS SELECT * FROM generate_test_table(100, 1000000, false);
CREATE TABLE pg_copy AS SELECT * FROM generate_test_table(100, 1000000, false);

-- Correctness: both PG tables should match
SELECT 'filter_simple_diff' AS check_name, count(*) AS diff_rows FROM (
    (SELECT col_int4 FROM bench_filter WHERE col_int4 > 0
     EXCEPT
     SELECT col_int4 FROM pg_copy WHERE col_int4 > 0)
    UNION ALL
    (SELECT col_int4 FROM pg_copy WHERE col_int4 > 0
     EXCEPT
     SELECT col_int4 FROM bench_filter WHERE col_int4 > 0)
) diffs;

SELECT 'filter_compound_diff' AS check_name, count(*) AS diff_rows FROM (
    (SELECT col_int4 FROM bench_filter WHERE col_int4 > 0 AND col_float8 < 0
     EXCEPT
     SELECT col_int4 FROM pg_copy WHERE col_int4 > 0 AND col_float8 < 0)
    UNION ALL
    (SELECT col_int4 FROM pg_copy WHERE col_int4 > 0 AND col_float8 < 0
     EXCEPT
     SELECT col_int4 FROM bench_filter WHERE col_int4 > 0 AND col_float8 < 0)
) diffs;
