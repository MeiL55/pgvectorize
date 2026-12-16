-- Copyright 2025 CS4440 Staff

CREATE FUNCTION parquet_fdw_handler() RETURNS fdw_handler
    AS 'MODULE_PATHNAME', 'ParquetFdwHandler'
    LANGUAGE C STRICT;

CREATE FUNCTION parquet_fdw_validator(text[], oid) RETURNS void
    AS 'MODULE_PATHNAME', 'ParquetFdwValidator'
    LANGUAGE C STRICT;

CREATE FOREIGN DATA WRAPPER parquet_fdw
    HANDLER parquet_fdw_handler
    VALIDATOR parquet_fdw_validator;

CREATE FUNCTION parquet_schema(filename text)
    RETURNS TABLE (column_name text, column_type text)
    AS 'MODULE_PATHNAME', 'parquet_schema'
    LANGUAGE C STRICT;

CREATE FUNCTION generate_test_parquet(
    filename text, seed integer,
    num_rows integer DEFAULT 10,
    nullable boolean DEFAULT false,
    row_group_size integer DEFAULT 0
) RETURNS void AS 'MODULE_PATHNAME', 'generate_test_parquet' LANGUAGE C STRICT;

CREATE FUNCTION generate_test_table(
    seed integer,
    num_rows integer DEFAULT 10,
    nullable boolean DEFAULT false
) RETURNS TABLE (
    col_bool boolean,
    col_int2 smallint,
    col_int4 integer,
    col_int8 bigint,
    col_float4 real,
    col_float8 double precision,
    col_text text
) AS 'MODULE_PATHNAME', 'generate_test_table' LANGUAGE C STRICT;
