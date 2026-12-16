-- Test: Basic scan - generate data and SELECT *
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

SELECT * FROM test_all_types;

-- Nullable (seed 43, 10 rows, nullable=true)
SELECT generate_test_parquet('/tmp/test_nullable.parquet', 43, 10, true, 0);

CREATE FOREIGN TABLE test_nullable (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_nullable.parquet');

SELECT * FROM test_nullable;

-- Multi-batch (seed 44, 2000 rows, row_group_size=500)
SELECT generate_test_parquet('/tmp/test_multi.parquet', 44, 2000, false, 500);

CREATE FOREIGN TABLE test_multi (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_multi.parquet');

SELECT count(*) FROM test_multi;
