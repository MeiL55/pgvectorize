/*
 * Copyright 2025 CS4440 Staff
 */
extern "C" {
#include "postgres.h"
#include "parser/parsetree.h"
#include "access/reloptions.h"
#include "access/table.h"
#include "catalog/pg_foreign_table.h"
#include "commands/defrem.h"
#include "executor/executor.h"
#include "foreign/fdwapi.h"
#include "foreign/foreign.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/pathnodes.h"
#include "nodes/value.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/restrictinfo.h"
#include "utils/rel.h"
}

#include <pgvparquet_fdw.hpp>
#include <pgvparquet_cscan.hpp>
#include <pgvparquet_devec.hpp>
#include <pgvparquet_reader.hpp>
#include <pgvparquet_typemap.hpp>
#include <pgvparquet_writer.hpp>

#include <sys/stat.h>

/* ----------------------------------------------------------------
 *	FDW private data stored in baserel->fdw_private
 * ----------------------------------------------------------------
 */
struct ParquetFdwPlanState
{
	char	   *filename;
	int64_t		nrows;
};

/* ----------------------------------------------------------------
 *	Helper: extract filename from FDW options
 * ----------------------------------------------------------------
 */
static char *
GetParquetFilename(Oid foreigntableid)
{
	ForeignTable *ft = GetForeignTable(foreigntableid);
	ListCell *lc;

	foreach(lc, ft->options)
	{
		DefElem *def = (DefElem *) lfirst(lc);
		if (strcmp(def->defname, "filename") == 0)
			return defGetString(def);
	}

	ereport(ERROR,
			(errcode(ERRCODE_FDW_OPTION_NAME_NOT_FOUND),
			 errmsg("foreign table has no \"filename\" option")));
	return NULL;
}

/* ----------------------------------------------------------------
 *	CustomPathMethods — PlanCustomPath creates two-layer CustomScan
 * ----------------------------------------------------------------
 */
static Plan *
PlanParquetCustomPath(PlannerInfo *root,
					  RelOptInfo *rel,
					  CustomPath *best_path,
					  List *tlist,
					  List *clauses,
					  List *custom_plans)
{
	/* Build a two-layer plan: Devectorize (outer) over ParquetScan (inner). */

	/* Extract filename from custom_private */
	char *filename = strVal(linitial(best_path->custom_private));

	RangeTblEntry *rte = planner_rt_fetch(rel->relid, root);
	Relation frel = table_open(rte->relid, NoLock);
	TupleDesc tupdesc = RelationGetDescr(frel);
	List *full_tlist = NIL;

	/* Build a full target list  */
	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);
		//skipp dripped columns
		if (att->attisdropped)
			continue;
		Var *var = makeVar(rel->relid, att->attnum, att->atttypid, att->atttypmod, att->attcollation, 0);
		TargetEntry *tle = makeTargetEntry((Expr *) var, att->attnum, pstrdup(NameStr(att->attname)), false);
		full_tlist = lappend(full_tlist, tle);
	}

	table_close(frel, NoLock);

	/*
	 * Compute the set of columns needed by the target list and clauses.
	 * pull_varattnos() returns a Bitmapset of 1-based attnos shifted by
	 * FirstLowInvalidHeapAttributeNumber, so we adjust accordingly.
	 */
	Bitmapset *needed_attnos = NULL;
	ListCell *lc;

	/* Columns needed by the query target */
	foreach(lc, rel->reltarget->exprs)
	{
		Node *expr = (Node *) lfirst(lc);
		pull_varattnos(expr, rel->relid, &needed_attnos);
	}

	/* Columns needed by WHERE clauses */
	foreach(lc, clauses)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		pull_varattnos((Node *) rinfo->clause, rel->relid, &needed_attnos);
	}

	/* Convert Bitmapset to List of Integer nodes (0-based column indices) */
	List *col_indices = NIL;
	int attno = -1;
	while ((attno = bms_next_member(needed_attnos, attno)) >= 0)
	{
		int real_attno = attno + FirstLowInvalidHeapAttributeNumber;
		if (real_attno <= 0)
			continue; /* skip system columns */
		col_indices = lappend_int(col_indices, real_attno - 1); /* 0-based */
	}
	bms_free(needed_attnos);

	/* Build inner CustomScan (ParquetScan) — returns all columns */
	CustomScan *inner = makeNode(CustomScan);	
	inner->scan.plan.targetlist = full_tlist;
	inner->scan.scanrelid = rel->relid;
	inner->custom_private = list_make2(makeString(pstrdup(filename)), col_indices);
	inner->methods = &parquet_cscan_methods;

	/* Build outer CustomScan (Devectorize) */
	CustomScan *outer = makeNode(CustomScan);
	outer->scan.plan.targetlist = tlist;
	outer->scan.plan.qual = extract_actual_clauses(clauses, false);
	outer->scan.scanrelid = 0;
	outer->custom_scan_tlist = full_tlist;
	outer->custom_plans = list_make1(inner);
	outer->custom_relids = rel->relids;
	outer->methods = &devec_cscan_methods;

	return (Plan *) outer;
}

