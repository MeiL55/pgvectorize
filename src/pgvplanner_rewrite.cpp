/*
 * pgvplanner_rewrite.cpp — plan tree walker and rewrite rules
 */
extern "C" {
#include "postgres.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/nodes.h"
#include "nodes/pg_list.h"
#include "nodes/primnodes.h"
#include "nodes/plannodes.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_proc.h"
#include "parser/parsetree.h"
#include "utils/syscache.h"
#include "utils/lsyscache.h"
}

#include <pgvplanner.hpp>
#include <pgvplanner_expr.hpp>
#include <pgvarrowtts.h>
#include <pgvparquet_devec.hpp>

#include <cstring>

/* ----------------------------------------------------------------
 * Node identification by CustomName
 * ----------------------------------------------------------------
 */
static bool
is_devec_node(Plan *plan)
{
	if (!IsA(plan, CustomScan))
		return false;
	CustomScan *cs = (CustomScan *) plan;
	return cs->methods && strcmp(cs->methods->CustomName, "Devectorize") == 0;
}

static bool
is_parquet_scan_node(Plan *plan)
{
	if (!IsA(plan, CustomScan))
		return false;
	CustomScan *cs = (CustomScan *) plan;
	return cs->methods && strcmp(cs->methods->CustomName, "ParquetScan") == 0;
}

static bool
is_vecops_node(Plan *plan)
{
	if (!IsA(plan, CustomScan))
		return false;
	CustomScan *cs = (CustomScan *) plan;
	return cs->methods && strcmp(cs->methods->CustomName, "VectorOps") == 0;
}

static bool
is_vecnestloop_node(Plan *plan)
{
	if (!IsA(plan, CustomScan))
		return false;
	CustomScan *cs = (CustomScan *) plan;
	return cs->methods && strcmp(cs->methods->CustomName, "VectorNestLoop") == 0;
}

static bool
is_vechashjoin_node(Plan *plan)
{
	if (!IsA(plan, CustomScan))
		return false;
	CustomScan *cs = (CustomScan *) plan;
	return cs->methods && strcmp(cs->methods->CustomName, "VectorHashJoin") == 0;
}

/*
 * Check if a node produces Arrow RecordBatches (used for composability).
 */
static bool
is_collectvec_node(Plan *plan)
{
	if (!IsA(plan, CustomScan))
		return false;
	CustomScan *cs = (CustomScan *) plan;
	return cs->methods && strcmp(cs->methods->CustomName, "CollectVectorize") == 0;
}

static bool
is_mixedhashjoin_node(Plan *plan)
{
	if (!IsA(plan, CustomScan))
		return false;
	CustomScan *cs = (CustomScan *) plan;
	return cs->methods && strcmp(cs->methods->CustomName, "MixedVectorizedHashJoin") == 0;
}

static bool
is_vecmergejoin_node(Plan *plan)
{
	if (!IsA(plan, CustomScan))
		return false;
	CustomScan *cs = (CustomScan *) plan;
	return cs->methods && strcmp(cs->methods->CustomName, "VectorMergeJoin") == 0;
}

static bool
is_arrow_producing_node(Plan *plan)
{
	return is_parquet_scan_node(plan) ||
		   is_vecops_node(plan) ||
		   is_vecnestloop_node(plan) ||
		   is_vechashjoin_node(plan) ||
		   is_mixedhashjoin_node(plan) ||
		   is_vecmergejoin_node(plan) ||
		   is_collectvec_node(plan);
}

/*
 * Get the Arrow-producing subtree below a Devec node.
 * Returns the child of the Devec (ParquetScan or VectorOps → ParquetScan).
 */
static Plan *
get_devec_arrow_child(CustomScan *devec)
{
	if (list_length(devec->custom_plans) != 1)
		return NULL;
	Plan *child = (Plan *) linitial(devec->custom_plans);
	if (is_arrow_producing_node(child))
		return child;
	return NULL;
}

/*
 * Count the number of columns a plan node's targetlist advertises.
 */
static int
plan_natts(Plan *plan)
{
	return list_length(plan->targetlist);
}

/* ----------------------------------------------------------------
 * Qual classification: split into vectorizable and remaining
 * ----------------------------------------------------------------
 */
static void
classify_quals(List *quals, List **vec_quals, List **remaining_quals)
{
	ListCell *lc;

	*vec_quals = NIL;
	*remaining_quals = NIL;

	foreach(lc, quals)
	{
		Expr *expr = (Expr *) lfirst(lc);

		if (is_expr_vectorizable(expr))
			*vec_quals = lappend(*vec_quals, expr);
		else
			*remaining_quals = lappend(*remaining_quals, expr);
	}
}

/* ----------------------------------------------------------------
 * Aggregate function classification
 * ----------------------------------------------------------------
 */
typedef enum VecAggFunc
{
	VECAGG_SUM = 1,
	VECAGG_COUNT = 2,
	VECAGG_MIN = 3,
	VECAGG_MAX = 4,
	VECAGG_AVG = 5,
	VECAGG_COUNT_STAR = 6,
} VecAggFunc;

static VecAggFunc
classify_agg_function(Oid aggfnoid)
{
	HeapTuple proctup;
	Form_pg_proc procform;

	proctup = SearchSysCache1(PROCOID, ObjectIdGetDatum(aggfnoid));
	if (!HeapTupleIsValid(proctup))
		return (VecAggFunc) 0;

	procform = (Form_pg_proc) GETSTRUCT(proctup);
	char *proname = NameStr(procform->proname);

	VecAggFunc result = (VecAggFunc) 0;
	if (strcmp(proname, "sum") == 0)
		result = VECAGG_SUM;
	else if (strcmp(proname, "count") == 0)
		result = VECAGG_COUNT;
	else if (strcmp(proname, "min") == 0)
		result = VECAGG_MIN;
	else if (strcmp(proname, "max") == 0)
		result = VECAGG_MAX;
	else if (strcmp(proname, "avg") == 0)
		result = VECAGG_AVG;

	ReleaseSysCache(proctup);
	return result;
}

static bool
is_agg_input_type_supported(Oid typid)
{
	switch (typid)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case FLOAT4OID:
		case FLOAT8OID:
			return true;
		default:
			return false;
	}
}

/* ----------------------------------------------------------------
 * Rewrite: Devec + ParquetScan → Devec + VectorOps + ParquetScan
 * ----------------------------------------------------------------
 */
static void
try_vectorize_devec(CustomScan *devec)
{
	// Verify the Devec has exactly one child and it's a ParquetScan.
	if (list_length(devec->custom_plans) != 1)
		return;
	Plan *child = (Plan *) linitial(devec->custom_plans);
	if (!is_parquet_scan_node(child))
		return;
	CustomScan *parquet_scan = (CustomScan *) child;

	/* Push vectorizable quals down into a VectorOps node; the rest stay on Devec. */
	List *vec_quals = NIL;
	List *remaining_quals = NIL;
	classify_quals(devec->scan.plan.qual, &vec_quals, &remaining_quals);
	if (vec_quals == NIL)
		return;
	CustomScan *vecops = makeNode(CustomScan);
	vecops->scan.plan.qual = NIL;
	vecops->scan.scanrelid = 0;
	vecops->flags = parquet_scan->flags;
	vecops->scan.plan.targetlist = copyObject(devec->custom_scan_tlist);
	vecops->custom_scan_tlist = copyObject(devec->custom_scan_tlist);
	vecops->custom_plans = list_make1(parquet_scan);
	vecops->custom_relids = bms_copy(devec->custom_relids);
	vecops->methods = &vecops_cscan_methods;
	vecops->custom_private = list_make1(makeString(nodeToString(vec_quals)));

	devec ->custom_plans = list_make1(vecops);
	devec->scan.plan.qual = remaining_quals;
}

/* ----------------------------------------------------------------
 * Rewrite: NestLoop with Devec children → VectorNestLoop
 * Returns the replacement node (Devec wrapping VectorNestLoop),
 * or NULL if no rewrite was possible.
 * ----------------------------------------------------------------
 */
