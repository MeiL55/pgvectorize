
/*
 * pgvplanner_vechashjoin.cpp — VectorHashJoin and MixedVectorizedHashJoin
 *
 * VectorHashJoin: both children are Arrow sources.
 * MixedVectorizedHashJoin: outer=Arrow (ParquetScan), inner=PG tuples (SeqScan).
 *
 * Three steps each:
 *   (1) Build inner hash table
 *   (2) Build outer hash table
 *   (3) Iterate buckets — emit one output batch at a time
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
#include <pgvplanner_joinindex.hpp>
/* ----------------------------------------------------------------
 * Shared state base for both hash join variants
 * ---------------------------------------------------------------- */

struct HashJoinCppStateBase
{
	JoinIndex inner;
	JoinIndex outer;
	JoinPhase phase;

	std::vector<int> inner_key_cols;
	std::vector<int> outer_key_cols;
	int outer_natts;

	cp::Expression join_filter;
	cp::Expression bound_filter;
	bool has_join_filter;
	bool filter_bound;

	std::shared_ptr<arrow::RecordBatch> current_output;

	size_t match_bucket;

	/* Cached for MATCH phase */
	std::shared_ptr<arrow::Schema> out_schema;
	Bitmapset *outer_need_bms;
	Bitmapset *inner_need_bms;
	bool match_inited;

	/* Persistent working buffers — reused across HashJoinMatchPhase calls
	 * to avoid repeated malloc/free (called ~92 times for 6M output rows) */
	std::vector<uint32_t> out_rows_buf;
	std::vector<uint32_t> inn_rows_buf;
	std::vector<uint32_t> inner_indices_buf;
	std::vector<uint32_t> outer_indices_buf;
	std::vector<int32_t>  ikeys32_buf;
	std::vector<int32_t>  okeys32_buf;
	std::vector<int64_t>  ikeys64_buf;
	std::vector<int64_t>  okeys64_buf;

	HashJoinCppStateBase()
		: phase(JoinPhase::BUILD_INNER),
		  outer_natts(0), join_filter(cp::literal(true)),
		  has_join_filter(false), filter_bound(false),
		  match_bucket(0),
		  outer_need_bms(nullptr), inner_need_bms(nullptr),
		  match_inited(false) {}
	virtual ~HashJoinCppStateBase()
	{
		if (outer_need_bms) bms_free(outer_need_bms);
		if (inner_need_bms) bms_free(inner_need_bms);
	}
};

struct HashJoinScanStateBase
{
	CustomScanState css;
	HashJoinCppStateBase *cpp;
	instr_time self_time;
	instr_time build_time;
};

/* ----------------------------------------------------------------
 * Shared MATCH phase
 * ---------------------------------------------------------------- */

