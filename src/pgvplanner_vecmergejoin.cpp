/*
 * pgvplanner_vecmergejoin.cpp — VectorMergeJoin CustomScan: vectorized merge join
 *
 * Uses mmap-backed columnar storage. Each incoming batch is sorted by key
 * columns then flushed column-by-column into mmap'd buffers (one per column).
 * During YIELD, an N-way merge of sorted runs feeds the join cursors.
 * Column-oriented layout ensures sequential access patterns for both writes
 * and reads.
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

#include <cstring>
#include <vector>
#include <queue>
#include <algorithm>
#include <sys/mman.h>

namespace cp = arrow::compute;

static constexpr int64_t BATCH_TARGET = 8192;

/* ----------------------------------------------------------------
 * String arena for variable-length data
 * ---------------------------------------------------------------- */

struct StringRef
{
	uint32_t offset;
	uint32_t length;
};

/* ----------------------------------------------------------------
 * Column storage: one contiguous mmap'd buffer per column
 * ---------------------------------------------------------------- */

struct ColStore
{
	arrow::Type::type type;
	size_t elem_size;	/* bytes per element (StringRef for strings) */
	char *data;			/* mmap'd storage */
	size_t cap;			/* capacity in bytes */

	ColStore() : type(arrow::Type::NA), elem_size(0), data(nullptr), cap(0) {}

	~ColStore()
	{
		if (data) munmap(data, cap);
	}

	void init(arrow::Type::type t)
	{
		type = t;
		switch (t)
		{
			case arrow::Type::BOOL:   elem_size = 1; break;
			case arrow::Type::INT16:  elem_size = 2; break;
			case arrow::Type::INT32:  elem_size = 4; break;
			case arrow::Type::INT64:  elem_size = 8; break;
			case arrow::Type::FLOAT:  elem_size = 4; break;
			case arrow::Type::DOUBLE: elem_size = 8; break;
			case arrow::Type::STRING: elem_size = sizeof(StringRef); break;
			default: elem_size = 8; break;
		}
		cap = 4096 * elem_size;
		data = (char *)mmap(nullptr, cap, PROT_READ | PROT_WRITE,
							MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (data == MAP_FAILED)
			ereport(ERROR, (errmsg("VectorMergeJoin: mmap col failed")));
	}

	void ensure_capacity(uint32_t row_count, uint32_t additional)
	{
		size_t needed = (size_t)(row_count + additional) * elem_size;
		if (needed <= cap) return;
		size_t new_cap = cap * 2;
		while (new_cap < needed) new_cap *= 2;
		data = (char *)mremap(data, cap, new_cap, MREMAP_MAYMOVE);
		if (data == (char *)MAP_FAILED)
			ereport(ERROR, (errmsg("VectorMergeJoin: mremap col failed")));
		cap = new_cap;
	}

	/* Read typed value at row index */
	inline const char *at(uint32_t idx) const
	{
		return data + (size_t)idx * elem_size;
	}
	inline char *at_mut(uint32_t idx)
	{
		return data + (size_t)idx * elem_size;
	}
};

/* ----------------------------------------------------------------
 * Sorted run info
 * ---------------------------------------------------------------- */

struct SortedRunInfo
{
	uint32_t start_row;
	uint32_t num_rows;
};

/* ----------------------------------------------------------------
 * MergeSide: columnar mmap'd storage for one join side
 * ---------------------------------------------------------------- */

struct MergeSide
{
	std::shared_ptr<arrow::Schema> schema;
	std::vector<ColStore> cols;
	std::vector<int> key_cols;
	int key_col_idx;	/* first key column index for fast comparison */

	/* String arena */
	char *arena;
	size_t arena_cap;
	size_t arena_used;

	uint32_t row_count;

	/* Sorted runs */
	std::vector<SortedRunInfo> runs;

	/* Merge heap */
	struct HeapEntry
	{
		int32_t key;
		int run_idx;
		bool operator>(const HeapEntry &o) const { return key > o.key; }
	};
	std::priority_queue<HeapEntry, std::vector<HeapEntry>, std::greater<HeapEntry>> heap;
	std::vector<uint32_t> run_cursors;

