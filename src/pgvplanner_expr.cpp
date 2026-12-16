/*
 * pgvplanner_expr.cpp — PG Expr tree to Arrow Compute expression translation
 */
extern "C" {
#include "postgres.h"
#include "catalog/pg_type_d.h"
#include "nodes/primnodes.h"
#include "nodes/pg_list.h"
#include "utils/builtins.h"
#include "varatt.h"
}

#include <pgvplanner_expr.hpp>

#include <pgvcompat.h>
#include <arrow/compute/expression.h>
#include <arrow/compute/api.h>
#include <pgvcompat_restore.h>

#include <cstring>

namespace cp = arrow::compute;

/* ----------------------------------------------------------------
 * Operator OID → Arrow function name mapping
 *
 * These OIDs are stable across PostgreSQL versions.
 * ----------------------------------------------------------------
 */

struct OpMapping {
	Oid		opoid;
	const char *arrow_func;
};

/*
 * Comparison operators for numeric types.
 * PG defines separate operators for each type combination;
 * we list the most common ones.
 */
static const OpMapping op_mappings[] = {
	/* int4 comparisons (PG 18 OIDs from pg_operator) */
	{96,   "equal"},          /* int4eq: = */
	{518,  "not_equal"},      /* int4ne: <> */
	{97,   "less"},           /* int4lt: < */
	{521,  "greater"},        /* int4gt: > */
	{523,  "less_equal"},     /* int4le: <= */
	{525,  "greater_equal"},  /* int4ge: >= */

	/* int2 comparisons */
	{94,   "equal"},          /* int2eq: = */
	{519,  "not_equal"},      /* int2ne: <> */
	{95,   "less"},           /* int2lt: < */
	{520,  "greater"},        /* int2gt: > */
	{522,  "less_equal"},     /* int2le: <= */
	{524,  "greater_equal"},  /* int2ge: >= */

	/* int8 comparisons */
	{410,  "equal"},          /* int8eq */
	{411,  "not_equal"},      /* int8ne */
	{412,  "less"},           /* int8lt */
	{413,  "greater"},        /* int8gt */
	{414,  "less_equal"},     /* int8le */
	{415,  "greater_equal"},  /* int8ge */

	/* float4 comparisons */
	{620,  "equal"},          /* float4eq */
	{621,  "not_equal"},      /* float4ne */
	{622,  "less"},           /* float4lt */
	{623,  "greater"},        /* float4gt */
	{624,  "less_equal"},     /* float4le */
	{625,  "greater_equal"},  /* float4ge */

	/* float8 comparisons */
	{670,  "equal"},          /* float8eq */
	{671,  "not_equal"},      /* float8ne */
	{672,  "less"},           /* float8lt */
	{674,  "greater"},        /* float8gt */
	{673,  "less_equal"},     /* float8le */
	{675,  "greater_equal"},  /* float8ge */

	/* int4 arithmetic */
	{551,  "add"},            /* int4pl: + */
	{555,  "subtract"},       /* int4mi: - */
	{514,  "multiply"},       /* int4mul: * */
	{528,  "divide"},         /* int4div: / */

	/* int2 arithmetic */
	{550,  "add"},            /* int2pl */
	{554,  "subtract"},       /* int2mi */
	{526,  "multiply"},       /* int2mul */
	{527,  "divide"},         /* int2div */

	/* int8 arithmetic */
	{684,  "add"},            /* int8pl */
	{685,  "subtract"},       /* int8mi */
	{686,  "multiply"},       /* int8mul */
	{687,  "divide"},         /* int8div */

	/* float4 arithmetic */
	{586,  "add"},            /* float4pl */
	{587,  "subtract"},       /* float4mi */
	{589,  "multiply"},       /* float4mul */
	{588,  "divide"},         /* float4div */

	/* float8 arithmetic */
	{591,  "add"},            /* float8pl */
	{592,  "subtract"},       /* float8mi */
	{594,  "multiply"},       /* float8mul */
	{593,  "divide"},         /* float8div */

	/* Cross-type: int2 op int4 (int24) */
	{532,  "equal"},          /* int24eq */
	{534,  "less"},           /* int24lt */
	{536,  "greater"},        /* int24gt */
	{538,  "not_equal"},      /* int24ne */
	{540,  "less_equal"},     /* int24le */
	{542,  "greater_equal"},  /* int24ge */
	{552,  "add"},            /* int24pl */
	{556,  "subtract"},       /* int24mi */
	{544,  "multiply"},       /* int24mul */
	{546,  "divide"},         /* int24div */

	/* Cross-type: int4 op int2 (int42) */
	{533,  "equal"},          /* int42eq */
	{535,  "less"},           /* int42lt */
	{537,  "greater"},        /* int42gt */
	{539,  "not_equal"},      /* int42ne */
	{541,  "less_equal"},     /* int42le */
	{543,  "greater_equal"},  /* int42ge */
	{553,  "add"},            /* int42pl */
	{557,  "subtract"},       /* int42mi */
	{545,  "multiply"},       /* int42mul */
	{547,  "divide"},         /* int42div */

	/* Cross-type: int4 op int8 (int48) */
	{15,   "equal"},          /* int48eq */
	{36,   "not_equal"},      /* int48ne */
	{37,   "less"},           /* int48lt */
	{76,   "greater"},        /* int48gt */
	{80,   "less_equal"},     /* int48le */
	{82,   "greater_equal"},  /* int48ge */
	{692,  "add"},            /* int48pl */
	{693,  "subtract"},       /* int48mi */
	{694,  "multiply"},       /* int48mul */
	{695,  "divide"},         /* int48div */

	/* Cross-type: int8 op int4 (int84) */
	{416,  "equal"},          /* int84eq */
	{417,  "not_equal"},      /* int84ne */
	{418,  "less"},           /* int84lt */
	{419,  "greater"},        /* int84gt */
	{420,  "less_equal"},     /* int84le */
	{430,  "greater_equal"},  /* int84ge */
	{688,  "add"},            /* int84pl */
	{689,  "subtract"},       /* int84mi */
	{690,  "multiply"},       /* int84mul */
	{691,  "divide"},         /* int84div */

	/* Cross-type: int2 op int8 (int28) */
	{1862, "equal"},          /* int28eq */
	{1863, "not_equal"},      /* int28ne */
	{1864, "less"},           /* int28lt */
	{1865, "greater"},        /* int28gt */
	{1866, "less_equal"},     /* int28le */
	{1867, "greater_equal"},  /* int28ge */
	{822,  "add"},            /* int28pl */
	{823,  "subtract"},       /* int28mi */
	{824,  "multiply"},       /* int28mul */
	{825,  "divide"},         /* int28div */

	/* Cross-type: int8 op int2 (int82) */
	{1868, "equal"},          /* int82eq */
	{1869, "not_equal"},      /* int82ne */
	{1870, "less"},           /* int82lt */
	{1871, "greater"},        /* int82gt */
	{1872, "less_equal"},     /* int82le */
	{1873, "greater_equal"},  /* int82ge */
	{818,  "add"},            /* int82pl */
	{819,  "subtract"},       /* int82mi */
	{820,  "multiply"},       /* int82mul */
	{821,  "divide"},         /* int82div */

	/* Cross-type: real op double precision (float48) */
	{1120, "equal"},          /* float48eq */
	{1121, "not_equal"},      /* float48ne */
	{1122, "less"},           /* float48lt */
	{1123, "greater"},        /* float48gt */
	{1124, "less_equal"},     /* float48le */
	{1125, "greater_equal"},  /* float48ge */
	{1116, "add"},            /* float48pl */
	{1117, "subtract"},       /* float48mi */
	{1119, "multiply"},       /* float48mul */
	{1118, "divide"},         /* float48div */

	/* Cross-type: double precision op real (float84) */
	{1130, "equal"},          /* float84eq */
	{1131, "not_equal"},      /* float84ne */
	{1132, "less"},           /* float84lt */
	{1133, "greater"},        /* float84gt */
	{1134, "less_equal"},     /* float84le */
	{1135, "greater_equal"},  /* float84ge */
	{1126, "add"},            /* float84pl */
	{1127, "subtract"},       /* float84mi */
	{1129, "multiply"},       /* float84mul */
	{1128, "divide"},         /* float84div */

	{0, NULL}  /* sentinel */
};

