/*
 * pgvplanner_vecops.cpp — VectorOps CustomScan: vectorized filter on Arrow batches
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

/* C++ state stored via a void pointer in the scan state struct */
struct VecOpsCppState
{
	arrow::compute::Expression	arrow_filter;
	arrow::compute::Expression	bound_filter;
	bool						filter_bound;
	std::shared_ptr<arrow::Schema> bound_schema;
	std::shared_ptr<arrow::RecordBatch> current_batch;

	VecOpsCppState() : arrow_filter(arrow::compute::literal(true)),
		bound_filter(arrow::compute::literal(true)),
		filter_bound(false) {}
	~VecOpsCppState() = default;
};

struct VecOpsScanState
{
	CustomScanState css;			/* must be first */
	VecOpsCppState *cpp;			/* C++ state (heap-allocated) */
	bool			has_filter;
	instr_time		self_time;
};

static Node *
VecOpsCreateCustomScanState(CustomScan *cscan)
{
	VecOpsScanState *state = (VecOpsScanState *)
		newNode(sizeof(VecOpsScanState), T_CustomScanState);

	state->css.flags = cscan->flags;
	state->css.slotOps = &TTSOpsArrowTuple;
	state->css.methods = &vecops_exec_methods;
	state->cpp = nullptr;
	state->has_filter = false;

	return (Node *) &state->css;
}

static void
VecOpsBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	VecOpsScanState *state = (VecOpsScanState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;

	/* Initialize child plans */
	ListCell *lc;
	foreach(lc, cscan->custom_plans)
	{
		Plan *child_plan = (Plan *) lfirst(lc);
		PlanState *child_ps = ExecInitNode(child_plan, estate, eflags);
		node->custom_ps = lappend(node->custom_ps, child_ps);
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	/* Allocate C++ state */
	state->cpp = new VecOpsCppState();

	/* Deserialize filter quals from custom_private */
	char *qual_str = strVal(linitial(cscan->custom_private));
	if (qual_str[0] != '\0')
	{
		List *quals = (List *) stringToNode(qual_str);
		arrow::compute::Expression filter;
		if (pg_quals_to_arrow(quals, &filter))
		{
			state->cpp->arrow_filter = filter;
			state->has_filter = true;
		}
	}
}

static TupleTableSlot *
VecOpsExecCustomScan(CustomScanState *node)
{
	VecOpsScanState *state = (VecOpsScanState *) node;
	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;
	instr_time start, end;

	INSTR_TIME_SET_CURRENT(start);

	for (;;)
	{
		/* Pause timer before calling child */
		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);

		/* Fetch next batch from inner ParquetScan */
		TupleTableSlot *arrow_slot = ExecProcNode(inner);

		/* Resume timer after child returns */
		INSTR_TIME_SET_CURRENT(start);

		if (TupIsNull(arrow_slot))
		{
			INSTR_TIME_SET_CURRENT(end);
			INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
			return NULL;
		}

		ArrowSlotContext *ctx = GetArrowContext(arrow_slot);
		auto batch = ctx->batch;

		if (!batch || batch->num_rows() == 0)
			continue;

		/* Apply filter if present */
		if (state->has_filter)
		{
			/* Bind expression once, reuse for all batches */
			if (!state->cpp->filter_bound)
			{
				auto bound = state->cpp->arrow_filter.Bind(*batch->schema());
				if (!bound.ok())
					ereport(ERROR,
							(errcode(ERRCODE_INTERNAL_ERROR),
							 errmsg("VectorOps: filter bind failed: %s",
									bound.status().ToString().c_str())));
				state->cpp->bound_filter = *bound;
				state->cpp->bound_schema = batch->schema();
				state->cpp->filter_bound = true;
			}

			auto result = arrow::compute::ExecuteScalarExpression(
				state->cpp->bound_filter, *state->cpp->bound_schema,
				arrow::Datum(batch));

			if (!result.ok())
			{
				ereport(ERROR,
						(errcode(ERRCODE_INTERNAL_ERROR),
						 errmsg("VectorOps: filter execution failed: %s",
								result.status().ToString().c_str())));
			}

			auto mask = result.ValueUnsafe();

			auto filtered = arrow::compute::Filter(batch, mask);
			if (!filtered.ok())
			{
				ereport(ERROR,
						(errcode(ERRCODE_INTERNAL_ERROR),
						 errmsg("VectorOps: batch filter failed: %s",
								filtered.status().ToString().c_str())));
			}

			batch = filtered.ValueUnsafe().record_batch();
		}

		/* Skip empty batches (all rows filtered out) */
		if (!batch || batch->num_rows() == 0)
			continue;

		/* Store the filtered batch in our output slot */
		state->cpp->current_batch = batch;
		ExecStoreArrowTuple(slot, &state->cpp->current_batch, 0);

		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
		return slot;
	}
}

static void
VecOpsReScanCustomScan(CustomScanState *node)
{
	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	ExecReScan(inner);
}

static void
VecOpsEndCustomScan(CustomScanState *node)
{
	VecOpsScanState *state = (VecOpsScanState *) node;

	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	ExecEndNode(inner);

	if (state->cpp)
	{
		delete state->cpp;
		state->cpp = nullptr;
	}
}

static void
VecOpsExplainCustomScan(CustomScanState *node, List *ancestors,
						ExplainState *es)
{
	VecOpsScanState *state = (VecOpsScanState *) node;
	if (state->has_filter)
		ExplainPropertyText("Vectorized Filter", "true", es);
	if (es->analyze)
		ExplainPropertyFloat("Self Time", "ms",
			INSTR_TIME_GET_MILLISEC(state->self_time), 3, es);
}

const CustomExecMethods vecops_exec_methods = {
	.CustomName				= "VectorOps",
	.BeginCustomScan		= VecOpsBeginCustomScan,
	.ExecCustomScan			= VecOpsExecCustomScan,
	.EndCustomScan			= VecOpsEndCustomScan,
	.ReScanCustomScan		= VecOpsReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= VecOpsExplainCustomScan,
};

const CustomScanMethods vecops_cscan_methods = {
	.CustomName				= "VectorOps",
	.CreateCustomScanState	= VecOpsCreateCustomScanState,
};
