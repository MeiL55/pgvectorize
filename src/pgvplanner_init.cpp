/*
 * pgvplanner_init.cpp — extension entry point, planner hook, CustomScan registration
 */
extern "C" {
#include "postgres.h"
#include "fmgr.h"
#include "nodes/extensible.h"
#include "optimizer/planner.h"

PG_MODULE_MAGIC;
}

#include <pgvplanner.hpp>

#include <pgvcompat.h>
#include <arrow/compute/api.h>
#include <pgvcompat_restore.h>

static planner_hook_type prev_planner_hook = NULL;

static PlannedStmt *
pgvectorize_planner(Query *parse, const char *query_string,
					int cursorOptions, ParamListInfo boundParams)
{
	PlannedStmt *stmt;

	/* Call previous hook or standard planner */
	if (prev_planner_hook)
		stmt = prev_planner_hook(parse, query_string, cursorOptions, boundParams);
	else
		stmt = standard_planner(parse, query_string, cursorOptions, boundParams);

	/* Rewrite the plan tree to push operations into vectorized nodes */
	if (stmt->planTree)
		stmt->planTree = vectorize_plan_tree(stmt->planTree);

	return stmt;
}

extern "C" void
_PG_init(void)
{
	/* Initialize Arrow Compute function registry (sum, min, max, etc.) */
	auto status = arrow::compute::Initialize();
	if (!status.ok())
		elog(ERROR, "pgvrewrite: arrow::compute::Initialize failed: %s",
			 status.ToString().c_str());

	RegisterCustomScanMethods(&vecops_cscan_methods);
	RegisterCustomScanMethods(&vecagg_cscan_methods);
	RegisterCustomScanMethods(&vecnestloop_cscan_methods);
	RegisterCustomScanMethods(&vechashjoin_cscan_methods);
	RegisterCustomScanMethods(&mixedhashjoin_cscan_methods);
	RegisterCustomScanMethods(&vecmergejoin_cscan_methods);
	RegisterCustomScanMethods(&collectvec_cscan_methods);

	prev_planner_hook = planner_hook;
	planner_hook = pgvectorize_planner;
}
