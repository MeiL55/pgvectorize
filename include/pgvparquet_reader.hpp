/*
 * Copyright 2025 CS4440 Staff
 */
#pragma once

#include <pgvcompat.h>
#include <arrow/api.h>
#include <parquet/arrow/reader.h>
#include <pgvcompat_restore.h>
#include <memory>
#include <vector>

class ParquetReader {
public:
	ParquetReader() = default;
	~ParquetReader();

	void Open(const char *filename);
	void Open(const char *filename, const std::vector<int> &column_indices);
	std::shared_ptr<arrow::Schema> GetSchema();
	std::shared_ptr<arrow::RecordBatch> NextBatch();
	int64_t NumRows();
	void Close();

private:
	std::unique_ptr<parquet::arrow::FileReader> file_reader_;
	std::unique_ptr<arrow::RecordBatchReader> batch_reader_;
	std::shared_ptr<arrow::Schema> schema_;
	std::vector<int> column_indices_;
	bool has_projection_ = false;
};
