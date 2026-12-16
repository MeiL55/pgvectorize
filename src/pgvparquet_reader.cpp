/*
 * Copyright 2025 CS4440 Staff
 */
extern "C" {
#include "postgres.h"
}

#include <pgvparquet_reader.hpp>

#include <arrow/io/file.h>
#include <arrow/type.h>
#include <parquet/arrow/reader.h>

#include <vector>

ParquetReader::~ParquetReader()
{
	Close();
}

void
ParquetReader::Open(const char *filename)
{
	Close();

	auto result = arrow::io::ReadableFile::Open(std::string(filename));
	if (!result.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot open Parquet file \"%s\": %s",
						filename, result.status().ToString().c_str())));

	auto file = result.ValueUnsafe();

	parquet::arrow::FileReaderBuilder builder;
	auto open_status = builder.Open(file);
	if (!open_status.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot open Parquet reader for \"%s\": %s",
						filename, open_status.ToString().c_str())));

	auto build_result = builder.Build();
	if (!build_result.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot build Parquet reader for \"%s\": %s",
						filename, build_result.status().ToString().c_str())));

	file_reader_ = std::move(build_result.ValueUnsafe());

	/* Cache the schema */
	std::shared_ptr<arrow::Schema> schema;
	auto schema_status = file_reader_->GetSchema(&schema);
	if (!schema_status.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot read Parquet schema: %s",
						schema_status.ToString().c_str())));
	schema_ = std::move(schema);

	/* Create a RecordBatchReader over all row groups and all columns */
	auto rb_result = file_reader_->GetRecordBatchReader();
	if (!rb_result.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot create RecordBatchReader: %s",
						rb_result.status().ToString().c_str())));
	batch_reader_ = std::move(rb_result.ValueUnsafe());

	has_projection_ = false;
	column_indices_.clear();
}

void
ParquetReader::Open(const char *filename, const std::vector<int> &column_indices)
{
	Close();

	auto result = arrow::io::ReadableFile::Open(std::string(filename));
	if (!result.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot open Parquet file \"%s\": %s",
						filename, result.status().ToString().c_str())));

	auto file = result.ValueUnsafe();

	parquet::arrow::FileReaderBuilder builder;
	auto open_status = builder.Open(file);
	if (!open_status.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot open Parquet reader for \"%s\": %s",
						filename, open_status.ToString().c_str())));

	auto build_result = builder.Build();
	if (!build_result.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot build Parquet reader for \"%s\": %s",
						filename, build_result.status().ToString().c_str())));

	file_reader_ = std::move(build_result.ValueUnsafe());

	/* Cache the full schema */
	std::shared_ptr<arrow::Schema> schema;
	auto schema_status = file_reader_->GetSchema(&schema);
	if (!schema_status.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot read Parquet schema: %s",
						schema_status.ToString().c_str())));
	schema_ = std::move(schema);

	/* Store projection info */
	column_indices_ = column_indices;
	has_projection_ = !column_indices_.empty();

	/* Create a RecordBatchReader over all row groups but selected columns only */
	int num_row_groups = file_reader_->parquet_reader()->metadata()->num_row_groups();
	std::vector<int> row_groups(num_row_groups);
	for (int i = 0; i < num_row_groups; i++)
		row_groups[i] = i;
	auto rb_result = file_reader_->GetRecordBatchReader(row_groups, column_indices_);
	if (!rb_result.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("cannot create RecordBatchReader: %s",
						rb_result.status().ToString().c_str())));
	batch_reader_ = std::move(rb_result.ValueUnsafe());
}

std::shared_ptr<arrow::Schema>
ParquetReader::GetSchema()
{
	return schema_;
}

int64_t
ParquetReader::NumRows()
{
	if (!file_reader_)
		return 0;
	return file_reader_->parquet_reader()->metadata()->num_rows();
}

std::shared_ptr<arrow::RecordBatch>
ParquetReader::NextBatch()
{
	if (!batch_reader_)
		return nullptr;

	std::shared_ptr<arrow::RecordBatch> batch;
	auto status = batch_reader_->ReadNext(&batch);
	if (!status.ok())
		ereport(ERROR,
				(errcode(ERRCODE_IO_ERROR),
				 errmsg("error reading Parquet batch: %s",
						status.ToString().c_str())));

	if (!batch)
		return nullptr; /* EOF */

	if (!has_projection_)
		return batch;

	/*
	 * Reconstruct a full-width batch: place read columns at their original
	 * positions and fill unread positions with null arrays.
	 */
	int full_ncols = schema_->num_fields();
	int64_t num_rows = batch->num_rows();
	std::vector<std::shared_ptr<arrow::Array>> full_columns(full_ncols);

	/* Map projected column index -> position in the subset batch */
	int subset_idx = 0;
	std::vector<bool> is_projected(full_ncols, false);
	for (int col : column_indices_)
	{
		is_projected[col] = true;
		full_columns[col] = batch->column(subset_idx++);
	}

	/* Fill unread columns with null arrays */
	for (int i = 0; i < full_ncols; i++)
	{
		if (!is_projected[i])
		{
			auto null_result = arrow::MakeArrayOfNull(schema_->field(i)->type(), num_rows);
			if (!null_result.ok())
				ereport(ERROR,
						(errcode(ERRCODE_IO_ERROR),
						 errmsg("cannot create null array: %s",
								null_result.status().ToString().c_str())));
			full_columns[i] = null_result.ValueUnsafe();
		}
	}

	return arrow::RecordBatch::Make(schema_, num_rows, std::move(full_columns));
}

void
ParquetReader::Close()
{
	batch_reader_.reset();
	file_reader_.reset();
	schema_.reset();
	column_indices_.clear();
	has_projection_ = false;
}
