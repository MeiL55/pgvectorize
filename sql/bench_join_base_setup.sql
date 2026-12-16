-- Setup: Baseline join operations (1M rows, pure PG tables)

CREATE TABLE bench_join_a AS SELECT * FROM generate_test_table(300, 1000000, false);
CREATE TABLE bench_join_b AS SELECT * FROM generate_test_table(300, 1000000, false);
