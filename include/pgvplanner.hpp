/*
 * pgvplanner.hpp — shared declarations for the pgvrewrite extension
 */
#pragma once

extern "C" {
#include "postgres.h"
#include "nodes/extensible.h"
}

/* CustomScan method structs (defined in respective .cpp files) */
extern const CustomScanMethods  vecops_cscan_methods;
extern const CustomExecMethods  vecops_exec_methods;

extern const CustomScanMethods  vecagg_cscan_methods;
extern const CustomExecMethods  vecagg_exec_methods;

extern const CustomScanMethods  vecnestloop_cscan_methods;
extern const CustomExecMethods  vecnestloop_exec_methods;

extern const CustomScanMethods  vechashjoin_cscan_methods;
extern const CustomExecMethods  vechashjoin_exec_methods;

extern const CustomScanMethods  mixedhashjoin_cscan_methods;
extern const CustomExecMethods  mixedhashjoin_exec_methods;

extern const CustomScanMethods  vecmergejoin_cscan_methods;
extern const CustomExecMethods  vecmergejoin_exec_methods;

extern const CustomScanMethods  collectvec_cscan_methods;
extern const CustomExecMethods  collectvec_exec_methods;

/* Plan tree rewriter (pgvplanner_rewrite.cpp) — returns possibly replaced root */
extern Plan *vectorize_plan_tree(Plan *plan);
