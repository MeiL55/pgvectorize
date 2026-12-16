-- Test: Combined vectorized features

SELECT generate_test_parquet('/tmp/test_all_types.parquet', 42, 10, false, 0);
SELECT generate_test_parquet('/tmp/test_multi.parquet', 44, 2000, false, 500);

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

CREATE FOREIGN TABLE test_multi (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_multi.parquet');

-- VectorOps: filter
SELECT col_int4, col_text FROM test_all_types WHERE col_int4 > 0;

-- VectorAgg: aggregation
SELECT sum(col_int4), min(col_int4), max(col_int4) FROM test_all_types;

-- VectorAgg: count
SELECT count(*) FROM test_all_types;

-- Multi-batch: filter with VectorOps
SELECT count(*) FROM (SELECT col_int4 FROM test_multi WHERE col_int4 > 0) sub;

-- Multi-batch: aggregation with VectorAgg
SELECT sum(col_int4), min(col_int4), max(col_int4) FROM test_multi;
SELECT count(*) FROM test_multi;
