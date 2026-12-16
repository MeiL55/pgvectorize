/*
 * pgvplanner_vecagg.cpp — VectorAgg CustomScan: vectorized aggregation
 */
extern "C" {
#include "postgres.h"
#include "executor/executor.h"
#include "nodes/extensible.h"
#include "nodes/readfuncs.h"
#include "commands/explain_format.h"
#include "portability/instr_time.h"
}

#include <pgvplanner.hpp>
#include <pgvplanner_expr.hpp>
#include <pgvarrowtts.h>
#include <pgvarrowtts_impl.hpp>

#include <pgvcompat.h>
#include <arrow/api.h>
#include <arrow/compute/api.h>
#include <pgvcompat_restore.h>

#include <cstring>
#include <vector>

/* Must match the enum in pgvplanner_rewrite.cpp */
typedef enum VecAggFunc
{
	VECAGG_SUM = 1,
	VECAGG_COUNT = 2,
	VECAGG_MIN = 3,
	VECAGG_MAX = 4,
	VECAGG_AVG = 5,
	VECAGG_COUNT_STAR = 6,
} VecAggFunc;

struct AggDescriptor
{
	VecAggFunc	func;
	int			input_attno;	/* 1-based column attno, 0 for count(*) */
	int			resno;			/* output column resno (1-based) */
};

/*
 * Partial aggregate state: accumulates results incrementally per-batch
 * instead of collecting all arrays then concatenating.
 */
struct PartialAgg
{
	VecAggFunc	func;
	bool		initialized;
	int64_t		count;		/* for COUNT, COUNT(*) */
	int64_t		sum_i64;	/* for SUM on integer types */
	double		sum_f64;	/* for SUM on float types */
	bool		sum_is_float;
	int64_t		min_i64;
	double		min_f64;
	int64_t		max_i64;
	double		max_f64;
	bool		minmax_is_float;
	/* AVG uses sum + count */

	PartialAgg() : initialized(false), count(0),
		sum_i64(0), sum_f64(0.0), sum_is_float(false),
		min_i64(0), min_f64(0.0), max_i64(0), max_f64(0.0),
		minmax_is_float(false) {}
};

struct VecAggCppState
{
	arrow::compute::Expression	arrow_filter;
	arrow::compute::Expression	bound_filter;
	bool						has_filter;
	bool						filter_bound;
	std::shared_ptr<arrow::Schema> bound_schema;
	std::vector<AggDescriptor>	agg_descs;
	std::vector<PartialAgg>		partials;

	VecAggCppState() : arrow_filter(arrow::compute::literal(true)),
		bound_filter(arrow::compute::literal(true)),
		has_filter(false), filter_bound(false) {}
	~VecAggCppState() = default;
};

struct VecAggScanState
{
	CustomScanState css;		/* must be first */
	VecAggCppState *cpp;		/* C++ state */
	bool			done;		/* true after first (and only) result returned */
	instr_time		self_time;
};

static Node *
VecAggCreateCustomScanState(CustomScan *cscan)
{
	VecAggScanState *state = (VecAggScanState *)
		newNode(sizeof(VecAggScanState), T_CustomScanState);

	state->css.flags = cscan->flags;
	state->css.slotOps = &TTSOpsVirtual;
	state->css.methods = &vecagg_exec_methods;
	state->cpp = nullptr;
	state->done = false;

	return (Node *) &state->css;
}

