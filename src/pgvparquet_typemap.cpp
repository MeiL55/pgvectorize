/*
 * Copyright 2025 CS4440 Staff
 */
extern "C" {
#include "postgres.h"
#include "catalog/pg_type.h"
#include "funcapi.h"
#include "utils/builtins.h"
}

#include <pgvparquet_typemap.hpp>
#include <pgvparquet_reader.hpp>

Oid
ArrowTypeToPgOid(const std::shared_ptr<arrow::DataType> &type)
{
	switch (type->id())
	{
		case arrow::Type::BOOL:
			return BOOLOID;
		case arrow::Type::INT8:
		case arrow::Type::INT16:
			return INT2OID;
		case arrow::Type::INT32:
			return INT4OID;
		case arrow::Type::INT64:
			return INT8OID;
		case arrow::Type::UINT8:
		case arrow::Type::UINT16:
			return INT2OID;
		case arrow::Type::UINT32:
			return INT4OID;
		case arrow::Type::UINT64:
			return INT8OID;
		case arrow::Type::FLOAT:
			return FLOAT4OID;
		case arrow::Type::DOUBLE:
			return FLOAT8OID;
		case arrow::Type::STRING:
		case arrow::Type::LARGE_STRING:
			return TEXTOID;
		case arrow::Type::BINARY:
		case arrow::Type::LARGE_BINARY:
			return BYTEAOID;
		default:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported Arrow type for PG mapping: %s",
							type->ToString().c_str())));
			return InvalidOid;
	}
}

std::shared_ptr<arrow::DataType>
PgOidToArrowType(Oid pg_oid)
{
	switch (pg_oid)
	{
		case BOOLOID:
			return arrow::boolean();
		case INT2OID:
			return arrow::int16();
		case INT4OID:
			return arrow::int32();
		case INT8OID:
			return arrow::int64();
		case FLOAT4OID:
			return arrow::float32();
		case FLOAT8OID:
			return arrow::float64();
		case TEXTOID:
			return arrow::utf8();
		case BYTEAOID:
			return arrow::binary();
		default:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported PG type for Arrow mapping: %u",
							pg_oid)));
			return nullptr;
	}
}

const char *
PgOidToTypeName(Oid oid)
{
	switch (oid)
	{
		case BOOLOID:	return "boolean";
		case INT2OID:	return "smallint";
		case INT4OID:	return "integer";
		case INT8OID:	return "bigint";
		case FLOAT4OID:	return "real";
		case FLOAT8OID:	return "double precision";
		case TEXTOID:	return "text";
		case BYTEAOID:	return "bytea";
		default:		return "unknown";
	}
}

extern "C" Datum
parquet_schema(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;

	if (SRF_IS_FIRSTCALL())
	{
		MemoryContext oldcxt;
		funcctx = SRF_FIRSTCALL_INIT();
		oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		char *filename = text_to_cstring(PG_GETARG_TEXT_PP(0));

		ParquetReader *reader = new ParquetReader();
		reader->Open(filename);
		auto schema = reader->GetSchema();

		funcctx->max_calls = schema->num_fields();
		funcctx->user_fctx = reader;

		TupleDesc tupdesc = CreateTemplateTupleDesc(2);
		TupleDescInitEntry(tupdesc, 1, "column_name", TEXTOID, -1, 0);
		TupleDescInitEntry(tupdesc, 2, "column_type", TEXTOID, -1, 0);
		funcctx->tuple_desc = BlessTupleDesc(tupdesc);

		MemoryContextSwitchTo(oldcxt);
	}

	funcctx = SRF_PERCALL_SETUP();

	if (funcctx->call_cntr < funcctx->max_calls)
	{
		ParquetReader *reader = (ParquetReader *) funcctx->user_fctx;
		auto schema = reader->GetSchema();
		int idx = funcctx->call_cntr;

		auto field = schema->field(idx);
		Oid pg_oid = ArrowTypeToPgOid(field->type());

		Datum values[2];
		bool nulls[2] = {false, false};

		values[0] = CStringGetTextDatum(field->name().c_str());
		values[1] = CStringGetTextDatum(PgOidToTypeName(pg_oid));

		HeapTuple tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
		Datum result = HeapTupleGetDatum(tuple);

		SRF_RETURN_NEXT(funcctx, result);
	}
	else
	{
		ParquetReader *reader = (ParquetReader *) funcctx->user_fctx;
		delete reader;
		SRF_RETURN_DONE(funcctx);
	}
}