static Plan *
try_vectorize_nestloop(NestLoop *nl)
{
	/* Only inner joins for now */
	if (nl->join.jointype != JOIN_INNER)
		return NULL;

	Plan *outer_plan = outerPlan(nl);
	Plan *inner_plan = innerPlan(nl);

	/* Both sides must be Devec nodes */
	if (!is_devec_node(outer_plan) || !is_devec_node(inner_plan))
		return NULL;

	CustomScan *outer_devec = (CustomScan *) outer_plan;
	CustomScan *inner_devec = (CustomScan *) inner_plan;

	/* Devec nodes must have no remaining non-vectorizable quals */
	if (outer_devec->scan.plan.qual != NIL || inner_devec->scan.plan.qual != NIL)
		return NULL;

	/* Get the Arrow-producing children */
	Plan *outer_arrow = get_devec_arrow_child(outer_devec);
	Plan *inner_arrow = get_devec_arrow_child(inner_devec);
	if (!outer_arrow || !inner_arrow)
		return NULL;

	int outer_natts = plan_natts(outer_arrow);

	/* Collect join quals (joinqual + qual) — all must be vectorizable */
	List *all_join_quals = NIL;
	if (nl->join.plan.qual != NIL)
		all_join_quals = list_concat(all_join_quals, copyObject(nl->join.plan.qual));
	if (nl->join.joinqual != NIL)
		all_join_quals = list_concat(all_join_quals, copyObject(nl->join.joinqual));

	if (all_join_quals != NIL)
	{
		ListCell *lc;
		foreach(lc, all_join_quals)
		{
			if (!is_expr_vectorizable((Expr *) lfirst(lc)))
				return NULL;
		}
	}

	/* Build VectorNestLoop CustomScan */
	CustomScan *vecnl = makeNode(CustomScan);
	vecnl->scan.plan.qual = NIL;
	vecnl->scan.scanrelid = 0;
	vecnl->flags = 0;
	vecnl->custom_plans = list_make2(outer_arrow, inner_arrow);
	vecnl->custom_relids = bms_union(outer_devec->custom_relids,
									  inner_devec->custom_relids);
	vecnl->methods = &vecnestloop_cscan_methods;

	/* Build custom_scan_tlist: outer columns then inner columns */
	List *cstlist = NIL;
	int resno = 1;
	ListCell *lc;

	foreach(lc, outer_arrow->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(OUTER_VAR,
						   te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr),
						   0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	foreach(lc, inner_arrow->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(INNER_VAR,
						   te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr),
						   0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	vecnl->custom_scan_tlist = cstlist;

	/* Build output targetlist using INDEX_VAR refs into custom_scan_tlist */
	List *tlist = NIL;
	resno = 1;
	foreach(lc, cstlist)
	{
		TargetEntry *cste = (TargetEntry *) lfirst(lc);
		Var *outvar = makeVar(INDEX_VAR,
							  cste->resno,
							  exprType((Node *) cste->expr),
							  exprTypmod((Node *) cste->expr),
							  exprCollation((Node *) cste->expr),
							  0);
		TargetEntry *outte = makeTargetEntry((Expr *) outvar, resno,
											 cste->resname ? pstrdup(cste->resname) : NULL,
											 false);
		tlist = lappend(tlist, outte);
		resno++;
	}
	vecnl->scan.plan.targetlist = tlist;

	/* Serialize join filter and outer_natts into custom_private */
	char *filter_str = all_join_quals ? nodeToString(all_join_quals) : pstrdup("");
	vecnl->custom_private = list_make2(makeString(filter_str),
									   makeInteger(outer_natts));

	/*
	 * Wrap in a new Devec node for PG's executor.
	 * Resolve join targetlist vars through Devec chains to INDEX_VAR refs.
	 */
	CustomScan *new_devec = makeNode(CustomScan);
	new_devec->scan.plan.qual = NIL;
	new_devec->scan.scanrelid = 0;
	new_devec->flags = 0;
	new_devec->custom_scan_tlist = copyObject(cstlist);
	new_devec->custom_plans = list_make1(vecnl);
	new_devec->custom_private = NIL;
	new_devec->custom_relids = bms_copy(vecnl->custom_relids);
	new_devec->methods = &devec_cscan_methods;

	auto resolve_to_rel_attno = [](Var *var, CustomScan *devec) -> int {
		TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
												 var->varattno);
		if (!devec_te || !IsA(devec_te->expr, Var))
			return -1;
		Var *devec_var = (Var *) devec_te->expr;
		if (devec_var->varno == INDEX_VAR)
		{
			TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
												   devec_var->varattno);
			if (!cst_te || !IsA(cst_te->expr, Var))
				return -1;
			return ((Var *) cst_te->expr)->varattno;
		}
		return devec_var->varattno;
	};

	List *devec_tlist = NIL;
	foreach(lc, nl->join.plan.targetlist)
	{
		TargetEntry *orig_te = (TargetEntry *) lfirst(lc);
		Expr *expr = orig_te->expr;

		if (IsA(expr, Var))
		{
			Var *var = (Var *) expr;
			int rel_attno;
			Index which_side;

			if (var->varno == OUTER_VAR)
			{
				rel_attno = resolve_to_rel_attno(var, outer_devec);
				which_side = OUTER_VAR;
			}
			else if (var->varno == INNER_VAR)
			{
				rel_attno = resolve_to_rel_attno(var, inner_devec);
				which_side = INNER_VAR;
			}
			else
				return NULL;

			if (rel_attno < 0)
				return NULL;

			int cst_resno = 0;
			ListCell *cst_lc;
			foreach(cst_lc, cstlist)
			{
				TargetEntry *cste = (TargetEntry *) lfirst(cst_lc);
				Var *cst_var = (Var *) cste->expr;
				if (IsA(cst_var, Var) &&
					cst_var->varno == which_side &&
					cst_var->varattno == rel_attno)
				{
					cst_resno = cste->resno;
					break;
				}
			}
			if (cst_resno == 0)
				return NULL;

			Var *outvar = makeVar(INDEX_VAR, cst_resno,
								  var->vartype, var->vartypmod, var->varcollid, 0);
			TargetEntry *outte = makeTargetEntry((Expr *) outvar, orig_te->resno,
												 orig_te->resname ? pstrdup(orig_te->resname) : NULL,
												 orig_te->resjunk);
			devec_tlist = lappend(devec_tlist, outte);
		}
		else
		{
			devec_tlist = lappend(devec_tlist, copyObject(orig_te));
		}
	}
	new_devec->scan.plan.targetlist = devec_tlist;

	return (Plan *) new_devec;
}

/* ----------------------------------------------------------------
 * Rewrite: HashJoin with Devec children → VectorHashJoin
 * Returns the replacement node (Devec wrapping VectorHashJoin),
 * or NULL if no rewrite was possible.
 * ----------------------------------------------------------------
 */