static TupleTableSlot *
HashJoinMatchPhase(HashJoinScanStateBase *state, TupleTableSlot *slot,
				   instr_time &start)
{
	auto *cpp = state->cpp;
	instr_time end;
	static const int64_t MATCH_BATCH_SIZE = 65536;
	auto &inner = cpp->inner;
	auto &outer = cpp->outer;
	size_t nbuckets = inner.num_buckets;
	int nkeys = (int)inner.inner_key_cols.size();

	/* MATCH: walk both hash tables bucket by bucket, emitting joined batches. */
	bool prune = inner.prune_active;

	if (!cpp->match_inited)
	{
		//Build pruning bitmapsets
		if (prune)
		{
			for (int c : inner.needed_outer_cols)
				cpp->outer_need_bms = bms_add_member(cpp->outer_need_bms, c);
			for (int c : inner.needed_inner_cols)
				cpp->inner_need_bms = bms_add_member(cpp->inner_need_bms, c);
		}

		std::vector<std::shared_ptr<arrow::Field>> fields;
		for (auto &f : outer.inner_schema->fields())
			fields.push_back(f);
		for (auto &f : inner.inner_schema->fields())
			fields.push_back(f);
		cpp->out_schema = arrow::schema(fields);
		cpp->match_inited = true;
	}

	Bitmapset *outer_need = cpp->outer_need_bms;
	Bitmapset *inner_need = cpp->inner_need_bms;
	//avoid repeated malloc
	auto &inner_indices = cpp->inner_indices_buf;
	auto &outer_indices = cpp->outer_indices_buf;
	auto &ikeys32 = cpp->ikeys32_buf;
	auto &okeys32 = cpp->okeys32_buf;
	auto &ikeys64 = cpp->ikeys64_buf;
	auto &okeys64 = cpp->okeys64_buf;
	for (;;)
	{
		auto &out_rows = cpp->out_rows_buf;
		auto &inn_rows = cpp->inn_rows_buf;
		out_rows.clear();
		inn_rows.clear();
		if (out_rows.capacity() < (size_t)MATCH_BATCH_SIZE)
			out_rows.reserve(MATCH_BATCH_SIZE);
		if (inn_rows.capacity() < (size_t)MATCH_BATCH_SIZE)
			inn_rows.reserve(MATCH_BATCH_SIZE);
		//Always complete each bucket before checking batch size
		for (; cpp->match_bucket < nbuckets; )
		{
			size_t b = cpp->match_bucket;
			inner_indices.clear();
			outer_indices.clear();
			for (int idx = inner.bucket_heads[b]; idx != INVALID_IDX; idx = inner.entries[idx].next)
				inner_indices.push_back(inner.entries[idx].store_idx);
			for (int idx = outer.bucket_heads[b]; idx != INVALID_IDX; idx = outer.entries[idx].next)
				outer_indices.push_back(outer.entries[idx].store_idx);
			cpp->match_bucket++;
			if (inner_indices.empty() || outer_indices.empty())
				continue;
			int ni = (int)inner_indices.size();
			int no = (int)outer_indices.size();
			//Optimization- single INT32 key fast path
			if (nkeys == 1 &&
				inner.cols[inner.inner_key_cols[0]].type == arrow::Type::INT32)
			{
				int ikc = inner.inner_key_cols[0];
				int okc = outer.inner_key_cols[0];
				const int32_t *isrc = (const int32_t *)
					(inner.mmap_base + inner.cols[ikc].mmap_offset);
				const int32_t *osrc = (const int32_t *)
					(outer.mmap_base + outer.cols[okc].mmap_offset);
				//Gather keys into contiguous buffers
				ikeys32.resize(ni);
				okeys32.resize(no);
				for (int i = 0; i < ni; i++) ikeys32[i] = isrc[inner_indices[i]];
				for (int o = 0; o < no; o++) okeys32[o] = osrc[outer_indices[o]];
				// Check if all keys in bucket are identical
				bool all_same = true;
				for (int i = 1; i < ni && all_same; i++)
					all_same = (ikeys32[i] == ikeys32[0]);
				for (int o = 0; o < no && all_same; o++)
					all_same = (okeys32[o] == ikeys32[0]);
				if (all_same)
				{
					size_t cross = (size_t)ni * (size_t)no;
					size_t base = out_rows.size();
					out_rows.resize(base + cross);
					inn_rows.resize(base + cross);
					for (int o = 0; o < no; o++)
					{
						uint32_t orow = outer_indices[o];
						size_t off = base + (size_t)o * ni;
						for (int i = 0; i < ni; i++)
						{
							out_rows[off + i] = orow;
							inn_rows[off + i] = inner_indices[i];
						}
					}
				}
				else
				{
					for (int o = 0; o < no; o++)
					{
						int32_t ok = okeys32[o];
						uint32_t orow = outer_indices[o];
						for (int i = 0; i < ni; i++)
						{
							if (ikeys32[i] == ok)
							{
								out_rows.push_back(orow);
								inn_rows.push_back(inner_indices[i]);
							}
						}
					}
				}
			}
			// Single INT64 key fast path
			else if (nkeys == 1 &&
					 inner.cols[inner.inner_key_cols[0]].type == arrow::Type::INT64)
			{
				int ikc = inner.inner_key_cols[0];
				int okc = outer.inner_key_cols[0];
				const int64_t *isrc = (const int64_t *)
					(inner.mmap_base + inner.cols[ikc].mmap_offset);
				const int64_t *osrc = (const int64_t *)
					(outer.mmap_base + outer.cols[okc].mmap_offset);

				ikeys64.resize(ni);
				okeys64.resize(no);
				for (int i = 0; i < ni; i++) ikeys64[i] = isrc[inner_indices[i]];
				for (int o = 0; o < no; o++) okeys64[o] = osrc[outer_indices[o]];

				for (int o = 0; o < no; o++)
				{
					int64_t ok = okeys64[o];
					uint32_t orow = outer_indices[o];
					for (int i = 0; i < ni; i++)
					{
						if (ikeys64[i] == ok)
						{
							out_rows.push_back(orow);
							inn_rows.push_back(inner_indices[i]);
						}
					}
				}
			}
			else
			{
				for (int o = 0; o < no; o++)
				{
					uint32_t orow = outer_indices[o];
					for (int i = 0; i < ni; i++)
					{
						bool match = true;
						for (int k = 0; k < nkeys && match; k++)
							match = JoinIndex::values_equal(
								inner, cpp->inner_key_cols[k], inner_indices[i],
								outer, cpp->outer_key_cols[k], orow);
						if (match)
						{
							out_rows.push_back(orow);
							inn_rows.push_back(inner_indices[i]);
						}
					}
				}
			}
			if ((int64_t)out_rows.size() >= MATCH_BATCH_SIZE)
				break;
		}
		if (out_rows.empty())
		{
			ExecClearTuple(slot);
			return slot;
		}
		int64_t total = out_rows.size();
		int outer_ncols = (int)outer.inner_schema->num_fields();
		int inner_ncols = (int)inner.inner_schema->num_fields();

		/* Optimization: column pruning — emit null arrays for unneeded columns */
		auto make_null_array = [total](const std::shared_ptr<arrow::DataType> &type)
			-> std::shared_ptr<arrow::Array> {
			return *arrow::MakeArrayOfNull(type, total);
		};
		std::vector<std::shared_ptr<arrow::Array>> columns;
		columns.reserve(outer_ncols + inner_ncols);
		for (int c = 0; c < outer_ncols; c++)
		{
			if (prune && !bms_is_member(c, outer_need))
				columns.push_back(make_null_array(outer.inner_schema->field(c)->type()));
			else
				columns.push_back(outer.gather(c, out_rows.data(), total));
		}
		for (int c = 0; c < inner_ncols; c++)
		{
			if (prune && !bms_is_member(c, inner_need))
				columns.push_back(make_null_array(inner.inner_schema->field(c)->type()));
			else
				columns.push_back(inner.gather(c, inn_rows.data(), total));
		}
		auto result = arrow::RecordBatch::Make(cpp->out_schema, total, columns);
		if (cpp->has_join_filter)
		{
			if (!cpp->filter_bound)
			{
				auto bound = cpp->join_filter.Bind(*result->schema());
				if (bound.ok())
				{
					cpp->bound_filter = bound.ValueUnsafe();
					cpp->filter_bound = true;
				}
			}
			auto mask = cp::ExecuteScalarExpression(cpp->bound_filter, *result->schema(), arrow::Datum(result));
			if (mask.ok()) {
				auto filtered = cp::Filter(result, mask.ValueUnsafe());
				if (filtered.ok())
					result = filtered.ValueUnsafe().record_batch();
			}
		}
		if (result->num_rows() == 0)
			continue;
		cpp->current_output = result;
		ExecStoreArrowTuple(slot, &cpp->current_output, 0);
		return slot;
	}
}

