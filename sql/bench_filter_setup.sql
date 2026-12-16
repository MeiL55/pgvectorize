-- Setup: Vectorized WHERE filtering (1M rows)

SELECT generate_test_parquet('/tmp/bench_filter.parquet', 100, 1000000, false, 10000);

CREATE SERVER parquet_srv FOREIGN DATA WRAPPER parquet_fdw;

CREATE FOREIGN TABLE bench_filter (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/bench_filter.parquet');
