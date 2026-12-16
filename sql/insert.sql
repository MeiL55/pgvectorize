-- Test: INSERT support
-- Overwrite any stale file from previous test runs
SELECT generate_test_parquet('/tmp/test_insert.parquet', 0, 0, false, 0);
CREATE SERVER parquet_srv FOREIGN DATA WRAPPER parquet_fdw;

CREATE FOREIGN TABLE test_insert (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) SERVER parquet_srv OPTIONS (filename '/tmp/test_insert.parquet');

INSERT INTO test_insert VALUES
    (true,  1, 100, 1000, 1.5, 2.5, 'hello'),
    (false, 2, 200, 2000, 3.5, 4.5, 'world'),
    (true,  3, 300, 3000, 5.5, 6.5, 'test');

SELECT * FROM test_insert;

-- INSERT append (add more rows to existing file)
INSERT INTO test_insert VALUES
    (false, 4, 400, 4000, 7.5, 8.5, 'append');

SELECT * FROM test_insert;
