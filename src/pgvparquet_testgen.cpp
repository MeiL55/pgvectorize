/*
 * Copyright 2025 CS4440 Staff
 */
extern "C" {
#include "postgres.h"
#include "fmgr.h"
#include "funcapi.h"
#include "catalog/pg_type.h"
#include "utils/builtins.h"
}

#include <pgvcompat.h>
#include <arrow/api.h>
#include <arrow/io/file.h>
#include <parquet/arrow/writer.h>
#include <pgvcompat_restore.h>

#include <cmath>
#include <random>
#include <string>

/*
 * Shared RNG helper: advances the RNG state identically to generate_test_parquet
 * for a single row, producing the 7 column values + null flags.
 */
struct TestRow
{
	bool col_bool;		bool col_bool_null;
	int16_t col_int2;	bool col_int2_null;
	int32_t col_int4;	bool col_int4_null;
	int64_t col_int8;	bool col_int8_null;
	float col_float4;	bool col_float4_null;
	double col_float8;	bool col_float8_null;
	std::string col_text; bool col_text_null;
};

static TestRow
generate_one_row(std::mt19937 &rng, bool nullable)
{
	TestRow r;

	/* col_bool */
	bool is_null = nullable && (rng() % 10 == 0);
	r.col_bool_null = is_null;
	r.col_bool = is_null ? false : ((rng() % 2) == 1);

	/* col_int2 */
	is_null = nullable && (rng() % 10 == 0);
	r.col_int2_null = is_null;
	r.col_int2 = is_null ? 0 : static_cast<int16_t>(static_cast<int32_t>(rng() % 2001) - 1000);

	/* col_int4 */
	is_null = nullable && (rng() % 10 == 0);
	r.col_int4_null = is_null;
	r.col_int4 = is_null ? 0 : static_cast<int32_t>(rng() % 200001) - 100000;

	/* col_int8 */
	is_null = nullable && (rng() % 10 == 0);
	r.col_int8_null = is_null;
	r.col_int8 = is_null ? 0 : static_cast<int64_t>(rng() % 2000001) - 1000000;

	/* col_float4 */
	is_null = nullable && (rng() % 10 == 0);
	r.col_float4_null = is_null;
	if (is_null)
		r.col_float4 = 0;
	else
	{
		float raw = (static_cast<float>(static_cast<int32_t>(rng() % 200001) - 100000)) / 100.0f;
		r.col_float4 = std::round(raw * 100.0f) / 100.0f;
	}

	/* col_float8 */
	is_null = nullable && (rng() % 10 == 0);
	r.col_float8_null = is_null;
	if (is_null)
		r.col_float8 = 0;
	else
	{
		double raw = (static_cast<double>(static_cast<int64_t>(rng() % 200000001) - 100000000)) / 10000.0;
		r.col_float8 = std::round(raw * 10000.0) / 10000.0;
	}

	/* col_text */
	is_null = nullable && (rng() % 10 == 0);
	r.col_text_null = is_null;
	if (!is_null)
	{
		int len = rng() % 10 + 1;
		r.col_text.clear();
		for (int j = 0; j < len; j++)
			r.col_text += static_cast<char>('a' + rng() % 26);
	}

	return r;
}

extern "C" Datum
generate_test_parquet(PG_FUNCTION_ARGS)
{
	char *filename = text_to_cstring(PG_GETARG_TEXT_PP(0));
	int seed = PG_GETARG_INT32(1);
	int num_rows = PG_GETARG_INT32(2);
	bool nullable = PG_GETARG_BOOL(3);
	int row_group_size = PG_GETARG_INT32(4);

	std::mt19937 rng(seed);

	/* Builders for each column */
	arrow::BooleanBuilder bool_builder;
	arrow::Int16Builder int2_builder;
	arrow::Int32Builder int4_builder;
	arrow::Int64Builder int8_builder;
	arrow::FloatBuilder float4_builder;
	arrow::DoubleBuilder float8_builder;
	arrow::StringBuilder text_builder;

	for (int i = 0; i < num_rows; i++)
	{
		TestRow r = generate_one_row(rng, nullable);

		if (r.col_bool_null) (void) bool_builder.AppendNull();
		else (void) bool_builder.Append(r.col_bool);

		if (r.col_int2_null) (void) int2_builder.AppendNull();
		else (void) int2_builder.Append(r.col_int2);

		if (r.col_int4_null) (void) int4_builder.AppendNull();
		else (void) int4_builder.Append(r.col_int4);

		if (r.col_int8_null) (void) int8_builder.AppendNull();
		else (void) int8_builder.Append(r.col_int8);

		if (r.col_float4_null) (void) float4_builder.AppendNull();
		else (void) float4_builder.Append(r.col_float4);

		if (r.col_float8_null) (void) float8_builder.AppendNull();
		else (void) float8_builder.Append(r.col_float8);

		if (r.col_text_null) (void) text_builder.AppendNull();
		else (void) text_builder.Append(r.col_text);
	}

	/* Finish arrays */
	std::shared_ptr<arrow::Array> bool_arr, int2_arr, int4_arr, int8_arr;
	std::shared_ptr<arrow::Array> float4_arr, float8_arr, text_arr;

	(void) bool_builder.Finish(&bool_arr);
	(void) int2_builder.Finish(&int2_arr);
	(void) int4_builder.Finish(&int4_arr);
	(void) int8_builder.Finish(&int8_arr);
	(void) float4_builder.Finish(&float4_arr);
	(void) float8_builder.Finish(&float8_arr);
	(void) text_builder.Finish(&text_arr);

	/* Build schema and table */
	auto schema = arrow::schema({
		arrow::field("col_bool", arrow::boolean()),
		arrow::field("col_int2", arrow::int16()),
		arrow::field("col_int4", arrow::int32()),
		arrow::field("col_int8", arrow::int64()),
		arrow::field("col_float4", arrow::float32()),
		arrow::field("col_float8", arrow::float64()),
		arrow::field("col_text", arrow::utf8()),
	});

	auto table = arrow::Table::Make(
		schema,
		{bool_arr, int2_arr, int4_arr, int8_arr, float4_arr, float8_arr, text_arr});

	/* Write to file */
	auto outfile = arrow::io::FileOutputStream::Open(std::string(filename));
	if (!outfile.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot open output file \"%s\": %s",
						filename, outfile.status().ToString().c_str())));

	int64_t rg_size = (row_group_size > 0) ? row_group_size : num_rows;

	auto writer_props = parquet::WriterProperties::Builder()
		.compression(parquet::Compression::UNCOMPRESSED)
		->build();

	auto write_status = parquet::arrow::WriteTable(
		*table, arrow::default_memory_pool(), outfile.ValueUnsafe(), rg_size,
		writer_props);
	if (!write_status.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("error writing Parquet file: %s",
						write_status.ToString().c_str())));

	PG_RETURN_VOID();
}

