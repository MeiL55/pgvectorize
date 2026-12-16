/*
 * pgvplanner_joinindex.hpp — shared hash table (JoinIndex) used by both
 * VectorHashJoin and MixedVectorizedHashJoin.
 */
#pragma once

extern "C" {
#include "postgres.h"
#include "catalog/pg_type.h"
#include "utils/builtins.h"
}

#include <pgvparquet_typemap.hpp>

#include <pgvcompat.h>
#include <arrow/api.h>
#include <arrow/compute/api.h>
#include <arrow/compute/api_vector.h>
#include <pgvcompat_restore.h>

#include <cstring>
#include <vector>
#include <sys/mman.h>

namespace cp = arrow::compute;

/* ----------------------------------------------------------------
 * Hash helpers
 * ---------------------------------------------------------------- */
static inline uint64_t
hash_combine(uint64_t seed, uint64_t h)
{
	seed ^= h + 0x9e3779b9 + (seed << 6) + (seed >> 2);
	return seed;
}

static inline uint64_t
hash_int64(int64_t v) { return std::hash<int64_t>()(v); }

static inline uint64_t
hash_double(double v) { return std::hash<double>()(v); }

/* ----------------------------------------------------------------
 * Hash table: single mmap, written directly during ingestion.
 *
 * Layout: [ bucket_heads | entries | col0 | col1 | ... ]
 * String arenas: separate mmap per string column.
 * ---------------------------------------------------------------- */

struct StringRef
{
	uint32_t offset;
	uint32_t length;
};

static constexpr uint32_t INVALID_IDX = UINT32_MAX;

struct HashEntry
{
	uint32_t next;
	uint32_t store_idx;
};

struct ColInfo
{
	arrow::Type::type type;
	size_t elem_size;
	size_t mmap_offset;
};

struct JoinIndex
{
	std::shared_ptr<arrow::Schema> inner_schema;
	int64_t inner_rows;

	/* Main mmap: [ bucket_heads | entries | col0 | col1 | ... ] */
	char *mmap_base;
	size_t mmap_capacity;

	uint32_t *bucket_heads;
	HashEntry *entries;
	size_t num_buckets;
	size_t bucket_mask;
	size_t max_rows;

	/* Column metadata */
	std::vector<ColInfo> cols;
	int ncols;

	/* String arenas: separate mmap per string column */
	struct Arena {
		char *data;
		size_t size;
		size_t capacity;
	};
	std::vector<Arena> arenas;

	/* Key columns */
	std::vector<int> inner_key_cols;
	std::vector<int> outer_key_cols;

	/* Pruning */
	std::vector<int> needed_outer_cols;
	std::vector<int> needed_inner_cols;
	bool prune_active;

	/* Offsets for recomputing layout */
	size_t off_entries;

	JoinIndex()
		: inner_rows(0), mmap_base(nullptr), mmap_capacity(0),
		  bucket_heads(nullptr), entries(nullptr),
		  num_buckets(0), bucket_mask(0), max_rows(0), ncols(0),
		  prune_active(false), off_entries(0) {}

	~JoinIndex()
	{
		if (mmap_base)
			munmap(mmap_base, mmap_capacity);
		for (auto &a : arenas)
			if (a.data) munmap(a.data, a.capacity);
	}

	/* ---- Step 1: PREPARE ---- */
	void prepare(double estimated_rows,
				 const std::vector<int> &ik, const std::vector<int> &ok,
				 size_t forced_buckets = 0)
	{
		inner_key_cols = ik;
		outer_key_cols = ok;

		size_t est = (size_t)(estimated_rows > 16 ? estimated_rows : 1024);
		max_rows = est * 2;

		if (forced_buckets > 0)
			num_buckets = forced_buckets;
		else
		{
			num_buckets = 1;
			while (num_buckets < max_rows * 2)
				num_buckets <<= 1;
		}
		bucket_mask = num_buckets - 1;
	}