/* ----------------------------------------------------------------
 * Shared helpers for Begin / ReScan / End / Explain
 * ---------------------------------------------------------------- */

static void
HashJoinParsePrivate(HashJoinCppStateBase *cpp, CustomScan *cscan)
{
	ListCell *lc;

	char *filter_str = strVal(linitial(cscan->custom_private));
	int outer_natts = intVal(lsecond(cscan->custom_private));
	cpp->outer_natts = outer_natts;

	if (filter_str[0] != '\0')
	{
		List *quals = (List *) stringToNode(filter_str);
		cp::Expression filter;
		if (pg_join_quals_to_arrow(quals, outer_natts, &filter))
		{
			cpp->join_filter = filter;
			cpp->has_join_filter = true;
		}
	}

	List *outer_keys = (List *) lthird(cscan->custom_private);
	List *inner_keys = (List *) lfourth(cscan->custom_private);

	foreach(lc, outer_keys)
		cpp->outer_key_cols.push_back(intVal(lfirst(lc)));

	foreach(lc, inner_keys)
		cpp->inner_key_cols.push_back(intVal(lfirst(lc)));

	if (list_length(cscan->custom_private) >= 6)
	{
		List *needed_outer = (List *) list_nth(cscan->custom_private, 4);
		List *needed_inner = (List *) list_nth(cscan->custom_private, 5);

		foreach(lc, needed_outer)
		{
			int v = intVal(lfirst(lc));
			if (v >= 0)
				cpp->inner.needed_outer_cols.push_back(v);
		}
		foreach(lc, needed_inner)
		{
			int v = intVal(lfirst(lc));
			if (v >= 0)
				cpp->inner.needed_inner_cols.push_back(v);
		}
		cpp->inner.prune_active = (needed_outer != NIL || needed_inner != NIL);
	}
}