static const char *
lookup_arrow_func(Oid opoid)
{
	for (const OpMapping *m = op_mappings; m->opoid != 0; m++)
	{
		if (m->opoid == opoid)
			return m->arrow_func;
	}
	return NULL;
}

/* ----------------------------------------------------------------
 * Check if a type is supported for vectorized operations
 * ----------------------------------------------------------------
 */
static bool
is_type_vectorizable(Oid typid)
{
	switch (typid)
	{
		case BOOLOID:
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case FLOAT4OID:
		case FLOAT8OID:
		case TEXTOID:
			return true;
		default:
			return false;
	}
}

/* ----------------------------------------------------------------
 * Convert PG Const to Arrow literal
 * ----------------------------------------------------------------
 */
static bool
pg_const_to_arrow_literal(Const *c, cp::Expression *out)
{
	if (c->constisnull)
	{
		*out = cp::literal(std::make_shared<arrow::Int32Scalar>());
		return true;
	}

	switch (c->consttype)
	{
		case BOOLOID:
			*out = cp::literal(DatumGetBool(c->constvalue));
			return true;
		case INT2OID:
			*out = cp::literal(DatumGetInt16(c->constvalue));
			return true;
		case INT4OID:
			*out = cp::literal(DatumGetInt32(c->constvalue));
			return true;
		case INT8OID:
			*out = cp::literal(DatumGetInt64(c->constvalue));
			return true;
		case FLOAT4OID:
			*out = cp::literal(DatumGetFloat4(c->constvalue));
			return true;
		case FLOAT8OID:
			*out = cp::literal(DatumGetFloat8(c->constvalue));
			return true;
		case TEXTOID:
		{
			char *str = TextDatumGetCString(c->constvalue);
			*out = cp::literal(std::string(str));
			pfree(str);
			return true;
		}
		default:
			return false;
	}
}