static Plan *
try_vectorize_hashjoin(HashJoin *hj)
{
	/* Only inner joins for now */
	if (hj->join.jointype != JOIN_INNER)
		return NULL;

	Plan *outer_plan = outerPlan(hj);
	Plan *inner_plan = innerPlan(hj);

	/* Outer must be Devec */
	if (!is_devec_node(outer_plan))
		return NULL;

	/* Inner must be Hash node whose child is Devec */
	if (!IsA(inner_plan, Hash))
		return NULL;

	Plan *hash_child = outerPlan(inner_plan);
	if (!is_devec_node(hash_child))
		return NULL;

	CustomScan *outer_devec = (CustomScan *) outer_plan;
	CustomScan *inner_devec = (CustomScan *) hash_child;

	/* Devec nodes must have no remaining non-vectorizable quals */
	if (outer_devec->scan.plan.qual != NIL || inner_devec->scan.plan.qual != NIL)
		return NULL;

	/* Get Arrow-producing children */
	Plan *outer_arrow = get_devec_arrow_child(outer_devec);
	Plan *inner_arrow = get_devec_arrow_child(inner_devec);
	if (!outer_arrow || !inner_arrow)
		return NULL;

	int outer_natts = plan_natts(outer_arrow);

	/*
	 * Extract hash key columns from hashclauses.
	 * Each hashclause must be a simple OpExpr with Var = Var.
	 *
	 * The Vars use OUTER_VAR/INNER_VAR with varattno referencing the
	 * Devec's output. We resolve through Devec's targetlist →
	 * custom_scan_tlist to get the actual ParquetScan column attno.
	 */
	List *outer_key_list = NIL;
	List *inner_key_list = NIL;
	ListCell *lc;

	foreach(lc, hj->hashclauses)
	{
		Expr *clause = (Expr *) lfirst(lc);

		if (!IsA(clause, OpExpr))
			return NULL;

		OpExpr *op = (OpExpr *) clause;
		if (list_length(op->args) != 2)
			return NULL;

		Expr *left = (Expr *) linitial(op->args);
		Expr *right = (Expr *) lsecond(op->args);

		if (!IsA(left, Var) || !IsA(right, Var))
			return NULL;

		Var *left_var = (Var *) left;
		Var *right_var = (Var *) right;

		/*
		 * Determine which side is outer and which is inner.
		 * PG uses OUTER_VAR and INNER_VAR in join node quals.
		 */
		Var *outer_var, *inner_var;
		CustomScan *outer_dev, *inner_dev;

		if (left_var->varno == OUTER_VAR && right_var->varno == INNER_VAR)
		{
			outer_var = left_var;
			inner_var = right_var;
			outer_dev = outer_devec;
			inner_dev = inner_devec;
		}
		else if (left_var->varno == INNER_VAR && right_var->varno == OUTER_VAR)
		{
			outer_var = right_var;
			inner_var = left_var;
			outer_dev = outer_devec;
			inner_dev = inner_devec;
		}
		else
		{
			return NULL;
		}

		/*
		 * Resolve varattno through Devec targetlist → custom_scan_tlist
		 * to get the underlying ParquetScan column index (0-based).
		 */
		auto resolve_attno = [](Var *var, CustomScan *devec) -> int {
			TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
													 var->varattno);
			if (!devec_te || !IsA(devec_te->expr, Var))
				return -1;

			Var *devec_var = (Var *) devec_te->expr;

			if (devec_var->varno == INDEX_VAR)
			{
				TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
													   devec_var->varattno);
				if (!cst_te || !IsA(cst_te->expr, Var))
					return -1;
				return ((Var *) cst_te->expr)->varattno - 1;
			}
			return devec_var->varattno - 1;
		};

		int outer_col = resolve_attno(outer_var, outer_dev);
		int inner_col = resolve_attno(inner_var, inner_dev);

		if (outer_col < 0 || inner_col < 0)
			return NULL;

		outer_key_list = lappend(outer_key_list, makeInteger(outer_col));
		inner_key_list = lappend(inner_key_list, makeInteger(inner_col));
	}

	if (outer_key_list == NIL)
		return NULL;

	/* Collect non-hash join quals — all must be vectorizable */
	List *join_filter_quals = NIL;
	if (hj->join.plan.qual != NIL)
		join_filter_quals = list_concat(join_filter_quals, copyObject(hj->join.plan.qual));
	if (hj->join.joinqual != NIL)
		join_filter_quals = list_concat(join_filter_quals, copyObject(hj->join.joinqual));

	if (join_filter_quals != NIL)
	{
		foreach(lc, join_filter_quals)
		{
			if (!is_expr_vectorizable((Expr *) lfirst(lc)))
				return NULL;
		}
	}

	/* Build VectorHashJoin CustomScan */
	CustomScan *vechj = makeNode(CustomScan);
	vechj->scan.plan.qual = NIL;
	vechj->scan.scanrelid = 0;
	vechj->flags = 0;
	vechj->custom_plans = list_make2(outer_arrow, inner_arrow);
	vechj->custom_relids = bms_union(outer_devec->custom_relids,
									  inner_devec->custom_relids);
	vechj->methods = &vechashjoin_cscan_methods;

	/* Build custom_scan_tlist: outer columns then inner columns */
	List *cstlist = NIL;
	int resno = 1;

	foreach(lc, outer_arrow->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(OUTER_VAR,
						   te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr),
						   0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	foreach(lc, inner_arrow->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(INNER_VAR,
						   te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr),
						   0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	vechj->custom_scan_tlist = cstlist;

	/* Build output targetlist using INDEX_VAR refs */
	List *tlist = NIL;
	resno = 1;
	foreach(lc, cstlist)
	{
		TargetEntry *cste = (TargetEntry *) lfirst(lc);
		Var *outvar = makeVar(INDEX_VAR,
							  cste->resno,
							  exprType((Node *) cste->expr),
							  exprTypmod((Node *) cste->expr),
							  exprCollation((Node *) cste->expr),
							  0);
		TargetEntry *outte = makeTargetEntry((Expr *) outvar, resno,
											 cste->resname ? pstrdup(cste->resname) : NULL,
											 false);
		tlist = lappend(tlist, outte);
		resno++;
	}
	vechj->scan.plan.targetlist = tlist;

	/*
	 * Determine which output columns are actually needed by the parent.
	 * Walk hj->join.plan.targetlist to find referenced outer/inner cols.
	 */
	List *needed_outer_list = NIL;
	List *needed_inner_list = NIL;
	{
		Bitmapset *outer_needed = NULL;
		Bitmapset *inner_needed = NULL;

		foreach(lc, hj->join.plan.targetlist)
		{
			TargetEntry *te = (TargetEntry *) lfirst(lc);
			if (!IsA(te->expr, Var))
				continue;
			Var *var = (Var *) te->expr;

			auto resolve_attno_fn = [](Var *v, CustomScan *devec) -> int {
				TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
														 v->varattno);
				if (!devec_te || !IsA(devec_te->expr, Var))
					return -1;
				Var *devec_var = (Var *) devec_te->expr;
				if (devec_var->varno == INDEX_VAR)
				{
					TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
														   devec_var->varattno);
					if (!cst_te || !IsA(cst_te->expr, Var))
						return -1;
					return ((Var *) cst_te->expr)->varattno - 1;
				}
				return devec_var->varattno - 1;
			};

			if (var->varno == OUTER_VAR)
			{
				int col = resolve_attno_fn(var, outer_devec);
				if (col >= 0)
					outer_needed = bms_add_member(outer_needed, col);
			}
			else if (var->varno == INNER_VAR)
			{
				int col = resolve_attno_fn(var, inner_devec);
				if (col >= 0)
					inner_needed = bms_add_member(inner_needed, col);
			}
		}

		/* Also check join filter quals for column references */
		if (join_filter_quals != NIL)
		{
			/* If join filter exists, we need all columns (conservative) */
			bms_free(outer_needed);
			bms_free(inner_needed);
			outer_needed = NULL;
			inner_needed = NULL;
		}

		/*
		 * Use sentinel -1 to indicate "prune mode active but no columns needed"
		 * vs empty list meaning "no pruning info available, use all columns".
		 */
		bool has_prune_info = (join_filter_quals == NIL);
		if (has_prune_info)
		{
			if (outer_needed)
			{
				int x = -1;
				while ((x = bms_next_member(outer_needed, x)) >= 0)
					needed_outer_list = lappend(needed_outer_list, makeInteger(x));
				bms_free(outer_needed);
			}
			else
			{
				/* Sentinel: prune mode active, 0 outer columns needed */
				needed_outer_list = list_make1(makeInteger(-1));
			}
			if (inner_needed)
			{
				int x = -1;
				while ((x = bms_next_member(inner_needed, x)) >= 0)
					needed_inner_list = lappend(needed_inner_list, makeInteger(x));
				bms_free(inner_needed);
			}
			else
			{
				/* Sentinel: prune mode active, 0 inner columns needed */
				needed_inner_list = list_make1(makeInteger(-1));
			}
		}
	}

	/*
	 * custom_private layout:
	 * [0] = join filter quals (serialized string, may be empty)
	 * [1] = outer_natts (Integer)
	 * [2] = outer_key_cols (list of Integer)
	 * [3] = inner_key_cols (list of Integer)
	 * [4] = needed_outer_cols (list of Integer, empty = all)
	 * [5] = needed_inner_cols (list of Integer, empty = all)
	 */
	char *filter_str = join_filter_quals ? nodeToString(join_filter_quals) : pstrdup("");
	vechj->custom_private = list_make4(makeString(filter_str),
									   makeInteger(outer_natts),
									   outer_key_list,
									   inner_key_list);
	vechj->custom_private = lappend(vechj->custom_private, needed_outer_list);
	vechj->custom_private = lappend(vechj->custom_private, needed_inner_list);

	/*
	 * Wrap in a new Devec node. The Devec's output targetlist must use
	 * INDEX_VAR references into the custom_scan_tlist.
	 *
	 * The join's targetlist vars reference the Devec output columns
	 * (OUTER_VAR/INNER_VAR with varattno into the Devec's output).
	 * We resolve through each Devec's targetlist → custom_scan_tlist
	 * to get the actual relation column attno, then find that in cstlist.
	 */
	CustomScan *new_devec = makeNode(CustomScan);
	new_devec->scan.plan.qual = NIL;
	new_devec->scan.scanrelid = 0;
	new_devec->flags = 0;
	new_devec->custom_scan_tlist = copyObject(cstlist);
	new_devec->custom_plans = list_make1(vechj);
	new_devec->custom_private = NIL;
	new_devec->custom_relids = bms_copy(vechj->custom_relids);
	new_devec->methods = &devec_cscan_methods;

	/*
	 * Helper: resolve a Var through a Devec's targetlist chain to get
	 * the underlying relation attno.
	 */
	auto resolve_to_rel_attno = [](Var *var, CustomScan *devec) -> int {
		TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
												 var->varattno);
		if (!devec_te || !IsA(devec_te->expr, Var))
			return -1;
		Var *devec_var = (Var *) devec_te->expr;
		if (devec_var->varno == INDEX_VAR)
		{
			TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
												   devec_var->varattno);
			if (!cst_te || !IsA(cst_te->expr, Var))
				return -1;
			return ((Var *) cst_te->expr)->varattno;
		}
		return devec_var->varattno;
	};

	List *devec_tlist = NIL;
	foreach(lc, hj->join.plan.targetlist)
	{
		TargetEntry *orig_te = (TargetEntry *) lfirst(lc);
		Expr *expr = orig_te->expr;

		if (IsA(expr, Var))
		{
			Var *var = (Var *) expr;

			/* Resolve to the relation attno */
			int rel_attno;
			Index which_side;  /* OUTER_VAR or INNER_VAR */
			if (var->varno == OUTER_VAR)
			{
				rel_attno = resolve_to_rel_attno(var, outer_devec);
				which_side = OUTER_VAR;
			}
			else if (var->varno == INNER_VAR)
			{
				/* For HashJoin, the inner is Hash → Devec */
				rel_attno = resolve_to_rel_attno(var, inner_devec);
				which_side = INNER_VAR;
			}
			else
			{
				return NULL;
			}

			if (rel_attno < 0)
				return NULL;

			/* Find matching position in cstlist */
			int cst_resno = 0;
			ListCell *cst_lc;
			foreach(cst_lc, cstlist)
			{
				TargetEntry *cste = (TargetEntry *) lfirst(cst_lc);
				Var *cst_var = (Var *) cste->expr;
				if (IsA(cst_var, Var) &&
					cst_var->varno == which_side &&
					cst_var->varattno == rel_attno)
				{
					cst_resno = cste->resno;
					break;
				}
			}

			if (cst_resno == 0)
				return NULL;

			Var *outvar = makeVar(INDEX_VAR, cst_resno,
								  var->vartype, var->vartypmod, var->varcollid, 0);
			TargetEntry *outte = makeTargetEntry((Expr *) outvar, orig_te->resno,
												 orig_te->resname ? pstrdup(orig_te->resname) : NULL,
												 orig_te->resjunk);
			devec_tlist = lappend(devec_tlist, outte);
		}
		else
		{
			devec_tlist = lappend(devec_tlist, copyObject(orig_te));
		}
	}
	new_devec->scan.plan.targetlist = devec_tlist;

	return (Plan *) new_devec;
}

