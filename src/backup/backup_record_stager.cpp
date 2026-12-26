#include "backup/backup_record_stager.hpp"

#include "backup/backup_collation.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_lob_map.hpp"
#include "backup/columnstore/cs_container.hpp"
#include "backup/columnstore/cs_dictionary.hpp"
#include "codec/code_page/code_page.hpp"
#include "codec/staging/row_stager.hpp"
#include "codec/string_codec.hpp"
#include "codec/xml/xml_compressed.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"

#include <algorithm>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace backup {

using codec::staging::AppendArm;
using codec::staging::ColumnStaging;
using codec::staging::FinalizeKernel;
using codec::staging::StagingKind;

namespace {

// A column's TDS form as the codec resolves it: the system type (its xtype is the TDS type id but
// for bit, whose bare TDS type is 0x32, and timestamp, which travels as binary(8)), the declared
// length (MAX as the PLP marker), precision, scale and, for a single-byte text, its code page.
tds::ColumnMetadata MetadataOf(const CatalogColumn &c, const TypeForms &forms) {
	tds::ColumnMetadata m{};
	m.name = c.name;
	m.flags = tds::COL_FLAG_NULLABLE;
	// Spec 093 T8 (D9): a type the TDS path's kernels read, described as that path's column of it.
	if (IsClrSystemType(c)) {
		DescribeClrSystemType(c, forms, m);
		return m;
	}
	if (c.system_type_id == XTYPE_SQL_VARIANT) {
		DescribeSqlVariant(m);
		return m;
	}
	std::string vector_why;
	if (IsVectorColumn(c) && VectorDeclaration(c, vector_why) != 0) {
		DescribeVector(c, m);
		return m;
	}
	m.type_id = c.system_type_id;
	if (c.system_type_id == XTYPE_BIT) {
		m.type_id = tds::TDS_TYPE_BIT;
	} else if (c.system_type_id == XTYPE_TIMESTAMP) {
		m.type_id = tds::TDS_TYPE_BIGBINARY;
	}
	m.max_length = c.max_length < 0 ? 0xFFFF : static_cast<uint16_t>(c.max_length);
	m.precision = c.precision;
	m.scale = c.scale;
	if (c.system_type_id == XTYPE_VARCHAR || c.system_type_id == XTYPE_CHAR || c.system_type_id == XTYPE_TEXT) {
		// A UTF-8 collation's bytes are UTF-8 already (no table); every other page has one, double-byte
		// ones included (spec 091), which the code-page kernel decodes on the client: a backup has no
		// server to convert it, where the TDS path keeps the server's cast for them only for speed.
		const CollationRow *row = CollationById(static_cast<int32_t>(c.collation_id));
		if (row && row->code_page != 65001) {
			m.code_page = codec::code_page::FindCodePage(static_cast<int32_t>(row->code_page));
		}
	}
	return m;
}

// Where a value walked off row goes: straight into its column's staging, leaf by leaf, the value
// begun at its first byte (a NULL root has none), and its nodes kept when the row's map wants them.
class StagingSink : public LobSink {
public:
	explicit StagingSink(ColumnStaging &st_p) : st(st_p) {}
	ColumnStaging &st;
	bool begun = false;
	void Data(const uint8_t *data, size_t size) override {
		if (!begun) {
			st.BeginVar();
			begun = true;
		}
		std::memcpy(st.ExtendVar(static_cast<uint32_t>(size)), data, size);
	}
};

// E5§3.5: a columnstore's (max) / json value inline, after this byte.
constexpr uint8_t VALUE_PREFIX_INLINE = 0x21;
// ... and one whose value is a blob container in the columnstore's LOB unit: 22 bytes, 0x11 and a pointer.
constexpr uint8_t VALUE_PREFIX_POINTER = 0x11;

// A delta store's (max) / json value stored off row (UseValuePrefix): its tree's first byte is the prefix 0x21,
// checked and dropped, the rest handed to `inner`.
class PrefixSink : public LobSink {
public:
	PrefixSink(LobSink &inner_p, const std::string &what_p) : inner(inner_p), what(what_p) {}
	LobSink &inner;
	const std::string &what;
	bool seen = false;
	void Data(const uint8_t *data, size_t size) override {
		if (!seen && size > 0) {
			if (data[0] != VALUE_PREFIX_INLINE) {
				throw FormatError("backup: " + what + "'s value stored off row begins with byte " +
								  std::to_string(data[0]) + ", not a columnstore value's prefix 0x21");
			}
			seen = true;
			data++;
			size--;
		}
		if (size > 0) {
			inner.Data(data, size);
		}
	}
	void Node(const LobNode &node) override {
		inner.Node(node);
	}
};

// Where a value written straight into an output vector goes: its string_t's bytes, never past the
// length its pointer (or root record) said.
class DirectSink : public LobSink {
public:
	DirectSink(char *data_p, uint64_t length_p, const std::string &what_p)
		: data(data_p), length(length_p), what(what_p) {}
	char *data;
	uint64_t length;
	const std::string &what;
	uint64_t at = 0;
	void Data(const uint8_t *bytes, size_t size) override {
		if (size > length - at) {
			throw FormatError("backup: " + what + " holds more bytes off row than its " + std::to_string(length));
		}
		std::memcpy(data + at, bytes, size);
		at += size;
	}
};

// Where a long text value goes (PR 3 S4): its fragments gathered into a block, each block decoded
// into the output vector at once -- by the batch kernels' own functions, so the text is theirs -- with
// a character the block's end would cut carried into the next one: the second half of a UTF-16
// surrogate pair, or a double-byte lead byte. Every byte is decoded once.
class StreamSink : public LobSink {
public:
	StreamSink(std::vector<uint8_t> &block_p, char *dst_p, const codec::code_page::tables::CodePageTable *page_p,
			   idx_t &replaced_p)
		: block(block_p), dst(dst_p), page(page_p), replaced(replaced_p) {}
	std::vector<uint8_t> &block;
	char *dst;
	const codec::code_page::tables::CodePageTable *page;  // nullptr: UTF-16
	idx_t &replaced;
	size_t used = 0;
	size_t written = 0;
	void Data(const uint8_t *bytes, size_t size) override {
		while (size > 0) {
			const size_t take = std::min(size, block.size() - used);
			std::memcpy(block.data() + used, bytes, take);
			used += take;
			bytes += take;
			size -= take;
			if (used == block.size()) {
				Flush(false);
			}
		}
	}
	//! Decodes what the block holds; on the last block (`last`) all of it, else up to a character's cut.
	//! Returns the bytes left undecoded (a UTF-16 value of an odd length leaves its last byte).
	size_t Flush(bool last) {
		size_t keep = 0;
		if (!page) {
			size_t units = used / 2;
			keep = used - units * 2;
			if (!last && units > 0) {
				const uint16_t unit = static_cast<uint16_t>(block[units * 2 - 2] | (block[units * 2 - 1] << 8));
				if (unit >= 0xD800 && unit <= 0xDBFF) {
					units--;  // a high surrogate: its pair's low half is in the next block
					keep += 2;
				}
			}
			written += codec::string::DecodeUtf16Block(block.data(), units, dst + written, replaced);
		} else if (last) {
			written += codec::code_page::DecodeToUtf8(*page, block.data(), used, dst + written);
		} else {
			size_t consumed = used;
			written += codec::code_page::DecodeToUtf8Block(*page, block.data(), used, dst + written, consumed);
			keep = used - consumed;
		}
		if (keep > 0) {
			std::memmove(block.data(), block.data() + used - keep, keep);
		}
		used = keep;
		return keep;
	}
};

// A walk whose bytes and nodes go nowhere: a root pointer's length and NULL, from its root record.
class NoSink : public LobSink {
public:
	void Data(const uint8_t *, size_t) override {}
};

// A column read as its stored bytes (ReadingOf's `raw`): a varbinary of its declared length, which the
// binary kernel publishes as they are.
tds::ColumnMetadata RawMetadataOf(const CatalogColumn &c) {
	tds::ColumnMetadata m{};
	m.name = c.name;
	m.type_id = tds::TDS_TYPE_BIGVARBINARY;
	m.max_length = c.max_length <= 0 ? 0xFFFF : static_cast<uint16_t>(c.max_length);
	m.flags = tds::COL_FLAG_NULLABLE;
	return m;
}

template <uint32_t STRIDE>
inline void Fixed(ColumnStaging &st, const uint8_t *p) {
	st.AppendFixed<STRIDE>(p);
}

// A fixed value staged at its column's stride, the copy sized at compile time (column_staging.hpp:
// a runtime-sized memcpy is a call into libc). The widths are the ones IsStageableFixedWidth admits
// and a fixed type of the reader has; RecordStager refuses a column of any other at construction.
void AppendFixed(ColumnStaging &st, const uint8_t *p) {
	switch (st.stride) {
	case 3:
		return Fixed<3>(st, p);
	case 4:
		return Fixed<4>(st, p);
	case 5:
		return Fixed<5>(st, p);
	case 6:
		return Fixed<6>(st, p);
	case 7:
		return Fixed<7>(st, p);
	case 8:
		return Fixed<8>(st, p);
	case 9:
		return Fixed<9>(st, p);
	case 10:
		return Fixed<10>(st, p);
	case 13:
		return Fixed<13>(st, p);
	case 16:
		return Fixed<16>(st, p);
	case 17:
		return Fixed<17>(st, p);
	default:
		throw InternalException("backup: a fixed column staged at stride %d", static_cast<int>(st.stride));
	}
}

bool StageableFixedStride(uint32_t stride) {
	switch (stride) {
	case 3:
	case 4:
	case 5:
	case 6:
	case 7:
	case 8:
	case 9:
	case 10:
	case 13:
	case 16:
	case 17:
		return true;
	default:
		return false;
	}
}

}  // namespace

