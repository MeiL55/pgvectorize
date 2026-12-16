/*
 * pgvplanner_vecnestloop.cpp — VectorNestLoop CustomScan: vectorized nested loop join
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

namespace cp = arrow::compute;

struct VecNestLoopCppState
{
	/* Current outer batch */
	std::shared_ptr<arrow::RecordBatch> current_outer_batch;

	/* Whether we're currently scanning inner for a given outer batch */
	bool inner_scan_active;

	/* Join qual as Arrow expression */
	cp::Expression join_filter;
	bool has_join_filter;

	/* Number of columns from outer side (for field_ref offset) */
	int outer_natts;

	/* Current output batch */
	std::shared_ptr<arrow::RecordBatch> current_output;

	VecNestLoopCppState()
		: inner_scan_active(false),
		  join_filter(cp::literal(true)), has_join_filter(false),
		  outer_natts(0) {}
	~VecNestLoopCppState() = default;
};

struct VecNestLoopScanState
{
	CustomScanState css;		/* must be first */
	VecNestLoopCppState *cpp;
	bool outer_exhausted;
	instr_time self_time;
};

static Node *
VecNestLoopCreateCustomScanState(CustomScan *cscan)
{
	VecNestLoopScanState *state = (VecNestLoopScanState *)
		newNode(sizeof(VecNestLoopScanState), T_CustomScanState);

	state->css.flags = cscan->flags;
	state->css.slotOps = &TTSOpsArrowTuple;
	state->css.methods = &vecnestloop_exec_methods;
	state->cpp = nullptr;
	state->outer_exhausted = false;

	return (Node *) &state->css;
}

