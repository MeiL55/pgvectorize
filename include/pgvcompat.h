/*
 * Copyright 2025 CS4440 Staff
 */
/*
 * pgvcompat.h — fix macro conflicts between PostgreSQL and Apache Parquet
 *
 * PostgreSQL defines:  #define NIL ((List *) NULL)
 * Parquet defines:     enum type { ... NIL, ... } in parquet::Type
 *
 * Include this header AFTER all PostgreSQL headers and BEFORE any
 * Parquet C++ headers.  It undefines the conflicting macro.
 * After all Parquet headers are included, use pgvcompat_restore.h
 * to bring the PG macro back.
 */
#pragma once

#ifdef NIL
#undef NIL
#endif
