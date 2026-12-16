-- Test: Mixed vectorized join operations (data correctness)
-- One side is a parquet foreign table (Arrow), the other is a local PG table.
-- We verify correctness by comparing mixed join results against a pure PG join.

SELECT generate_test_parquet('/tmp/test_mixed_join.parquet', 42, 10, false, 0);

CREATE SERVER parquet_srv FOREIGN DATA WRAPPER parquet_fdw;

CREATE FOREIGN TABLE mixed_parquet (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_mixed_join.parquet');

-- Create local PG tables: one for the inner side, one with identical data for reference
CREATE TABLE mixed_local (id int, val int);
INSERT INTO mixed_local
SELECT col_int4, col_int4 * 2
FROM mixed_parquet;

-- Also create a pure PG copy of the parquet data (same seed, same RNG)
CREATE TABLE pg_copy AS SELECT * FROM generate_test_table(42, 10, false);

-- Mixed HashJoin: parquet JOIN local
SELECT a.col_int4 AS a_val, b.id AS b_id, b.val AS b_val
FROM mixed_parquet a JOIN mixed_local b ON a.col_int4 = b.id
ORDER BY a.col_int4;

-- Mixed HashJoin: count
SELECT count(*) AS mixed_join_count
FROM mixed_parquet a JOIN mixed_local b ON a.col_int4 = b.id;

-- Mixed HashJoin: sum
SELECT sum(a.col_int4) AS total
FROM mixed_parquet a JOIN mixed_local b ON a.col_int4 = b.id;

-- Mixed join with filter on PG side
SELECT a.col_int4 AS a_val, b.id AS b_id
FROM mixed_parquet a JOIN mixed_local b ON a.col_int4 = b.id
WHERE b.val > 0
ORDER BY a.col_int4;

-- Correctness check: mixed join vs pure PG join should return the same rows
-- This EXCEPT query should return 0 rows if both produce identical results.
SELECT 'mixed_vs_pg_diff' AS check_name, count(*) AS diff_rows FROM (
    (SELECT a.col_int4, b.id FROM mixed_parquet a JOIN mixed_local b ON a.col_int4 = b.id
     EXCEPT
     SELECT a.col_int4, b.id FROM pg_copy a JOIN mixed_local b ON a.col_int4 = b.id)
    UNION ALL
    (SELECT a.col_int4, b.id FROM pg_copy a JOIN mixed_local b ON a.col_int4 = b.id
     EXCEPT
     SELECT a.col_int4, b.id FROM mixed_parquet a JOIN mixed_local b ON a.col_int4 = b.id)
) diffs;

-- Correctness check: generate_test_table produces same data as parquet
SELECT 'parquet_vs_table_diff' AS check_name, count(*) AS diff_rows FROM (
    (SELECT * FROM mixed_parquet EXCEPT SELECT * FROM pg_copy)
    UNION ALL
    (SELECT * FROM pg_copy EXCEPT SELECT * FROM mixed_parquet)
) diffs;