static const CustomPathMethods parquet_cpath_methods = {
	.CustomName				= "ParquetScan",
	.PlanCustomPath			= PlanParquetCustomPath,
	.ReparameterizeCustomPathByChild = NULL,
};

/* ----------------------------------------------------------------
 *	FDW callback: Validator
 * ----------------------------------------------------------------
 */
extern "C" Datum
ParquetFdwValidator(PG_FUNCTION_ARGS)
{
	List *options = untransformRelOptions(PG_GETARG_DATUM(0));
	Oid catalog = PG_GETARG_OID(1);

	/*
	 * Only validate table-level options. Server and user mapping options
	 * are not used.
	 */
	if (catalog == ForeignTableRelationId)
	{
		bool has_filename = false;
		ListCell *lc;

		foreach(lc, options)
		{
			DefElem *def = (DefElem *) lfirst(lc);

			if (strcmp(def->defname, "filename") == 0)
			{
				has_filename = true;
			}
			else
			{
				ereport(ERROR,
						(errcode(ERRCODE_FDW_INVALID_OPTION_NAME),
						 errmsg("invalid option \"%s\"", def->defname),
						 errhint("Valid option is \"filename\".")));
			}
		}

		if (!has_filename)
			ereport(ERROR,
					(errcode(ERRCODE_FDW_OPTION_NAME_NOT_FOUND),
					 errmsg("\"filename\" option is required for parquet_fdw foreign tables")));
	}

	PG_RETURN_VOID();
}

/* ----------------------------------------------------------------
 *	FDW callback: GetForeignRelSize
 * ----------------------------------------------------------------
 */
static void
ParquetGetForeignRelSize(PlannerInfo *root, RelOptInfo *baserel,
						 Oid foreigntableid)
{
	ParquetFdwPlanState *fpstate = (ParquetFdwPlanState *)
		palloc0(sizeof(ParquetFdwPlanState));

	fpstate->filename = GetParquetFilename(foreigntableid);

	/* If file exists, open it to get row count; otherwise assume 0 rows */
	struct stat st;
	if (stat(fpstate->filename, &st) == 0)
	{
		ParquetReader reader;
		reader.Open(fpstate->filename);
		fpstate->nrows = reader.NumRows();
		reader.Close();
	}
	else
	{
		fpstate->nrows = 0;
	}

	baserel->rows = fpstate->nrows;
	baserel->fdw_private = fpstate;
}

/* ----------------------------------------------------------------
 *	FDW callback: GetForeignPaths
 *
 *	Instead of adding a ForeignPath, we add a CustomPath that
 *	the planner will prefer over any ForeignScan path.
 * ----------------------------------------------------------------
 */
static void
ParquetGetForeignPaths(PlannerInfo *root, RelOptInfo *baserel,
					   Oid foreigntableid)
{
	ParquetFdwPlanState *fpstate = (ParquetFdwPlanState *)
		baserel->fdw_private;

	CustomPath *cpath = makeNode(CustomPath);
	cpath->path.type = T_CustomPath;
	cpath->path.pathtype = T_CustomScan;
	cpath->path.parent = baserel;
	cpath->path.pathtarget = baserel->reltarget;
	cpath->path.param_info = NULL;
	cpath->path.rows = fpstate->nrows;
	cpath->path.startup_cost = 0;
	cpath->path.total_cost = fpstate->nrows * 0.01; /* cheap sequential read */
	cpath->path.pathkeys = NIL;
	cpath->flags = 0;
	cpath->custom_paths = NIL;
	cpath->custom_restrictinfo = NIL;
	cpath->custom_private = list_make1(makeString(pstrdup(fpstate->filename)));
	cpath->methods = &parquet_cpath_methods;

	add_path(baserel, (Path *) cpath);
}

/* ----------------------------------------------------------------
 *	FDW callback: GetForeignPlan
 *
 *	Required by the FDW API but should never be called since we
 *	only add CustomPaths (not ForeignPaths) in GetForeignPaths.
 * ----------------------------------------------------------------
 */
static ForeignScan *
ParquetGetForeignPlan(PlannerInfo *root, RelOptInfo *baserel,
					  Oid foreigntableid, ForeignPath *best_path,
					  List *tlist, List *scan_clauses, Plan *outer_plan)
{
	ereport(ERROR,
			(errcode(ERRCODE_INTERNAL_ERROR),
			 errmsg("parquet_fdw: GetForeignPlan should not be called; "
					"CustomPath should have been selected")));
	return NULL;
}

/* ----------------------------------------------------------------
 *	Dummy FDW scan callbacks (never called since we use CustomScan)
 * ----------------------------------------------------------------
 */
static void
ParquetBeginForeignScan_dummy(ForeignScanState *node, int eflags)
{
	ereport(ERROR,
			(errcode(ERRCODE_INTERNAL_ERROR),
			 errmsg("parquet_fdw: BeginForeignScan should not be called")));
}