//! How column `c`, staged by the codec as `ops`, is taken from a record.
StageArm RecordStager::ArmOf(const CatalogColumn &c, const codec::staging::ColumnOps &ops) {
	switch (c.system_type_id) {
	case XTYPE_BIT:
		return StageArm::Bit;
	case XTYPE_DATETIME:
	case XTYPE_SMALLDATETIME:
	case XTYPE_MONEY:
		return StageArm::SwapHalves;
	default:
		break;
	}
	if (codec::staging::IsDirectKind(ops.kind)) {
		return StageArm::Direct;
	}
	if (ops.kind == StagingKind::Fixed) {
		return StageArm::Fixed;
	}
	if (ops.arm == AppendArm::P2StageString || ops.arm == AppendArm::PlpStageString ||
		ops.arm == AppendArm::LobStageString) {
		return StageArm::Utf16;
	}
	return StageArm::Bytes;
}

//! What each arm stages must be what the codec resolved: a direct value into a vector slot of
//! its width, a fixed one at a stride AppendFixed has (and for a swap, the 8 or 4 bytes it swaps).
void RecordStager::CheckArm(const Column &col, const CatalogColumn &c) {
	const bool direct = col.arm == StageArm::Direct || col.arm == StageArm::Bit;
	const bool fixed = col.arm == StageArm::Fixed || col.arm == StageArm::SwapHalves;
	if ((direct && !codec::staging::IsDirectKind(col.ops.kind)) || (col.arm == StageArm::Bit && col.ops.stride != 1) ||
		(fixed && (col.ops.kind != StagingKind::Fixed || !StageableFixedStride(col.ops.stride))) ||
		(col.arm == StageArm::SwapHalves && col.ops.stride != 8 && col.ops.stride != 4)) {
		throw InvalidInputException("backup: %s (%s) is staged by the codec in a form this reader does not fill",
									col.name, c.system_type_name);
	}
}

//! Column `c` of `table` resolved to its staging, the type it is read as into `type`: an
//! InvalidInputException naming it when the reader has no way to read it.
RecordStager::Column RecordStager::ResolveColumn(const std::string &table, const CatalogColumn &c,
												 const TypeForms &forms, LogicalType &type) {
	Column col;
	col.column_id = c.column_id;
	col.name = table + "." + c.name;
	// text / ntext / image declare 16 bytes (their pointer), but text in row keeps up to 7,000 in the row.
	const bool legacy_lob =
		c.system_type_id == XTYPE_TEXT || c.system_type_id == XTYPE_NTEXT || c.system_type_id == XTYPE_IMAGE;
	col.declared_bytes = c.max_length < 0 || legacy_lob ? IN_ROW_BYTES : static_cast<uint32_t>(c.max_length);
	const ColumnReading reading = ReadingOf(c, forms);
	if (!reading.readable && !reading.by_name) {
		throw InvalidInputException("backup: %s: %s", col.name, reading.note);
	}
	type = reading.type;
	col.json = !reading.raw && IsJsonColumn(c);
	col.xml = !reading.raw && IsXmlColumn(c);
	col.max_column = c.max_length == -1 || IsJsonColumn(c);
	if (col.json) {
		// Spec 086 PR 6: its stored binary form, staged as bytes for the codec's Json kernel.
		col.meta = RawMetadataOf(c);
		col.meta.json_disk_form = true;
	} else if (col.xml) {
		// Spec 086 PR 4: its stored MS-BINXML form, staged as bytes for the codec's Xml kernel.
		col.meta = RawMetadataOf(c);
		col.meta.xml_disk_form = true;
	} else {
		col.meta = reading.raw ? RawMetadataOf(c) : MetadataOf(c, forms);
	}
	col.ops = codec::staging::ResolveColumnOps(col.meta, type);
	col.counts_out_of_range = col.ops.kernel == FinalizeKernel::Datetime &&
							  col.meta.type_id == tds::TDS_TYPE_DATETIME2 && type.id() == LogicalTypeId::TIMESTAMP_NS;
	col.binary_kernel = col.ops.kernel == FinalizeKernel::Binary && col.meta.type_id != tds::TDS_TYPE_BIGCHAR;
	col.utf16_kernel = col.ops.kernel == FinalizeKernel::String && col.meta.type_id != tds::TDS_TYPE_NCHAR;
	col.code_page_kernel = col.ops.kernel == FinalizeKernel::CodePage && col.meta.code_page != nullptr &&
						   col.meta.type_id != tds::TDS_TYPE_BIGCHAR;
	if (col.ops.arm == AppendArm::Unsupported || col.ops.kernel == FinalizeKernel::Text) {
		// The TDS map and D6's would disagree about the column (the text fallback), or the codec
		// has no way in: both are this reader's gap, named, never a value rendered another way.
		throw InvalidInputException("backup: %s (%s) has no staged decode to %s", col.name, c.system_type_name,
									type.ToString());
	}
	col.arm = ArmOf(c, col.ops);
	CheckArm(col, c);
	// The live path's budget (RowStager::Configure): its MAX columns, a code-page one twice.
	if (col.ops.arm >= AppendArm::PlpStageString && col.ops.arm <= AppendArm::LobStageBinary) {
		col.budget_weight = col.ops.kernel == FinalizeKernel::CodePage ? 2 : 1;
	}
	return col;
}