	MergeSide()
		: arena(nullptr), arena_cap(0), arena_used(0),
		  row_count(0), key_col_idx(0) {}

	~MergeSide()
	{
		if (arena) munmap(arena, arena_cap);
	}

	void init(const std::shared_ptr<arrow::Schema> &sch, const std::vector<int> &keys)
	{
		schema = sch;
		key_cols = keys;
		key_col_idx = keys[0];

		cols.resize(sch->num_fields());
		for (int i = 0; i < sch->num_fields(); i++)
			cols[i].init(sch->field(i)->type()->id());

		arena_cap = 4 * 1024 * 1024;
		arena = (char *)mmap(nullptr, arena_cap, PROT_READ | PROT_WRITE,
							 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (arena == MAP_FAILED)
			ereport(ERROR, (errmsg("VectorMergeJoin: mmap arena failed")));
	}

	void ensure_arena(size_t additional)
	{
		if (arena_used + additional <= arena_cap) return;
		size_t new_cap = arena_cap * 2;
		while (new_cap < arena_used + additional) new_cap *= 2;
		arena = (char *)mremap(arena, arena_cap, new_cap, MREMAP_MAYMOVE);
		if (arena == (char *)MAP_FAILED)
			ereport(ERROR, (errmsg("VectorMergeJoin: mremap arena failed")));
		arena_cap = new_cap;
	}

	/* Fast key access for int32 keys */
	inline int32_t key_int32(uint32_t idx) const
	{
		int32_t v;
		memcpy(&v, cols[key_col_idx].at(idx), 4);
		return v;
	}

	/* Flush a pre-sorted batch into columnar storage */
	void flush_sorted_batch(const std::shared_ptr<arrow::RecordBatch> &batch,
							const uint64_t *perm, int64_t nrows)
	{
		uint32_t run_start = row_count;

		for (int c = 0; c < (int)cols.size(); c++)
		{
			ColStore &cs = cols[c];
			cs.ensure_capacity(row_count, (uint32_t)nrows);
			auto col = batch->column(c);

			switch (cs.type)
			{
				case arrow::Type::BOOL:
				{
					auto arr = std::static_pointer_cast<arrow::BooleanArray>(col);
					for (int64_t i = 0; i < nrows; i++)
					{
						uint8_t v = arr->Value(perm[i]) ? 1 : 0;
						*cs.at_mut(row_count + i) = v;
					}
					break;
				}
				case arrow::Type::INT16:
				{
					const int16_t *src = std::static_pointer_cast<arrow::Int16Array>(col)->raw_values();
					int16_t *dst = (int16_t *)cs.at_mut(row_count);
					for (int64_t i = 0; i < nrows; i++)
						dst[i] = src[perm[i]];
					break;
				}
				case arrow::Type::INT32:
				{
					const int32_t *src = std::static_pointer_cast<arrow::Int32Array>(col)->raw_values();
					int32_t *dst = (int32_t *)cs.at_mut(row_count);
					for (int64_t i = 0; i < nrows; i++)
						dst[i] = src[perm[i]];
					break;
				}
				case arrow::Type::INT64:
				{
					const int64_t *src = std::static_pointer_cast<arrow::Int64Array>(col)->raw_values();
					int64_t *dst = (int64_t *)cs.at_mut(row_count);
					for (int64_t i = 0; i < nrows; i++)
						dst[i] = src[perm[i]];
					break;
				}
				case arrow::Type::FLOAT:
				{
					const float *src = std::static_pointer_cast<arrow::FloatArray>(col)->raw_values();
					float *dst = (float *)cs.at_mut(row_count);
					for (int64_t i = 0; i < nrows; i++)
						dst[i] = src[perm[i]];
					break;
				}
				case arrow::Type::DOUBLE:
				{
					const double *src = std::static_pointer_cast<arrow::DoubleArray>(col)->raw_values();
					double *dst = (double *)cs.at_mut(row_count);
					for (int64_t i = 0; i < nrows; i++)
						dst[i] = src[perm[i]];
					break;
				}
				case arrow::Type::STRING:
				{
					auto arr = std::static_pointer_cast<arrow::StringArray>(col);
					StringRef *dst = (StringRef *)cs.at_mut(row_count);
					for (int64_t i = 0; i < nrows; i++)
					{
						auto sv = arr->GetView(perm[i]);
						ensure_arena(sv.size());
						dst[i].offset = (uint32_t)arena_used;
						dst[i].length = (uint32_t)sv.size();
						memcpy(arena + arena_used, sv.data(), sv.size());
						arena_used += sv.size();
					}
					break;
				}
				default:
					break;
			}
		}

		row_count += (uint32_t)nrows;

		SortedRunInfo run;
		run.start_row = run_start;
		run.num_rows = (uint32_t)nrows;
		runs.push_back(run);
	}

	/* Sort batch and flush */
	void ingest_batch(const std::shared_ptr<arrow::RecordBatch> &batch)
	{
		int64_t nrows = batch->num_rows();
		if (nrows == 0) return;

		/* Sort by key column using std::sort (faster than Arrow SortIndices for int32) */
		const int32_t *raw_keys = std::static_pointer_cast<arrow::Int32Array>(
			batch->column(key_col_idx))->raw_values();

		std::vector<uint64_t> perm(nrows);
		for (int64_t i = 0; i < nrows; i++) perm[i] = i;
		std::sort(perm.begin(), perm.end(), [raw_keys](uint64_t a, uint64_t b) {
			return raw_keys[a] < raw_keys[b];
		});

		flush_sorted_batch(batch, perm.data(), nrows);
	}

	/* Initialize merge heap */
	void init_merge()
	{
		run_cursors.resize(runs.size());
		while (!heap.empty()) heap.pop();
		for (size_t i = 0; i < runs.size(); i++)
		{
			run_cursors[i] = 0;
			if (runs[i].num_rows > 0)
				heap.push({key_int32(runs[i].start_row), (int)i});
		}
	}

	bool exhausted() const { return heap.empty(); }
	int32_t peek_min_key() const { return heap.top().key; }

	void collect_key_group(int32_t key_val, std::vector<uint32_t> &out)
	{
		while (!heap.empty() && heap.top().key == key_val)
		{
			int ri = heap.top().run_idx;
			heap.pop();

			while (run_cursors[ri] < runs[ri].num_rows)
			{
				uint32_t row_idx = runs[ri].start_row + run_cursors[ri];
				if (key_int32(row_idx) != key_val)
					break;
				out.push_back(row_idx);
				run_cursors[ri]++;
			}

			if (run_cursors[ri] < runs[ri].num_rows)
			{
				uint32_t row_idx = runs[ri].start_row + run_cursors[ri];
				heap.push({key_int32(row_idx), ri});
			}
		}
	}

	/* Build Arrow array from indexed rows of one column */
	std::shared_ptr<arrow::Array>
	build_array(const uint32_t *indices, size_t count, int col_idx) const
	{
		const ColStore &cs = cols[col_idx];
		int64_t n = (int64_t)count;

		switch (cs.type)
		{
			case arrow::Type::BOOL:
			{
				arrow::BooleanBuilder b;
				(void)b.Reserve(n);
				for (size_t i = 0; i < count; i++)
				{
					uint8_t v;
					memcpy(&v, cs.at(indices[i]), 1);
					b.UnsafeAppend(v != 0);
				}
				return b.Finish().ValueUnsafe();
			}
			case arrow::Type::INT16:
			{
				arrow::Int16Builder b;
				(void)b.Reserve(n);
				const int16_t *base = (const int16_t *)cs.data;
				for (size_t i = 0; i < count; i++)
					b.UnsafeAppend(base[indices[i]]);
				return b.Finish().ValueUnsafe();
			}
			case arrow::Type::INT32:
			{
				arrow::Int32Builder b;
				(void)b.Reserve(n);
				const int32_t *base = (const int32_t *)cs.data;
				for (size_t i = 0; i < count; i++)
					b.UnsafeAppend(base[indices[i]]);
				return b.Finish().ValueUnsafe();
			}
			case arrow::Type::INT64:
			{
				arrow::Int64Builder b;
				(void)b.Reserve(n);
				const int64_t *base = (const int64_t *)cs.data;
				for (size_t i = 0; i < count; i++)
					b.UnsafeAppend(base[indices[i]]);
				return b.Finish().ValueUnsafe();
			}
			case arrow::Type::FLOAT:
			{
				arrow::FloatBuilder b;
				(void)b.Reserve(n);
				const float *base = (const float *)cs.data;
				for (size_t i = 0; i < count; i++)
					b.UnsafeAppend(base[indices[i]]);
				return b.Finish().ValueUnsafe();
			}
			case arrow::Type::DOUBLE:
			{
				arrow::DoubleBuilder b;
				(void)b.Reserve(n);
				const double *base = (const double *)cs.data;
				for (size_t i = 0; i < count; i++)
					b.UnsafeAppend(base[indices[i]]);
				return b.Finish().ValueUnsafe();
			}
			case arrow::Type::STRING:
			{
				arrow::StringBuilder b;
				(void)b.Reserve(n);
				const StringRef *base = (const StringRef *)cs.data;
				for (size_t i = 0; i < count; i++)
				{
					const StringRef &ref = base[indices[i]];
					(void)b.Append(arena + ref.offset, ref.length);
				}
				return b.Finish().ValueUnsafe();
			}
			default:
				return nullptr;
		}
	}
};

/* ----------------------------------------------------------------
 * Execution state
 * ---------------------------------------------------------------- */

enum class MergePhase { BUILD_INNER, BUILD_OUTER, YIELD };

struct VecMergeJoinCppState
{
	MergePhase phase;

