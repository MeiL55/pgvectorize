-- Setup: Vectorized join operations (1M rows)

-- Single parquet file (both tables use same seed = same data)
SELECT generate_test_parquet('/tmp/bench_join.parquet', 300, 1000000, false, 10000);

CREATE SERVER parquet_srv FOREIGN DATA WRAPPER parquet_fdw;

CREATE FOREIGN TABLE bench_join_a (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/bench_join.parquet');

CREATE FOREIGN TABLE bench_join_b (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/bench_join.parquet');