//! The arena's columns as the codec staged them.
void RecordStager::ConfigureArena() {
	arena_.Configure(columns_.size());
	for (size_t i = 0; i < columns_.size(); i++) {
		arena_.Column(i).Configure(columns_[i].ops.kind, columns_[i].ops.stride, columns_[i].ops.max_value_bytes);
		// A value stored off row runs to 2^31 - 1 bytes (DQ-46: past the wire's 2047 MiB cap, on this path
		// only), within the offsets' 32 bits.
		arena_.Column(i).payload_cap = 0xFFFFFFFFull;
	}
}

//! The staging's bound (FixedStagingBytes, VarRowBytes): a direct value or a bit goes into its vector
//! and stages nothing; a fixed one a vector of strides; a variable one its offset and length per row
//! and a first buffer, and its stored bytes (+2 for UTF-16's delimiter), a row's in-row part at most.
void RecordStager::MeasureStaging() {
	uint64_t declared = 0;
	uint64_t delimiters = 0;
	for (const auto &col : columns_) {
		if (col.arm == StageArm::Fixed || col.arm == StageArm::SwapHalves) {
			fixed_staging_ += static_cast<uint64_t>(col.ops.stride) * STANDARD_VECTOR_SIZE;
		} else if (col.arm == StageArm::Utf16 || col.arm == StageArm::Bytes) {
			fixed_staging_ +=
				STANDARD_VECTOR_SIZE * 2 * sizeof(uint64_t) + codec::staging::STAGING_INITIAL_PAYLOAD_BYTES;
			declared += col.declared_bytes;
			delimiters += col.arm == StageArm::Utf16 ? 2 : 0;
		}
	}
	var_row_ = std::min<uint64_t>(declared, IN_ROW_BYTES) + delimiters;
	if (!graph_.empty()) {
		var_row_ += graph_.size() * graph_names_->MaxBytes();  // computed, past what a record holds
	}
}

RecordStager::RecordStager(const CatalogTable &table, const std::vector<int32_t> &column_ids, const TypeForms &forms)
	: table_(table.schema_name + "." + table.name) {
	for (int32_t id : column_ids) {
		const CatalogColumn *found = nullptr;
		for (const auto &c : table.columns) {
			if (c.column_id == id) {
				found = &c;
			}
		}
		if (!found) {
			throw InvalidInputException("backup: %s has no column %d", table_, id);
		}
		if (IsGraphId(found->graph)) {
			if (!table.graph_names) {
				throw InternalException("backup: %s.%s with no graph names", table_, found->name);
			}
			const GraphSources from = GraphSourcesOf(found->graph);
			GraphColumn g;
			g.output = types_.size();
			g.id_column = from.id_column;
			g.object_column = from.object_column;
			g.own = table.graph_names->Find(table.object_id);
			g.name = table_ + "." + found->name;
			graph_.push_back(std::move(g));
			graph_names_ = table.graph_names;
			types_.push_back(LogicalType::VARCHAR);
			continue;
		}
		LogicalType type;
		columns_.push_back(ResolveColumn(table_, *found, forms, type));
		outputs_.push_back(types_.size());
		types_.push_back(type);
	}
	prepared_.assign(columns_.size(), PreparedValue());
	for (size_t i = 0; i < columns_.size(); i++) {
		if (columns_[i].arm == StageArm::Utf16 || columns_[i].arm == StageArm::Bytes) {
			var_columns_.push_back(i);
		}
	}
	ConfigureArena();
	MeasureStaging();
}

void RecordStager::UseLayout(const RowsetLayout &layout) {
	// Resolved whole before any of it is kept: a refused layout leaves the stager on the one it had.
	std::vector<std::pair<size_t, uint8_t>> places;
	for (auto &col : columns_) {
		size_t k = 0;
		while (k < layout.columns.size() && (layout.columns[k].rscolid != col.column_id ||
											 layout.columns[k].Dropped() || layout.columns[k].Uniquifier())) {
			k++;
		}
		if (k == layout.columns.size()) {
			throw FormatError("backup: " + col.name + " has no physical column in its partition's layout");
		}
		const PhysicalColumn &p = layout.columns[k];
		const bool fixed_arm = col.arm == StageArm::Direct || col.arm == StageArm::Fixed ||
							   col.arm == StageArm::SwapHalves || col.arm == StageArm::Bit;
		// A fixed arm copies `stride` bytes from the record (a bit, one): the physical column must be a
		// fixed one of that width, and a default given for it the same width, so no value needs a test.
		const uint32_t width = col.arm == StageArm::Bit ? 1u : col.ops.stride;
		// A ROW-compressed rowset's values are put in that width as they are read (CdRow), whatever
		// their CD index; a sparse column's entry is checked to be its type's width as it is located (LocateValue),
		// which must be the arm's.
		if (fixed_arm && layout.compression == 0 && p.Sparse() && p.FixedLength(layout.table) != width) {
			throw FormatError("backup: " + col.name + " is a sparse column of " +
							  std::to_string(p.FixedLength(layout.table)) + " bytes, where its type takes " +
							  std::to_string(width) + " fixed bytes");
		}
		// A vardecimal's is put in that width as it is located (RowRecord::Locate).
		if (fixed_arm && layout.compression == 0 && !p.Sparse() && !p.Vardecimal() &&
			(p.offset <= 0 || p.FixedLength(layout.table) != width)) {
			throw FormatError("backup: " + col.name + " is stored " +
							  (p.offset <= 0 ? std::string("as a variable column")
											 : std::to_string(p.FixedLength(layout.table)) + " bytes wide") +
							  ", where its type takes " + std::to_string(width) + " fixed bytes");
		}
		if (fixed_arm && p.has_default && p.default_bytes.size() != width) {
			throw FormatError("backup: " + col.name + "'s default is " + std::to_string(p.default_bytes.size()) +
							  " bytes, where its type takes " + std::to_string(width));
		}
		places.emplace_back(k, p.bit_position);
	}
	std::vector<std::pair<size_t, size_t>> graph_places;
	for (const auto &g : graph_) {
		auto place = [&](int32_t column_id, uint8_t xtype) {
			for (size_t k = 0; k < layout.columns.size(); k++) {
				const PhysicalColumn &p = layout.columns[k];
				if (p.rscolid == column_id && !p.Dropped() && !p.Uniquifier() && p.xtype == xtype) {
					return k;
				}
			}
			throw FormatError("backup: " + g.name + " is computed from column " + std::to_string(column_id) +
							  ", which its partition's layout does not hold as a graph table's");
		};
		graph_places.emplace_back(place(g.id_column, XTYPE_BIGINT),
								  g.object_column ? place(g.object_column, XTYPE_INT) : 0);
	}
	for (size_t i = 0; i < graph_.size(); i++) {
		graph_[i].id_index = graph_places[i].first;
		graph_[i].object_index = graph_places[i].second;
	}
	for (size_t i = 0; i < columns_.size(); i++) {
		columns_[i].layout_index = places[i].first;
		columns_[i].bit_position = places[i].second;
	}
	// The map's columns: every variable column of the rowset, projected or not (DQ-46), by catalog id; a
	// sparse one of any type not fixed too, whose entry can be off row (E24), as LocateValue reads it (review of
	// #626: a type of neither list was left out).
	map_columns_.clear();
	for (size_t k = 0; k < layout.columns.size(); k++) {
		const PhysicalColumn &p = layout.columns[k];
		const bool variable = (p.offset < 0 && !p.Vardecimal()) || (p.Sparse() && !KnownFixedXtype(p.xtype));
		if (variable && !p.Dropped() && !p.Uniquifier()) {
			map_columns_.push_back(MapColumn{k, p.rscolid, table_ + "." + p.name});
		}
	}
	std::sort(map_columns_.begin(), map_columns_.end(),
			  [](const MapColumn &a, const MapColumn &b) { return a.column_id < b.column_id; });
	layout_ = &layout;
}

