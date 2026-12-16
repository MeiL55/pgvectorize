-- Test: Vectorized join operations (data correctness)

-- Generate two test parquet files with the same seed for guaranteed matches
SELECT generate_test_parquet('/tmp/test_join_a.parquet', 42, 10, false, 0);
SELECT generate_test_parquet('/tmp/test_join_b.parquet', 42, 10, false, 0);

CREATE SERVER parquet_srv FOREIGN DATA WRAPPER parquet_fdw;

CREATE FOREIGN TABLE join_a (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_join_a.parquet');

CREATE FOREIGN TABLE join_b (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_join_b.parquet');

-- Data: simple hash join
SELECT a.col_int4 AS a_val, b.col_int4 AS b_val
FROM join_a a JOIN join_b b ON a.col_int4 = b.col_int4
ORDER BY a.col_int4, b.col_int4;

-- Data: join with sum (goes through VectorAgg + VectorHashJoin)
SELECT sum(a.col_int4) AS total FROM join_a a JOIN join_b b ON a.col_int4 = b.col_int4;

-- Data: join with count (goes through VectorAgg + VectorHashJoin)
SELECT count(*) AS join_count FROM join_a a JOIN join_b b ON a.col_int4 = b.col_int4;
