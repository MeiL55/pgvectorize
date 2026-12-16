/*
 * Copyright 2025 CS4440 Staff
 */
#pragma once

extern "C" {
#include "postgres.h"
#include "nodes/extensible.h"
}

extern const CustomScanMethods  parquet_cscan_methods;
extern const CustomExecMethods  parquet_exec_methods;