static TupleTableSlot *
ParquetIterateForeignScan_dummy(ForeignScanState *node)
{
	ereport(ERROR,
			(errcode(ERRCODE_INTERNAL_ERROR),
			 errmsg("parquet_fdw: IterateForeignScan should not be called")));
	return NULL;
}

static void
ParquetReScanForeignScan_dummy(ForeignScanState *node)
{
	ereport(ERROR,
			(errcode(ERRCODE_INTERNAL_ERROR),
			 errmsg("parquet_fdw: ReScanForeignScan should not be called")));
}

static void
ParquetEndForeignScan_dummy(ForeignScanState *node)
{
	ereport(ERROR,
			(errcode(ERRCODE_INTERNAL_ERROR),
			 errmsg("parquet_fdw: EndForeignScan should not be called")));
}

/* ----------------------------------------------------------------
 *	FDW modify state (INSERT support)
 * ----------------------------------------------------------------
 */
struct ParquetModifyState
{
	ParquetWriter  *writer;
	TupleDesc		tupdesc;
};

#define PARQUET_DEFAULT_ROW_GROUP_SIZE 65536

/* ----------------------------------------------------------------
 *	IsForeignRelUpdatable — report that INSERT is supported
 * ----------------------------------------------------------------
 */
static int
ParquetIsForeignRelUpdatable(Relation rel)
{
	return (1 << CMD_INSERT);
}

/* ----------------------------------------------------------------
 *	BeginForeignModify — open writer for INSERT
 * ----------------------------------------------------------------
 */
static void
ParquetBeginForeignModify(ModifyTableState *mtstate,
						  ResultRelInfo *rinfo,
						  List *fdw_private,
						  int subplan_index,
						  int eflags)
{
	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	Oid foreigntableid = RelationGetRelid(rinfo->ri_RelationDesc);
	char *filename = GetParquetFilename(foreigntableid);
	TupleDesc tupdesc = RelationGetDescr(rinfo->ri_RelationDesc);

	/* Build Arrow schema from TupleDesc */
	std::vector<std::shared_ptr<arrow::Field>> fields;
	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);
		if (att->attisdropped)
			continue;
		auto arrow_type = PgOidToArrowType(att->atttypid);
		fields.push_back(arrow::field(NameStr(att->attname), arrow_type));
	}
	auto schema = arrow::schema(fields);

	ParquetModifyState *fmstate = (ParquetModifyState *)
		palloc0(sizeof(ParquetModifyState));
	fmstate->writer = new ParquetWriter();
	fmstate->writer->Open(filename, schema, PARQUET_DEFAULT_ROW_GROUP_SIZE);
	fmstate->tupdesc = tupdesc;

	rinfo->ri_FdwState = fmstate;
}

/* ----------------------------------------------------------------
 *	ExecForeignInsert — write one row
 * ----------------------------------------------------------------
 */
static TupleTableSlot *
ParquetExecForeignInsert(EState *estate,
						 ResultRelInfo *rinfo,
						 TupleTableSlot *slot,
						 TupleTableSlot *planSlot)
{
	ParquetModifyState *fmstate = (ParquetModifyState *) rinfo->ri_FdwState;

	slot_getallattrs(slot);

	fmstate->writer->AppendRow(slot->tts_values, slot->tts_isnull,
							   slot->tts_tupleDescriptor->natts);

	return slot;
}

/* ----------------------------------------------------------------
 *	EndForeignModify — flush and close writer
 * ----------------------------------------------------------------
 */
static void
ParquetEndForeignModify(EState *estate, ResultRelInfo *rinfo)
{
	ParquetModifyState *fmstate = (ParquetModifyState *) rinfo->ri_FdwState;
	if (fmstate && fmstate->writer)
	{
		fmstate->writer->Close();
		delete fmstate->writer;
		fmstate->writer = nullptr;
	}
}

/* ----------------------------------------------------------------
 *	FDW handler
 * ----------------------------------------------------------------
 */
extern "C" Datum
ParquetFdwHandler(PG_FUNCTION_ARGS)
{
	FdwRoutine *fdw = makeNode(FdwRoutine);

	/* Planning callbacks */
	fdw->GetForeignRelSize = ParquetGetForeignRelSize;
	fdw->GetForeignPaths = ParquetGetForeignPaths;
	fdw->GetForeignPlan = ParquetGetForeignPlan;

	/* Execution callbacks (dummies — CustomScan handles execution) */
	fdw->BeginForeignScan = ParquetBeginForeignScan_dummy;
	fdw->IterateForeignScan = ParquetIterateForeignScan_dummy;
	fdw->ReScanForeignScan = ParquetReScanForeignScan_dummy;
	fdw->EndForeignScan = ParquetEndForeignScan_dummy;

	/* Modify callbacks (INSERT support) */
	fdw->IsForeignRelUpdatable = ParquetIsForeignRelUpdatable;
	fdw->PlanForeignModify = NULL;
	fdw->BeginForeignModify = ParquetBeginForeignModify;
	fdw->ExecForeignInsert = ParquetExecForeignInsert;
	fdw->EndForeignModify = ParquetEndForeignModify;

	PG_RETURN_POINTER(fdw);
}