void RecordStager::UseValuePrefix(bool on) {
	for (auto &c : columns_) {
		c.value_prefix = on && c.max_column;
	}
}

void RecordStager::UseOffRow(const LobPageFetch *fetch, const LobUnits &units) {
	fetch_ = fetch;
	units_ = units;
}

void RecordStager::MapOffRow(bool on) {
	map_off_row_ = on;
}

const LobPageFetch &RecordStager::Fetch(const std::string &what) const {
	if (!fetch_) {
		throw InternalException("backup: %s is stored off row, and the stager was given no pages to read it from",
								what);
	}
	return *fetch_;
}

void RecordStager::CollectOffRow(const RowRecord &row, std::vector<std::string> &pointers) const {
	if (!layout_) {
		return;
	}
	for (size_t i : var_columns_) {
		const ValueRef v = row.Locate(*layout_, columns_[i].layout_index);
		if (v.state == ValueState::OffRow) {
			pointers.emplace_back(reinterpret_cast<const char *>(v.data), v.size);
		}
	}
}

void RecordStager::ReadValuesAhead(const std::vector<std::string> &pointers, const LobPageFetch &fetch) const {
	ReadValuesLeavesAhead(pointers, fetch, units_, MAX_OFF_ROW_BYTES, leaves_ahead_);
}

const LobPageFetch &RecordStager::AssembleFetch(const std::string &what, const PreparedValue &p) {
	const LobPageFetch &fetch = Fetch(what);
	if (!leaves_ahead_.read || p.length < leaves_ahead_.min_bytes) {
		return fetch;  // every value of a local scan, every small one: no copy of the fetch (review)
	}
	ahead_fetch_ = LeavesReadAhead(fetch, p.pointer, p.length, units_, MAX_OFF_ROW_BYTES, what, leaves_ahead_);
	return ahead_fetch_;
}

OffRowNeed RecordStager::PrepareRow(const RecordView &record) {
	if (!layout_) {
		throw InternalException("backup: RecordStager::PrepareRow with no layout");
	}
	return PrepareRow(RowRecord::Fixed(record, *layout_));
}

template <class WALK>
bool RecordStager::UnlessPending(WALK &&walk) {
	try {
		walk();
		return true;
	} catch (PendingPageError &e) {
		const bool file = dynamic_cast<UnreadableFileError *>(&e) || dynamic_cast<LeftOutPageError *>(&e);
		if (!pending_as_null_ && !(file && files_as_null_)) {
			throw PendingValueError(e.what(), e.store, file);
		}
		if (dynamic_cast<UnreadablePageError *>(&e)) {
			if (unreadable_values_++ == 0) {
				first_unreadable_ = e.what();
			}
		} else if (pending_values_++ == 0) {
			first_pending_ = e.what();
		}
		return false;
	}
}

OffRowNeed RecordStager::PrepareRow(const RowRecord &row) {
	if (!layout_) {
		throw InternalException("backup: RecordStager::PrepareRow with no layout");
	}
	OffRowNeed need;
	prepared_record_ = row.data;
	prepared_valid_ = true;
	// Only the columns that can hold a value stored off row are looked at; a row of none, with no map
	// wanted, costs nothing more (review of PR 3 S4: this runs for every row).
	if (var_columns_.empty() && !map_off_row_) {
		return need;
	}
	prepared_valid_ = false;
	for (size_t i : var_columns_) {
		Column &c = columns_[i];
		PreparedValue &p = prepared_[i];
		p = PreparedValue();
		const ValueRef v = row.Locate(*layout_, c.layout_index);
		if (c.value_prefix && v.state == ValueState::Inline && v.size > 0 && v.data[0] == VALUE_PREFIX_POINTER) {
			const columnstore::MaxEntry entry = columnstore::ParseMaxEntry(v.data, v.size, c.name);
			p.entry = true;
			p.length = entry.length;
			p.entry_pointer = entry.pointer;
			// Its container (about the value's length when it does not compress), the value unwrapped from it, then the
			// staged copy; their buffers' growth past that is not counted.
			need.staged += 3 * p.length + (c.arm == StageArm::Utf16 ? 2 : 0);
			continue;
		}
		if (v.state != ValueState::OffRow) {
			continue;
		}
		p.off_row = true;
		p.pointer = ParseOffRowPointer(v.data, v.size, c.name);
		if (p.pointer.form == OffRowForm::RootPointer || p.pointer.form == OffRowForm::File) {
			// Its length (and whether it is NULL) is its root record's, or its file's: read now, so it is reserved
			// before it is assembled.
			NoSink none;
			LobValue root;
			if (!UnlessPending([&]() {
					root = WalkLob(Fetch(c.name), p.pointer, units_, LobWalk::MapOnly, MAX_OFF_ROW_BYTES, c.name, none);
				})) {
				p.is_null = true;  // a node on a Pending page: the value NULL (PendingValuesAsNull)
				continue;
			}
			p.length = root.length;
			p.is_null = root.is_null;
		} else {
			p.length = p.pointer.length;
		}
		if (p.is_null) {
			continue;
		}
		if (c.value_prefix) {
			// UseValuePrefix: the tree's first byte is the prefix, not the value's.
			if (p.length == 0) {
				throw FormatError("backup: " + c.name + "'s value stored off row is empty, with no columnstore prefix");
			}
			p.length--;
			p.prefixed = true;
		}
		// A sql_variant longer than any (review of #631: a pointer to a long tree in a crafted record) is
		// malformed, as SplitDiskVariant says of one in row: NULL and counted when staged, nothing read or
		// reserved for it -- a value past the budget would otherwise be refused, and its row with it.
		if (c.meta.variant_disk_form && p.length > tds::SQL_VARIANT_MAX_BYTES) {
			p.oversized = true;
			continue;
		}
		// So is a vector of another length than its declared shape's (spec 093 T8d): the kernel would answer
		// WrongLength after the tree was walked and reserved for.
		if (c.meta.IsVectorWire() &&
			p.length != codec::sql_vector::ValueBytes(c.meta.VectorDimensions(), c.meta.vector_element_type)) {
			p.oversized = true;
			continue;
		}
		// A long value goes to its vector by the shortest way: its bytes (a BLOB, a UTF-8 text), or decoded
		// block by block into room for its longest UTF-8 (3 bytes a UTF-16 unit or a code-page byte); a short
		// one, and any other, is staged for its column's batch kernel.
		if (p.length >= DIRECT_VALUE_BYTES && (c.binary_kernel || c.utf16_kernel || c.code_page_kernel)) {
			p.direct = c.binary_kernel;
			p.stream = !c.binary_kernel;
			p.output = c.binary_kernel	? p.length
					   : c.utf16_kernel ? 3 * (p.length / 2)
										: codec::code_page::Utf8Bound(p.length);
			if (p.output > string_t::MAX_STRING_SIZE) {
				// Room for its longest UTF-8 passes DuckDB's longest string (a code page's 3 bytes a byte past
				// about 1.43 GB): staged instead, where the kernel sizes the output exactly (review of PR 3 S4).
				p.direct = p.stream = false;
				p.output = 0;
			}
		}
		if (p.direct || p.stream) {
			need.direct += p.output;
		} else {
			// AppendOffRow grows the buffer once for the value (ReserveMore): it is in memory once, the
			// buffer's slack past it (RESERVE_SLACK_BYTES at most) unaccounted, like its retained capacity.
			need.staged += p.length + (c.arm == StageArm::Utf16 ? 2 : 0);
		}
	}
	if (map_off_row_) {
		MapRow(row);
		need.map = row_lob_map_.size();
	}
	prepared_valid_ = true;
	return need;
}