static void
HashJoinReScan(HashJoinScanStateBase *state, CustomScanState *node)
{
	auto *cpp = state->cpp;

	cpp->phase = JoinPhase::BUILD_OUTER;
	cpp->match_bucket = 0;
	cpp->filter_bound = false;
	cpp->match_inited = false;
	if (cpp->outer_need_bms) { bms_free(cpp->outer_need_bms); cpp->outer_need_bms = nullptr; }
	if (cpp->inner_need_bms) { bms_free(cpp->inner_need_bms); cpp->inner_need_bms = nullptr; }

	PlanState *outer_ps = (PlanState *) linitial(node->custom_ps);
	ExecReScan(outer_ps);
}

static void
HashJoinEnd(HashJoinScanStateBase *state, CustomScanState *node)
{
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
HashJoinExplain(HashJoinScanStateBase *state, ExplainState *es,
				const char *join_label)
{
	if (state->cpp)
	{
		if (!state->cpp->outer_key_cols.empty())
			ExplainPropertyText(join_label, "true", es);
		if (state->cpp->has_join_filter)
			ExplainPropertyText("Vectorized Join Filter", "true", es);
	}
	if (es->analyze)
	{
		ExplainPropertyFloat("Self Time", "ms",
			INSTR_TIME_GET_MILLISEC(state->self_time), 3, es);
		ExplainPropertyFloat("Build Time", "ms",
			INSTR_TIME_GET_MILLISEC(state->build_time), 3, es);
	}
}

/* ----------------------------------------------------------------
 * BUILD OUTER — shared by both operators (always Arrow batches)
 * ---------------------------------------------------------------- */

static TupleTableSlot *
HashJoinBuildOuterAndMatch(HashJoinScanStateBase *state, CustomScanState *node,
						   instr_time &start)
{
	auto *cpp = state->cpp;
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;
	PlanState *outer_ps = (PlanState *) linitial(node->custom_ps);
	instr_time end;

	if (cpp->phase == JoinPhase::BUILD_OUTER)
	{
		if (cpp->inner.inner_rows == 0)
		{
			INSTR_TIME_SET_CURRENT(end);
			INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
			ExecClearTuple(slot);
			return slot;
		}

		CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
		Plan *outer_plan = (Plan *) linitial(cscan->custom_plans);
		cpp->outer.prepare(outer_plan->plan_rows,
			cpp->outer_key_cols, cpp->inner_key_cols,
			cpp->inner.num_buckets);

		std::vector<bool> outer_col_mask;
		bool use_outer_mask = false;
		if (cpp->inner.prune_active)
			use_outer_mask = true;

		for (;;)
		{
			INSTR_TIME_SET_CURRENT(end);
			INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
			INSTR_TIME_ACCUM_DIFF(state->build_time, end, start);
			TupleTableSlot *outer_slot = ExecProcNode(outer_ps);
			INSTR_TIME_SET_CURRENT(start);

			if (TupIsNull(outer_slot))
				break;

			ArrowSlotContext *ctx = GetArrowContext(outer_slot);
			if (!ctx->batch || ctx->batch->num_rows() == 0)
				continue;

			if (use_outer_mask && outer_col_mask.empty())
			{
				int nc = ctx->batch->num_columns();
				outer_col_mask.resize(nc, false);
				for (int kc : cpp->outer_key_cols)
					if (kc >= 0 && kc < nc) outer_col_mask[kc] = true;
				for (int c : cpp->inner.needed_outer_cols)
					if (c >= 0 && c < nc) outer_col_mask[c] = true;
			}

			cpp->outer.ingest_batch(ctx->batch, cpp->outer_key_cols,
				use_outer_mask ? &outer_col_mask : nullptr);
		}

		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->build_time, end, start);
		INSTR_TIME_SET_CURRENT(start);
		cpp->match_bucket = 0;
		cpp->phase = JoinPhase::MATCH;
	}

	/* Step 3: ITERATE BUCKETS */
	TupleTableSlot *result = HashJoinMatchPhase(state, slot, start);
	INSTR_TIME_SET_CURRENT(end);
	INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
	return result;
}

/* ================================================================
 * VectorHashJoin — both children are Arrow sources
 * ================================================================ */

static Node *
VecHashJoinCreateCustomScanState(CustomScan *cscan)
{
	HashJoinScanStateBase *state = (HashJoinScanStateBase *)
		newNode(sizeof(HashJoinScanStateBase), T_CustomScanState);

	state->css.flags = cscan->flags;
	state->css.slotOps = &TTSOpsArrowTuple;
	state->css.methods = &vechashjoin_exec_methods;
	state->cpp = nullptr;

	return (Node *) &state->css;
}

