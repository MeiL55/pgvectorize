-- Benchmark: Vectorized aggregation (1M rows)

-- Filtered SUM
SELECT sum(col_int4) AS filtered_sum FROM bench_agg WHERE col_int4 > 0;