std::string RecordStager::DescribePrepared() const {
	std::string out;
	for (size_t i : var_columns_) {
		const PreparedValue &p = prepared_[i];
		// An oversized sql_variant: nothing reserved.
		if (p.entry || (p.off_row && !p.is_null && !p.oversized)) {
			out += (out.empty() ? "" : ", ") + columns_[i].name + " (" +
				   StringUtil::BytesToHumanReadableString(p.length) + ")";
		}
	}
	return out;
}

void RecordStager::AppendDirect(size_t column, Column &c, ColumnStaging &st, const PreparedValue &p) {
	string_t value;
	try {
		value = StringVector::EmptyString(*targets_[column], p.length);
	} catch (OutOfMemoryException &e) {
		throw OutOfMemoryException("backup: %s holds a value of %s stored off row, which DuckDB cannot allocate: %s",
								   c.name, StringUtil::BytesToHumanReadableString(p.length), ErrorData(e).RawMessage());
	}
	DirectSink sink(value.GetDataWriteable(), p.length, c.name);
	PrefixSink prefix(sink, c.name);
	LobSink &walk = p.prefixed ? static_cast<LobSink &>(prefix) : sink;
	if (!UnlessPending([&]() {
			WalkLob(AssembleFetch(c.name, p), p.pointer, units_, LobWalk::Assemble, MAX_OFF_ROW_BYTES, c.name, walk);
		})) {
		st.AppendNull();  // its room in the vector's heap stays unused
		return;
	}
	if (sink.at != p.length) {
		throw FormatError("backup: " + c.name + " holds " + std::to_string(sink.at) + " bytes off row, not its " +
						  std::to_string(p.length));
	}
	value.Finalize();
	st.AppendVar(nullptr, 0);  // a placeholder, set to the value once the kernel has run
	direct_values_.push_back(DirectValue{column, count_, value});
	// Its bytes are the chunk's too, in the vector's heap until the chunk is consumed: they count
	// toward Full(), so a chunk of large values closes on them (review of PR 3 S4).
	payload_bytes_ += p.length;
}

void RecordStager::AppendStream(size_t column, Column &c, ColumnStaging &st, const PreparedValue &p) {
	string_t value;
	try {
		value = StringVector::EmptyString(*targets_[column], p.output);
	} catch (OutOfMemoryException &e) {
		throw OutOfMemoryException(
			"backup: %s holds a value of %s stored off row, which DuckDB cannot allocate "
			"room to decode (%s): %s",
			c.name, StringUtil::BytesToHumanReadableString(p.length), StringUtil::BytesToHumanReadableString(p.output),
			ErrorData(e).RawMessage());
	}
	if (stream_block_.size() != STREAM_BLOCK_BYTES) {
		stream_block_.resize(STREAM_BLOCK_BYTES);
	}
	StreamSink sink(stream_block_, value.GetDataWriteable(), c.code_page_kernel ? c.meta.code_page : nullptr,
					st.replaced_units);
	PrefixSink prefix(sink, c.name);
	LobSink &walk = p.prefixed ? static_cast<LobSink &>(prefix) : sink;
	if (!UnlessPending([&]() {
			WalkLob(AssembleFetch(c.name, p), p.pointer, units_, LobWalk::Assemble, MAX_OFF_ROW_BYTES, c.name, walk);
		})) {
		st.AppendNull();
		return;
	}
	if (sink.Flush(true) != 0) {
		throw FormatError("backup: " + c.name + " holds " + std::to_string(p.length) +
						  " bytes off row, not a whole number of UTF-16 units");
	}
	value.SetSizeAndFinalize(static_cast<uint32_t>(sink.written), p.output);
	// A placeholder, set to the value once the kernel has run; a UTF-16 column's carries its delimiter,
	// which its kernel splits the column on (review of PR 3 S4: without it the next value lost a byte).
	if (c.arm == StageArm::Utf16) {
		st.BeginVar();
		st.FinishVarDelimited();
	} else {
		st.AppendVar(nullptr, 0);
	}
	direct_values_.push_back(DirectValue{column, count_, value});
	payload_bytes_ += p.output;
}

uint64_t RecordStager::Rendered(const Column &c, const uint8_t *data, uint64_t size) {
	return c.xml ? codec::xml::UncompressedXmlSize(data, size) : size;
}

void RecordStager::AppendOffRow(Column &c, ColumnStaging &st, const PreparedValue &p) {
	if (p.is_null) {
		st.AppendNull();
		return;
	}
	// The buffer grown once for the value (doubling, within RESERVE_SLACK_BYTES of what it needs) before
	// its fragments are copied in; a large one closes the chunk after its row (Full).
	st.ReserveMore(p.length + (c.arm == StageArm::Utf16 ? 2 : 0));
	if (p.length >= DIRECT_VALUE_BYTES) {
		large_staged_ = true;
	}
	StagingSink sink(st);
	PrefixSink prefix(sink, c.name);
	LobSink &walk = p.prefixed ? static_cast<LobSink &>(prefix) : sink;
	const idx_t staged_before = st.payload_used;
	LobValue value;
	if (!UnlessPending([&]() {
			value = WalkLob(AssembleFetch(c.name, p), p.pointer, units_, LobWalk::Assemble, MAX_OFF_ROW_BYTES, c.name,
							walk);
		})) {
		st.payload_used = staged_before;  // the fragments staged before the Pending page, given back
		st.AppendNull();
		return;
	}
	if (value.is_null) {
		st.AppendNull();
		return;
	}
	if (p.prefixed) {
		value.length = p.length;  // the tree's, less its prefix byte
	}
	if (!sink.begun) {
		st.BeginVar();	// an empty value
	}
	if (c.arm == StageArm::Utf16) {
		if (value.length & 1) {
			throw FormatError("backup: " + c.name + " holds " + std::to_string(value.length) +
							  " bytes off row, not a whole number of UTF-16 units");
		}
		st.FinishVarDelimited();
		payload_bytes_ += c.budget_weight * (value.length + 2);
		staged_bytes_ += value.length + 2;
		return;
	}
	st.FinishVar();
	payload_bytes_ += c.budget_weight * Rendered(c, st.buffer.data() + staged_before, value.length);
	staged_bytes_ += value.length;
}

