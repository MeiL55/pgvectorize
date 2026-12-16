/*
 * Copyright 2025 CS4440 Staff
 */
extern "C" {
#include "postgres.h"
#include "catalog/pg_type.h"
#include "utils/builtins.h"
#include "varatt.h"
}

#include <pgvparquet_writer.hpp>
#include <pgvparquet_typemap.hpp>

#include <arrow/io/file.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>

static void
DatumToArrow(std::shared_ptr<arrow::ArrayBuilder> &builder,
			 arrow::Type::type arrow_type,
			 Datum value, bool isnull)
{
	if (isnull)
	{
		auto status = builder->AppendNull();
		if (!status.ok())
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("Arrow AppendNull failed: %s",
							status.ToString().c_str())));
		return;
	}

	arrow::Status status;

	switch (arrow_type)
	{
		case arrow::Type::BOOL:
			status = std::static_pointer_cast<arrow::BooleanBuilder>(builder)
				->Append(DatumGetBool(value));
			break;
		case arrow::Type::INT16:
			status = std::static_pointer_cast<arrow::Int16Builder>(builder)
				->Append(DatumGetInt16(value));
			break;
		case arrow::Type::INT32:
			status = std::static_pointer_cast<arrow::Int32Builder>(builder)
				->Append(DatumGetInt32(value));
			break;
		case arrow::Type::INT64:
			status = std::static_pointer_cast<arrow::Int64Builder>(builder)
				->Append(DatumGetInt64(value));
			break;
		case arrow::Type::FLOAT:
			status = std::static_pointer_cast<arrow::FloatBuilder>(builder)
				->Append(DatumGetFloat4(value));
			break;
		case arrow::Type::DOUBLE:
			status = std::static_pointer_cast<arrow::DoubleBuilder>(builder)
				->Append(DatumGetFloat8(value));
			break;
		case arrow::Type::STRING:
		{
			text *t = DatumGetTextPP(value);
			status = std::static_pointer_cast<arrow::StringBuilder>(builder)
				->Append(VARDATA_ANY(t), VARSIZE_ANY_EXHDR(t));
			break;
		}
		case arrow::Type::BINARY:
		{
			bytea *b = DatumGetByteaPP(value);
			status = std::static_pointer_cast<arrow::BinaryBuilder>(builder)
				->Append(reinterpret_cast<const uint8_t *>(VARDATA_ANY(b)),
						 VARSIZE_ANY_EXHDR(b));
			break;
		}
		default:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported Arrow type for write: %d",
							(int) arrow_type)));
			return;
	}

	if (!status.ok())
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("Arrow Append failed: %s",
						status.ToString().c_str())));
}

ParquetWriter::~ParquetWriter()
{
	/* Best-effort cleanup; caller should call Close() explicitly */
}

void
ParquetWriter::InitBuilders()
{
	builders_.clear();
	for (int i = 0; i < schema_->num_fields(); i++)
	{
		std::unique_ptr<arrow::ArrayBuilder> builder;
		auto status = arrow::MakeBuilder(arrow::default_memory_pool(),
										 schema_->field(i)->type(),
										 &builder);
		if (!status.ok())
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("cannot create Arrow builder for field \"%s\": %s",
							schema_->field(i)->name().c_str(),
							status.ToString().c_str())));
		builders_.push_back(std::move(builder));
	}
	rows_in_current_group_ = 0;
}

void
ParquetWriter::Open(const char *filename,
					std::shared_ptr<arrow::Schema> schema,
					int64_t row_group_size)
{
	filename_ = filename;
	schema_ = std::move(schema);
	row_group_size_ = row_group_size;
	existing_table_.reset();
	completed_batches_.clear();

	/* If file exists, read existing data for appending */
	auto file_result = arrow::io::ReadableFile::Open(filename_);
	if (file_result.ok())
	{
		auto file = file_result.ValueUnsafe();
		parquet::arrow::FileReaderBuilder builder;
		auto open_status = builder.Open(file);
		if (open_status.ok())
		{
			auto build_result = builder.Build();
			if (build_result.ok())
			{
				auto reader = std::move(build_result.ValueUnsafe());
				std::shared_ptr<arrow::Table> table;
				auto read_status = reader->ReadTable(&table);
				if (read_status.ok())
					existing_table_ = std::move(table);
			}
		}
	}

	InitBuilders();
}

