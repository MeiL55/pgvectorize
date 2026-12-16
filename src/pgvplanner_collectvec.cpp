/*
 * pgvplanner_collectvec.cpp — CollectVectorize CustomScan:
 * reads PG tuples from a standard plan node and converts them into
 * Arrow RecordBatches (the inverse of Devec).
 *
 * Fixed-width columns use direct buffer construction (bypassing Arrow
 * builders) for maximum throughput.
 */
extern "C" {
#include "postgres.h"
#include "executor/executor.h"
#include "nodes/extensible.h"
#include "catalog/pg_type.h"
#include "commands/explain_format.h"
#include "portability/instr_time.h"
#include "utils/builtins.h"
}

#include <pgvplanner.hpp>
#include <pgvarrowtts.h>
#include <pgvarrowtts_impl.hpp>
#include <pgvparquet_typemap.hpp>

#include <pgvcompat.h>
#include <arrow/api.h>
#include <pgvcompat_restore.h>

#include <cstring>
#include <vector>
#include <memory>

static const int COLLECTVEC_BATCH_SIZE = 65536;

/* ----------------------------------------------------------------
 * Direct buffer helpers for fixed-width types
 * ---------------------------------------------------------------- */
static inline void
set_validity_bit(uint8_t *bits, int64_t i)
{
	bits[i >> 3] |= static_cast<uint8_t>(1 << (i & 7));
}

typedef void (*DatumStoreFn)(uint8_t *buf, int row, Datum val);

static inline void store_i16(uint8_t *buf, int row, Datum val)
{ reinterpret_cast<int16_t*>(buf)[row] = DatumGetInt16(val); }

static inline void store_i32(uint8_t *buf, int row, Datum val)
{ reinterpret_cast<int32_t*>(buf)[row] = DatumGetInt32(val); }

static inline void store_i64(uint8_t *buf, int row, Datum val)
{ reinterpret_cast<int64_t*>(buf)[row] = DatumGetInt64(val); }

static inline void store_f32(uint8_t *buf, int row, Datum val)
{ reinterpret_cast<float*>(buf)[row] = DatumGetFloat4(val); }

static inline void store_f64(uint8_t *buf, int row, Datum val)
{ reinterpret_cast<double*>(buf)[row] = DatumGetFloat8(val); }

/* Column using direct buffer construction (fixed-width types) */
struct DirectCol
{
	int col_idx;              /* index into tts_values / RecordBatch column */
	int elem_size;            /* bytes per element */
	DatumStoreFn store;       /* typed store function */
	std::shared_ptr<arrow::DataType> arrow_type;
	std::vector<uint8_t> values;   /* batch_size * elem_size */
	std::vector<uint8_t> nulls;    /* (batch_size + 7) / 8, zero = null */
	int null_count;
};

/* Column using Arrow builder (variable-length types like TEXT) */
struct BuilderCol
{
	int col_idx;
	Oid typid;
	std::unique_ptr<arrow::ArrayBuilder> builder;
};

struct CollectVecCppState
{
	std::shared_ptr<arrow::Schema> schema;
	std::shared_ptr<arrow::RecordBatch> current_batch;
	int batch_size;
	int natts;
	bool child_exhausted;

	/* Projection pushdown */
	std::vector<bool> col_needed;
	int max_needed_attno;
	bool has_projection;

	/* Fast path: direct buffer columns (fixed-width) */
	std::vector<DirectCol> direct_cols;
	/* Slow path: builder columns (variable-length) */
	std::vector<BuilderCol> builder_cols;

	CollectVecCppState()
		: batch_size(COLLECTVEC_BATCH_SIZE), natts(0),
		  child_exhausted(false), max_needed_attno(0),
		  has_projection(false) {}
	~CollectVecCppState() = default;
};

struct CollectVecScanState
{
	CustomScanState css;	/* must be first */
	CollectVecCppState *cpp;
	instr_time self_time;
};

static Node *
CollectVecCreateCustomScanState(CustomScan *cscan)
{
	CollectVecScanState *state = (CollectVecScanState *)
		newNode(sizeof(CollectVecScanState), T_CustomScanState);

	state->css.flags = cscan->flags;
	state->css.slotOps = &TTSOpsArrowTuple;
	state->css.methods = &collectvec_exec_methods;
	state->cpp = nullptr;

	return (Node *) &state->css;
}