/* ----------------------------------------------------------------
 * Rewrite: MergeJoin with Sort → Devec children → VectorMergeJoin
 * ----------------------------------------------------------------
 */
static Plan *
try_vectorize_mergejoin(MergeJoin *mj)
{
	/* Only inner joins for now */
	if (mj->join.jointype != JOIN_INNER)
		return NULL;

	Plan *outer_plan = outerPlan(mj);
	Plan *inner_plan = innerPlan(mj);

	/* Unwrap optional Materialize on inner side */
	Plan *inner_unwrapped = inner_plan;
	if (IsA(inner_unwrapped, Material))
		inner_unwrapped = outerPlan(inner_unwrapped);

	/* Both sides should be Sort nodes */
	if (!IsA(outer_plan, Sort) || !IsA(inner_unwrapped, Sort))
		return NULL;

	/* Children of Sort should be Devec nodes */
	Plan *outer_sort_child = outerPlan(outer_plan);
	Plan *inner_sort_child = outerPlan(inner_unwrapped);

	if (!is_devec_node(outer_sort_child) || !is_devec_node(inner_sort_child))
		return NULL;

	CustomScan *outer_devec = (CustomScan *) outer_sort_child;
	CustomScan *inner_devec = (CustomScan *) inner_sort_child;

	if (outer_devec->scan.plan.qual != NIL || inner_devec->scan.plan.qual != NIL)
		return NULL;

	Plan *outer_arrow = get_devec_arrow_child(outer_devec);
	Plan *inner_arrow = get_devec_arrow_child(inner_devec);
	if (!outer_arrow || !inner_arrow)
		return NULL;

	int outer_natts = plan_natts(outer_arrow);

	/* Extract key columns from mergeclauses */
	List *outer_key_list = NIL;
	List *inner_key_list = NIL;
	ListCell *lc;

	foreach(lc, mj->mergeclauses)
	{
		Expr *clause = (Expr *) lfirst(lc);

		if (!IsA(clause, OpExpr))
			return NULL;

		OpExpr *op = (OpExpr *) clause;
		if (list_length(op->args) != 2)
			return NULL;

		Expr *left = (Expr *) linitial(op->args);
		Expr *right = (Expr *) lsecond(op->args);

		if (!IsA(left, Var) || !IsA(right, Var))
			return NULL;

		Var *left_var = (Var *) left;
		Var *right_var = (Var *) right;

		Var *outer_var, *inner_var;
		CustomScan *outer_dev, *inner_dev;

		if (left_var->varno == OUTER_VAR && right_var->varno == INNER_VAR)
		{
			outer_var = left_var;
			inner_var = right_var;
			outer_dev = outer_devec;
			inner_dev = inner_devec;
		}
		else if (left_var->varno == INNER_VAR && right_var->varno == OUTER_VAR)
		{
			outer_var = right_var;
			inner_var = left_var;
			outer_dev = outer_devec;
			inner_dev = inner_devec;
		}
		else
		{
			return NULL;
		}

		auto resolve_attno = [](Var *var, CustomScan *devec) -> int {
			TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
													 var->varattno);
			if (!devec_te || !IsA(devec_te->expr, Var))
				return -1;
			Var *devec_var = (Var *) devec_te->expr;
			if (devec_var->varno == INDEX_VAR)
			{
				TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
													   devec_var->varattno);
				if (!cst_te || !IsA(cst_te->expr, Var))
					return -1;
				return ((Var *) cst_te->expr)->varattno - 1;
			}
			return devec_var->varattno - 1;
		};

		int outer_col = resolve_attno(outer_var, outer_dev);
		int inner_col = resolve_attno(inner_var, inner_dev);

		if (outer_col < 0 || inner_col < 0)
			return NULL;

		outer_key_list = lappend(outer_key_list, makeInteger(outer_col));
		inner_key_list = lappend(inner_key_list, makeInteger(inner_col));
	}

	if (outer_key_list == NIL)
		return NULL;

	/* Collect non-merge join quals */
	List *join_filter_quals = NIL;
	if (mj->join.plan.qual != NIL)
		join_filter_quals = list_concat(join_filter_quals, copyObject(mj->join.plan.qual));
	if (mj->join.joinqual != NIL)
		join_filter_quals = list_concat(join_filter_quals, copyObject(mj->join.joinqual));

	if (join_filter_quals != NIL)
	{
		foreach(lc, join_filter_quals)
		{
			if (!is_expr_vectorizable((Expr *) lfirst(lc)))
				return NULL;
		}
	}

	/* Build VectorMergeJoin CustomScan */
	CustomScan *vecmj = makeNode(CustomScan);
	vecmj->scan.plan.qual = NIL;
	vecmj->scan.scanrelid = 0;
	vecmj->flags = 0;
	vecmj->custom_plans = list_make2(outer_arrow, inner_arrow);
	vecmj->custom_relids = bms_union(outer_devec->custom_relids,
									  inner_devec->custom_relids);
	vecmj->methods = &vechashjoin_cscan_methods;

	/* Build custom_scan_tlist: outer columns then inner columns */
	List *cstlist = NIL;
	int resno = 1;

	foreach(lc, outer_arrow->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(OUTER_VAR,
						   te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr),
						   0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	foreach(lc, inner_arrow->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(INNER_VAR,
						   te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr),
						   0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	vecmj->custom_scan_tlist = cstlist;

	/* Build output targetlist using INDEX_VAR refs */
	List *tlist = NIL;
	resno = 1;
	foreach(lc, cstlist)
	{
		TargetEntry *cste = (TargetEntry *) lfirst(lc);
		Var *outvar = makeVar(INDEX_VAR,
							  cste->resno,
							  exprType((Node *) cste->expr),
							  exprTypmod((Node *) cste->expr),
							  exprCollation((Node *) cste->expr),
							  0);
		TargetEntry *outte = makeTargetEntry((Expr *) outvar, resno,
											 cste->resname ? pstrdup(cste->resname) : NULL,
											 false);
		tlist = lappend(tlist, outte);
		resno++;
	}
	vecmj->scan.plan.targetlist = tlist;

	/* Determine needed output columns */
	List *mj_needed_outer_list = NIL;
	List *mj_needed_inner_list = NIL;
	{
		Bitmapset *outer_needed = NULL;
		Bitmapset *inner_needed = NULL;

		foreach(lc, mj->join.plan.targetlist)
		{
			TargetEntry *te = (TargetEntry *) lfirst(lc);
			if (!IsA(te->expr, Var))
				continue;
			Var *var = (Var *) te->expr;

			auto resolve_attno_fn = [](Var *v, CustomScan *devec) -> int {
				TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
														 v->varattno);
				if (!devec_te || !IsA(devec_te->expr, Var))
					return -1;
				Var *devec_var = (Var *) devec_te->expr;
				if (devec_var->varno == INDEX_VAR)
				{
					TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
														   devec_var->varattno);
					if (!cst_te || !IsA(cst_te->expr, Var))
						return -1;
					return ((Var *) cst_te->expr)->varattno - 1;
				}
				return devec_var->varattno - 1;
			};

			if (var->varno == OUTER_VAR)
			{
				int col = resolve_attno_fn(var, outer_devec);
				if (col >= 0)
					outer_needed = bms_add_member(outer_needed, col);
			}
			else if (var->varno == INNER_VAR)
			{
				int col = resolve_attno_fn(var, inner_devec);
				if (col >= 0)
					inner_needed = bms_add_member(inner_needed, col);
			}
		}

		if (join_filter_quals != NIL)
		{
			bms_free(outer_needed);
			bms_free(inner_needed);
			outer_needed = NULL;
			inner_needed = NULL;
		}

		bool has_prune_info = (join_filter_quals == NIL);
		if (has_prune_info)
		{
			if (outer_needed)
			{
				int x = -1;
				while ((x = bms_next_member(outer_needed, x)) >= 0)
					mj_needed_outer_list = lappend(mj_needed_outer_list, makeInteger(x));
				bms_free(outer_needed);
			}
			else
				mj_needed_outer_list = list_make1(makeInteger(-1));
			if (inner_needed)
			{
				int x = -1;
				while ((x = bms_next_member(inner_needed, x)) >= 0)
					mj_needed_inner_list = lappend(mj_needed_inner_list, makeInteger(x));
				bms_free(inner_needed);
			}
			else
				mj_needed_inner_list = list_make1(makeInteger(-1));
		}
	}

	/* custom_private: same layout as VectorHashJoin */
	char *filter_str = join_filter_quals ? nodeToString(join_filter_quals) : pstrdup("");
	vecmj->custom_private = list_make4(makeString(filter_str),
									   makeInteger(outer_natts),
									   outer_key_list,
									   inner_key_list);
	vecmj->custom_private = lappend(vecmj->custom_private, mj_needed_outer_list);
	vecmj->custom_private = lappend(vecmj->custom_private, mj_needed_inner_list);

	/* Wrap in Devec */
	CustomScan *new_devec = makeNode(CustomScan);
	new_devec->scan.plan.qual = NIL;
	new_devec->scan.scanrelid = 0;
	new_devec->flags = 0;
	new_devec->custom_scan_tlist = copyObject(cstlist);
	new_devec->custom_plans = list_make1(vecmj);
	new_devec->custom_private = NIL;
	new_devec->custom_relids = bms_copy(vecmj->custom_relids);
	new_devec->methods = &devec_cscan_methods;

	auto resolve_to_rel_attno = [](Var *var, CustomScan *devec) -> int {
		TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
												 var->varattno);
		if (!devec_te || !IsA(devec_te->expr, Var))
			return -1;
		Var *devec_var = (Var *) devec_te->expr;
		if (devec_var->varno == INDEX_VAR)
		{
			TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
												   devec_var->varattno);
			if (!cst_te || !IsA(cst_te->expr, Var))
				return -1;
			return ((Var *) cst_te->expr)->varattno;
		}
		return devec_var->varattno;
	};

	List *devec_tlist = NIL;
	foreach(lc, mj->join.plan.targetlist)
	{
		TargetEntry *orig_te = (TargetEntry *) lfirst(lc);
		Expr *expr = orig_te->expr;

		if (IsA(expr, Var))
		{
			Var *var = (Var *) expr;
			int rel_attno;
			Index which_side;

			if (var->varno == OUTER_VAR)
			{
				rel_attno = resolve_to_rel_attno(var, outer_devec);
				which_side = OUTER_VAR;
			}
			else if (var->varno == INNER_VAR)
			{
				rel_attno = resolve_to_rel_attno(var, inner_devec);
				which_side = INNER_VAR;
			}
			else
			{
				return NULL;
			}

			if (rel_attno < 0)
				return NULL;

			int cst_resno = 0;
			ListCell *cst_lc;
			foreach(cst_lc, cstlist)
			{
				TargetEntry *cste = (TargetEntry *) lfirst(cst_lc);
				Var *cst_var = (Var *) cste->expr;
				if (IsA(cst_var, Var) &&
					cst_var->varno == which_side &&
					cst_var->varattno == rel_attno)
				{
					cst_resno = cste->resno;
					break;
				}
			}

			if (cst_resno == 0)
				return NULL;

			Var *outvar = makeVar(INDEX_VAR, cst_resno,
								  var->vartype, var->vartypmod, var->varcollid, 0);
			TargetEntry *outte = makeTargetEntry((Expr *) outvar, orig_te->resno,
												 orig_te->resname ? pstrdup(orig_te->resname) : NULL,
												 orig_te->resjunk);
			devec_tlist = lappend(devec_tlist, outte);
		}
		else
		{
			devec_tlist = lappend(devec_tlist, copyObject(orig_te));
		}
	}
	new_devec->scan.plan.targetlist = devec_tlist;

	return (Plan *) new_devec;
}

