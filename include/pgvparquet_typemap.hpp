/*
 * Copyright 2025 CS4440 Staff
 */
#pragma once

extern "C" {
#include "postgres.h"
#include "fmgr.h"
}

#include <arrow/type.h>
#include <memory>

Oid ArrowTypeToPgOid(const std::shared_ptr<arrow::DataType> &type);
std::shared_ptr<arrow::DataType> PgOidToArrowType(Oid pg_oid);
const char *PgOidToTypeName(Oid oid);

extern "C" Datum parquet_schema(PG_FUNCTION_ARGS);
