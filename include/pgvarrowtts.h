/*
 * Copyright 2025 CS4440 Staff
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "postgres.h"
#include "executor/tuptable.h"

typedef struct ArrowTupleTableSlot
{
	TupleTableSlot base;
	void	   *arrow_ctx;		/* Opaque pointer to C++ ArrowSlotContext */
	int64_t		row_index;		/* Current row cursor within RecordBatch */
	bool		materialized;	/* True after materialize() called */
} ArrowTupleTableSlot;

extern const TupleTableSlotOps TTSOpsArrowTuple;

#define TTS_IS_ARROWTUPLE(slot) ((slot)->tts_ops == &TTSOpsArrowTuple)

extern void ExecStoreArrowTuple(TupleTableSlot *slot, void *batch_ptr, int64_t row_index);
extern bool ExecArrowSlotNext(TupleTableSlot *slot);

#ifdef __cplusplus
}
#endif
