/*
 * Copyright 2025 CS4440 Staff
 */

extern "C" {
#include <postgres.h>
#include <fmgr.h>
#include <nodes/extensible.h>
PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(ParquetFdwValidator);
PG_FUNCTION_INFO_V1(ParquetFdwHandler);
PG_FUNCTION_INFO_V1(parquet_schema);
PG_FUNCTION_INFO_V1(generate_test_parquet);
PG_FUNCTION_INFO_V1(generate_test_table);
}

#include <pgvparquet_fdw.hpp>
#include <pgvparquet_typemap.hpp>
#include <pgvparquet_cscan.hpp>
#include <pgvparquet_devec.hpp>

extern "C" void
_PG_init(void)
{
	RegisterCustomScanMethods(&parquet_cscan_methods);
	RegisterCustomScanMethods(&devec_cscan_methods);
}