void RecordStager::AppendEntry(Column &c, ColumnStaging &st, const PreparedValue &p) {
	std::string bytes;
	if (!UnlessPending([&]() {
			const LobPageFetch &fetch = Fetch(c.name);
			bytes = columnstore::ReadOffRowEntry(
				[&fetch](const PagePointer &at, Page &out, const std::string &) { fetch(at, out); }, units_.columnstore,
				p.entry_pointer, static_cast<uint32_t>(p.length), c.name, &leaves_ahead_);
		})) {
		st.AppendNull();
		return;
	}
	st.ReserveMore(bytes.size() + (c.arm == StageArm::Utf16 ? 2 : 0));
	if (bytes.size() >= DIRECT_VALUE_BYTES) {
		large_staged_ = true;
	}
	ValueRef value;
	value.state = ValueState::Inline;
	value.data = reinterpret_cast<const uint8_t *>(bytes.data());
	value.size = static_cast<uint32_t>(bytes.size());
	AppendValue(c, st, value);
}

void RecordStager::MapRow(const RowRecord &row) {
	row_lob_map_.clear();
	std::vector<LobMapEntry> entries;
	for (const auto &mc : map_columns_) {
		const ValueRef v = row.Locate(*layout_, mc.layout_index);
		if (v.state != ValueState::OffRow) {
			continue;
		}
		const std::string &what = mc.name;
		LobMapEntry e;
		e.column_id = static_cast<uint32_t>(mc.column_id);
		const OffRowPointer pointer = ParseOffRowPointer(v.data, v.size, what);
		e.form = pointer.form;
		e.pointer.assign(reinterpret_cast<const char *>(v.data), v.size);
		LobNodeList nodes;
		LobValue value;
		if (!UnlessPending([&]() {
				value = WalkLob(Fetch(what), pointer, units_, LobWalk::MapOnly, MAX_OFF_ROW_BYTES, what, nodes);
			})) {
			continue;  // its tree on a Pending page: not in the map, as the value is NULL
		}
		e.is_null = value.is_null;
		e.length = static_cast<uint32_t>(value.length);
		e.nodes = std::move(nodes.nodes);
		entries.push_back(std::move(e));
	}
	if (!entries.empty()) {
		AppendLobMap(entries, table_, row_lob_map_);
	}
}

void RecordStager::BeginChunk(DataChunk &out) {
	if (out.ColumnCount() != types_.size()) {
		throw InternalException("backup: RecordStager::BeginChunk with a chunk of %d columns for %d",
								static_cast<int>(out.ColumnCount()), static_cast<int>(types_.size()));
	}
	std::vector<Vector *> targets;
	for (size_t i = 0; i < types_.size(); i++) {
		targets.push_back(&out.data[i]);
	}
	BeginChunk(targets);
}

void RecordStager::BeginChunk(const std::vector<Vector *> &targets) {
	if (targets.size() != types_.size()) {
		throw InternalException("backup: RecordStager::BeginChunk with %d vectors for %d columns",
								static_cast<int>(targets.size()), static_cast<int>(types_.size()));
	}
	// The kernels and the direct writes resolved against Types(): a vector of another type (a plan whose
	// types are not this stager's) would be written at another width -- refused before any write.
	for (size_t i = 0; i < types_.size(); i++) {
		if (targets[i]->GetType() != types_[i]) {
			throw InternalException(
				"backup: RecordStager::BeginChunk: %s's column %d has a %s vector, the stager's type %s", table_,
				static_cast<int>(i), targets[i]->GetType().ToString(), types_[i].ToString());
		}
	}
	targets_.clear();
	for (size_t output : outputs_) {
		targets_.push_back(targets[output]);
	}
	graph_targets_.clear();
	for (const auto &g : graph_) {
		graph_targets_.push_back(targets[g.output]);
	}
	for (size_t i = 0; i < columns_.size(); i++) {
		uint8_t *direct = columns_[i].ops.direct_write
							  ? reinterpret_cast<uint8_t *>(FlatVector::GetDataMutable(*targets_[i]))
							  : nullptr;
		arena_.Column(i).BeginChunk(direct);
	}
	count_ = 0;
	column_staged_.assign(columns_.size(), 0);
	payload_bytes_ = 0;
	staged_bytes_ = 0;
	direct_values_.clear();
	prepared_valid_ = false;
	large_staged_ = false;
	spoiled_ = false;
	begun_ = true;
}

void RecordStager::AppendValue(Column &c, ColumnStaging &st, const ValueRef &v) {
	switch (c.arm) {
	case StageArm::Direct:
		switch (st.stride) {
		case 1:
			st.AppendDirect<1>(v.data);
			break;
		case 2:
			st.AppendDirect<2>(v.data);
			break;
		case 4:
			st.AppendDirect<4>(v.data);
			break;
		default:
			st.AppendDirect<8>(v.data);
		}
		return;
	case StageArm::Bit: {
		// A default is a bit value of its own (a sql_variant bit, one byte 0 / 1), not a shared byte.
		const uint8_t bit = v.state == ValueState::Default ? (v.data[0] != 0) : ((v.data[0] >> c.bit_position) & 1);
		st.AppendDirect<1>(&bit);
		return;
	}
	case StageArm::Fixed:
		AppendFixed(st, v.data);
		return;
	case StageArm::SwapHalves: {
		uint8_t wire[8];
		const uint32_t half = st.stride / 2;
		std::memcpy(wire, v.data + half, half);
		std::memcpy(wire + half, v.data, half);
		AppendFixed(st, wire);
		return;
	}
	case StageArm::Utf16:
		if (v.size & 1) {
			throw FormatError("backup: " + c.name + " holds " + std::to_string(v.size) +
							  " bytes, not a whole number of UTF-16 units");
		}
		st.AppendVarDelimited(v.data, v.size);
		payload_bytes_ += c.budget_weight * (v.size + 2);
		staged_bytes_ += v.size + 2;
		return;
	case StageArm::Bytes:
		st.AppendVar(v.data, v.size);
		payload_bytes_ += c.budget_weight * Rendered(c, v.data, v.size);
		staged_bytes_ += v.size;
		return;
	}
}