static void
VecAggBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	VecAggScanState *state = (VecAggScanState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;

	/* Initialize child plans (ParquetScan) */
	ListCell *lc;
	foreach(lc, cscan->custom_plans)
	{
		Plan *child_plan = (Plan *) lfirst(lc);
		PlanState *child_ps = ExecInitNode(child_plan, estate, eflags);
		node->custom_ps = lappend(node->custom_ps, child_ps);
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	state->cpp = new VecAggCppState();

	/* Deserialize filter quals from custom_private[0] */
	char *filter_str = strVal(linitial(cscan->custom_private));
	if (filter_str[0] != '\0')
	{
		List *quals = (List *) stringToNode(filter_str);
		arrow::compute::Expression filter;
		if (pg_quals_to_arrow(quals, &filter))
		{
			state->cpp->arrow_filter = filter;
			state->cpp->has_filter = true;
		}
	}

	/* Deserialize aggregate descriptors from custom_private[1] */
	List *agg_desc_list = (List *) lsecond(cscan->custom_private);
	foreach(lc, agg_desc_list)
	{
		List *desc = (List *) lfirst(lc);
		AggDescriptor ad;
		ad.func = (VecAggFunc) linitial_int(desc);
		ad.input_attno = lsecond_int(desc);
		ad.resno = lthird_int(desc);
		state->cpp->agg_descs.push_back(ad);
	}
}

/*
 * Accumulate partial aggregate for one batch's column array.
 */
static void
accumulate_partial(PartialAgg &pa, VecAggFunc func,
				   const std::shared_ptr<arrow::Array> &array)
{
	if (func == VECAGG_COUNT_STAR)
	{
		pa.count += array->length();
		pa.initialized = true;
		return;
	}

	if (func == VECAGG_COUNT)
	{
		pa.count += array->length() - array->null_count();
		pa.initialized = true;
		return;
	}

	/* For SUM/MIN/MAX/AVG, use Arrow compute on the single batch array */
	switch (func)
	{
		case VECAGG_SUM:
		case VECAGG_AVG:
		{
			/* Accumulate count for AVG */
			if (func == VECAGG_AVG)
				pa.count += array->length() - array->null_count();

			auto result = arrow::compute::Sum(array);
			if (!result.ok() || !result->is_scalar() || !result->scalar()->is_valid)
				return;
			auto scalar = result->scalar();
			bool is_float = (scalar->type->id() == arrow::Type::DOUBLE ||
							 scalar->type->id() == arrow::Type::FLOAT);
			if (!pa.initialized)
				pa.sum_is_float = is_float;

			if (is_float)
			{
				double v = 0;
				if (scalar->type->id() == arrow::Type::DOUBLE)
					v = std::static_pointer_cast<arrow::DoubleScalar>(scalar)->value;
				else
					v = std::static_pointer_cast<arrow::FloatScalar>(scalar)->value;
				pa.sum_f64 += v;
			}
			else
			{
				int64_t v = 0;
				if (scalar->type->id() == arrow::Type::INT64)
					v = std::static_pointer_cast<arrow::Int64Scalar>(scalar)->value;
				else if (scalar->type->id() == arrow::Type::UINT64)
					v = (int64_t) std::static_pointer_cast<arrow::UInt64Scalar>(scalar)->value;
				else if (scalar->type->id() == arrow::Type::INT32)
					v = std::static_pointer_cast<arrow::Int32Scalar>(scalar)->value;
				else if (scalar->type->id() == arrow::Type::INT16)
					v = std::static_pointer_cast<arrow::Int16Scalar>(scalar)->value;
				pa.sum_i64 += v;
			}
			pa.initialized = true;
			break;
		}
		case VECAGG_MIN:
		case VECAGG_MAX:
		{
			arrow::compute::ScalarAggregateOptions opts(true, 1);
			auto result = arrow::compute::MinMax(array, opts);
			if (!result.ok() || !result->is_scalar() || !result->scalar()->is_valid)
				return;
			auto struct_scalar = std::static_pointer_cast<arrow::StructScalar>(result->scalar());
			int field_idx = (func == VECAGG_MIN) ? 0 : 1;
			auto scalar = struct_scalar->value[field_idx];
			if (!scalar->is_valid)
				return;

			bool is_float = (scalar->type->id() == arrow::Type::DOUBLE ||
							 scalar->type->id() == arrow::Type::FLOAT);
			if (!pa.initialized)
				pa.minmax_is_float = is_float;

			if (is_float)
			{
				double v = 0;
				if (scalar->type->id() == arrow::Type::DOUBLE)
					v = std::static_pointer_cast<arrow::DoubleScalar>(scalar)->value;
				else
					v = std::static_pointer_cast<arrow::FloatScalar>(scalar)->value;
				if (!pa.initialized)
				{
					pa.min_f64 = v;
					pa.max_f64 = v;
				}
				else
				{
					if (func == VECAGG_MIN && v < pa.min_f64) pa.min_f64 = v;
					if (func == VECAGG_MAX && v > pa.max_f64) pa.max_f64 = v;
				}
			}
			else
			{
				int64_t v = 0;
				if (scalar->type->id() == arrow::Type::INT64)
					v = std::static_pointer_cast<arrow::Int64Scalar>(scalar)->value;
				else if (scalar->type->id() == arrow::Type::INT32)
					v = std::static_pointer_cast<arrow::Int32Scalar>(scalar)->value;
				else if (scalar->type->id() == arrow::Type::INT16)
					v = std::static_pointer_cast<arrow::Int16Scalar>(scalar)->value;
				if (!pa.initialized)
				{
					pa.min_i64 = v;
					pa.max_i64 = v;
				}
				else
				{
					if (func == VECAGG_MIN && v < pa.min_i64) pa.min_i64 = v;
					if (func == VECAGG_MAX && v > pa.max_i64) pa.max_i64 = v;
				}
			}
			pa.initialized = true;
			break;
		}
		default:
			break;
	}
}

/*
 * Finalize a partial aggregate into a PG Datum.
 */
static void
finalize_partial(const PartialAgg &pa, VecAggFunc func, int64_t total_rows,
				 Datum *value, bool *isnull)
{
	if (!pa.initialized)
	{
		if (func == VECAGG_COUNT || func == VECAGG_COUNT_STAR)
		{
			*value = Int64GetDatum(0);
			*isnull = false;
		}
		else
		{
			*value = (Datum) 0;
			*isnull = true;
		}
		return;
	}

	*isnull = false;

	switch (func)
	{
		case VECAGG_COUNT_STAR:
			*value = Int64GetDatum(total_rows);
			break;
		case VECAGG_COUNT:
			*value = Int64GetDatum(pa.count);
			break;
		case VECAGG_SUM:
			if (pa.sum_is_float)
				*value = Float8GetDatum(pa.sum_f64);
			else
				*value = Int64GetDatum(pa.sum_i64);
			break;
		case VECAGG_AVG:
			if (pa.count > 0)
			{
				double avg;
				if (pa.sum_is_float)
					avg = pa.sum_f64 / pa.count;
				else
					avg = (double) pa.sum_i64 / pa.count;
				*value = Float8GetDatum(avg);
			}
			else
			{
				*value = (Datum) 0;
				*isnull = true;
			}
			break;
		case VECAGG_MIN:
			if (pa.minmax_is_float)
				*value = Float8GetDatum(pa.min_f64);
			else
				*value = Int64GetDatum(pa.min_i64);
			break;
		case VECAGG_MAX:
			if (pa.minmax_is_float)
				*value = Float8GetDatum(pa.max_f64);
			else
				*value = Int64GetDatum(pa.max_i64);
			break;
		default:
			*value = (Datum) 0;
			*isnull = true;
			break;
	}
}

/*
 * Compute a single aggregate function on an Arrow array.
 * Returns the result as a Datum + isnull.
 */
static void
compute_agg(VecAggFunc func, const std::shared_ptr<arrow::Array> &array,
			int64_t total_rows, Oid result_type,
			Datum *value, bool *isnull)
{
	 
	arrow::Result<arrow::Datum> result;
	switch (func)
	{
		/* Use Arrow Compute functions based on func */
		case VECAGG_SUM:
			result = arrow::compute::Sum(array);
				break;
		case VECAGG_COUNT:
			result = arrow::compute::Count(array, arrow::compute::CountOptions(arrow::compute::CountOptions::ONLY_VALID));
			break;
		case VECAGG_COUNT_STAR:
			*value = Int64GetDatum(total_rows);
			*isnull = false;
			return;
		case VECAGG_MIN:
		case VECAGG_MAX:
		    result = arrow::compute::MinMax(array);
			break;
		case VECAGG_AVG:
			result = arrow::compute::Mean(array);
			break;

		default:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("VectorAgg: unsupported aggregate function")));
			return;
	}
	
	if (!result.ok())
	{
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("VectorAgg: compute failed: %s",
						result.status().ToString().c_str())));
	}
	
	auto datum = result.ValueUnsafe();

	if (!datum.is_scalar() || !datum.scalar())
	{
		*isnull = true;
		*value = (Datum) 0;
		return;
	}

	/* Extract the result scalar. */
	auto scalar = datum.scalar();
	if (!scalar->is_valid)
	{
		*isnull = true;
		*value = (Datum) 0;
		return;
	}

	*isnull = false;

	/* For MinMax, extract the specific field */
	if (func == VECAGG_MIN || func == VECAGG_MAX)
	{
		auto struct_scalar = std::static_pointer_cast<arrow::StructScalar>(scalar);
		int field_idx = (func == VECAGG_MIN) ? 0 : 1;
		scalar = struct_scalar->value[field_idx];
		if (!scalar->is_valid)
		{
			*isnull = true;
			*value = (Datum) 0;
			return;
		}
	}

	/* Convert Arrow scalar to PG Datum based on result type */
	switch (scalar->type->id())
	{
		case arrow::Type::INT64:
			*value = Int64GetDatum(std::static_pointer_cast<arrow::Int64Scalar>(scalar)->value);
			break;
		case arrow::Type::UINT64:
			*value = Int64GetDatum((int64_t) std::static_pointer_cast<arrow::UInt64Scalar>(scalar)->value);
			break;
		case arrow::Type::INT32:
			*value = Int32GetDatum(std::static_pointer_cast<arrow::Int32Scalar>(scalar)->value);
			break;
		case arrow::Type::INT16:
			*value = Int16GetDatum(std::static_pointer_cast<arrow::Int16Scalar>(scalar)->value);
			break;
		case arrow::Type::FLOAT:
			*value = Float4GetDatum(std::static_pointer_cast<arrow::FloatScalar>(scalar)->value);
			break;
		case arrow::Type::DOUBLE:
			*value = Float8GetDatum(std::static_pointer_cast<arrow::DoubleScalar>(scalar)->value);
			break;
		default:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("VectorAgg: unsupported scalar type: %s",
							scalar->type->ToString().c_str())));
			break;
	}
}