/* ----------------------------------------------------------------
 * Helper: wrap a standard PG plan node in a CollectVectorize CustomScan.
 * ----------------------------------------------------------------
 */
static CustomScan *
wrap_in_collectvec(Plan *pg_plan)
{
	CustomScan *cv = makeNode(CustomScan);
	cv->scan.plan.targetlist = copyObject(pg_plan->targetlist);
	cv->scan.plan.qual = NIL;
	cv->scan.scanrelid = 0;
	cv->flags = 0;
	cv->custom_plans = list_make1(pg_plan);
	cv->custom_private = NIL;
	cv->methods = &collectvec_cscan_methods;

	/* Build custom_scan_tlist: one entry per output column */
	List *cstlist = NIL;
	int resno = 1;
	ListCell *lc;
	foreach(lc, pg_plan->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(INDEX_VAR,
						   te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr),
						   0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}
	cv->custom_scan_tlist = cstlist;

	return cv;
}

/* ----------------------------------------------------------------
 * Rewrite: NestLoop with one Devec side and one PG side
 *          → Devec + VectorNestLoop(Arrow, CollectVectorize(PG))
 * ----------------------------------------------------------------
 */
static Plan *
try_vectorize_mixed_nestloop(NestLoop *nl)
{
	if (nl->join.jointype != JOIN_INNER)
		return NULL;

	Plan *outer_plan = outerPlan(nl);
	Plan *inner_plan = innerPlan(nl);

	/* We need exactly one side to be Devec and the other to be non-Devec */
	bool outer_is_devec = is_devec_node(outer_plan);
	bool inner_is_devec = is_devec_node(inner_plan);

	/* Both devec → handled by try_vectorize_nestloop; neither → can't vectorize */
	if (outer_is_devec == inner_is_devec)
		return NULL;

	/* Determine which side is Arrow (via Devec) and which is PG */
	CustomScan *devec_side;
	Plan *pg_side;
	bool outer_is_arrow;

	if (outer_is_devec)
	{
		devec_side = (CustomScan *) outer_plan;
		pg_side = inner_plan;
		outer_is_arrow = true;
	}
	else
	{
		devec_side = (CustomScan *) inner_plan;
		pg_side = outer_plan;
		outer_is_arrow = false;
	}

	/* Devec must have no remaining quals */
	if (devec_side->scan.plan.qual != NIL)
		return NULL;

	Plan *arrow_child = get_devec_arrow_child(devec_side);
	if (!arrow_child)
		return NULL;

	/* Wrap the PG side in CollectVectorize */
	CustomScan *collectvec = wrap_in_collectvec(pg_side);

	/* Determine outer/inner arrow nodes */
	Plan *outer_arrow, *inner_arrow;
	if (outer_is_arrow)
	{
		outer_arrow = arrow_child;
		inner_arrow = (Plan *) collectvec;
	}
	else
	{
		outer_arrow = (Plan *) collectvec;
		inner_arrow = arrow_child;
	}

	int outer_natts = plan_natts(outer_arrow);

	/* Collect join quals — all must be vectorizable */
	List *all_join_quals = NIL;
	if (nl->join.plan.qual != NIL)
		all_join_quals = list_concat(all_join_quals, copyObject(nl->join.plan.qual));
	if (nl->join.joinqual != NIL)
		all_join_quals = list_concat(all_join_quals, copyObject(nl->join.joinqual));

	if (all_join_quals != NIL)
	{
		ListCell *lc;
		foreach(lc, all_join_quals)
		{
			if (!is_expr_vectorizable((Expr *) lfirst(lc)))
				return NULL;
		}
	}

	/* Build VectorNestLoop CustomScan */
	CustomScan *vecnl = makeNode(CustomScan);
	vecnl->scan.plan.qual = NIL;
	vecnl->scan.scanrelid = 0;
	vecnl->flags = 0;
	vecnl->custom_plans = list_make2(outer_arrow, inner_arrow);
	vecnl->custom_relids = bms_copy(devec_side->custom_relids);
	vecnl->methods = &vecnestloop_cscan_methods;

	/* Build custom_scan_tlist: outer columns then inner columns */
	List *cstlist = NIL;
	int resno = 1;
	ListCell *lc;

	foreach(lc, outer_arrow->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(OUTER_VAR, te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr), 0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	foreach(lc, inner_arrow->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(INNER_VAR, te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr), 0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	vecnl->custom_scan_tlist = cstlist;

	/* Build output targetlist using INDEX_VAR refs into custom_scan_tlist */
	List *tlist = NIL;
	resno = 1;
	foreach(lc, cstlist)
	{
		TargetEntry *cste = (TargetEntry *) lfirst(lc);
		Var *outvar = makeVar(INDEX_VAR, cste->resno,
							  exprType((Node *) cste->expr),
							  exprTypmod((Node *) cste->expr),
							  exprCollation((Node *) cste->expr), 0);
		TargetEntry *outte = makeTargetEntry((Expr *) outvar, resno,
											 cste->resname ? pstrdup(cste->resname) : NULL,
											 false);
		tlist = lappend(tlist, outte);
		resno++;
	}
	vecnl->scan.plan.targetlist = tlist;

	/* Serialize join filter and outer_natts into custom_private */
	char *filter_str = all_join_quals ? nodeToString(all_join_quals) : pstrdup("");
	vecnl->custom_private = list_make2(makeString(filter_str),
									   makeInteger(outer_natts));

	/* Wrap in Devec */
	CustomScan *new_devec = makeNode(CustomScan);
	new_devec->scan.plan.qual = NIL;
	new_devec->scan.scanrelid = 0;
	new_devec->flags = 0;
	new_devec->custom_scan_tlist = copyObject(cstlist);
	new_devec->custom_plans = list_make1(vecnl);
	new_devec->custom_private = NIL;
	new_devec->custom_relids = bms_copy(vecnl->custom_relids);
	new_devec->methods = &devec_cscan_methods;

	/*
	 * Build Devec output targetlist. Resolve original NestLoop targetlist
	 * vars through the Devec chain (for arrow side) or directly (for PG side).
	 */
	auto resolve_to_rel_attno = [](Var *var, CustomScan *devec) -> int {
		TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
												 var->varattno);
		if (!devec_te || !IsA(devec_te->expr, Var))
			return -1;
		Var *devec_var = (Var *) devec_te->expr;
		if (devec_var->varno == INDEX_VAR)
		{
			TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
												   devec_var->varattno);
			if (!cst_te || !IsA(cst_te->expr, Var))
				return -1;
			return ((Var *) cst_te->expr)->varattno;
		}
		return devec_var->varattno;
	};

	/* For the PG side, varattno maps directly to the plan targetlist resno */
	auto resolve_pg_attno = [](Var *var, Plan *pg_plan) -> int {
		TargetEntry *te = get_tle_by_resno(pg_plan->targetlist, var->varattno);
		if (!te)
			return -1;
		return te->resno;
	};

	List *devec_tlist = NIL;
	foreach(lc, nl->join.plan.targetlist)
	{
		TargetEntry *orig_te = (TargetEntry *) lfirst(lc);
		Expr *expr = orig_te->expr;

		if (IsA(expr, Var))
		{
			Var *var = (Var *) expr;
			int rel_attno;
			Index which_side;

			if (var->varno == OUTER_VAR && outer_is_arrow)
			{
				rel_attno = resolve_to_rel_attno(var, devec_side);
				which_side = OUTER_VAR;
			}
			else if (var->varno == OUTER_VAR && !outer_is_arrow)
			{
				rel_attno = resolve_pg_attno(var, pg_side);
				which_side = OUTER_VAR;
			}
			else if (var->varno == INNER_VAR && !outer_is_arrow)
			{
				rel_attno = resolve_to_rel_attno(var, devec_side);
				which_side = INNER_VAR;
			}
			else if (var->varno == INNER_VAR && outer_is_arrow)
			{
				rel_attno = resolve_pg_attno(var, pg_side);
				which_side = INNER_VAR;
			}
			else
				return NULL;

			if (rel_attno < 0)
				return NULL;

			/* Find matching position in cstlist */
			int cst_resno = 0;
			ListCell *cst_lc;
			foreach(cst_lc, cstlist)
			{
				TargetEntry *cste = (TargetEntry *) lfirst(cst_lc);
				Var *cst_var = (Var *) cste->expr;
				if (IsA(cst_var, Var) &&
					cst_var->varno == which_side &&
					cst_var->varattno == rel_attno)
				{
					cst_resno = cste->resno;
					break;
				}
			}
			if (cst_resno == 0)
				return NULL;

			Var *outvar = makeVar(INDEX_VAR, cst_resno,
								  var->vartype, var->vartypmod, var->varcollid, 0);
			TargetEntry *outte = makeTargetEntry((Expr *) outvar, orig_te->resno,
												 orig_te->resname ? pstrdup(orig_te->resname) : NULL,
												 orig_te->resjunk);
			devec_tlist = lappend(devec_tlist, outte);
		}
		else
		{
			devec_tlist = lappend(devec_tlist, copyObject(orig_te));
		}
	}
	new_devec->scan.plan.targetlist = devec_tlist;

	return (Plan *) new_devec;
}

