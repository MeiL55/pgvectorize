-- Test: Vectorized aggregation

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

-- SUM/MIN/MAX — should use VectorAgg
SELECT sum(col_int4), min(col_int4), max(col_int4) FROM test_all_types;

-- COUNT(*)
SELECT count(*) FROM test_all_types;

-- COUNT(column)
SELECT count(col_int4) FROM test_all_types;