static TupleTableSlot *
VecAggExecCustomScan(CustomScanState *node)
{
	VecAggScanState *state = (VecAggScanState *) node;
	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	TupleTableSlot *result_slot = node->ss.ss_ScanTupleSlot;

	if (state->done)
	{
		return NULL;
	}

	state->done = true;


	int natts = node->ss.ss_ScanTupleSlot->tts_tupleDescriptor->natts;

	/* Initialize partial aggregates */
	auto &partials = state->cpp->partials;
	partials.resize(state->cpp->agg_descs.size());

	int64_t total_rows = 0;

	/* Scan all batches — streaming aggregation */
	for (;;) {
		TupleTableSlot * slot = ExecProcNode(inner);
		if (TTS_EMPTY(slot)) {
			break;
		}
		ArrowSlotContext *ctx = GetArrowContext(slot);
		if (!ctx || !ctx->batch)
		{
			/* No Arrow batch — skip */
			continue;
		}
		std::shared_ptr<arrow::RecordBatch> batch = ctx->batch;
		if (state->cpp->has_filter)
		{
			if (!state->cpp->filter_bound)
			{
				auto bound = state->cpp->arrow_filter.Bind(*batch->schema());
				if (!bound.ok()) continue;
				state->cpp->bound_filter = bound.ValueUnsafe();
				state->cpp->filter_bound = true;
			}
			auto mask_result = arrow::compute::ExecuteScalarExpression(state->cpp->bound_filter, *batch->schema(), arrow::Datum(batch));
			if (!mask_result.ok()) continue;
			auto filtered = arrow::compute::Filter(batch, mask_result.ValueUnsafe());
			if (!filtered.ok()) continue;
			batch = filtered.ValueUnsafe().record_batch();
		}
		total_rows += batch->num_rows();
		for (size_t i = 0; i < state->cpp->agg_descs.size(); i++)
		{
			auto &ad = state->cpp->agg_descs[i];
			std::shared_ptr<arrow::Array> col;
			if (ad.input_attno == 0)
			{
				col = batch->column(0);
			} else {
				col = batch->column(ad.input_attno - 1);
			}
			accumulate_partial(partials[i], ad.func, col);
			

		}
	}

	/* Build result slot */
	ExecClearTuple(result_slot);

	for (int i = 0; i < natts; i++)
	{
		result_slot->tts_values[i] = (Datum) 0;
		result_slot->tts_isnull[i] = true;
	}

	/* Finalize partial aggregates */
	for (size_t i = 0; i < state->cpp->agg_descs.size(); i++)
	{
		auto &ad = state->cpp->agg_descs[i];
		int resno_idx = ad.resno - 1;
		finalize_partial(partials[i], ad.func, total_rows,
						 &result_slot->tts_values[resno_idx],
						 &result_slot->tts_isnull[resno_idx]);
	}

	ExecStoreVirtualTuple(result_slot);

	return result_slot;
}