/*
 * generate_test_table(seed, num_rows, nullable)
 *
 * SRF that returns the same deterministic test data as generate_test_parquet,
 * but as PG rows instead of writing to a file. Use with:
 *
 *   INSERT INTO t SELECT * FROM generate_test_table(42, 10, false);
 *
 * or compare directly:
 *
 *   SELECT * FROM generate_test_table(42, 10, false);
 */
struct GenerateTestTableCtx
{
	std::mt19937 rng;
	int num_rows;
	bool nullable;
};

extern "C" Datum
generate_test_table(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;

	if (SRF_IS_FIRSTCALL())
	{
		MemoryContext oldcxt;
		funcctx = SRF_FIRSTCALL_INIT();
		oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		int seed = PG_GETARG_INT32(0);
		int num_rows = PG_GETARG_INT32(1);
		bool nullable = PG_GETARG_BOOL(2);

		auto *ctx = new GenerateTestTableCtx();
		ctx->rng.seed(seed);
		ctx->num_rows = num_rows;
		ctx->nullable = nullable;

		funcctx->user_fctx = ctx;
		funcctx->max_calls = num_rows;

		/* Build result TupleDesc: 7 columns matching the parquet schema */
		TupleDesc tupdesc = CreateTemplateTupleDesc(7);
		TupleDescInitEntry(tupdesc, 1, "col_bool", BOOLOID, -1, 0);
		TupleDescInitEntry(tupdesc, 2, "col_int2", INT2OID, -1, 0);
		TupleDescInitEntry(tupdesc, 3, "col_int4", INT4OID, -1, 0);
		TupleDescInitEntry(tupdesc, 4, "col_int8", INT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, 5, "col_float4", FLOAT4OID, -1, 0);
		TupleDescInitEntry(tupdesc, 6, "col_float8", FLOAT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, 7, "col_text", TEXTOID, -1, 0);
		funcctx->tuple_desc = BlessTupleDesc(tupdesc);

		MemoryContextSwitchTo(oldcxt);
	}

	funcctx = SRF_PERCALL_SETUP();

	if (funcctx->call_cntr < funcctx->max_calls)
	{
		auto *ctx = (GenerateTestTableCtx *) funcctx->user_fctx;
		TestRow r = generate_one_row(ctx->rng, ctx->nullable);

		Datum values[7];
		bool nulls[7];

		values[0] = BoolGetDatum(r.col_bool);
		nulls[0] = r.col_bool_null;

		values[1] = Int16GetDatum(r.col_int2);
		nulls[1] = r.col_int2_null;

		values[2] = Int32GetDatum(r.col_int4);
		nulls[2] = r.col_int4_null;

		values[3] = Int64GetDatum(r.col_int8);
		nulls[3] = r.col_int8_null;

		values[4] = Float4GetDatum(r.col_float4);
		nulls[4] = r.col_float4_null;

		values[5] = Float8GetDatum(r.col_float8);
		nulls[5] = r.col_float8_null;

		if (r.col_text_null)
		{
			values[6] = (Datum) 0;
			nulls[6] = true;
		}
		else
		{
			values[6] = CStringGetTextDatum(r.col_text.c_str());
			nulls[6] = false;
		}

		HeapTuple tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
		Datum result = HeapTupleGetDatum(tuple);

		SRF_RETURN_NEXT(funcctx, result);
	}
	else
	{
		auto *ctx = (GenerateTestTableCtx *) funcctx->user_fctx;
		delete ctx;
		SRF_RETURN_DONE(funcctx);
	}
}