	std::vector<int> outer_key_cols;
	std::vector<int> inner_key_cols;
	int outer_natts;

	MergeSide outer_side;
	MergeSide inner_side;

	cp::Expression join_filter;
	cp::Expression bound_filter;
	bool has_join_filter;
	bool filter_bound;

	std::shared_ptr<arrow::RecordBatch> current_output;

	VecMergeJoinCppState()
		: phase(MergePhase::BUILD_INNER), outer_natts(0),
		  join_filter(cp::literal(true)),
		  has_join_filter(false), filter_bound(false) {}
	~VecMergeJoinCppState() = default;
};

struct VecMergeJoinScanState
{
	CustomScanState css;
	VecMergeJoinCppState *cpp;
	instr_time self_time;
};

/* ----------------------------------------------------------------
 * Ingest: read all batches from child, sort each, flush to mmap
 * ---------------------------------------------------------------- */
static void
ingest_side(PlanState *child_ps, MergeSide &side,
			VecMergeJoinScanState *state, instr_time *start)
{
	instr_time end;

	for (;;)
	{
		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->self_time, end, *start);
		TupleTableSlot *slot = ExecProcNode(child_ps);
		INSTR_TIME_SET_CURRENT(*start);

		if (TupIsNull(slot))
			break;

		ArrowSlotContext *ctx = GetArrowContext(slot);
		if (!ctx->batch || ctx->batch->num_rows() == 0)
			continue;

		if (side.cols.empty())
			side.init(ctx->batch->schema(), side.key_cols);

		side.ingest_batch(ctx->batch);
	}
}

/* ----------------------------------------------------------------
 * CustomScan callbacks
 * ---------------------------------------------------------------- */

static Node *
VecMergeJoinCreateCustomScanState(CustomScan *cscan)
{
	VecMergeJoinScanState *state = (VecMergeJoinScanState *)
		newNode(sizeof(VecMergeJoinScanState), T_CustomScanState);

	state->css.flags = cscan->flags;
	state->css.slotOps = &TTSOpsArrowTuple;
	state->css.methods = &vecmergejoin_exec_methods;
	state->cpp = nullptr;

	return (Node *) &state->css;
}

static void
VecMergeJoinBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	VecMergeJoinScanState *state = (VecMergeJoinScanState *) node;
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

