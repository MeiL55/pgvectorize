-- Profile: Vectorized aggregation (1M rows)

-- SUM/MIN/MAX
EXPLAIN ANALYZE SELECT sum(col_int4) AS s, min(col_int4) AS mi, max(col_int4) AS ma FROM bench_agg;

-- COUNT(*)
EXPLAIN ANALYZE SELECT count(*) FROM bench_agg;

-- COUNT(column)
EXPLAIN ANALYZE SELECT count(col_int4) FROM bench_agg;

-- Filtered SUM
EXPLAIN ANALYZE SELECT sum(col_int4) AS filtered_sum FROM bench_agg WHERE col_int4 > 0;