void
ParquetWriter::AppendRow(Datum *values, bool *isnull, int natts)
{
	int ncols = schema_->num_fields();
	if (natts < ncols)
		ncols = natts;

	for (int i = 0; i < ncols; i++)
	{
		DatumToArrow(builders_[i],
					 schema_->field(i)->type()->id(),
					 values[i], isnull[i]);
	}

	rows_in_current_group_++;

	if (rows_in_current_group_ >= row_group_size_)
		FlushRowGroup();
}

void
ParquetWriter::FlushRowGroup()
{
	if (rows_in_current_group_ == 0)
		return;

	std::vector<std::shared_ptr<arrow::Array>> arrays;
	for (auto &builder : builders_)
	{
		auto result = builder->Finish();
		if (!result.ok())
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("Arrow Finish failed: %s",
							result.status().ToString().c_str())));
		arrays.push_back(result.ValueUnsafe());
	}

	auto batch = arrow::RecordBatch::Make(schema_, rows_in_current_group_,
										  std::move(arrays));
	completed_batches_.push_back(std::move(batch));

	/* Re-initialize builders for next group */
	InitBuilders();
}

void
ParquetWriter::Close()
{
	/* Flush any remaining rows */
	FlushRowGroup();

	/* Collect all tables to concatenate */
	std::vector<std::shared_ptr<arrow::Table>> tables;

	if (existing_table_)
		tables.push_back(existing_table_);

	/* Convert new batches to a table */
	if (!completed_batches_.empty())
	{
		auto new_table = arrow::Table::FromRecordBatches(schema_,
														 completed_batches_);
		if (!new_table.ok())
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("cannot create Arrow table from batches: %s",
							new_table.status().ToString().c_str())));
		tables.push_back(new_table.ValueUnsafe());
	}

	if (tables.empty())
	{
		/* Nothing to write — create empty file */
		auto outfile = arrow::io::FileOutputStream::Open(filename_);
		if (!outfile.ok())
			ereport(ERROR,
					(errcode(ERRCODE_IO_ERROR),
					 errmsg("cannot open output file \"%s\": %s",
							filename_.c_str(),
							outfile.status().ToString().c_str())));

		std::vector<std::shared_ptr<arrow::ChunkedArray>> empty_cols;
		auto empty_table = arrow::Table::Make(schema_, empty_cols, 0);
		auto writer_props = parquet::WriterProperties::Builder()
			.compression(parquet::Compression::UNCOMPRESSED)
			->build();
		auto write_status = parquet::arrow::WriteTable(
			*empty_table, arrow::default_memory_pool(),
			outfile.ValueUnsafe(), row_group_size_, writer_props);
		if (!write_status.ok())
			ereport(ERROR,
					(errcode(ERRCODE_IO_ERROR),
					 errmsg("cannot write empty parquet file: %s",
							write_status.ToString().c_str())));
		return;
	}

	/* Concatenate all tables */
	std::shared_ptr<arrow::Table> combined;
	if (tables.size() == 1)
	{
		combined = tables[0];
	}
	else
	{
		auto concat = arrow::ConcatenateTables(tables);
		if (!concat.ok())
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("cannot concatenate tables: %s",
							concat.status().ToString().c_str())));
		combined = concat.ValueUnsafe();
	}

	/* Write the combined table */
	auto outfile = arrow::io::FileOutputStream::Open(filename_);
	if (!outfile.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot open output file \"%s\": %s",
						filename_.c_str(),
						outfile.status().ToString().c_str())));

	auto writer_props = parquet::WriterProperties::Builder()
		.compression(parquet::Compression::UNCOMPRESSED)
		->build();
	auto write_status = parquet::arrow::WriteTable(
		*combined, arrow::default_memory_pool(),
		outfile.ValueUnsafe(), row_group_size_, writer_props);
	if (!write_status.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot write parquet file \"%s\": %s",
						filename_.c_str(),
						write_status.ToString().c_str())));

	/* Clean up */
	existing_table_.reset();
	completed_batches_.clear();
	builders_.clear();
}