	state->cpp = new VecMergeJoinCppState();

	char *filter_str = strVal(linitial(cscan->custom_private));
	int outer_natts = intVal(lsecond(cscan->custom_private));
	state->cpp->outer_natts = outer_natts;

	if (filter_str[0] != '\0')
	{
		List *quals = (List *) stringToNode(filter_str);
		cp::Expression filter;
		if (pg_join_quals_to_arrow(quals, outer_natts, &filter))
		{
			state->cpp->join_filter = filter;
			state->cpp->has_join_filter = true;
		}
	}

	List *outer_keys = (List *) lthird(cscan->custom_private);
	List *inner_keys = (List *) lfourth(cscan->custom_private);

	foreach(lc, outer_keys)
	{
		state->cpp->outer_key_cols.push_back(intVal(lfirst(lc)));
		state->cpp->outer_side.key_cols.push_back(intVal(lfirst(lc)));
	}

	foreach(lc, inner_keys)
	{
		state->cpp->inner_key_cols.push_back(intVal(lfirst(lc)));
		state->cpp->inner_side.key_cols.push_back(intVal(lfirst(lc)));
	}
}

static TupleTableSlot *
VecMergeJoinExecCustomScan(CustomScanState *node)
{
	VecMergeJoinScanState *state = (VecMergeJoinScanState *) node;
	auto *cpp = state->cpp;
	PlanState *outer_ps = (PlanState *) linitial(node->custom_ps);
	PlanState *inner_ps = (PlanState *) lsecond(node->custom_ps);
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;
	instr_time start, end;

	INSTR_TIME_SET_CURRENT(start);

	if (cpp->phase == MergePhase::BUILD_INNER)
	{
		ingest_side(inner_ps, cpp->inner_side, state, &start);
		cpp->phase = MergePhase::BUILD_OUTER;
	}

	if (cpp->phase == MergePhase::BUILD_OUTER)
	{
		ingest_side(outer_ps, cpp->outer_side, state, &start);

		if (cpp->inner_side.row_count == 0 || cpp->outer_side.row_count == 0)
		{
			INSTR_TIME_SET_CURRENT(end);
			INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
			return NULL;
		}

		cpp->inner_side.init_merge();
		cpp->outer_side.init_merge();
		cpp->phase = MergePhase::YIELD;
	}

	/* YIELD phase */
	MergeSide &os = cpp->outer_side;
	MergeSide &is = cpp->inner_side;

	std::vector<uint32_t> out_outer, out_inner;
	int64_t accumulated = 0;

	while (!os.exhausted() && !is.exhausted())
	{
		int32_t ok = os.peek_min_key();
		int32_t ik = is.peek_min_key();

		if (ok < ik)
		{
			std::vector<uint32_t> tmp;
			os.collect_key_group(ok, tmp);
			continue;
		}
		if (ok > ik)
		{
			std::vector<uint32_t> tmp;
			is.collect_key_group(ik, tmp);
			continue;
		}

		std::vector<uint32_t> outer_group, inner_group;
		os.collect_key_group(ok, outer_group);
		is.collect_key_group(ok, inner_group);

		int64_t total = (int64_t)outer_group.size() * (int64_t)inner_group.size();
		out_outer.reserve(out_outer.size() + total);
		out_inner.reserve(out_inner.size() + total);

		for (uint32_t o : outer_group)
			for (uint32_t i : inner_group)
			{
				out_outer.push_back(o);
				out_inner.push_back(i);
			}

		accumulated += total;
		if (accumulated >= BATCH_TARGET)
			break;
	}

	if (accumulated == 0)
	{
		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
		return NULL;
	}

	/* Build result batch from columnar storage */
	int outer_ncols = (int)os.cols.size();
	int inner_ncols = (int)is.cols.size();
	std::vector<std::shared_ptr<arrow::Array>> columns;
	std::vector<std::shared_ptr<arrow::Field>> fields;
	columns.reserve(outer_ncols + inner_ncols);
	fields.reserve(outer_ncols + inner_ncols);

	for (int c = 0; c < outer_ncols; c++)
	{
		columns.push_back(os.build_array(out_outer.data(), out_outer.size(), c));
		fields.push_back(arrow::field("o" + std::to_string(c),
									  os.schema->field(c)->type()));
	}
	for (int c = 0; c < inner_ncols; c++)
	{
		columns.push_back(is.build_array(out_inner.data(), out_inner.size(), c));
		fields.push_back(arrow::field("i" + std::to_string(c),
									  is.schema->field(c)->type()));
	}

	auto schema = arrow::schema(fields);
	auto result = arrow::RecordBatch::Make(schema, accumulated, columns);

	/* Apply join filter if present */
	if (cpp->has_join_filter)
	{
		if (!cpp->filter_bound)
		{
			auto bound = cpp->join_filter.Bind(*result->schema());
			if (!bound.ok())
				ereport(ERROR, (errmsg("VectorMergeJoin: filter bind failed")));
			cpp->bound_filter = *bound;
			cpp->filter_bound = true;
		}

		auto exec_result = cp::ExecuteScalarExpression(
			cpp->bound_filter, *result->schema(), arrow::Datum(result));
		if (!exec_result.ok())
			ereport(ERROR, (errmsg("VectorMergeJoin: filter exec failed")));

		auto filtered = cp::Filter(result, exec_result.ValueUnsafe());
		if (!filtered.ok())
			ereport(ERROR, (errmsg("VectorMergeJoin: filter apply failed")));

		result = filtered.ValueUnsafe().record_batch();
	}

	if (!result || result->num_rows() == 0)
	{
		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
		return VecMergeJoinExecCustomScan(node);
	}

	cpp->current_output = result;
	ExecStoreArrowTuple(slot, &cpp->current_output, 0);

	INSTR_TIME_SET_CURRENT(end);
	INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
	return slot;
}

