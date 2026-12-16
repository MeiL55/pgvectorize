/*
 * Copyright 2025 CS4440 Staff
 */
#pragma once

extern "C" {
#include "postgres.h"
#include "executor/tuptable.h"
}

#include <pgvarrowtts.h>
#include <arrow/api.h>
#include <memory>
#include <vector>

struct ArrowSlotContext
{
	std::shared_ptr<arrow::RecordBatch> batch;
	std::vector<std::shared_ptr<arrow::Array>> columns;

	ArrowSlotContext() = default;
	~ArrowSlotContext() = default;

	void SetBatch(std::shared_ptr<arrow::RecordBatch> rb);
	void Clear();
};

static inline ArrowTupleTableSlot *
AsArrowSlot(TupleTableSlot *slot)
{
	return reinterpret_cast<ArrowTupleTableSlot *>(slot);
}

static inline ArrowSlotContext *
GetArrowContext(TupleTableSlot *slot)
{
	return static_cast<ArrowSlotContext *>(reinterpret_cast<ArrowTupleTableSlot *>(slot)->arrow_ctx);
}

Datum ArrowValueToDatum(const std::shared_ptr<arrow::Array> &array, int64_t row_index, bool *isnull);