static void
CollectVecBeginCustomScan(CustomScanState *node, EState *estate, int eflags)
{
	CollectVecScanState *state = (CollectVecScanState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;

	/* Initialize child plan (the standard PG node) */
	ListCell *lc;
	foreach(lc, cscan->custom_plans)
	{
		Plan *child_plan = (Plan *) lfirst(lc);
		PlanState *child_ps = ExecInitNode(child_plan, estate, eflags);
		node->custom_ps = lappend(node->custom_ps, child_ps);
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	state->cpp = new CollectVecCppState();

	/* Read projection pushdown info from custom_private */
	if (cscan->custom_private != NIL)
	{
		List *needed_list = (List *) linitial(cscan->custom_private);
		if (needed_list != NIL)
			state->cpp->has_projection = true;
	}

	/* Build Arrow schema from the child plan's targetlist */
	PlanState *child_ps = (PlanState *) linitial(node->custom_ps);
	TupleDesc tupdesc = ExecGetResultType(child_ps);
	int natts = tupdesc->natts;
	state->cpp->natts = natts;

	/* Initialize projection: mark which columns to materialize */
	state->cpp->col_needed.resize(natts, true);
	state->cpp->max_needed_attno = natts;
	if (state->cpp->has_projection)
	{
		List *needed_list = (List *) linitial(cscan->custom_private);
		std::fill(state->cpp->col_needed.begin(),
				  state->cpp->col_needed.end(), false);
		int max_attno = 0;
		ListCell *lc2;
		foreach(lc2, needed_list)
		{
			int col_idx = intVal(lfirst(lc2));
			if (col_idx >= 0 && col_idx < natts)
			{
				state->cpp->col_needed[col_idx] = true;
				if (col_idx + 1 > max_attno)
					max_attno = col_idx + 1;
			}
		}
		state->cpp->max_needed_attno = max_attno;
	}

	int bs = state->cpp->batch_size;
	std::vector<std::shared_ptr<arrow::Field>> fields;

	for (int i = 0; i < natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(tupdesc, i);
		auto arrow_type = PgOidToArrowType(attr->atttypid);
		fields.push_back(arrow::field(NameStr(attr->attname), arrow_type));

		if (!state->cpp->col_needed[i])
			continue;

		/* Try direct buffer path for fixed-width types */
		DatumStoreFn fn = nullptr;
		int elem_sz = 0;
		switch (attr->atttypid)
		{
			case INT2OID:   fn = store_i16; elem_sz = 2; break;
			case INT4OID:   fn = store_i32; elem_sz = 4; break;
			case INT8OID:   fn = store_i64; elem_sz = 8; break;
			case FLOAT4OID: fn = store_f32; elem_sz = 4; break;
			case FLOAT8OID: fn = store_f64; elem_sz = 8; break;
			default: break;
		}

		if (fn)
		{
			DirectCol dc;
			dc.col_idx = i;
			dc.elem_size = elem_sz;
			dc.store = fn;
			dc.arrow_type = arrow_type;
			dc.values.resize(bs * elem_sz);
			dc.nulls.resize((bs + 7) / 8, 0);
			dc.null_count = 0;
			state->cpp->direct_cols.push_back(std::move(dc));
		}
		else
		{
			/* Variable-length (TEXT) or BOOL — use Arrow builder */
			BuilderCol bc;
			bc.col_idx = i;
			bc.typid = attr->atttypid;
			auto s = arrow::MakeBuilder(arrow::default_memory_pool(),
										arrow_type, &bc.builder);
			if (!s.ok())
				ereport(ERROR, (errmsg("CollectVectorize: MakeBuilder failed: %s",
									   s.ToString().c_str())));
			state->cpp->builder_cols.push_back(std::move(bc));
		}
	}
	state->cpp->schema = arrow::schema(fields);
}

static TupleTableSlot *
CollectVecExecCustomScan(CustomScanState *node)
{
	CollectVecScanState *state = (CollectVecScanState *) node;
	PlanState *child_ps = (PlanState *) linitial(node->custom_ps);
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;
	auto cpp = state->cpp;
	instr_time start, end;

	INSTR_TIME_SET_CURRENT(start);

	if (cpp->child_exhausted)
	{
		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
		return NULL;
	}

	/* Reset direct-col null bitmaps */
	for (auto &dc : cpp->direct_cols)
	{
		memset(dc.nulls.data(), 0, dc.nulls.size());
		dc.null_count = 0;
	}

	/* Reset builder cols */
	for (auto &bc : cpp->builder_cols)
	{
		bc.builder->Reset();
		auto s = bc.builder->Reserve(cpp->batch_size);
		(void)s;
	}

	int rows_collected = 0;
	int max_attno = cpp->max_needed_attno;

	/* Accumulate tuples from child — no per-row timing to avoid
	 * 2M clock_gettime syscalls per 1M rows */
	while (rows_collected < cpp->batch_size)
	{
		TupleTableSlot *child_slot = ExecProcNode(child_ps);

		if (TupIsNull(child_slot))
		{
			cpp->child_exhausted = true;
			break;
		}

		/* Deform only up to the highest needed attribute */
		slot_getsomeattrs(child_slot, max_attno);

		/* Direct buffer columns (fast path) */
		for (auto &dc : cpp->direct_cols)
		{
			if (child_slot->tts_isnull[dc.col_idx])
			{
				dc.null_count++;
			}
			else
			{
				set_validity_bit(dc.nulls.data(), rows_collected);
				dc.store(dc.values.data(), rows_collected,
						 child_slot->tts_values[dc.col_idx]);
			}
		}

		/* Builder columns (variable-length fallback) */
		for (auto &bc : cpp->builder_cols)
		{
			Datum val = child_slot->tts_values[bc.col_idx];
			bool isnull = child_slot->tts_isnull[bc.col_idx];

			if (isnull)
			{
				(void)bc.builder->AppendNull();
			}
			else
			{
				switch (bc.typid)
				{
					case BOOLOID:
						(void)static_cast<arrow::BooleanBuilder *>(bc.builder.get())
							->Append(DatumGetBool(val));
						break;
					case TEXTOID:
					{
						text *t = DatumGetTextPP(val);
						(void)static_cast<arrow::StringBuilder *>(bc.builder.get())
							->Append(VARDATA_ANY(t), VARSIZE_ANY_EXHDR(t));
						break;
					}
					default:
						ereport(ERROR, (errmsg("CollectVectorize: "
							"unsupported builder type OID %u", bc.typid)));
				}
			}
		}

		rows_collected++;
	}

	if (rows_collected == 0)
	{
		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
		return NULL;
	}

	/* Build arrays */
	std::vector<std::shared_ptr<arrow::Array>> arrays(cpp->natts);

	/* Direct columns → construct arrays from raw buffers (zero-copy) */
	for (auto &dc : cpp->direct_cols)
	{
		auto null_buf = std::make_shared<arrow::Buffer>(
			dc.nulls.data(), (rows_collected + 7) / 8);
		auto val_buf = std::make_shared<arrow::Buffer>(
			dc.values.data(), rows_collected * dc.elem_size);

		auto arr_data = arrow::ArrayData::Make(
			dc.arrow_type, rows_collected,
			{std::move(null_buf), std::move(val_buf)},
			dc.null_count);
		arrays[dc.col_idx] = arrow::MakeArray(arr_data);
	}

	/* Builder columns → Finish */
	for (auto &bc : cpp->builder_cols)
	{
		auto result = bc.builder->Finish();
		if (!result.ok())
			ereport(ERROR, (errmsg("CollectVectorize: Finish failed: %s",
								   result.status().ToString().c_str())));
		arrays[bc.col_idx] = result.ValueUnsafe();
	}

	/* Unneeded columns → null arrays */
	for (int i = 0; i < cpp->natts; i++)
	{
		if (!arrays[i])
			arrays[i] = *arrow::MakeArrayOfNull(
				cpp->schema->field(i)->type(), rows_collected);
	}

	cpp->current_batch = arrow::RecordBatch::Make(
		cpp->schema, rows_collected, arrays);

	ExecStoreArrowTuple(slot, &cpp->current_batch, 0);

	INSTR_TIME_SET_CURRENT(end);
	INSTR_TIME_ACCUM_DIFF(state->self_time, end, start);
	return slot;
}

static void
CollectVecReScanCustomScan(CustomScanState *node)
{
	CollectVecScanState *state = (CollectVecScanState *) node;

	PlanState *child_ps = (PlanState *) linitial(node->custom_ps);
	ExecReScan(child_ps);

	if (state->cpp)
	{
		for (auto &dc : state->cpp->direct_cols)
		{
			memset(dc.nulls.data(), 0, dc.nulls.size());
			dc.null_count = 0;
		}
		for (auto &bc : state->cpp->builder_cols)
			bc.builder->Reset();
		state->cpp->child_exhausted = false;
	}
}

static void
CollectVecEndCustomScan(CustomScanState *node)
{
	CollectVecScanState *state = (CollectVecScanState *) node;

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
CollectVecExplainCustomScan(CustomScanState *node, List *ancestors,
							ExplainState *es)
{
	CollectVecScanState *state = (CollectVecScanState *) node;
	char buf[64];
	snprintf(buf, sizeof(buf), "%d", COLLECTVEC_BATCH_SIZE);
	ExplainPropertyText("Batch Size", buf, es);
	if (es->analyze)
		ExplainPropertyFloat("Self Time", "ms",
			INSTR_TIME_GET_MILLISEC(state->self_time), 3, es);
}

const CustomExecMethods collectvec_exec_methods = {
	.CustomName				= "CollectVectorize",
	.BeginCustomScan		= CollectVecBeginCustomScan,
	.ExecCustomScan			= CollectVecExecCustomScan,
	.EndCustomScan			= CollectVecEndCustomScan,
	.ReScanCustomScan		= CollectVecReScanCustomScan,
	.MarkPosCustomScan		= NULL,
	.RestrPosCustomScan		= NULL,
	.EstimateDSMCustomScan	= NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan		= NULL,
	.ExplainCustomScan		= CollectVecExplainCustomScan,
};

const CustomScanMethods collectvec_cscan_methods = {
	.CustomName				= "CollectVectorize",
	.CreateCustomScanState	= CollectVecCreateCustomScanState,
};
