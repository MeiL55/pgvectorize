/*
 * Copyright 2025 CS4440 Staff
 */
/*
 * pgvcompat_restore.h — restore PostgreSQL macros removed by pgvcompat.h
 *
 * Include this AFTER all Parquet headers to bring back PG macros.
 * This file has NO include guard so it can be included multiple times.
 */
#ifndef NIL
#define NIL ((List *) NULL)
#endif
