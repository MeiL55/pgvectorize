# pgvectorize

Vectorized query execution over Parquet files in PostgreSQL 18, built on Apache Arrow.

PostgreSQL's executor processes one row at a time, so querying a Parquet file through an ordinary foreign data wrapper means converting columnar data into tuples right above the scan. pgvectorize keeps data in Arrow batches for as much of the plan as possible, running filters, joins and aggregates on whole batches and converting to tuples only when a row-based operator needs them.

It consists of two extensions:

- **pgvparquet**: a foreign data wrapper that reads Parquet files into Arrow RecordBatches and supports `INSERT`.
- **pgvrewrite**: a planner hook that replaces row-based plan nodes above a Parquet scan with vectorized ones.

For example, `SELECT sum(score) FROM t WHERE id > 100` changes from

```
Aggregate
  └─ Devectorize (filter)
       └─ ParquetScan
```

to

```
VectorAgg
  └─ VectorOps (filter)
       └─ ParquetScan
```

## Vectorized operators

| Node | Purpose |
|------|---------|
| `VectorOps` | Filters |
| `VectorAgg` | `SUM`, `COUNT`, `MIN`, `MAX`, `AVG` |
| `VectorHashJoin` | Hash join of two Arrow inputs |
| `MixedVectorizedHashJoin` | Hash join of an Arrow input with a regular PostgreSQL input |
| `VectorMergeJoin` | Merge join |
| `VectorNestLoop` | Nested loop join |
| `CollectVectorize` | Converts PostgreSQL tuples into Arrow batches |

Only inner joins are vectorized. Expressions and plans that can't be vectorized fall back to PostgreSQL's own executor.

## Building

The Docker image includes PostgreSQL 18, Arrow, Parquet and the build tools. From the repository root:

```bash
bash docker/dev.sh
```

Then, inside the container:

```bash
mkdir -p build && cd build
cmake ..
make -j$(nproc)
cmake --install .
```

Alternatively, open the folder in VS Code and choose **Dev Containers: Reopen in Container**.

## Usage

Add the libraries to `postgresql.conf` and restart PostgreSQL:

```
shared_preload_libraries = 'pgvparquet, pgvrewrite'
```

```sql
CREATE EXTENSION pgvparquet;
CREATE EXTENSION pgvrewrite;
CREATE SERVER parquet_srv FOREIGN DATA WRAPPER parquet_fdw;

CREATE FOREIGN TABLE iris (
    sepal_length double precision,
    sepal_width  double precision,
    petal_length double precision,
    petal_width  double precision,
    variety      text
) SERVER parquet_srv OPTIONS (filename '/src/testdata/iris.parquet');

SELECT avg(sepal_length) FROM iris WHERE petal_length > 2.0;
```

Use `EXPLAIN` to see which operators were vectorized, and `parquet_schema('<file>')` to list a file's columns.

Supported column types: `boolean`, `smallint`, `integer`, `bigint`, `real`, `double precision`, `text`, `bytea`.

## Testing

Tests use `pg_regress`, with queries in `sql/` and expected output in `expected/`. Inside the container, from the repository root:

```bash
chown -R postgres:postgres build
su postgres -c "cd build && ctest --output-on-failure"
```

## Layout

```
src/pgvarrowtts.cpp   Arrow-backed tuple table slot
src/pgvparquet_*      Parquet reader, writer and foreign data wrapper
src/pgvplanner_*      Plan rewriter and vectorized operators
include/              Headers
sql/, expected/       Extension scripts and regression tests
docker/               Development and test images
```
