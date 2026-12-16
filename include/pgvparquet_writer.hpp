/*
 * Copyright 2025 CS4440 Staff
 */
#pragma once

extern "C" {
#include "postgres.h"
}

#include <pgvcompat.h>
#include <arrow/api.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <pgvcompat_restore.h>

#include <memory>
#include <string>
#include <vector>

class ParquetWriter {
public:
	ParquetWriter() = default;
	~ParquetWriter();

	void Open(const char *filename, std::shared_ptr<arrow::Schema> schema,
			  int64_t row_group_size);
	void AppendRow(Datum *values, bool *isnull, int natts);
	void Close();

private:
	std::shared_ptr<arrow::Schema> schema_;
	int64_t row_group_size_;
	std::string filename_;

	std::vector<std::shared_ptr<arrow::ArrayBuilder>> builders_;
	std::shared_ptr<arrow::Table> existing_table_;

	int64_t rows_in_current_group_;
	std::vector<std::shared_ptr<arrow::RecordBatch>> completed_batches_;

	void FlushRowGroup();
	void InitBuilders();
};
