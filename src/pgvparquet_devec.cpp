/*
 * Copyright 2025 CS4440 Staff
 */
extern "C" {
#include "postgres.h"
#include "executor/executor.h"
#include "nodes/extensible.h"
#include "commands/explain_format.h"
#include "portability/instr_time.h"
}

#include <cstring>

#include <pgvparquet_devec.hpp>
#include <pgvarrowtts.h>

struct DevecScanState
{
	CustomScanState css;			/* must be first */
	bool			need_new_batch;	/* true on first call or batch exhausted */
	instr_time		self_time;
};

static Node *
DevecCreateCustomScanState(CustomScan *cscan)
{
	DevecScanState *dss = (DevecScanState *)
		newNode(sizeof(DevecScanState), T_CustomScanState);

	dss->css.flags = cscan->flags;
	dss->css.slotOps = &TTSOpsVirtual;
	dss->css.methods = &devec_exec_methods;
	dss->need_new_batch = true;

	return (Node *) &dss->css;
}

static void
DevecBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
	ListCell   *lc;

	foreach(lc, cscan->custom_plans)
	{
		Plan *child_plan = (Plan *) lfirst(lc);
		PlanState *child_ps = ExecInitNode(child_plan, estate, eflags);
		node->custom_ps = lappend(node->custom_ps, child_ps);
	}
}

static TupleTableSlot *
DevecExecCustomScan(CustomScanState *node)
{
	DevecScanState *dss = (DevecScanState *) node;
	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	ExprContext *econtext = node->ss.ps.ps_ExprContext;
	ProjectionInfo *projInfo = node->ss.ps.ps_ProjInfo;
	ExprState *qual = node->ss.ps.qual;
	TupleTableSlot *scan_slot = node->ss.ss_ScanTupleSlot;

	ResetExprContext(econtext);
	


	// devectorization loop
	for (;;)
	{
		TupleTableSlot *arrow_slot;

		if (dss->need_new_batch)
		{
			/* Get the next batch */
			arrow_slot = ExecProcNode(inner);
			if (TupIsNull(arrow_slot)) {
				return NULL;
			}
			dss->need_new_batch = false;
		}
		else
		{
			/* Try to advance within current batch */
			CustomScanState *inner_css = (CustomScanState *) inner;
			arrow_slot = inner_css->ss.ss_ScanTupleSlot;
			if (!ExecArrowSlotNext(arrow_slot))
			{
				dss->need_new_batch = true;
				continue;
			}

		}

		/*
		 * Deform all columns from the ArrowSlot into our 
		 * VirtualTuple scan slot
		 */
		slot_getallattrs(arrow_slot);
		ExecClearTuple(scan_slot);
		int natts = arrow_slot->tts_tupleDescriptor->natts;
		memcpy(scan_slot->tts_values, arrow_slot->tts_values, natts * sizeof(Datum));
		memcpy(scan_slot->tts_isnull, arrow_slot->tts_isnull, natts * sizeof(bool));
		ExecStoreVirtualTuple(scan_slot);
		
		/* Set econtext->ecxt_scantuple */
		econtext->ecxt_scantuple = scan_slot;

		/* Evaluate WHERE clause */
		if (qual && !ExecQual(qual, econtext))
		{
			ResetExprContext(econtext);
			continue; /* row filtered out */
		}

		/* Project to output columns */
		if (projInfo) return ExecProject(projInfo);

		return scan_slot;
	}
}

static void
DevecReScanCustomScan(CustomScanState *node)
{
	DevecScanState *dss = (DevecScanState *) node;

	dss->need_new_batch = true;

	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	ExecReScan(inner);
}

static void
DevecEndCustomScan(CustomScanState *node)
{
	PlanState *inner = (PlanState *) linitial(node->custom_ps);
	ExecEndNode(inner);
}

static void
DevecExplainCustomScan(CustomScanState *node, List *ancestors,
					   ExplainState *es)
{
	DevecScanState *dss = (DevecScanState *) node;
	if (es->analyze)
		ExplainPropertyFloat("Self Time", "ms",
			INSTR_TIME_GET_MILLISEC(dss->self_time), 3, es);
}

const CustomExecMethods devec_exec_methods = {
	.CustomName				= "Devectorize",
	.BeginCustomScan		= DevecBeginCustomScan,
	.ExecCustomScan			= DevecExecCustomScan,
	.EndCustomScan			= DevecEndCustomScan,
	.ReScanCustomScan		= DevecReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= DevecExplainCustomScan,
};

const CustomScanMethods devec_cscan_methods = {
	.CustomName				= "Devectorize",
	.CreateCustomScanState	= DevecCreateCustomScanState,
};