/* ----------------------------------------------------------------
 * Rewrite: HashJoin with one Devec side and one PG side
 *          → Devec + VectorHashJoin(Arrow, CollectVectorize(PG))
 *
 * Handles two cases:
 *   Case A: outer=Devec(Arrow), inner=Hash(non-Devec PG)
 *   Case B: outer=non-Devec PG, inner=Hash(Devec(Arrow))
 * ----------------------------------------------------------------
 */
static Plan *
try_vectorize_mixed_hashjoin(HashJoin *hj)
{
	if (hj->join.jointype != JOIN_INNER)
		return NULL;

	Plan *outer_plan = outerPlan(hj);
	Plan *inner_plan = innerPlan(hj);

	/* Inner must be Hash node */
	if (!IsA(inner_plan, Hash))
		return NULL;

	Plan *hash_child = outerPlan(inner_plan);

	bool outer_is_devec = is_devec_node(outer_plan);
	bool inner_is_devec = is_devec_node(hash_child);

	/* Need exactly one Devec side */
	if (outer_is_devec == inner_is_devec)
		return NULL;

	/*
	 * Identify the Devec side and the PG side.
	 * In VectorHashJoin, custom_plans[0]=outer_arrow, custom_plans[1]=inner_arrow.
	 * We always put the Arrow(Devec) child as VHJ outer and CollectVectorize as VHJ inner.
	 */
	CustomScan *devec_node;
	Plan *pg_plan;
	bool hj_outer_is_devec;  /* true if HJ outer is the Devec side */

	if (outer_is_devec)
	{
		devec_node = (CustomScan *) outer_plan;
		pg_plan = hash_child;
		hj_outer_is_devec = true;
	}
	else
	{
		devec_node = (CustomScan *) hash_child;
		pg_plan = outer_plan;
		hj_outer_is_devec = false;
	}

	/* Devec must have no remaining quals */
	if (devec_node->scan.plan.qual != NIL)
		return NULL;

	Plan *arrow_child = get_devec_arrow_child(devec_node);
	if (!arrow_child)
		return NULL;

	/* MHJ outer = arrow_child, MHJ inner = pg_plan (consumed directly as PG tuples) */
	Plan *vhj_outer = arrow_child;
	Plan *vhj_inner = pg_plan;

	int outer_natts = plan_natts(vhj_outer);

	/* Helper to resolve a Var through a Devec chain to 0-based column index */
	auto resolve_attno_devec = [](Var *var, CustomScan *devec) -> int {
		TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
												 var->varattno);
		if (!devec_te || !IsA(devec_te->expr, Var))
			return -1;
		Var *devec_var = (Var *) devec_te->expr;
		if (devec_var->varno == INDEX_VAR)
		{
			TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
												   devec_var->varattno);
			if (!cst_te || !IsA(cst_te->expr, Var))
				return -1;
			return ((Var *) cst_te->expr)->varattno - 1;
		}
		return devec_var->varattno - 1;
	};

	/*
	 * Extract hash key columns from hashclauses.
	 * The HJ outer/inner var sides map to the Devec or PG side.
	 * We need to resolve to VHJ outer (arrow) and VHJ inner (collectvec) 0-based indices.
	 */
	List *vhj_outer_key_list = NIL;
	List *vhj_inner_key_list = NIL;
	ListCell *lc;

	foreach(lc, hj->hashclauses)
	{
		Expr *clause = (Expr *) lfirst(lc);

		if (!IsA(clause, OpExpr))
			return NULL;

		OpExpr *op = (OpExpr *) clause;
		if (list_length(op->args) != 2)
			return NULL;

		Expr *left = (Expr *) linitial(op->args);
		Expr *right = (Expr *) lsecond(op->args);

		if (!IsA(left, Var) || !IsA(right, Var))
			return NULL;

		Var *left_var = (Var *) left;
		Var *right_var = (Var *) right;

		Var *hj_outer_var, *hj_inner_var;
		if (left_var->varno == OUTER_VAR && right_var->varno == INNER_VAR)
		{
			hj_outer_var = left_var;
			hj_inner_var = right_var;
		}
		else if (left_var->varno == INNER_VAR && right_var->varno == OUTER_VAR)
		{
			hj_outer_var = right_var;
			hj_inner_var = left_var;
		}
		else
			return NULL;

		int vhj_outer_col, vhj_inner_col;

		if (hj_outer_is_devec)
		{
			/* HJ outer = Devec → VHJ outer (arrow) */
			vhj_outer_col = resolve_attno_devec(hj_outer_var, devec_node);
			/* HJ inner = Hash(PG) → VHJ inner (collectvec): varattno - 1 */
			vhj_inner_col = hj_inner_var->varattno - 1;
		}
		else
		{
			/* HJ outer = PG → VHJ inner (collectvec): varattno - 1 */
			vhj_inner_col = hj_outer_var->varattno - 1;
			/* HJ inner = Hash(Devec) → VHJ outer (arrow) */
			vhj_outer_col = resolve_attno_devec(hj_inner_var, devec_node);
		}

		if (vhj_outer_col < 0 || vhj_inner_col < 0)
			return NULL;

		vhj_outer_key_list = lappend(vhj_outer_key_list, makeInteger(vhj_outer_col));
		vhj_inner_key_list = lappend(vhj_inner_key_list, makeInteger(vhj_inner_col));
	}

	if (vhj_outer_key_list == NIL)
		return NULL;

	/* Collect non-hash join quals — all must be vectorizable */
	List *join_filter_quals = NIL;
	if (hj->join.plan.qual != NIL)
		join_filter_quals = list_concat(join_filter_quals, copyObject(hj->join.plan.qual));
	if (hj->join.joinqual != NIL)
		join_filter_quals = list_concat(join_filter_quals, copyObject(hj->join.joinqual));

	if (join_filter_quals != NIL)
	{
		foreach(lc, join_filter_quals)
		{
			if (!is_expr_vectorizable((Expr *) lfirst(lc)))
				return NULL;
		}
	}

	/* Build VectorHashJoin CustomScan */
	CustomScan *vechj = makeNode(CustomScan);
	vechj->scan.plan.qual = NIL;
	vechj->scan.scanrelid = 0;
	vechj->flags = 0;
	vechj->custom_plans = list_make2(vhj_outer, vhj_inner);
	vechj->custom_relids = bms_copy(devec_node->custom_relids);
	vechj->methods = &mixedhashjoin_cscan_methods;

	/* Build custom_scan_tlist: VHJ outer columns then VHJ inner columns */
	List *cstlist = NIL;
	int resno = 1;

	foreach(lc, vhj_outer->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(OUTER_VAR, te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr), 0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	foreach(lc, vhj_inner->targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var *var = makeVar(INNER_VAR, te->resno,
						   exprType((Node *) te->expr),
						   exprTypmod((Node *) te->expr),
						   exprCollation((Node *) te->expr), 0);
		TargetEntry *cste = makeTargetEntry((Expr *) var, resno,
											te->resname ? pstrdup(te->resname) : NULL,
											false);
		cstlist = lappend(cstlist, cste);
		resno++;
	}

	vechj->custom_scan_tlist = cstlist;

	/* Build output targetlist using INDEX_VAR refs */
	List *vec_tlist = NIL;
	resno = 1;
	foreach(lc, cstlist)
	{
		TargetEntry *cste = (TargetEntry *) lfirst(lc);
		Var *outvar = makeVar(INDEX_VAR, cste->resno,
							  exprType((Node *) cste->expr),
							  exprTypmod((Node *) cste->expr),
							  exprCollation((Node *) cste->expr), 0);
		TargetEntry *outte = makeTargetEntry((Expr *) outvar, resno,
											 cste->resname ? pstrdup(cste->resname) : NULL,
											 false);
		vec_tlist = lappend(vec_tlist, outte);
		resno++;
	}
	vechj->scan.plan.targetlist = vec_tlist;

	/* Determine needed output columns for pruning */
	List *mixed_needed_outer = NIL;
	List *mixed_needed_inner = NIL;
	if (join_filter_quals == NIL)
	{
		Bitmapset *outer_needed = NULL;
		Bitmapset *inner_needed = NULL;

		foreach(lc, hj->join.plan.targetlist)
		{
			TargetEntry *te = (TargetEntry *) lfirst(lc);
			if (!IsA(te->expr, Var))
				continue;
			Var *var = (Var *) te->expr;

			if (hj_outer_is_devec)
			{
				if (var->varno == OUTER_VAR)
				{
					/* HJ outer = Devec → VHJ outer: resolve through devec */
					int rel_attno = -1;
					TargetEntry *devec_te = get_tle_by_resno(
						devec_node->scan.plan.targetlist, var->varattno);
					if (devec_te && IsA(devec_te->expr, Var))
					{
						Var *dv = (Var *) devec_te->expr;
						if (dv->varno == INDEX_VAR)
						{
							TargetEntry *cst_te = get_tle_by_resno(
								devec_node->custom_scan_tlist, dv->varattno);
							if (cst_te && IsA(cst_te->expr, Var))
								rel_attno = ((Var *) cst_te->expr)->varattno - 1;
						}
						else
							rel_attno = dv->varattno - 1;
					}
					if (rel_attno >= 0)
						outer_needed = bms_add_member(outer_needed, rel_attno);
				}
				else if (var->varno == INNER_VAR)
				{
					/* HJ inner = Hash(PG) → VHJ inner: varattno - 1 */
					inner_needed = bms_add_member(inner_needed, var->varattno - 1);
				}
			}
			else
			{
				if (var->varno == OUTER_VAR)
				{
					/* HJ outer = PG → VHJ inner */
					inner_needed = bms_add_member(inner_needed, var->varattno - 1);
				}
				else if (var->varno == INNER_VAR)
				{
					/* HJ inner = Hash(Devec) → VHJ outer */
					int rel_attno = -1;
					TargetEntry *devec_te = get_tle_by_resno(
						devec_node->scan.plan.targetlist, var->varattno);
					if (devec_te && IsA(devec_te->expr, Var))
					{
						Var *dv = (Var *) devec_te->expr;
						if (dv->varno == INDEX_VAR)
						{
							TargetEntry *cst_te = get_tle_by_resno(
								devec_node->custom_scan_tlist, dv->varattno);
							if (cst_te && IsA(cst_te->expr, Var))
								rel_attno = ((Var *) cst_te->expr)->varattno - 1;
						}
						else
							rel_attno = dv->varattno - 1;
					}
					if (rel_attno >= 0)
						outer_needed = bms_add_member(outer_needed, rel_attno);
				}
			}
		}

		if (outer_needed)
		{
			int x = -1;
			while ((x = bms_next_member(outer_needed, x)) >= 0)
				mixed_needed_outer = lappend(mixed_needed_outer, makeInteger(x));
			bms_free(outer_needed);
		}
		else
			mixed_needed_outer = list_make1(makeInteger(-1));
		if (inner_needed)
		{
			int x = -1;
			while ((x = bms_next_member(inner_needed, x)) >= 0)
				mixed_needed_inner = lappend(mixed_needed_inner, makeInteger(x));
			bms_free(inner_needed);
		}
		else
			mixed_needed_inner = list_make1(makeInteger(-1));
	}

	/* custom_private layout (same as existing VectorHashJoin) */
	char *filter_str = join_filter_quals ? nodeToString(join_filter_quals) : pstrdup("");
	vechj->custom_private = list_make4(makeString(filter_str),
									   makeInteger(outer_natts),
									   vhj_outer_key_list,
									   vhj_inner_key_list);
	vechj->custom_private = lappend(vechj->custom_private, mixed_needed_outer);
	vechj->custom_private = lappend(vechj->custom_private, mixed_needed_inner);

	/* Wrap in Devec */
	CustomScan *new_devec = makeNode(CustomScan);
	new_devec->scan.plan.qual = NIL;
	new_devec->scan.scanrelid = 0;
	new_devec->flags = 0;
	new_devec->custom_scan_tlist = copyObject(cstlist);
	new_devec->custom_plans = list_make1(vechj);
	new_devec->custom_private = NIL;
	new_devec->custom_relids = bms_copy(vechj->custom_relids);
	new_devec->methods = &devec_cscan_methods;

	/*
	 * Build Devec output targetlist.
	 * We need to map HJ targetlist vars to positions in cstlist.
	 * HJ uses OUTER_VAR/INNER_VAR; we map each to VHJ OUTER_VAR (arrow)
	 * or VHJ INNER_VAR (collectvec) depending on which side has the Devec.
	 */
	auto resolve_to_rel_attno = [](Var *var, CustomScan *devec) -> int {
		TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
												 var->varattno);
		if (!devec_te || !IsA(devec_te->expr, Var))
			return -1;
		Var *devec_var = (Var *) devec_te->expr;
		if (devec_var->varno == INDEX_VAR)
		{
			TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
												   devec_var->varattno);
			if (!cst_te || !IsA(cst_te->expr, Var))
				return -1;
			return ((Var *) cst_te->expr)->varattno;
		}
		return devec_var->varattno;
	};

	List *devec_tlist = NIL;
	foreach(lc, hj->join.plan.targetlist)
	{
		TargetEntry *orig_te = (TargetEntry *) lfirst(lc);
		Expr *expr = orig_te->expr;

		if (IsA(expr, Var))
		{
			Var *var = (Var *) expr;
			int rel_attno;
			Index vhj_side;  /* OUTER_VAR or INNER_VAR in VHJ's cstlist */

			if (hj_outer_is_devec)
			{
				if (var->varno == OUTER_VAR)
				{
					/* HJ outer = Devec → VHJ outer */
					rel_attno = resolve_to_rel_attno(var, devec_node);
					vhj_side = OUTER_VAR;
				}
				else if (var->varno == INNER_VAR)
				{
					/* HJ inner = Hash(PG) → VHJ inner */
					rel_attno = var->varattno;
					vhj_side = INNER_VAR;
				}
				else
					return NULL;
			}
			else
			{
				if (var->varno == OUTER_VAR)
				{
					/* HJ outer = PG → VHJ inner */
					rel_attno = var->varattno;
					vhj_side = INNER_VAR;
				}
				else if (var->varno == INNER_VAR)
				{
					/* HJ inner = Hash(Devec) → VHJ outer */
					rel_attno = resolve_to_rel_attno(var, devec_node);
					vhj_side = OUTER_VAR;
				}
				else
					return NULL;
			}

			if (rel_attno < 0)
				return NULL;

			/* Find matching position in cstlist */
			int cst_resno = 0;
			ListCell *cst_lc;
			foreach(cst_lc, cstlist)
			{
				TargetEntry *cste = (TargetEntry *) lfirst(cst_lc);
				Var *cst_var = (Var *) cste->expr;
				if (IsA(cst_var, Var) &&
					cst_var->varno == vhj_side &&
					cst_var->varattno == rel_attno)
				{
					cst_resno = cste->resno;
					break;
				}
			}

			if (cst_resno == 0)
				return NULL;

			Var *outvar = makeVar(INDEX_VAR, cst_resno,
								  var->vartype, var->vartypmod, var->varcollid, 0);
			TargetEntry *outte = makeTargetEntry((Expr *) outvar, orig_te->resno,
												 orig_te->resname ? pstrdup(orig_te->resname) : NULL,
												 orig_te->resjunk);
			devec_tlist = lappend(devec_tlist, outte);
		}
		else
		{
			devec_tlist = lappend(devec_tlist, copyObject(orig_te));
		}
	}
	new_devec->scan.plan.targetlist = devec_tlist;

	return (Plan *) new_devec;
}