static void
VecNestLoopBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	VecNestLoopScanState *state = (VecNestLoopScanState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;

	/* Initialize child plans: custom_plans[0] = outer, custom_plans[1] = inner */
	ListCell *lc;
	foreach(lc, cscan->custom_plans)
	{
		Plan *child_plan = (Plan *) lfirst(lc);
		PlanState *child_ps = ExecInitNode(child_plan, estate, eflags);
		node->custom_ps = lappend(node->custom_ps, child_ps);
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	state->cpp = new VecNestLoopCppState();

	/* Deserialize join filter from custom_private[0] */
	char *filter_str = strVal(linitial(cscan->custom_private));
	if (filter_str[0] != '\0')
	{
		/* outer_natts stored in custom_private[1] */
		int outer_natts = intVal(lsecond(cscan->custom_private));
		state->cpp->outer_natts = outer_natts;

		List *quals = (List *) stringToNode(filter_str);
		cp::Expression filter;
		if (pg_join_quals_to_arrow(quals, outer_natts, &filter))
		{
			state->cpp->join_filter = filter;
			state->cpp->has_join_filter = true;
		}
	}
	else
	{
		int outer_natts = intVal(lsecond(cscan->custom_private));
		state->cpp->outer_natts = outer_natts;
	}
}

/*
 * Build a cross-product batch from an outer batch (M rows) and inner batch (N rows).
 * Result has M*N rows with columns: [outer_cols..., inner_cols...]
 */
static std::shared_ptr<arrow::RecordBatch>
build_cross_product(const std::shared_ptr<arrow::RecordBatch> &outer,
					const std::shared_ptr<arrow::RecordBatch> &inner)
{
	int64_t M = outer->num_rows();
	int64_t N = inner->num_rows();
	int64_t total = M * N;

	if (total == 0)
		return nullptr;

	/* Build outer index array: [0,0,...,0, 1,1,...,1, ..., M-1,...,M-1] */
	arrow::Int64Builder outer_idx_builder;
	auto status = outer_idx_builder.Reserve(total);
	if (!status.ok())
		ereport(ERROR, (errmsg("VectorNestLoop: reserve failed: %s", status.ToString().c_str())));

	for (int64_t i = 0; i < M; i++)
		for (int64_t j = 0; j < N; j++)
			outer_idx_builder.UnsafeAppend(i);

	auto outer_idx_result = outer_idx_builder.Finish();
	if (!outer_idx_result.ok())
		ereport(ERROR, (errmsg("VectorNestLoop: outer index build failed")));
	auto outer_indices = outer_idx_result.ValueUnsafe();

	/* Build inner index array: [0,1,...,N-1, 0,1,...,N-1, ...] */
	arrow::Int64Builder inner_idx_builder;
	status = inner_idx_builder.Reserve(total);
	if (!status.ok())
		ereport(ERROR, (errmsg("VectorNestLoop: reserve failed: %s", status.ToString().c_str())));

	for (int64_t i = 0; i < M; i++)
		for (int64_t j = 0; j < N; j++)
			inner_idx_builder.UnsafeAppend(j);

	auto inner_idx_result = inner_idx_builder.Finish();
	if (!inner_idx_result.ok())
		ereport(ERROR, (errmsg("VectorNestLoop: inner index build failed")));
	auto inner_indices = inner_idx_result.ValueUnsafe();

	/* Take from outer and inner batches */
	std::vector<std::shared_ptr<arrow::Array>> columns;
	std::vector<std::shared_ptr<arrow::Field>> fields;

	for (int i = 0; i < outer->num_columns(); i++)
	{
		auto taken = arrow::compute::Take(outer->column(i), outer_indices);
		if (!taken.ok())
			ereport(ERROR, (errmsg("VectorNestLoop: outer Take failed: %s", taken.status().ToString().c_str())));
		columns.push_back(taken.ValueUnsafe().make_array());
		fields.push_back(arrow::field("o" + std::to_string(i), outer->schema()->field(i)->type()));
	}

	for (int i = 0; i < inner->num_columns(); i++)
	{
		auto taken = arrow::compute::Take(inner->column(i), inner_indices);
		if (!taken.ok())
			ereport(ERROR, (errmsg("VectorNestLoop: inner Take failed: %s", taken.status().ToString().c_str())));
		columns.push_back(taken.ValueUnsafe().make_array());
		fields.push_back(arrow::field("i" + std::to_string(i), inner->schema()->field(i)->type()));
	}

	auto schema = arrow::schema(fields);
	return arrow::RecordBatch::Make(schema, total, columns);
}

static TupleTableSlot *
VecNestLoopExecCustomScan(CustomScanState *node)
{
	VecNestLoopScanState *state = (VecNestLoopScanState *) node;
	PlanState *outer_ps = (PlanState *) linitial(node->custom_ps);
	PlanState *inner_ps = (PlanState *) lsecond(node->custom_ps);
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;
	instr_time start, end;

	INSTR_TIME_SET_CURRENT(start);

	for (;;)
	{
		/* If we have a current outer batch, pull inner batches */
		if (state->cpp->current_outer_batch)
		{
			INSTR_TIME_SET_CURRENT(end);
			INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
			TupleTableSlot *inner_slot = ExecProcNode(inner_ps);
			INSTR_TIME_SET_CURRENT(start);

			if (!TupIsNull(inner_slot))
			{
				ArrowSlotContext *ctx = GetArrowContext(inner_slot);
				if (!ctx->batch || ctx->batch->num_rows() == 0)
					continue;

				auto cross = build_cross_product(
					state->cpp->current_outer_batch, ctx->batch);
				if (!cross || cross->num_rows() == 0)
					continue;

				/* Apply join filter */
				if (state->cpp->has_join_filter)
				{
					auto bound = state->cpp->join_filter.Bind(*cross->schema());
					if (!bound.ok())
						ereport(ERROR, (errmsg("VectorNestLoop: filter bind failed: %s",
							bound.status().ToString().c_str())));

					auto result = cp::ExecuteScalarExpression(
						*bound, *cross->schema(), arrow::Datum(cross));
					if (!result.ok())
						ereport(ERROR, (errmsg("VectorNestLoop: filter exec failed: %s",
							result.status().ToString().c_str())));

					auto filtered = arrow::compute::Filter(cross, result.ValueUnsafe());
					if (!filtered.ok())
						ereport(ERROR, (errmsg("VectorNestLoop: filter apply failed: %s",
							filtered.status().ToString().c_str())));

					cross = filtered.ValueUnsafe().record_batch();
				}

				if (!cross || cross->num_rows() == 0)
					continue;

				state->cpp->current_output = cross;
				ExecStoreArrowTuple(slot, &state->cpp->current_output, 0);

				INSTR_TIME_SET_CURRENT(end);
				INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
				return slot;
			}

			/* Inner exhausted for this outer batch — move to next outer */
			state->cpp->current_outer_batch.reset();
			state->cpp->inner_scan_active = false;
		}

		/* Get next outer batch */
		if (state->outer_exhausted)
		{
			INSTR_TIME_SET_CURRENT(end);
			INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
			return NULL;
		}

		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
		TupleTableSlot *outer_slot = ExecProcNode(outer_ps);
		INSTR_TIME_SET_CURRENT(start);

		if (TupIsNull(outer_slot))
		{
			state->outer_exhausted = true;
			INSTR_TIME_SET_CURRENT(end);
			INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
			return NULL;
		}

		ArrowSlotContext *ctx = GetArrowContext(outer_slot);
		if (!ctx->batch || ctx->batch->num_rows() == 0)
			continue;

		state->cpp->current_outer_batch = ctx->batch;

		/* Rescan inner child for this new outer batch */
		if (state->cpp->inner_scan_active)
		{
			INSTR_TIME_SET_CURRENT(end);
			INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
			ExecReScan(inner_ps);
			INSTR_TIME_SET_CURRENT(start);
		}
		state->cpp->inner_scan_active = true;
	}
}

static void
VecNestLoopReScanCustomScan(CustomScanState *node)
{
	VecNestLoopScanState *state = (VecNestLoopScanState *) node;

	PlanState *outer_ps = (PlanState *) linitial(node->custom_ps);
	PlanState *inner_ps = (PlanState *) lsecond(node->custom_ps);
	ExecReScan(outer_ps);
	ExecReScan(inner_ps);

	state->outer_exhausted = false;
	if (state->cpp)
	{
		state->cpp->current_outer_batch.reset();
		state->cpp->inner_scan_active = false;
	}
}

static void
VecNestLoopEndCustomScan(CustomScanState *node)
{
	VecNestLoopScanState *state = (VecNestLoopScanState *) node;

	ListCell *lc;
	foreach(lc, node->custom_ps)
	{
		PlanState *ps = (PlanState *) lfirst(lc);
		ExecEndNode(ps);
	}

	if (state->cpp)
	{
		delete state->cpp;
		state->cpp = nullptr;
	}
}

static void
VecNestLoopExplainCustomScan(CustomScanState *node, List *ancestors,
							  ExplainState *es)
{
	VecNestLoopScanState *state = (VecNestLoopScanState *) node;
	if (state->cpp && state->cpp->has_join_filter)
		ExplainPropertyText("Vectorized Join Filter", "true", es);
	if (es->analyze)
		ExplainPropertyFloat("Self Time", "ms",
			INSTR_TIME_GET_MILLISEC(state->self_time), 3, es);
}

const CustomExecMethods vecnestloop_exec_methods = {
	.CustomName				= "VectorNestLoop",
	.BeginCustomScan		= VecNestLoopBeginCustomScan,
	.ExecCustomScan			= VecNestLoopExecCustomScan,
	.EndCustomScan			= VecNestLoopEndCustomScan,
	.ReScanCustomScan		= VecNestLoopReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= VecNestLoopExplainCustomScan,
};

const CustomScanMethods vecnestloop_cscan_methods = {
	.CustomName				= "VectorNestLoop",
	.CreateCustomScanState	= VecNestLoopCreateCustomScanState,
};
