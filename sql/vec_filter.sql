-- Test: Vectorized WHERE filtering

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

-- Simple WHERE — should use VectorOps
SELECT col_int4, col_text FROM test_all_types WHERE col_int4 > 0;

-- Mixed expressions in WHERE
SELECT col_int4, col_text FROM test_all_types
    WHERE col_int4 + col_int2 > 0 AND col_float8 > 0;