/* ----------------------------------------------------------------
 * Rewrite: Agg + Devec + ParquetScan → VectorAgg + ParquetScan
 * Returns the replacement node, or NULL if no rewrite was possible.
 * ----------------------------------------------------------------
 */
static Plan *
try_vectorize_agg(Agg *agg)
{
	/* Only handle AGG_PLAIN (no GROUP BY).  */
	if (agg->aggstrategy != AGG_PLAIN)
		return NULL;

	/* The Agg's child must be a Devec node */
	Plan *child = outerPlan(agg);
	if (!is_devec_node(child))
		return NULL;

	CustomScan *devec = (CustomScan *) child;

	if (list_length(devec->custom_plans) != 1)
		return NULL;
	Plan *grandchild = (Plan *) linitial(devec->custom_plans);

	/*
	 * The grandchild must be an Arrow-producing node: ParquetScan,
	 * VectorOps, VectorNestLoop, or VectorHashJoin.
	 */
	if (!is_arrow_producing_node(grandchild))
		return NULL;

	CustomScan *arrow_child = (CustomScan *) grandchild;

	/*
	 * If grandchild is VecOps, absorb its filter into VecAgg and bypass it.
	 * This avoids VecOps doing Filter(batch, mask) which copies ALL columns,
	 * when VecAgg only needs num_rows() or a single column.
	 */
	List *absorbed_vecops_quals = NIL;
	if (is_vecops_node(grandchild))
	{
		CustomScan *vecops = (CustomScan *) grandchild;
		/* Get the VecOps' filter quals from its custom_private */
		char *vecops_filter_str = strVal(linitial(vecops->custom_private));
		if (vecops_filter_str[0] != '\0')
			absorbed_vecops_quals = (List *) stringToNode(vecops_filter_str);
		/* Bypass VecOps: use its child (ParquetScan) directly */
		arrow_child = (CustomScan *) linitial(vecops->custom_plans);
		grandchild = (Plan *) arrow_child;
	}

	/* All Devec quals must be vectorizable */
	if (devec->scan.plan.qual != NIL)
	{
		ListCell *lc;
		foreach(lc, devec->scan.plan.qual)
		{
			if (!is_expr_vectorizable((Expr *) lfirst(lc)))
				return NULL;
		}
	}

	/* No Devec wrapper is needed: VectorAgg returns a virtual tuple. */

	
	 /* Check all aggregate functions */
	List *agg_descriptors = NIL;
	ListCell *lc;

	foreach(lc, agg->plan.targetlist)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Expr *expr = te->expr;

		if (IsA(expr, Aggref))
		{
			/* Resolve Aggref and build a descriptor */
			Aggref *aggref = (Aggref *) expr;
			if (aggref->aggdistinct || aggref->aggorder != NIL || aggref->aggfilter != NULL)
				return NULL;
			VecAggFunc func = classify_agg_function(aggref->aggfnoid);
			if (func == 0) 
				return NULL;
			if (aggref->aggdistinct || aggref->aggorder != NIL || aggref->aggfilter != NULL)
				return NULL;
			int input_attno;
			if (list_length(aggref->args) == 0)
			{
				input_attno = 0;  /* COUNT(*) case */
				func = VECAGG_COUNT_STAR;
			}
			else {
				TargetEntry *arg_te = (TargetEntry *) linitial(aggref->args);
				if (!IsA(arg_te->expr, Var))
					return NULL;
				Var *input_var = (Var *) arg_te->expr;
				/* Resolve through Devec chain to get 1-based batch column attno */
				{
					TargetEntry *devec_te = get_tle_by_resno(devec->scan.plan.targetlist,
															 input_var->varattno);
					if (devec_te && IsA(devec_te->expr, Var))
					{
						Var *devec_var = (Var *) devec_te->expr;
						if (devec_var->varno == INDEX_VAR)
						{
							TargetEntry *cst_te = get_tle_by_resno(devec->custom_scan_tlist,
																   devec_var->varattno);
							if (cst_te && IsA(cst_te->expr, Var))
								input_attno = ((Var *) cst_te->expr)->varattno;
							else
								input_attno = devec_var->varattno;
						}
						else
						{
							input_attno = devec_var->varattno;
						}
					}
					else
					{
						input_attno = input_var->varattno;
					}
				}
			}
			List *desc = list_make3_int(func, input_attno, te->resno);
			agg_descriptors = lappend(agg_descriptors, desc);
		}
		else if (IsA(expr, Const))
		{
			/* Constants are fine */
		}
		else
		{
			/* Non-Aggref, non-Const in targetlist — reject */
			return NULL;
		}
	}

	if (agg_descriptors == NIL)
		return NULL;

	/*
	 * 2. Build VectorAgg CustomScan.
	 *
	 * The targetlist cannot contain Aggref nodes (those are only valid in
	 * Agg plan nodes). Instead, we build a custom_scan_tlist that defines
	 * the output columns (one per aggregate result), and the targetlist
	 * uses Var nodes with INDEX_VAR referencing the custom_scan_tlist.
	 */
	CustomScan *vecagg = makeNode(CustomScan);
	vecagg->scan.plan.qual = NIL;
	vecagg->scan.scanrelid = 0;
	vecagg->flags = arrow_child->flags;
	vecagg->custom_plans = list_make1(arrow_child);
	vecagg->custom_relids = bms_copy(devec->custom_relids);
	vecagg->methods = &vecagg_cscan_methods;

	/* Build custom_scan_tlist: one entry per output column of the Agg */
	List *cstlist = NIL;
	List *tlist = NIL;

	foreach(lc, agg->plan.targetlist)
	{
		TargetEntry *orig_te = (TargetEntry *) lfirst(lc);
		Oid result_type;
		int32 result_typmod = -1;
		Oid result_collid = InvalidOid;

		if (IsA(orig_te->expr, Aggref))
		{
			Aggref *aggref = (Aggref *) orig_te->expr;
			result_type = aggref->aggtype;
			result_collid = aggref->aggcollid;
		}
		else if (IsA(orig_te->expr, Const))
		{
			Const *c = (Const *) orig_te->expr;
			result_type = c->consttype;
			result_typmod = c->consttypmod;
			result_collid = c->constcollid;
		}
		else
		{
			return NULL;
		}

		/* custom_scan_tlist entry */
		Var *csvar = makeVar(INDEX_VAR,
							 orig_te->resno,
							 result_type,
							 result_typmod,
							 result_collid,
							 0);
		TargetEntry *cste = makeTargetEntry((Expr *) csvar,
											orig_te->resno,
											orig_te->resname ? pstrdup(orig_te->resname) : NULL,
											orig_te->resjunk);
		cstlist = lappend(cstlist, cste);

		/* Output targetlist entry: Var referencing custom_scan_tlist */
		Var *outvar = makeVar(INDEX_VAR,
							  orig_te->resno,
							  result_type,
							  result_typmod,
							  result_collid,
							  0);
		TargetEntry *outte = makeTargetEntry((Expr *) outvar,
											 orig_te->resno,
											 orig_te->resname ? pstrdup(orig_te->resname) : NULL,
											 orig_te->resjunk);
		tlist = lappend(tlist, outte);
	}

	vecagg->custom_scan_tlist = cstlist;
	vecagg->scan.plan.targetlist = tlist;

	List *filter_quals = devec->scan.plan.qual;
	/* Merge absorbed VecOps quals with any remaining Devec quals */
	if (absorbed_vecops_quals != NIL)
		filter_quals = list_concat(list_copy(absorbed_vecops_quals),
								   filter_quals ? list_copy(filter_quals) : NIL);
	char *filter_str = filter_quals ? nodeToString(filter_quals) : pstrdup("");
	vecagg->custom_private = list_make2(makeString(filter_str), agg_descriptors);

	return (Plan *) vecagg;
}