static void
VecMergeJoinReScanCustomScan(CustomScanState *node)
{
	VecMergeJoinScanState *state = (VecMergeJoinScanState *) node;
	auto *cpp = state->cpp;

	cpp->outer_side.init_merge();
	cpp->inner_side.init_merge();
	cpp->phase = MergePhase::YIELD;

	PlanState *outer_ps = (PlanState *) linitial(node->custom_ps);
	ExecReScan(outer_ps);
}

static void
VecMergeJoinEndCustomScan(CustomScanState *node)
{
	VecMergeJoinScanState *state = (VecMergeJoinScanState *) node;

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
VecMergeJoinExplainCustomScan(CustomScanState *node, List *ancestors,
							   ExplainState *es)
{
	VecMergeJoinScanState *state = (VecMergeJoinScanState *) node;
	if (state->cpp)
	{
		if (!state->cpp->outer_key_cols.empty())
			ExplainPropertyText("Vectorized Merge Join", "true", es);
		if (state->cpp->has_join_filter)
			ExplainPropertyText("Vectorized Join Filter", "true", es);
	}
	if (es->analyze)
		ExplainPropertyFloat("Self Time", "ms",
			INSTR_TIME_GET_MILLISEC(state->self_time), 3, es);
}

const CustomExecMethods vecmergejoin_exec_methods = {
	.CustomName				= "VectorMergeJoin",
	.BeginCustomScan		= VecMergeJoinBeginCustomScan,
	.ExecCustomScan			= VecMergeJoinExecCustomScan,
	.EndCustomScan			= VecMergeJoinEndCustomScan,
	.ReScanCustomScan		= VecMergeJoinReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= VecMergeJoinExplainCustomScan,
};

const CustomScanMethods vecmergejoin_cscan_methods = {
	.CustomName				= "VectorMergeJoin",
	.CreateCustomScanState	= VecMergeJoinCreateCustomScanState,
};