	/* Allocate mmap, called on first batch when schema is known */
	void alloc_mmap()
	{
		size_t off = 0;
		size_t sz_buckets = num_buckets * sizeof(uint32_t);
		off += sz_buckets;

		off_entries = off;
		off += max_rows * sizeof(HashEntry);

		for (int c = 0; c < ncols; c++)
		{
			off = (off + 7) & ~(size_t)7;
			cols[c].mmap_offset = off;
			off += max_rows * cols[c].elem_size;
		}

		mmap_capacity = off;
		mmap_base = (char *)mmap(nullptr, mmap_capacity,
			PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		bucket_heads = (uint32_t *)mmap_base;
		memset(bucket_heads, 0xFF, sz_buckets);
		entries = (HashEntry *)(mmap_base + off_entries);

		arenas.resize(ncols);
		for (int c = 0; c < ncols; c++)
		{
			if (cols[c].type == arrow::Type::STRING)
			{
				size_t arena_cap = max_rows * 32;
				arenas[c].data = (char *)mmap(nullptr, arena_cap,
					PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				arenas[c].size = 0;
				arenas[c].capacity = arena_cap;
			}
			else
				arenas[c] = {nullptr, 0, 0};
		}
	}

	/* Grow mmap when max_rows exceeded */
	void grow(size_t new_max_rows)
	{
		size_t old_max = max_rows;
		max_rows = new_max_rows;

		size_t off = 0;
		size_t sz_buckets = num_buckets * sizeof(uint32_t);
		off += sz_buckets;
		size_t new_off_entries = off;
		off += max_rows * sizeof(HashEntry);

		std::vector<size_t> new_col_offsets(ncols);
		for (int c = 0; c < ncols; c++)
		{
			off = (off + 7) & ~(size_t)7;
			new_col_offsets[c] = off;
			off += max_rows * cols[c].elem_size;
		}

		size_t new_cap = off;
		char *new_base = (char *)mmap(nullptr, new_cap,
			PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		memcpy(new_base, mmap_base, sz_buckets);
		memcpy(new_base + new_off_entries,
			   mmap_base + off_entries,
			   (size_t)inner_rows * sizeof(HashEntry));
		for (int c = 0; c < ncols; c++)
			memcpy(new_base + new_col_offsets[c],
				   mmap_base + cols[c].mmap_offset,
				   (size_t)inner_rows * cols[c].elem_size);

		munmap(mmap_base, mmap_capacity);
		mmap_base = new_base;
		mmap_capacity = new_cap;
		bucket_heads = (uint32_t *)new_base;
		off_entries = new_off_entries;
		entries = (HashEntry *)(new_base + off_entries);
		for (int c = 0; c < ncols; c++)
			cols[c].mmap_offset = new_col_offsets[c];
	}

	/* Rehash into more buckets after all rows are ingested */
	void rehash()
	{
		if (inner_rows == 0 || !mmap_base)
			return;

		/* Compute proper bucket count based on actual row count */
		size_t new_buckets = 1;
		while (new_buckets < (size_t)inner_rows * 2)
			new_buckets <<= 1;

		if (new_buckets <= num_buckets)
			return;

		/* Need to grow mmap to accommodate new bucket_heads */
		size_t old_sz_buckets = num_buckets * sizeof(uint32_t);
		size_t new_sz_buckets = new_buckets * sizeof(uint32_t);
		size_t delta = new_sz_buckets - old_sz_buckets;

		/* Allocate new mmap with larger bucket_heads */
		size_t new_off_entries = new_sz_buckets;
		size_t off = new_off_entries + max_rows * sizeof(HashEntry);

		std::vector<size_t> new_col_offsets(ncols);
		for (int c = 0; c < ncols; c++)
		{
			off = (off + 7) & ~(size_t)7;
			new_col_offsets[c] = off;
			off += max_rows * cols[c].elem_size;
		}

		size_t new_cap = off;
		char *new_base = (char *)mmap(nullptr, new_cap,
			PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		/* Copy entries and column data */
		memcpy(new_base + new_off_entries,
			   mmap_base + off_entries,
			   (size_t)inner_rows * sizeof(HashEntry));
		for (int c = 0; c < ncols; c++)
			memcpy(new_base + new_col_offsets[c],
				   mmap_base + cols[c].mmap_offset,
				   (size_t)inner_rows * cols[c].elem_size);

		munmap(mmap_base, mmap_capacity);
		mmap_base = new_base;
		mmap_capacity = new_cap;
		off_entries = new_off_entries;
		entries = (HashEntry *)(new_base + off_entries);
		for (int c = 0; c < ncols; c++)
			cols[c].mmap_offset = new_col_offsets[c];

		/* Update bucket count and rebuild bucket chains */
		num_buckets = new_buckets;
		bucket_mask = num_buckets - 1;
		bucket_heads = (uint32_t *)new_base;
		memset(bucket_heads, 0xFF, new_sz_buckets);

		for (int64_t r = 0; r < inner_rows; r++)
		{
			uint64_t h = 0;
			for (int kc : inner_key_cols)
				h = hash_combine(h, hash_value(kc, (uint32_t)r));
			uint32_t bucket = (uint32_t)(h & bucket_mask);
			entries[r].next = bucket_heads[bucket];
			entries[r].store_idx = (uint32_t)r;
			bucket_heads[bucket] = (uint32_t)r;
		}
	}

	void grow_arena(int col, size_t needed)
	{
		auto &a = arenas[col];
		size_t new_cap = a.capacity * 2;
		while (new_cap < needed) new_cap *= 2;
		char *new_data = (char *)mmap(nullptr, new_cap,
			PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		memcpy(new_data, a.data, a.size);
		munmap(a.data, a.capacity);
		a.data = new_data;
		a.capacity = new_cap;
	}

	/* ---- Init from PG TupleDesc (for direct PG tuple consumption) ---- */
	void init_from_tupdesc(TupleDesc tupdesc)
	{
		if (inner_schema)
			return; /* already initialized */

		ncols = tupdesc->natts;
		cols.resize(ncols);

		std::vector<std::shared_ptr<arrow::Field>> fields;
		for (int c = 0; c < ncols; c++)
		{
			Form_pg_attribute attr = TupleDescAttr(tupdesc, c);
			auto arrow_type = PgOidToArrowType(attr->atttypid);
			fields.push_back(arrow::field(NameStr(attr->attname), arrow_type));
			auto t = arrow_type->id();
			cols[c].type = t;
			switch (t)
			{
				case arrow::Type::BOOL:   cols[c].elem_size = 1; break;
				case arrow::Type::INT16:  cols[c].elem_size = 2; break;
				case arrow::Type::INT32:  cols[c].elem_size = 4; break;
				case arrow::Type::INT64:  cols[c].elem_size = 8; break;
				case arrow::Type::FLOAT:  cols[c].elem_size = 4; break;
				case arrow::Type::DOUBLE: cols[c].elem_size = 8; break;
				case arrow::Type::STRING: cols[c].elem_size = sizeof(StringRef); break;
				default: cols[c].elem_size = 8; break;
			}
		}
		inner_schema = arrow::schema(fields);
		alloc_mmap();
	}

	/* ---- Ingest a single PG tuple row directly into mmap ---- */
	inline void ingest_pg_row(Datum *values, bool *isnull, int nkeys,
							  const int *key_cols,
							  const std::vector<bool> *col_mask)
	{
		uint32_t row = (uint32_t)inner_rows;
		if (row >= max_rows)
			grow((size_t)row * 2 + 1);

		/* Store column values + compute hash in one pass */
		uint64_t h = 0;
		for (int ki = 0; ki < nkeys; ki++)
		{
			int kc = key_cols[ki];
			char *dst = mmap_base + cols[kc].mmap_offset
						+ (size_t)row * cols[kc].elem_size;

			if (isnull[kc])
			{
				memset(dst, 0, cols[kc].elem_size);
			}
			else
			{
				switch (cols[kc].type)
				{
					case arrow::Type::INT16:
					{
						int16_t v = DatumGetInt16(values[kc]);
						memcpy(dst, &v, 2);
						h = hash_combine(h, hash_int64(v));
						break;
					}
					case arrow::Type::INT32:
					{
						int32_t v = DatumGetInt32(values[kc]);
						memcpy(dst, &v, 4);
						h = hash_combine(h, hash_int64(v));
						break;
					}
					case arrow::Type::INT64:
					{
						int64_t v = DatumGetInt64(values[kc]);
						memcpy(dst, &v, 8);
						h = hash_combine(h, hash_int64(v));
						break;
					}
					case arrow::Type::FLOAT:
					{
						float v = DatumGetFloat4(values[kc]);
						memcpy(dst, &v, 4);
						h = hash_combine(h, hash_double(v));
						break;
					}
					case arrow::Type::DOUBLE:
					{
						double v = DatumGetFloat8(values[kc]);
						memcpy(dst, &v, 8);
						h = hash_combine(h, hash_double(v));
						break;
					}
					default:
						break;
				}
			}
		}

		/* Store non-key needed columns */
		{
			for (int c = 0; c < ncols; c++)
			{
				if (col_mask && !(*col_mask)[c])
					continue;
				/* Skip key columns (already stored above) */
				bool is_key = false;
				for (int ki = 0; ki < nkeys; ki++)
					if (key_cols[ki] == c) { is_key = true; break; }
				if (is_key)
					continue;

				char *dst = mmap_base + cols[c].mmap_offset
							+ (size_t)row * cols[c].elem_size;
				if (isnull[c])
				{
					memset(dst, 0, cols[c].elem_size);
					continue;
				}
				switch (cols[c].type)
				{
					case arrow::Type::BOOL:
						*dst = DatumGetBool(values[c]) ? 1 : 0; break;
					case arrow::Type::INT16:
					{
						int16_t v = DatumGetInt16(values[c]);
						memcpy(dst, &v, 2); break;
					}
					case arrow::Type::INT32:
					{
						int32_t v = DatumGetInt32(values[c]);
						memcpy(dst, &v, 4); break;
					}
					case arrow::Type::INT64:
					{
						int64_t v = DatumGetInt64(values[c]);
						memcpy(dst, &v, 8); break;
					}
					case arrow::Type::FLOAT:
					{
						float v = DatumGetFloat4(values[c]);
						memcpy(dst, &v, 4); break;
					}
					case arrow::Type::DOUBLE:
					{
						double v = DatumGetFloat8(values[c]);
						memcpy(dst, &v, 8); break;
					}
					case arrow::Type::STRING:
					{
						text *t = DatumGetTextPP(values[c]);
						const char *str = VARDATA_ANY(t);
						uint32_t len = VARSIZE_ANY_EXHDR(t);
						auto &arena = arenas[c];
						if (arena.size + len > arena.capacity)
							grow_arena(c, arena.size + len);
						StringRef ref = {(uint32_t)arena.size, len};
						memcpy(dst, &ref, sizeof(StringRef));
						memcpy(arena.data + arena.size, str, len);
						arena.size += len;
						break;
					}
					default: break;
				}
			}
		}

		/* Update bucket chain */
		uint32_t bucket = (uint32_t)(h & bucket_mask);
		entries[row] = {bucket_heads[bucket], row};
		bucket_heads[bucket] = row;
		inner_rows++;
	}

	/* ---- Step 2: INGEST BATCH (writes directly to mmap) ---- */
	void ingest_batch(const std::shared_ptr<arrow::RecordBatch> &batch,
					  const std::vector<int> &ik,
					  const std::vector<bool> *col_mask = nullptr)
	{
		int64_t nrows = batch->num_rows();
		if (nrows == 0)
			return;

		/* First batch: init schema and allocate mmap */
		if (!inner_schema)
		{
			inner_schema = batch->schema();
			ncols = inner_schema->num_fields();
			cols.resize(ncols);
			for (int c = 0; c < ncols; c++)
			{
				auto t = inner_schema->field(c)->type()->id();
				cols[c].type = t;
				switch (t)
				{
					case arrow::Type::BOOL:   cols[c].elem_size = 1; break;
					case arrow::Type::INT16:  cols[c].elem_size = 2; break;
					case arrow::Type::INT32:  cols[c].elem_size = 4; break;
					case arrow::Type::INT64:  cols[c].elem_size = 8; break;
					case arrow::Type::FLOAT:  cols[c].elem_size = 4; break;
					case arrow::Type::DOUBLE: cols[c].elem_size = 8; break;
					case arrow::Type::STRING: cols[c].elem_size = sizeof(StringRef); break;
					default: cols[c].elem_size = 8; break;
				}
			}
			alloc_mmap();
		}

		if ((size_t)(inner_rows + nrows) > max_rows)
			grow((size_t)(inner_rows + nrows) * 2);

		uint32_t base_row = (uint32_t)inner_rows;

		/* Write column data directly into mmap */
		for (int c = 0; c < ncols; c++)
		{
			if (col_mask && !(*col_mask)[c])
				continue;

			char *dst = mmap_base + cols[c].mmap_offset
						+ (size_t)base_row * cols[c].elem_size;
			auto col = batch->column(c);

			switch (cols[c].type)
			{
				case arrow::Type::BOOL:
				{
					auto arr = std::static_pointer_cast<arrow::BooleanArray>(col);
					for (int64_t i = 0; i < nrows; i++)
						dst[i] = arr->Value(i) ? 1 : 0;
					break;
				}
				case arrow::Type::INT16:
					memcpy(dst, std::static_pointer_cast<arrow::Int16Array>(col)->raw_values(), nrows * 2);
					break;
				case arrow::Type::INT32:
					memcpy(dst, std::static_pointer_cast<arrow::Int32Array>(col)->raw_values(), nrows * 4);
					break;
				case arrow::Type::INT64:
					memcpy(dst, std::static_pointer_cast<arrow::Int64Array>(col)->raw_values(), nrows * 8);
					break;
				case arrow::Type::FLOAT:
					memcpy(dst, std::static_pointer_cast<arrow::FloatArray>(col)->raw_values(), nrows * 4);
					break;
				case arrow::Type::DOUBLE:
					memcpy(dst, std::static_pointer_cast<arrow::DoubleArray>(col)->raw_values(), nrows * 8);
					break;
				case arrow::Type::STRING:
				{
					auto arr = std::static_pointer_cast<arrow::StringArray>(col);
					StringRef *refs = (StringRef *)dst;
					auto &arena = arenas[c];
					for (int64_t i = 0; i < nrows; i++)
					{
						auto sv = arr->GetView(i);
						if (arena.size + sv.size() > arena.capacity)
							grow_arena(c, arena.size + sv.size());
						refs[i].offset = (uint32_t)arena.size;
						refs[i].length = (uint32_t)sv.size();
						memcpy(arena.data + arena.size, sv.data(), sv.size());
						arena.size += sv.size();
					}
					break;
				}
				default:
					break;
			}
		}

		/* Write entries + hash directly into mmap */
		for (int64_t i = 0; i < nrows; i++)
		{
			uint32_t row = base_row + (uint32_t)i;
			uint64_t h = 0;
			for (int kc : ik)
				h = hash_combine(h, hash_value(kc, row));

			uint32_t bucket = (uint32_t)(h & bucket_mask);
			entries[row] = {bucket_heads[bucket], row};
			bucket_heads[bucket] = row;
		}

		inner_rows += nrows;
	}

	/* ---- Hash helpers (read from mmap) ---- */

	inline uint64_t hash_value(int col, uint32_t row) const
	{
		const char *ptr = mmap_base + cols[col].mmap_offset
						  + (size_t)row * cols[col].elem_size;
		switch (cols[col].type)
		{
			case arrow::Type::BOOL:
				return std::hash<bool>()(*ptr != 0);
			case arrow::Type::INT16:
			{
				int16_t v; memcpy(&v, ptr, 2);
				return hash_int64(v);
			}
			case arrow::Type::INT32:
			{
				int32_t v; memcpy(&v, ptr, 4);
				return hash_int64(v);
			}
			case arrow::Type::INT64:
			{
				int64_t v; memcpy(&v, ptr, 8);
				return hash_int64(v);
			}
			case arrow::Type::FLOAT:
			{
				float v; memcpy(&v, ptr, 4);
				return hash_double(v);
			}
			case arrow::Type::DOUBLE:
			{
				double v; memcpy(&v, ptr, 8);
				return hash_double(v);
			}
			case arrow::Type::STRING:
			{
				const StringRef *ref = (const StringRef *)ptr;
				return std::hash<std::string_view>()(
					std::string_view(arenas[col].data + ref->offset, ref->length));
			}
			default: return 0;
		}
	}

	static inline bool values_equal(
		const JoinIndex &a, int acol, uint32_t arow,
		const JoinIndex &b, int bcol, uint32_t brow)
	{
		const char *ap = a.mmap_base + a.cols[acol].mmap_offset
						 + (size_t)arow * a.cols[acol].elem_size;
		const char *bp = b.mmap_base + b.cols[bcol].mmap_offset
						 + (size_t)brow * b.cols[bcol].elem_size;

		if (a.cols[acol].type == b.cols[bcol].type)
		{
			switch (a.cols[acol].type)
			{
				case arrow::Type::INT32:
				case arrow::Type::FLOAT:
					return memcmp(ap, bp, 4) == 0;
				case arrow::Type::INT64:
				case arrow::Type::DOUBLE:
					return memcmp(ap, bp, 8) == 0;
				case arrow::Type::INT16:
					return memcmp(ap, bp, 2) == 0;
				case arrow::Type::BOOL:
					return *ap == *bp;
				case arrow::Type::STRING:
				{
					const StringRef *ar = (const StringRef *)ap;
					const StringRef *br = (const StringRef *)bp;
					if (ar->length != br->length) return false;
					return memcmp(a.arenas[acol].data + ar->offset,
								  b.arenas[bcol].data + br->offset, ar->length) == 0;
				}
				default: return false;
			}
		}

		/* Cross-type */
		auto to_int64 = [](const JoinIndex &idx, int c, const char *p) -> int64_t {
			switch (idx.cols[c].type) {
				case arrow::Type::INT16: { int16_t v; memcpy(&v, p, 2); return v; }
				case arrow::Type::INT32: { int32_t v; memcpy(&v, p, 4); return v; }
				case arrow::Type::INT64: { int64_t v; memcpy(&v, p, 8); return v; }
				case arrow::Type::BOOL:  return *p ? 1 : 0;
				default: return 0;
			}
		};
		auto to_double = [&to_int64](const JoinIndex &idx, int c, const char *p) -> double {
			switch (idx.cols[c].type) {
				case arrow::Type::FLOAT:  { float v; memcpy(&v, p, 4); return v; }
				case arrow::Type::DOUBLE: { double v; memcpy(&v, p, 8); return v; }
				default: return (double)to_int64(idx, c, p);
			}
		};

		bool af = (a.cols[acol].type == arrow::Type::FLOAT || a.cols[acol].type == arrow::Type::DOUBLE);
		bool bf = (b.cols[bcol].type == arrow::Type::FLOAT || b.cols[bcol].type == arrow::Type::DOUBLE);
		if (af || bf)
			return to_double(a, acol, ap) == to_double(b, bcol, bp);
		return to_int64(a, acol, ap) == to_int64(b, bcol, bp);
	}

	/* ---- Gather: build Arrow array from row indices ---- */
	std::shared_ptr<arrow::Array>
	gather(int col, const uint32_t *indices, int64_t count) const
	{
		const auto &ci = cols[col];
		const char *base = mmap_base + ci.mmap_offset;

		if (ci.type == arrow::Type::STRING)
		{
			arrow::StringBuilder b;
			(void)b.Reserve(count);
			const StringRef *refs = (const StringRef *)base;
			const char *arena = arenas[col].data;
			for (int64_t i = 0; i < count; i++)
			{
				const StringRef &ref = refs[indices[i]];
				(void)b.Append(arena + ref.offset, ref.length);
			}
			return b.Finish().ValueUnsafe();
		}
		if (ci.type == arrow::Type::BOOL)
		{
			arrow::BooleanBuilder b;
			(void)b.Reserve(count);
			for (int64_t i = 0; i < count; i++)
				b.UnsafeAppend(base[indices[i] * ci.elem_size] != 0);
			return b.Finish().ValueUnsafe();
		}

		auto buf = arrow::AllocateBuffer(count * ci.elem_size).ValueUnsafe();
		char *dst = (char *)buf->mutable_data();

		switch (ci.elem_size)
		{
			case 2:
			{
				const int16_t *s = (const int16_t *)base;
				int16_t *d = (int16_t *)dst;
				for (int64_t i = 0; i < count; i++) d[i] = s[indices[i]];
				break;
			}
			case 4:
			{
				const int32_t *s = (const int32_t *)base;
				int32_t *d = (int32_t *)dst;
				for (int64_t i = 0; i < count; i++) d[i] = s[indices[i]];
				break;
			}
			case 8:
			{
				const int64_t *s = (const int64_t *)base;
				int64_t *d = (int64_t *)dst;
				for (int64_t i = 0; i < count; i++) d[i] = s[indices[i]];
				break;
			}
			default:
				for (int64_t i = 0; i < count; i++)
					memcpy(dst + i * ci.elem_size, base + indices[i] * ci.elem_size, ci.elem_size);
				break;
		}

		std::shared_ptr<arrow::DataType> dt;
		switch (ci.type)
		{
			case arrow::Type::INT16:  dt = arrow::int16(); break;
			case arrow::Type::INT32:  dt = arrow::int32(); break;
			case arrow::Type::INT64:  dt = arrow::int64(); break;
			case arrow::Type::FLOAT:  dt = arrow::float32(); break;
			case arrow::Type::DOUBLE: dt = arrow::float64(); break;
			default: dt = arrow::int64(); break;
		}
		auto arr_data = arrow::ArrayData::Make(dt, count, {nullptr, std::move(buf)});
		return arrow::MakeArray(arr_data);
	}
};

/* ----------------------------------------------------------------
 * Shared execution state and phase enum
 * ---------------------------------------------------------------- */
enum class JoinPhase { BUILD_INNER, BUILD_OUTER, MATCH };
