/*
 * Copyright 2025 CS4440 Staff
 */
extern "C" {
#include "postgres.h"
#include "access/htup_details.h"
#include "executor/tuptable.h"
#include "utils/builtins.h"
#include "utils/datum.h"
}

#include <pgvarrowtts_impl.hpp>

#include <arrow/api.h>
#include <exception>
#include <cstring>

void
ArrowSlotContext::SetBatch(std::shared_ptr<arrow::RecordBatch> rb)
{
	batch = std::move(rb);
	columns.clear();
	if (batch)
	{
		int ncols = batch->num_columns();
		columns.reserve(ncols);
		for (int i = 0; i < ncols; i++)
			columns.push_back(batch->column(i));
	}
}

void
ArrowSlotContext::Clear()
{
	batch.reset();
	columns.clear();
}

Datum
ArrowValueToDatum(const std::shared_ptr<arrow::Array> &array,
				  int64_t row_index, bool *isnull)
{
	if (array->IsNull(row_index))
	{
		*isnull = true;
		return (Datum) 0;
	}

	*isnull = false;

	switch (array->type_id())
	{
		case arrow::Type::BOOL:
		{
			auto typed = std::static_pointer_cast<arrow::BooleanArray>(array);
			return BoolGetDatum(typed->Value(row_index));
		}
		case arrow::Type::INT8:
		{
			auto typed = std::static_pointer_cast<arrow::Int8Array>(array);
			return Int8GetDatum(typed->Value(row_index));
		}
		case arrow::Type::INT16:
		{
			auto typed = std::static_pointer_cast<arrow::Int16Array>(array);
			return Int16GetDatum(typed->Value(row_index));
		}
		case arrow::Type::INT32:
		{
			auto typed = std::static_pointer_cast<arrow::Int32Array>(array);
			return Int32GetDatum(typed->Value(row_index));
		}
		case arrow::Type::INT64:
		{
			auto typed = std::static_pointer_cast<arrow::Int64Array>(array);
			return Int64GetDatum(typed->Value(row_index));
		}
		case arrow::Type::UINT8:
		{
			auto typed = std::static_pointer_cast<arrow::UInt8Array>(array);
			return UInt8GetDatum(typed->Value(row_index));
		}
		case arrow::Type::UINT16:
		{
			auto typed = std::static_pointer_cast<arrow::UInt16Array>(array);
			return UInt16GetDatum(typed->Value(row_index));
		}
		case arrow::Type::UINT32:
		{
			auto typed = std::static_pointer_cast<arrow::UInt32Array>(array);
			return UInt32GetDatum(typed->Value(row_index));
		}
		case arrow::Type::UINT64:
		{
			auto typed = std::static_pointer_cast<arrow::UInt64Array>(array);
			return UInt64GetDatum(typed->Value(row_index));
		}
		case arrow::Type::FLOAT:
		{
			auto typed = std::static_pointer_cast<arrow::FloatArray>(array);
			return Float4GetDatum(typed->Value(row_index));
		}
		case arrow::Type::DOUBLE:
		{
			auto typed = std::static_pointer_cast<arrow::DoubleArray>(array);
			return Float8GetDatum(typed->Value(row_index));
		}
		case arrow::Type::STRING:
		{
			auto typed = std::static_pointer_cast<arrow::StringArray>(array);
			auto view = typed->GetView(row_index);
			return PointerGetDatum(cstring_to_text_with_len(view.data(), view.size()));
		}
		case arrow::Type::LARGE_STRING:
		{
			auto typed = std::static_pointer_cast<arrow::LargeStringArray>(array);
			auto view = typed->GetView(row_index);
			return PointerGetDatum(cstring_to_text_with_len(view.data(), view.size()));
		}
		default:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported Arrow type: %s",
							array->type()->ToString().c_str())));
			return (Datum) 0;
	}
}

extern "C" void
arrow_slot_init(TupleTableSlot *slot)
{
	ArrowTupleTableSlot *aslot = AsArrowSlot(slot);
	aslot->arrow_ctx = new ArrowSlotContext();
	aslot->row_index = 0;
	aslot->materialized = false;
}

extern "C" void
arrow_slot_release(TupleTableSlot *slot)
{
	ArrowTupleTableSlot *aslot = AsArrowSlot(slot);
	if (aslot->arrow_ctx)
	{
		delete GetArrowContext(slot);
		aslot->arrow_ctx = nullptr;
	}
}

extern "C" void
arrow_slot_clear(TupleTableSlot *slot)
{
	ArrowTupleTableSlot *aslot = AsArrowSlot(slot);

	slot->tts_nvalid = 0;
	slot->tts_flags |= TTS_FLAG_EMPTY;
	slot->tts_flags &= ~TTS_FLAG_SHOULDFREE;

	ArrowSlotContext *ctx = GetArrowContext(slot);
	if (ctx) ctx->Clear();

	aslot->row_index = 0;
	aslot->materialized = false;
}