uint32_t RecordStager::StageWidth(size_t column) const {
	const Column &c = columns_.at(column);
	switch (c.arm) {
	case StageArm::Bit:
		return 1;
	case StageArm::Direct:
	case StageArm::Fixed:
	case StageArm::SwapHalves:
		return c.ops.stride;
	default:
		return 0;
	}
}

void RecordStager::StageColumn(size_t column, const uint8_t *values, const bool *nulls, idx_t count) {
	if (!begun_ || column >= columns_.size() || count_ + count > STANDARD_VECTOR_SIZE) {
		throw InternalException("backup: RecordStager::StageColumn on a chunk that is %s", !begun_ ? "not begun"
																						   : column >= columns_.size()
																							   ? "of fewer columns"
																							   : "full");
	}
	column_staged_.resize(columns_.size(), 0);
	if (column_staged_[column] != 0) {
		throw InternalException("backup: RecordStager::StageColumn: %s staged twice", columns_[column].name);
	}
	// The column holds exactly the chunk's committed rows: an Append that threw part-way left some columns a row
	// ahead (spoiled), which no columnar round may hide.
	if (arena_.Column(column).count != count_) {
		throw InternalException(
			"backup: RecordStager::StageColumn: %s holds %d rows of a chunk of %d (spoiled by an "
			"error)",
			columns_[column].name, static_cast<int>(arena_.Column(column).count), static_cast<int>(count_));
	}
	Column &c = columns_[column];
	const uint32_t width = StageWidth(column);
	if (width == 0) {
		throw InternalException("backup: RecordStager::StageColumn: %s is not of a fixed width", c.name);
	}
	// Part of the chunk's rows until CommitColumns: a throw below leaves the chunk spoiled, never a row shifted.
	spoiled_ = true;
	ColumnStaging &st = arena_.Column(column);
	ValueRef v;
	v.state = ValueState::Default;	// a value of its own (the Bit arm reads its byte, not a record's bit)
	v.size = width;
	for (idx_t k = 0; k < count; k++) {
		if (nulls[k]) {
			st.AppendNull();
		} else {
			v.data = values + k * width;
			AppendValue(c, st, v);
		}
	}
	column_staged_[column] = count;
}

void RecordStager::StageColumnBytes(size_t column, const uint8_t *const *data, const uint32_t *sizes, const bool *nulls,
									idx_t count) {
	if (!begun_ || column >= columns_.size() || count_ + count > STANDARD_VECTOR_SIZE) {
		throw InternalException("backup: RecordStager::StageColumnBytes on a chunk that is %s",
								!begun_						? "not begun"
								: column >= columns_.size() ? "of fewer columns"
															: "full");
	}
	column_staged_.resize(columns_.size(), 0);
	if (column_staged_[column] != 0) {
		throw InternalException("backup: RecordStager::StageColumnBytes: %s staged twice", columns_[column].name);
	}
	if (arena_.Column(column).count != count_) {
		throw InternalException(
			"backup: RecordStager::StageColumnBytes: %s holds %d rows of a chunk of %d (spoiled by "
			"an error)",
			columns_[column].name, static_cast<int>(arena_.Column(column).count), static_cast<int>(count_));
	}
	Column &c = columns_[column];
	const uint32_t width = StageWidth(column);
	// From the file, not the caller: a value no value of the column is is the file's error, named -- every value
	// checked before any is staged, so a refused round leaves the column as it was and the caller can stage it
	// again (its NULLs: spec 088 D5).
	for (idx_t k = 0; k < count; k++) {
		if (nulls[k]) {
			continue;
		}
		if (width != 0 && sizes[k] != width) {
			throw FormatError("backup: " + c.name + " is " + std::to_string(width) + " bytes wide, a value " +
							  std::to_string(sizes[k]));
		}
		if (sizes[k] > codec::staging::MAX_STAGING_PAYLOAD_BYTES) {
			throw FormatError("backup: " + c.name + " holds a value of " + std::to_string(sizes[k]) +
							  " bytes, past the most a staging holds");
		}
		if (c.arm == StageArm::Utf16 && (sizes[k] & 1)) {
			throw FormatError("backup: " + c.name + " holds " + std::to_string(sizes[k]) +
							  " bytes, not a whole number of UTF-16 units");
		}
	}
	spoiled_ = true;
	ColumnStaging &st = arena_.Column(column);
	ValueRef v;
	v.state = ValueState::Default;	// a value of its own (the Bit arm reads its byte, not a record's bit)
	for (idx_t k = 0; k < count; k++) {
		if (nulls[k]) {
			st.AppendNull();
			continue;
		}
		v.data = data[k];
		v.size = sizes[k];
		AppendValue(c, st, v);
	}
	column_staged_[column] = count;
}

void RecordStager::CommitColumns(idx_t count) {
	if (!begun_ || !graph_.empty() || count_ + count > STANDARD_VECTOR_SIZE) {
		throw InternalException("backup: RecordStager::CommitColumns on a chunk that is %s", !begun_ ? "not begun"
																							 : !graph_.empty()
																								 ? "of $ columns"
																								 : "full");
	}
	column_staged_.resize(columns_.size(), 0);
	for (size_t i = 0; i < columns_.size(); i++) {
		if (column_staged_[i] != count || arena_.Column(i).count != count_ + count) {
			throw InternalException("backup: RecordStager::CommitColumns(%d): %s was given %d values",
									static_cast<int>(count), columns_[i].name, static_cast<int>(column_staged_[i]));
		}
		column_staged_[i] = 0;
	}
	count_ += count;
	spoiled_ = false;
}

void RecordStager::MarkNeeded(std::vector<bool> &needed) const {
	if (!layout_) {
		throw InternalException("backup: RecordStager::MarkNeeded with no layout");
	}
	needed.assign(layout_->columns.size(), false);
	for (const auto &c : columns_) {
		needed[c.layout_index] = true;
	}
	for (const auto &g : graph_) {
		needed[g.id_index] = true;
		if (g.object_column) {
			needed[g.object_index] = true;
		}
	}
}

void RecordStager::AppendGraph(const GraphColumn &g, const RowRecord &row) {
	Vector &out = *graph_targets_[static_cast<size_t>(&g - graph_.data())];
	const auto fixed = [&](size_t index, void *value, uint32_t size) {
		const ValueRef v = row.Locate(*layout_, index);
		if (v.state == ValueState::Null) {
			return false;
		}
		if (v.state == ValueState::OffRow || v.size != size) {
			throw FormatError("backup: " + g.name + " is computed from a value of " + std::to_string(v.size) +
							  " bytes, not " + std::to_string(size));
		}
		std::memcpy(value, v.data, size);
		return true;
	};
	int64_t id = 0;
	int32_t object = 0;
	const std::string *prefix = nullptr;
	if (fixed(g.id_index, &id, sizeof(id))) {
		// An end's table dropped since: the server gives NULL.
		prefix = !g.object_column								  ? g.own
				 : fixed(g.object_index, &object, sizeof(object)) ? graph_names_->Find(object)
																  : nullptr;
	}
	if (!prefix) {
		FlatVector::SetNull(out, count_, true);
		return;
	}
	const std::string text = GraphIdText(*prefix, id);
	FlatVector::GetDataMutable<string_t>(out)[count_] = StringVector::AddString(out, text);
	staged_bytes_ += text.size();
}

