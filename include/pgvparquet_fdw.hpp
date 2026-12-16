/*
 * Copyright 2025 CS4440 Staff
 */
#pragma once

extern "C" {
#include "postgres.h"
#include "fmgr.h"
}

extern "C" Datum ParquetFdwValidator(PG_FUNCTION_ARGS);
extern "C" Datum ParquetFdwHandler(PG_FUNCTION_ARGS);
