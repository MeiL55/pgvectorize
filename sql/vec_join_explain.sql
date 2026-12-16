-- Test: EXPLAIN plans show VectorHashJoin and VectorAgg stacking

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

-- VectorHashJoin: simple join
EXPLAIN (COSTS OFF) SELECT * FROM join_a a JOIN join_b b ON a.col_int4 = b.col_int4;

-- VectorAgg + VectorHashJoin: join with aggregate
EXPLAIN (COSTS OFF) SELECT sum(a.col_int4) FROM join_a a JOIN join_b b ON a.col_int4 = b.col_int4;

-- VectorAgg + VectorHashJoin: join with count
EXPLAIN (COSTS OFF) SELECT count(*) FROM join_a a JOIN join_b b ON a.col_int4 = b.col_int4;