/* ----------------------------------------------------------------
 * Plan tree walker — rewrites plan nodes bottom-up
 *
 * Returns the (possibly replaced) plan node.
 * ----------------------------------------------------------------
 */
static Plan *
vectorize_plan_walker(Plan *plan)
{
	if (plan == NULL)
		return NULL;

	/* Recurse into children first (bottom-up) */
	if (outerPlan(plan))
		outerPlan(plan) = vectorize_plan_walker(outerPlan(plan));
	if (innerPlan(plan))
		innerPlan(plan) = vectorize_plan_walker(innerPlan(plan));

	/* Recurse into custom_plans for CustomScan nodes */
	if (IsA(plan, CustomScan))
	{
		CustomScan *cs = (CustomScan *) plan;
		ListCell *lc;
		foreach(lc, cs->custom_plans)
		{
			lfirst(lc) = vectorize_plan_walker((Plan *) lfirst(lc));
		}
	}

	/*
	 * Try VectorAgg first, BEFORE VecOps insertion.  This allows VecAgg
	 * to absorb Devec quals directly as its filter, avoiding the phase-
	 * ordering problem where VecOps steals the quals before VecAgg can
	 * see them.
	 */
	if (IsA(plan, Agg))
	{
		Plan *replacement = try_vectorize_agg((Agg *) plan);
		if (replacement)
			return replacement;
	}

	/* Try VectorNestLoop rewrite: NestLoop + Devec children */
	if (IsA(plan, NestLoop))
	{
		Plan *replacement = try_vectorize_nestloop((NestLoop *) plan);
		if (!replacement)
			replacement = try_vectorize_mixed_nestloop((NestLoop *) plan);
		if (replacement)
			return replacement;
	}

	/* Try VectorHashJoin rewrite: HashJoin + Devec/Hash children */
	if (IsA(plan, HashJoin))
	{
		Plan *replacement = try_vectorize_hashjoin((HashJoin *) plan);
		if (!replacement)
			replacement = try_vectorize_mixed_hashjoin((HashJoin *) plan);
		if (replacement)
			return replacement;
	}

	/* Try VectorMergeJoin rewrite: MergeJoin + Sort + Devec children */
	if (IsA(plan, MergeJoin))
	{
		Plan *replacement = try_vectorize_mergejoin((MergeJoin *) plan);
		if (replacement)
			return replacement;
	}

	/* Try VectorOps rewrite: Devec with quals (fallback when no parent absorbed them) */
	if (is_devec_node(plan))
	{
		try_vectorize_devec((CustomScan *) plan);
	}

	return plan;
}

Plan *
vectorize_plan_tree(Plan *plan)
{
	return vectorize_plan_walker(plan);
}