/* ----------------------------------------------------------------
 * Public API
 * ----------------------------------------------------------------
 */
bool
pg_expr_to_arrow(Expr *expr, cp::Expression *out)
{

	if (expr == NULL)
		return false;

	switch (nodeTag(expr))
	{
		case T_Var:
		{
			Var *var = (Var *) expr;
			if (!is_type_vectorizable(var->vartype))
				return false;
			/* Arrow uses 0-based column indices; PG attno is 1-based */
			*out = cp::field_ref(var->varattno - 1);
			return true;
		}

		case T_Const:
		{
			return pg_const_to_arrow_literal((Const *) expr, out);
		}

		case T_OpExpr:
		{
			/* Look up op->opno via lookup_arrow_func(), recurse on both args, 
			         return cp::call(func, {left, right}) */
			OpExpr *op = (OpExpr *) expr;
			const char *arrow_func = lookup_arrow_func(op->opno);
			if (!arrow_func) {
				return false;
			}
			//base case: binary operator with 2 args
			if (list_length(op->args) != 2) {
				return false;
			}
			//recursive case: translate both args
			cp::Expression left, right;
			if (!pg_expr_to_arrow((Expr *) linitial(op->args), &left)) {
				return false;
			}
			if (!pg_expr_to_arrow((Expr *) lsecond(op->args), &right)) {
				return false;
			}
			*out = cp::call(arrow_func, {left, right});
			return true;
		}

		case T_BoolExpr:
		{
			/* Boolean expressions (NOT, AND, OR)*/
			BoolExpr *bexpr = (BoolExpr *) expr;
			if (bexpr->boolop == NOT_EXPR) {
				cp::Expression arg;
				if (!pg_expr_to_arrow((Expr *) linitial(bexpr->args), &arg)) {
					return false;
				}
				*out = cp::call("invert", {arg});
				return true;
			}
			const char *func = (bexpr->boolop == AND_EXPR) ? "and_kleene" : "or_kleene";
			ListCell *lc = list_head(bexpr->args);
			cp::Expression result;
			if (!pg_expr_to_arrow((Expr *) lfirst(lc), &result)) {
				return false;
			}
			for_each_from(lc, bexpr->args, 1) {
				cp::Expression next;
				if (!pg_expr_to_arrow((Expr *) lfirst(lc), &next)) {
					return false;
				}
				result = cp::call(func, {result, next});
			}
			*out = result;
			return true;
		}

		default:
			return false;
	}
}

