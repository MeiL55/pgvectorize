/*
 * pgvplanner_expr.hpp — PG Expr tree to Arrow Compute expression translation
 */
#pragma once

extern "C" {
#include "postgres.h"
#include "nodes/primnodes.h"
}

#include <pgvcompat.h>
#include <arrow/compute/expression.h>
#include <pgvcompat_restore.h>

/*
 * Translate a PG expression tree (qual) to an Arrow Compute expression.
 * Returns true if translation succeeded, false if the expression contains
 * unsupported constructs.
 */
bool pg_expr_to_arrow(Expr *expr, arrow::compute::Expression *out);

/*
 * Translate a list of qual expressions (implicitly ANDed) to a single
 * Arrow Compute expression.
 */
bool pg_quals_to_arrow(List *quals, arrow::compute::Expression *out);

/*
 * Check whether a single qual expression is vectorizable (can be translated
 * to Arrow Compute). Does not produce the expression — just checks.
 */
bool is_expr_vectorizable(Expr *expr);

/*
 * Translate a join expression that uses OUTER_VAR / INNER_VAR references
 * to an Arrow Compute expression with flat field_ref indices.
 * outer_natts is the number of columns from the outer side; inner columns
 * are offset by outer_natts.
 */
bool pg_join_expr_to_arrow(Expr *expr, int outer_natts,
						   arrow::compute::Expression *out);

/*
 * Translate a list of join qual expressions (implicitly ANDed) to a single
 * Arrow Compute expression using flat field_ref indices.
 */
bool pg_join_quals_to_arrow(List *quals, int outer_natts,
							arrow::compute::Expression *out);