void RecordStager::Append(const RecordView &record) {
	if (!layout_) {
		throw InternalException("backup: RecordStager::Append with no layout");
	}
	Append(RowRecord::Fixed(record, *layout_));
}

void RecordStager::Append(const RowRecord &row) {
	if (!begun_ || spoiled_ || !layout_ || count_ == STANDARD_VECTOR_SIZE) {
		throw InternalException("backup: RecordStager::Append on a chunk that is %s", !begun_	 ? "not begun"
																					  : spoiled_ ? "spoiled by an error"
																					  : !layout_ ? "of no layout"
																								 : "full");
	}
	if (!prepared_valid_ || prepared_record_ != row.data) {
		PrepareRow(row);  // a caller that reserves nothing for it (tests), or another record than prepared
	}
	prepared_valid_ = false;
	// Set until the row is whole: a throw below leaves a chunk with part of a row.
	spoiled_ = true;
	for (size_t i = 0; i < columns_.size(); i++) {
		Column &c = columns_[i];
		ColumnStaging &st = arena_.Column(i);
		const ValueRef v = row.Locate(*layout_, c.layout_index);
		switch (v.state) {
		case ValueState::Null:
			st.AppendNull();
			break;
		case ValueState::Inline:
			if (prepared_[i].entry) {
				AppendEntry(c, st, prepared_[i]);
				break;
			}
			if (c.value_prefix) {
				// UseValuePrefix: the prefix, then the value.
				if (v.size == 0 || v.data[0] != VALUE_PREFIX_INLINE) {
					throw FormatError(
						"backup: " + c.name + "'s value in the row " +
						(v.size == 0 ? std::string("is empty") : "begins with byte " + std::to_string(v.data[0])) +
						", not a columnstore value's prefix 0x21");
				}
				ValueRef value = v;
				value.data++;
				value.size--;
				AppendValue(c, st, value);
				break;
			}
			AppendValue(c, st, v);
			break;
		case ValueState::OffRow:
			if (c.arm != StageArm::Utf16 && c.arm != StageArm::Bytes) {
				throw FormatError("backup: " + c.name +
								  " is a fixed-width column whose value is marked as stored off row");
			}
			if (prepared_[i].oversized) {
				if (c.meta.IsVectorWire()) {
					if (c.vector_notes.malformed++ == 0) {
						c.vector_notes.first_malformed = codec::sql_vector::VectorStatus::WrongLength;
					}
				} else if (c.variant_notes.malformed++ == 0) {
					c.variant_notes.first_malformed = "a sql_variant value of " + std::to_string(prepared_[i].length) +
													  " bytes stored off row, longer than any (" +
													  std::to_string(tds::SQL_VARIANT_MAX_BYTES) + ")";
				}
				st.AppendNull();
			} else if (prepared_[i].direct) {
				AppendDirect(i, c, st, prepared_[i]);
			} else if (prepared_[i].stream) {
				AppendStream(i, c, st, prepared_[i]);
			} else {
				AppendOffRow(c, st, prepared_[i]);
			}
			break;
		case ValueState::Default:
			AppendValue(c, st, v);
			break;
		}
	}
	for (const auto &g : graph_) {
		AppendGraph(g, row);
	}
	if (map_off_row_) {
		// The map is staged for the chunk too (the scan keeps it until the chunk is written): it counts
		// toward Full() like a value, so a chunk of deep trees' maps closes on its bytes (review of S3).
		payload_bytes_ += row_lob_map_.size();
		staged_bytes_ += row_lob_map_.size();
	}
	spoiled_ = false;
	count_++;
}

std::vector<RecordStager::TypeNote> RecordStager::TypeNotes() const {
	std::vector<TypeNote> notes;
	for (const auto &col : columns_) {
		const auto &v = col.variant_notes;
		if (col.spatial_notes.not_geometry + col.spatial_notes.malformed + col.hierarchyid_notes.malformed +
				v.malformed + v.unknown_collation + v.invalid_utf8 + col.vector_notes.malformed + col.out_of_range +
				col.json_notes.malformed + col.xml_notes.malformed >
			0) {
			const std::string type = col.meta.variant_disk_form ? "sql_variant"
									 : col.meta.IsVectorWire()	? "vector"
									 : col.counts_out_of_range	? "datetime2(7)"
									 : col.json					? "json"
									 : col.xml					? "xml"
																: col.meta.udt_type_name;
			TypeNote note{col.name, type, col.spatial_notes, col.hierarchyid_notes, v, col.vector_notes};
			note.out_of_range = col.out_of_range;
			note.json = col.json_notes;
			note.xml = col.xml_notes;
			notes.push_back(std::move(note));
		}
	}
	return notes;
}

void RecordStager::FinalizeChunk(DataChunk &out) {
	FinalizeChunk();
	out.SetChildCardinality(count_);
}

void RecordStager::FinalizeChunk() {
	if (!begun_ || spoiled_) {
		throw InternalException("backup: RecordStager::FinalizeChunk on a chunk %s",
								begun_ ? "spoiled by an error" : "not begun");
	}
	begun_ = false;
	for (size_t i = 0; i < columns_.size(); i++) {
		const ColumnStaging &st = arena_.Column(i);
		// A spatial, hierarchyid, sql_variant or vector column's notes kept across chunks (spec 093 T8: a
		// value the kernel cannot read is NULL, its row read).
		codec::staging::FinalizeStagedColumn(columns_[i].ops.kernel, st, count_, columns_[i].meta, *targets_[i],
											 &columns_[i].variant_notes, &columns_[i].spatial_notes,
											 &columns_[i].hierarchyid_notes, &columns_[i].vector_notes,
											 &columns_[i].json_notes, &columns_[i].xml_notes);
		if (columns_[i].counts_out_of_range) {
			// Spec 093 T8c, as RowStager counts D8's: the kernel's NULLs are in the mask before the staged
			// validity is ANDed in, so its NULLs now are exactly the values that did not fit TIMESTAMP_NS.
			const ValidityMask &kernel_nulls = FlatVector::Validity(*targets_[i]);
			if (!kernel_nulls.CannotHaveNull()) {
				columns_[i].out_of_range += count_ - kernel_nulls.CountValid(count_);
			}
		}
		codec::staging::PublishStagedValidity(st, count_, *targets_[i]);
	}
	// The values written straight into their vectors, over their placeholders.
	for (const auto &d : direct_values_) {
		FlatVector::GetDataMutable<string_t>(*targets_[d.column])[d.row] = d.value;
	}
	direct_values_.clear();

	arena_.EndChunk();
	// A value stored off row may have grown a column's buffer far past what its next chunk needs; what
	// a task keeps between calls stays about one reservation (D17), so the excess goes now.
	for (size_t i = 0; i < columns_.size(); i++) {
		ColumnStaging &st = arena_.Column(i);
		if (!st.payload_bounded && st.buffer.capacity() > RETAINED_STAGING_BYTES) {
			// A first buffer kept, as Configure leaves one: a chunk of empty values still has storage.
			codec::staging::PayloadBuffer fresh(st.buffer.get_allocator());
			fresh.resize(codec::staging::STAGING_INITIAL_PAYLOAD_BYTES);
			st.buffer.swap(fresh);
		}
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
