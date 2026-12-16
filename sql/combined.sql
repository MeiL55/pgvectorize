-- Test: Combined - all features together
-- Overwrite any stale insert files from previous test runs
SELECT generate_test_parquet('/tmp/test_combined_insert.parquet', 0, 0, false, 0);
SELECT generate_test_parquet('/tmp/test_all_types.parquet', 42, 10, false, 0);
SELECT generate_test_parquet('/tmp/test_nullable.parquet', 43, 10, true, 0);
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

CREATE FOREIGN TABLE test_nullable (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_nullable.parquet');

CREATE FOREIGN TABLE test_multi (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_multi.parquet');

-- Scan
SELECT * FROM test_all_types;
SELECT * FROM test_nullable;
SELECT count(*) FROM test_multi;

-- Projection
SELECT col_int4, col_text FROM test_all_types;

-- Scalar operations
SELECT sum(col_int4), min(col_int4), max(col_int4) FROM test_all_types;
SELECT col_int4 + col_int2 AS sum_ints,
       col_float8 - col_float4 AS diff_floats,
       col_int4 * 2 AS doubled,
       col_int8 / 100 AS divided
FROM test_all_types;

-- Filtering
SELECT col_int4, col_text FROM test_all_types WHERE col_int4 > 0;
SELECT col_int4, col_text FROM test_all_types
    WHERE col_int4 + col_int2 > 0 AND col_float8 > 0;

-- Insert
CREATE FOREIGN TABLE test_insert (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_combined_insert.parquet');

INSERT INTO test_insert VALUES
    (true,  1, 100, 1000, 1.5, 2.5, 'hello'),
    (false, 2, 200, 2000, 3.5, 4.5, 'world'),
    (true,  3, 300, 3000, 5.5, 6.5, 'test');

SELECT * FROM test_insert;

INSERT INTO test_insert VALUES
    (false, 4, 400, 4000, 7.5, 8.5, 'append');

SELECT * FROM test_insert;
