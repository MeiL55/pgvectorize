-- Setup: Mixed vectorized join (parquet + PG table, 1M rows)
SET max_parallel_workers_per_gather = 0;
SET enable_mergejoin = off;

SELECT generate_test_parquet('/tmp/bench_mixed_join.parquet', 400, 1000000, false, 10000);

CREATE SERVER parquet_srv FOREIGN DATA WRAPPER parquet_fdw;

CREATE FOREIGN TABLE bench_mixed_parquet (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/bench_mixed_join.parquet');

-- Local PG table with same data as parquet
CREATE TABLE bench_mixed_local AS SELECT * FROM bench_mixed_parquet;
