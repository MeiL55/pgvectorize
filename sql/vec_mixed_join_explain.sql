-- Test: EXPLAIN plans show VectorHashJoin with CollectVectorize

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

CREATE TABLE mixed_local (id int, val int);
INSERT INTO mixed_local
SELECT col_int4, col_int4 * 2
FROM mixed_parquet;

-- Mixed VectorHashJoin: parquet JOIN local
EXPLAIN (COSTS OFF) SELECT a.col_int4, b.id
FROM mixed_parquet a JOIN mixed_local b ON a.col_int4 = b.id;

-- Mixed VectorHashJoin with aggregate
EXPLAIN (COSTS OFF) SELECT sum(a.col_int4)
FROM mixed_parquet a JOIN mixed_local b ON a.col_int4 = b.id;
