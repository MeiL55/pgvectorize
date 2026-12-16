-- Test: Scalar operations (aggregates and arithmetic expressions)
SELECT generate_test_parquet('/tmp/test_all_types.parquet', 42, 10, false, 0);

CREATE SERVER parquet_srv FOREIGN DATA WRAPPER parquet_fdw;

CREATE FOREIGN TABLE test_all_types (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_all_types.parquet');

-- Aggregates
SELECT sum(col_int4), min(col_int4), max(col_int4) FROM test_all_types;

-- Arithmetic expressions
SELECT col_int4 + col_int2 AS sum_ints,
       col_float8 - col_float4 AS diff_floats,
       col_int4 * 2 AS doubled,
       col_int8 / 100 AS divided
FROM test_all_types;