extern "C" void
arrow_slot_getsomeattrs(TupleTableSlot *slot, int natts)
{
	ArrowTupleTableSlot *aslot = AsArrowSlot(slot);

	if (slot->tts_nvalid >= natts)
		return;

	ArrowSlotContext *ctx = GetArrowContext(slot);
	Assert(ctx != nullptr);
	Assert(ctx->batch != nullptr);

	int ncolumns = ctx->batch->num_columns();
	if (natts > ncolumns)
		natts = ncolumns;

	int maxatts = slot->tts_tupleDescriptor->natts;
	if (natts > maxatts)
		natts = maxatts;

	try
	{
		for (int i = slot->tts_nvalid; i < natts; i++)
		{
			slot->tts_values[i] = ArrowValueToDatum(
				ctx->columns[i], aslot->row_index, &slot->tts_isnull[i]);
		}
	}
	catch (const std::exception &e)
	{
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("Arrow error in getsomeattrs: %s", e.what())));
	}

	slot->tts_nvalid = natts;
}

extern "C" Datum
arrow_slot_getsysattr(TupleTableSlot *slot, int attnum, bool *isnull)
{
	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("Arrow tuple slots do not support system attributes")));
	*isnull = true;
	return (Datum) 0;
}

extern "C" bool
arrow_slot_is_current_xact_tuple(TupleTableSlot *slot)
{
	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("Arrow tuple slots do not contain storage tuples")));
	return false;
}

extern "C" void
arrow_slot_materialize(TupleTableSlot *slot)
{
	ArrowTupleTableSlot *aslot = AsArrowSlot(slot);

	if (aslot->materialized || TTS_EMPTY(slot))
		return;

	/* Ensure all attributes are deformed */
	slot_getallattrs(slot);

	/* Re-copy pass-by-reference Datums into the slot's memory context */
	MemoryContext oldcxt = MemoryContextSwitchTo(slot->tts_mcxt);

	TupleDesc tupdesc = slot->tts_tupleDescriptor;
	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);

		if (slot->tts_isnull[i] || att->attbyval)
			continue;

		slot->tts_values[i] = datumCopy(slot->tts_values[i],
										false, att->attlen);
	}

	MemoryContextSwitchTo(oldcxt);

	aslot->materialized = true;
}

extern "C" void
arrow_slot_copyslot(TupleTableSlot *dstslot, TupleTableSlot *srcslot)
{
	slot_getallattrs(srcslot);
	ExecClearTuple(dstslot);

	int natts = srcslot->tts_tupleDescriptor->natts;
	memcpy(dstslot->tts_values, srcslot->tts_values, natts * sizeof(Datum));
	memcpy(dstslot->tts_isnull, srcslot->tts_isnull, natts * sizeof(bool));

	dstslot->tts_nvalid = natts;
	dstslot->tts_flags &= ~TTS_FLAG_EMPTY;
}

extern "C" HeapTuple
arrow_slot_copy_heap_tuple(TupleTableSlot *slot)
{
	slot_getallattrs(slot);

	return heap_form_tuple(slot->tts_tupleDescriptor,
						   slot->tts_values,
						   slot->tts_isnull);
}

extern "C" MinimalTuple
arrow_slot_copy_minimal_tuple(TupleTableSlot *slot, Size extra)
{
	slot_getallattrs(slot);

	return heap_form_minimal_tuple(slot->tts_tupleDescriptor,
								   slot->tts_values,
								   slot->tts_isnull,
								   extra);
}

extern "C" const TupleTableSlotOps TTSOpsArrowTuple = {
	sizeof(ArrowTupleTableSlot),		/* base_slot_size */
	arrow_slot_init,					/* init */
	arrow_slot_release,					/* release */
	arrow_slot_clear,					/* clear */
	arrow_slot_getsomeattrs,			/* getsomeattrs */
	arrow_slot_getsysattr,				/* getsysattr */
	arrow_slot_is_current_xact_tuple,	/* is_current_xact_tuple */
	arrow_slot_materialize,				/* materialize */
	arrow_slot_copyslot,				/* copyslot */
	NULL,								/* get_heap_tuple */
	NULL,								/* get_minimal_tuple */
	arrow_slot_copy_heap_tuple,			/* copy_heap_tuple */
	arrow_slot_copy_minimal_tuple,		/* copy_minimal_tuple */
};

extern "C" void
ExecStoreArrowTuple(TupleTableSlot *slot, void *batch_ptr, int64_t row_index)
{
	// Assert the slot is an ArrowTupleTableSlot (TTS_IS_ARROWTUPLE).
	Assert(TTS_IS_ARROWTUPLE(slot));
	ArrowTupleTableSlot *aslot = AsArrowSlot(slot);
	ArrowSlotContext *ctx = GetArrowContext(slot);

	// Call ExecClearTuple(slot) to reset prior state.
	ExecClearTuple(slot);

	/* Bind the RecordBatch; attributes are deformed lazily on access. */
	auto batch_shared = static_cast<std::shared_ptr<arrow::RecordBatch> *>(batch_ptr);
	ctx->SetBatch(*batch_shared);
	aslot->row_index = row_index;
	aslot->materialized = false;
	slot->tts_flags &= ~TTS_FLAG_EMPTY;
	slot->tts_nvalid = 0;

}

extern "C" bool
ExecArrowSlotNext(TupleTableSlot *slot)
{
	Assert(TTS_IS_ARROWTUPLE(slot));
	ArrowTupleTableSlot *aslot = AsArrowSlot(slot);
	ArrowSlotContext *ctx = GetArrowContext(slot);

	/* Advance one row, invalidating any deformed attributes. */
	aslot->row_index++;
	slot->tts_nvalid = 0;
	aslot->materialized = false;
	if (!ctx->batch || aslot ->row_index >= ctx->batch->num_rows())
	{
		slot->tts_flags |= TTS_FLAG_EMPTY;
		return false;
	}
	return true;
}
