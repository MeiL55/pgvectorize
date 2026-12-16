-- Benchmark: Vectorized WHERE filtering (1M rows)

-- Simple WHERE filter
SELECT count(*) AS simple_filter_count FROM bench_filter WHERE col_int4 > 0;

-- Compound WHERE filter
SELECT count(*) AS compound_filter_count FROM bench_filter
    WHERE col_int4 > 0 AND col_float8 < 0;

-- Filtered count with expression
SELECT count(*) AS expr_filter_count FROM bench_filter
    WHERE col_int4 + col_int2 > 0;