bool
pg_quals_to_arrow(List *quals, cp::Expression *out)
{
	if (quals == NIL)
		return false;

	if (list_length(quals) == 1)
		return pg_expr_to_arrow((Expr *) linitial(quals), out);

	/* Multiple quals: AND them together */
	ListCell *lc = list_head(quals);
	cp::Expression result;
	if (!pg_expr_to_arrow((Expr *) lfirst(lc), &result))
		return false;

	for_each_from(lc, quals, 1)
	{
		cp::Expression next;
		if (!pg_expr_to_arrow((Expr *) lfirst(lc), &next))
			return false;
		result = cp::call("and_kleene", {result, next});
	}

	*out = result;
	return true;
}

bool
is_expr_vectorizable(Expr *expr)
{
	cp::Expression dummy;
	return pg_expr_to_arrow(expr, &dummy);
}

/* ----------------------------------------------------------------
 * Join expression translation: OUTER_VAR / INNER_VAR → flat field_ref
 *
 * In a joined batch, outer columns occupy indices [0, outer_natts)
 * and inner columns occupy indices [outer_natts, outer_natts + inner_natts).
 * ----------------------------------------------------------------
 */
bool
pg_join_expr_to_arrow(Expr *expr, int outer_natts, cp::Expression *out)
{
	if (expr == NULL)
		return false;

	switch (nodeTag(expr))
	{
		case T_Var:
		{
			Var *var = (Var *) expr;
			if (!is_type_vectorizable(var->vartype))
				return false;

			int idx;
			if (var->varno == OUTER_VAR)
				idx = var->varattno - 1;
			else if (var->varno == INNER_VAR)
				idx = outer_natts + var->varattno - 1;
			else
			{
				/* Plain table Var — use 0-based attno */
				idx = var->varattno - 1;
			}

			*out = cp::field_ref(idx);
			return true;
		}

		case T_Const:
			return pg_const_to_arrow_literal((Const *) expr, out);

		case T_OpExpr:
		{
			OpExpr *op = (OpExpr *) expr;
			const char *arrow_func = lookup_arrow_func(op->opno);
			if (!arrow_func)
				return false;
			if (list_length(op->args) != 2)
				return false;

			cp::Expression left, right;
			if (!pg_join_expr_to_arrow((Expr *) linitial(op->args), outer_natts, &left))
				return false;
			if (!pg_join_expr_to_arrow((Expr *) lsecond(op->args), outer_natts, &right))
				return false;

			*out = cp::call(arrow_func, {left, right});
			return true;
		}

		case T_BoolExpr:
		{
			BoolExpr *bexpr = (BoolExpr *) expr;

			if (bexpr->boolop == NOT_EXPR)
			{
				Assert(list_length(bexpr->args) == 1);
				cp::Expression arg;
				if (!pg_join_expr_to_arrow((Expr *) linitial(bexpr->args), outer_natts, &arg))
					return false;
				*out = cp::call("invert", {arg});
				return true;
			}

			const char *func = (bexpr->boolop == AND_EXPR) ? "and_kleene" : "or_kleene";

			ListCell *lc = list_head(bexpr->args);
			cp::Expression result;
			if (!pg_join_expr_to_arrow((Expr *) lfirst(lc), outer_natts, &result))
				return false;

			for_each_from(lc, bexpr->args, 1)
			{
				cp::Expression next;
				if (!pg_join_expr_to_arrow((Expr *) lfirst(lc), outer_natts, &next))
					return false;
				result = cp::call(func, {result, next});
			}

			*out = result;
			return true;
		}

		default:
			return false;
	}
}

bool
pg_join_quals_to_arrow(List *quals, int outer_natts, cp::Expression *out)
{
	if (quals == NIL)
		return false;

	if (list_length(quals) == 1)
		return pg_join_expr_to_arrow((Expr *) linitial(quals), outer_natts, out);

	ListCell *lc = list_head(quals);
	cp::Expression result;
	if (!pg_join_expr_to_arrow((Expr *) lfirst(lc), outer_natts, &result))
		return false;

	for_each_from(lc, quals, 1)
	{
		cp::Expression next;
		if (!pg_join_expr_to_arrow((Expr *) lfirst(lc), outer_natts, &next))
			return false;
		result = cp::call("and_kleene", {result, next});
	}

	*out = result;
	return true;
}