static void
VecAggReScanCustomScan(CustomScanState *node)
{
	VecAggScanState *state = (VecAggScanState *) node;
	state->done = false;

	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	ExecReScan(inner);
}

static void
VecAggEndCustomScan(CustomScanState *node)
{
	VecAggScanState *state = (VecAggScanState *) node;

	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	ExecEndNode(inner);

	if (state->cpp)
	{
		delete state->cpp;
		state->cpp = nullptr;
	}
}

static void
VecAggExplainCustomScan(CustomScanState *node, List *ancestors,
						ExplainState *es)
{
	VecAggScanState *state = (VecAggScanState *) node;

	if (state->cpp)
	{
		for (const auto &ad : state->cpp->agg_descs)
		{
			const char *func_name = "unknown";
			switch (ad.func)
			{
				case VECAGG_SUM: func_name = "SUM"; break;
				case VECAGG_COUNT: func_name = "COUNT"; break;
				case VECAGG_COUNT_STAR: func_name = "COUNT(*)"; break;
				case VECAGG_MIN: func_name = "MIN"; break;
				case VECAGG_MAX: func_name = "MAX"; break;
				case VECAGG_AVG: func_name = "AVG"; break;
			}
			ExplainPropertyText("Vectorized Aggregate", func_name, es);
		}
	}
	if (es->analyze)
		ExplainPropertyFloat("Self Time", "ms",
			INSTR_TIME_GET_MILLISEC(state->self_time), 3, es);
}

const CustomExecMethods vecagg_exec_methods = {
	.CustomName				= "VectorAgg",
	.BeginCustomScan		= VecAggBeginCustomScan,
	.ExecCustomScan			= VecAggExecCustomScan,
	.EndCustomScan			= VecAggEndCustomScan,
	.ReScanCustomScan		= VecAggReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= VecAggExplainCustomScan,
};

const CustomScanMethods vecagg_cscan_methods = {
	.CustomName				= "VectorAgg",
	.CreateCustomScanState	= VecAggCreateCustomScanState,
};
