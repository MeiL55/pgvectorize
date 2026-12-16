-- Test: EXPLAIN plans show VectorOps and VectorAgg nodes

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

-- VectorOps: simple WHERE filter
EXPLAIN (COSTS OFF) SELECT col_int4, col_text FROM test_all_types WHERE col_int4 > 0;

-- VectorOps: mixed vectorizable + non-vectorizable quals
EXPLAIN (COSTS OFF) SELECT col_int4, col_text FROM test_all_types
    WHERE col_int4 + col_int2 > 0 AND col_float8 > 0;

-- VectorOps: projection with filter
EXPLAIN (COSTS OFF) SELECT col_int4, col_text FROM test_all_types WHERE col_int4 > 0;

-- VectorAgg: SUM/MIN/MAX
EXPLAIN (COSTS OFF) SELECT sum(col_int4), min(col_int4), max(col_int4) FROM test_all_types;

-- VectorAgg: filter + aggregation
EXPLAIN (COSTS OFF) SELECT sum(col_int4), min(col_int4), max(col_int4) FROM test_all_types;

-- Combined: VectorOps filter
EXPLAIN (COSTS OFF) SELECT col_int4, col_text FROM test_all_types WHERE col_int4 > 0;
