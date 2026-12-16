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

#include <pgvparquet_cscan.hpp>
#include <pgvparquet_reader.hpp>
#include <pgvarrowtts.h>
#include <pgvarrowtts_impl.hpp>

#include <vector>

struct ParquetScanState
{
	CustomScanState css;			/* must be first */
	ParquetReader  *reader;			/* C++ heap-allocated Parquet reader */
	char		   *filename;		/* file path (palloc'd) */
	std::shared_ptr<arrow::RecordBatch> current_batch; /* keeps batch alive */
	instr_time		self_time;
	std::vector<int> column_indices; /* projected column indices (0-based) */
};

static Node *
ParquetCreateCustomScanState(CustomScan *cscan)
{
	ParquetScanState *pss = (ParquetScanState *)
		newNode(sizeof(ParquetScanState), T_CustomScanState);

	pss->css.flags = cscan->flags;
	pss->css.slotOps = &TTSOpsArrowTuple;
	pss->css.methods = &parquet_exec_methods;
	pss->reader = nullptr;
	pss->filename = nullptr;
	new (&pss->current_batch) std::shared_ptr<arrow::RecordBatch>();
	new (&pss->column_indices) std::vector<int>();

	return (Node *) &pss->css;
}

static void
ParquetBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	ParquetScanState *pss = (ParquetScanState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;

	/* Extract filename from custom_private (first element is a String node) */
	char *filename = strVal(linitial(cscan->custom_private));
	pss->filename = pstrdup(filename);

	/* Extract projected column indices (second element is a List of ints) */
	if (list_length(cscan->custom_private) >= 2)
	{
		List *col_list = (List *) lsecond(cscan->custom_private);
		ListCell *lc;
		foreach(lc, col_list)
		{
			pss->column_indices.push_back(lfirst_int(lc));
		}
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	pss->reader = new ParquetReader();
	if (!pss->column_indices.empty())
		pss->reader->Open(pss->filename, pss->column_indices);
	else
		pss->reader->Open(pss->filename);
}

static TupleTableSlot *
ParquetExecCustomScan(CustomScanState *node)
{
	
	ParquetScanState *pss = (ParquetScanState *) node;
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;

	/* current_batch keeps the batch alive while the slot refers to it. */
	pss->current_batch = pss->reader->NextBatch();
	if (!pss->current_batch)
	{
		ExecClearTuple(slot);
		return slot;
	}
	ExecStoreArrowTuple(slot, &pss->current_batch, 0);
	return slot;
}

static void
ParquetReScanCustomScan(CustomScanState *node)
{
	ParquetScanState *pss = (ParquetScanState *) node;

	if (pss->reader)
	{
		pss->reader->Close();
		if (!pss->column_indices.empty())
			pss->reader->Open(pss->filename, pss->column_indices);
		else
			pss->reader->Open(pss->filename);
	}
}

static void
ParquetEndCustomScan(CustomScanState *node)
{
	ParquetScanState *pss = (ParquetScanState *) node;

	pss->current_batch.reset();
	pss->column_indices.~vector();
	if (pss->reader)
	{
		delete pss->reader;
		pss->reader = nullptr;
	}
}

static void
ParquetExplainCustomScan(CustomScanState *node, List *ancestors,
						 ExplainState *es)
{
	ParquetScanState *pss = (ParquetScanState *) node;

	if (pss->filename)
		ExplainPropertyText("Parquet File", pss->filename, es);
	if (es->analyze)
		ExplainPropertyFloat("Self Time", "ms",
			INSTR_TIME_GET_MILLISEC(pss->self_time), 3, es);
}

const CustomExecMethods parquet_exec_methods = {
	.CustomName				= "ParquetScan",
	.BeginCustomScan		= ParquetBeginCustomScan,
	.ExecCustomScan			= ParquetExecCustomScan,
	.EndCustomScan			= ParquetEndCustomScan,
	.ReScanCustomScan		= ParquetReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= ParquetExplainCustomScan,
};

const CustomScanMethods parquet_cscan_methods = {
	.CustomName				= "ParquetScan",
	.CreateCustomScanState	= ParquetCreateCustomScanState,
};
