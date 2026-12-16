# Copyright 2025 CS4440 Staff

cmake_minimum_required(VERSION 3.20)
project(pgvectorize)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/cmake)
find_package(PostgreSQL REQUIRED)
find_package(Arrow REQUIRED)
find_package(Parquet REQUIRED)
set(CMAKE_CXX_STANDARD 20)
include_directories(${PostgreSQL_INCLUDE_DIRS}
                    ${PostgreSQL_SERVER_INCLUDE_DIRS})
enable_testing()

# pgvparquet: Parquet foreign data wrapper
file(GLOB PGVPARQUET_SOURCES src/pgvparquet_*.cpp src/pgvarrowtts.cpp)
add_postgresql_extension(pgvparquet
  VERSION 1.0
  SOURCES ${PGVPARQUET_SOURCES}
  SCRIPTS sql/pgvparquet--1.0.sql
  REGRESS scan projection scalar_ops filter insert combined
)
target_include_directories(pgvparquet PRIVATE include)
target_link_libraries(pgvparquet PRIVATE arrow parquet)

# pgvrewrite: vectorized plan rewriter
file(GLOB PGVREWRITE_SOURCES src/pgvplanner_*.cpp)
add_postgresql_extension(pgvrewrite
  VERSION 1.0
  REQUIRES pgvparquet
  SOURCES ${PGVREWRITE_SOURCES}
  SCRIPTS sql/pgvrewrite--1.0.sql
  REGRESS vec_explain vec_filter vec_projection vec_agg vec_combined vec_join vec_join_explain vec_mixed_join vec_mixed_join_explain
          bench_filter:bench_filter_setup bench_agg:bench_agg_setup
          bench_join_count:bench_join_count_setup bench_join_sum:bench_join_sum_setup
          bench_mixed_join_count:bench_mixed_join_count_setup bench_mixed_join_sum:bench_mixed_join_sum_setup
          bench_filter_base:bench_filter_base_setup bench_agg_base:bench_agg_base_setup
          bench_join_count_base:bench_join_count_base_setup bench_join_sum_base:bench_join_sum_base_setup
          bench_mixed_join_count_base:bench_mixed_join_count_base_setup bench_mixed_join_sum_base:bench_mixed_join_sum_base_setup
)
target_include_directories(pgvrewrite PRIVATE include)
target_link_libraries(pgvrewrite PRIVATE arrow arrow_compute arrow_acero)