static void
VecHashJoinBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	HashJoinScanStateBase *state = (HashJoinScanStateBase *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;

	ListCell *lc;
	foreach(lc, cscan->custom_plans)
	{
		Plan *child_plan = (Plan *) lfirst(lc);
		PlanState *child_ps = ExecInitNode(child_plan, estate, eflags);
		node->custom_ps = lappend(node->custom_ps, child_ps);
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	state->cpp = new HashJoinCppStateBase();
	HashJoinParsePrivate(state->cpp, cscan);

	Plan *inner_plan = (Plan *) lsecond(cscan->custom_plans);
	state->cpp->inner.prepare(inner_plan->plan_rows,
		state->cpp->inner_key_cols, state->cpp->outer_key_cols);
}

static TupleTableSlot *
VecHashJoinExecCustomScan(CustomScanState *node)
{
	HashJoinScanStateBase *state = (HashJoinScanStateBase *) node;
	auto *cpp = state->cpp;
	PlanState *inner_ps = (PlanState *) lsecond(node->custom_ps);
	instr_time start, end;

	INSTR_TIME_SET_CURRENT(start);

	/* BUILD_INNER: ingest all inner Arrow batches into the hash table. */
	if (cpp->phase == JoinPhase::BUILD_INNER)
	{
		std::vector<bool> inner_col_mask;
		bool use_inner_mask = false;

		for (;;)
		{
			TupleTableSlot *slot = ExecProcNode(inner_ps);
			if (TupIsNull(slot))
				break;
			ArrowSlotContext *ctx = GetArrowContext(slot);
			if (!ctx->batch || ctx->batch->num_rows() == 0)
				continue;

			if (cpp->inner.prune_active && inner_col_mask.empty())
			{
				int nc = ctx->batch->num_columns();
				inner_col_mask.resize(nc, false);
				for (int kc : cpp->inner_key_cols)
					if (kc >= 0 && kc < nc) inner_col_mask[kc] = true;
				for (int c : cpp->inner.needed_inner_cols)
					if (c >= 0 && c < nc) inner_col_mask[c] = true;
				use_inner_mask = true;
			}

			cpp->inner.ingest_batch(ctx->batch, cpp->inner_key_cols,
				use_inner_mask ? &inner_col_mask : nullptr);
		}
		cpp->inner.rehash();
		cpp->phase = JoinPhase::BUILD_OUTER;
	}
	return HashJoinBuildOuterAndMatch(state, node, start);
}

static void
VecHashJoinReScanCustomScan(CustomScanState *node)
{
	HashJoinReScan((HashJoinScanStateBase *) node, node);
}

static void
VecHashJoinEndCustomScan(CustomScanState *node)
{
	HashJoinEnd((HashJoinScanStateBase *) node, node);
}

static void
VecHashJoinExplainCustomScan(CustomScanState *node, List *ancestors,
							  ExplainState *es)
{
	HashJoinExplain((HashJoinScanStateBase *) node, es, "Vectorized Hash Join");
}

const CustomExecMethods vechashjoin_exec_methods = {
	.CustomName				= "VectorHashJoin",
	.BeginCustomScan		= VecHashJoinBeginCustomScan,
	.ExecCustomScan			= VecHashJoinExecCustomScan,
	.EndCustomScan			= VecHashJoinEndCustomScan,
	.ReScanCustomScan		= VecHashJoinReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= VecHashJoinExplainCustomScan,
};

const CustomScanMethods vechashjoin_cscan_methods = {
	.CustomName				= "VectorHashJoin",
	.CreateCustomScanState	= VecHashJoinCreateCustomScanState,
};

/* ================================================================
 * MixedVectorizedHashJoin — outer=Arrow, inner=PG tuples
 * ================================================================ */

struct MixedHashJoinCppState : public HashJoinCppStateBase
{
	int inner_pg_max_attno;
	MixedHashJoinCppState() : inner_pg_max_attno(0) {}
};

static Node *
MixedHashJoinCreateCustomScanState(CustomScan *cscan)
{
	HashJoinScanStateBase *state = (HashJoinScanStateBase *)
		newNode(sizeof(HashJoinScanStateBase), T_CustomScanState);

	state->css.flags = cscan->flags;
	state->css.slotOps = &TTSOpsArrowTuple;
	state->css.methods = &mixedhashjoin_exec_methods;
	state->cpp = nullptr;

	return (Node *) &state->css;
}

static void
MixedHashJoinBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	HashJoinScanStateBase *state = (HashJoinScanStateBase *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;

	ListCell *lc;
	foreach(lc, cscan->custom_plans)
	{
		Plan *child_plan = (Plan *) lfirst(lc);
		PlanState *child_ps = ExecInitNode(child_plan, estate, eflags);
		node->custom_ps = lappend(node->custom_ps, child_ps);
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	auto *cpp = new MixedHashJoinCppState();
	state->cpp = cpp;
	HashJoinParsePrivate(cpp, cscan);

	/* Compute max attno to deform from PG tuples */
	int max_a = 0;
	for (int kc : cpp->inner_key_cols)
		if (kc + 1 > max_a) max_a = kc + 1;
	for (int c : cpp->inner.needed_inner_cols)
		if (c + 1 > max_a) max_a = c + 1;
	cpp->inner_pg_max_attno = max_a;

	Plan *inner_plan = (Plan *) lsecond(cscan->custom_plans);
	cpp->inner.prepare(inner_plan->plan_rows,
		cpp->inner_key_cols, cpp->outer_key_cols);
}

static TupleTableSlot *
MixedHashJoinExecCustomScan(CustomScanState *node)
{
	HashJoinScanStateBase *state = (HashJoinScanStateBase *) node;
	auto *cpp = static_cast<MixedHashJoinCppState *>(state->cpp);
	PlanState *inner_ps = (PlanState *) lsecond(node->custom_ps);
	instr_time start, end;

	INSTR_TIME_SET_CURRENT(start);

	/* BUILD_INNER: ingest all inner PG tuples into the hash table. */

	if (cpp->phase == JoinPhase::BUILD_INNER)
	{
		int nkeys = (int)cpp->inner.inner_key_cols.size();
		int *key_cols_ptr = cpp->inner_key_cols.data();
		std::vector<bool> inner_col_mask;
		bool use_mask = false;

		for (;;)
		{
			TupleTableSlot *child_slot = ExecProcNode(inner_ps);
			if (TupIsNull(child_slot)) break;
			if (!cpp->inner.inner_schema)
			{
				TupleDesc tupdesc = ExecGetResultType(inner_ps);
				cpp->inner.init_from_tupdesc(tupdesc);
				if (cpp->inner.prune_active)
				{
					int nc = tupdesc->natts;
					inner_col_mask.resize(nc, false);
					for (int kc : cpp->inner_key_cols)
						if (kc >= 0 && kc < nc) inner_col_mask[kc] = true;
					for (int c : cpp->inner.needed_inner_cols)
						if (c >= 0 && c < nc) inner_col_mask[c] = true;
					use_mask = true;
				}
			}
			slot_getsomeattrs(child_slot, cpp->inner_pg_max_attno);
			cpp->inner.ingest_pg_row(child_slot->tts_values, child_slot->tts_isnull,
				nkeys, key_cols_ptr, use_mask ? &inner_col_mask : nullptr);
		}
		cpp->inner.rehash();
		cpp->phase = JoinPhase::BUILD_OUTER;
	}
	return HashJoinBuildOuterAndMatch(state, node, start);
}

static void
MixedHashJoinReScanCustomScan(CustomScanState *node)
{
	HashJoinReScan((HashJoinScanStateBase *) node, node);
}

static void
MixedHashJoinEndCustomScan(CustomScanState *node)
{
	HashJoinEnd((HashJoinScanStateBase *) node, node);
}

static void
MixedHashJoinExplainCustomScan(CustomScanState *node, List *ancestors,
								ExplainState *es)
{
	HashJoinExplain((HashJoinScanStateBase *) node, es,
					"Mixed Vectorized Hash Join");
}

const CustomExecMethods mixedhashjoin_exec_methods = {
	.CustomName				= "MixedVectorizedHashJoin",
	.BeginCustomScan		= MixedHashJoinBeginCustomScan,
	.ExecCustomScan			= MixedHashJoinExecCustomScan,
	.EndCustomScan			= MixedHashJoinEndCustomScan,
	.ReScanCustomScan		= MixedHashJoinReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= MixedHashJoinExplainCustomScan,
};

const CustomScanMethods mixedhashjoin_cscan_methods = {
	.CustomName				= "MixedVectorizedHashJoin",
	.CreateCustomScanState	= MixedHashJoinCreateCustomScanState,
};