#include "backup/backup_system_tables.hpp"

#include "backup/backup_cd_record.hpp"
#include "backup/backup_cd_writer.hpp"
#include "backup/backup_iam.hpp"
#include "backup/backup_versions.hpp"

#include <algorithm>
#include <exception>
#include <initializer_list>
#include <limits>
#include <map>
#include <mutex>
#include <set>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

// The bootstrap tables' allocation units: m_indexId << 48 | m_objId << 16 of their pages' headers
// (sysallocunits' is its first page's; measured 2017-2025, and E1's BOOT_TABLES).
constexpr uint64_t AU_SYSROWSETS = 5ull << 16;
constexpr uint64_t AU_SYSSCHOBJS = (1ull << 48) | (34ull << 16);
constexpr uint64_t AU_SYSCOLPARS = (1ull << 48) | (41ull << 16);
constexpr uint64_t AU_SYSRSCOLS = 3ull << 16;

// A forwarded record's back pointer: u16 0x0400, then the original RID (u32 page, u16 file, u16 slot).
constexpr uint16_t BACK_POINTER_TAG = 0x0400;
constexpr uint16_t BACK_POINTER_BYTES = 10;

// A physical column is numbered by a 16-bit null bit.
constexpr size_t MAX_PHYSICAL_COLUMNS = 65535;
//! The rscolids of the columns the engine adds to a table's rows, with no syscolpars row (change tracking's).
constexpr int32_t INTERNAL_RSCOLID = 0x08000000;

PhysicalColumn Literal(const char *name, uint8_t xtype, int16_t offset, uint16_t null_bit, uint16_t length = 0) {
	PhysicalColumn c;
	c.name = name;
	c.xtype = xtype;
	c.offset = offset;
	c.null_bit = null_bit;
	c.length = length;
	c.status = 0x80;
	return c;
}

RowsetLayout LiteralLayout(const char *table, std::vector<PhysicalColumn> columns) {
	RowsetLayout l;
	l.table = table;
	l.columns = std::move(columns);
	return l;
}

// spec 085 § Rules, catalog: the fields the reader takes, at their record offsets.
const std::map<std::string, RowsetLayout> &Literals() {
	static const std::map<std::string, RowsetLayout> literals = {
		{"sysallocunits",
		 LiteralLayout("sysallocunits",
					   {Literal("auid", XTYPE_BIGINT, 4, 1), Literal("type", XTYPE_TINYINT, 12, 2),
						Literal("ownerid", XTYPE_BIGINT, 13, 3), Literal("status", XTYPE_INT, 21, 4),
						Literal("fgid", XTYPE_SMALLINT, 25, 5), Literal("pgfirst", XTYPE_BINARY, 27, 6, 6),
						Literal("pgroot", XTYPE_BINARY, 33, 7, 6), Literal("pgfirstiam", XTYPE_BINARY, 39, 8, 6)})},
		{"sysrowsets",
		 LiteralLayout("sysrowsets",
					   {Literal("rowsetid", XTYPE_BIGINT, 4, 1), Literal("ownertype", XTYPE_TINYINT, 12, 2),
						Literal("idmajor", XTYPE_INT, 13, 3), Literal("idminor", XTYPE_INT, 17, 4),
						Literal("numpart", XTYPE_INT, 21, 5), Literal("status", XTYPE_INT, 25, 6),
						Literal("rcrows", XTYPE_BIGINT, 31, 8), Literal("cmprlevel", XTYPE_TINYINT, 39, 9)})},
		{"sysschobjs",
		 LiteralLayout("sysschobjs",
					   {Literal("id", XTYPE_INT, 4, 1), Literal("name", XTYPE_NVARCHAR, -1, 2, 256),
						Literal("nsid", XTYPE_INT, 8, 3), Literal("status", XTYPE_INT, 13, 5),
						Literal("type", XTYPE_CHAR, 17, 6, 2), Literal("pid", XTYPE_INT, 19, 7),
						Literal("created", XTYPE_DATETIME, 28, 10), Literal("modified", XTYPE_DATETIME, 36, 11),
						// Spec 101 part 2: status2, its 0x8 a memory-optimized table (OBJTAB2_HEKATON).
						Literal("status2", XTYPE_INT, 44, 12)})},
		{"syscolpars",
		 LiteralLayout("syscolpars", {Literal("id", XTYPE_INT, 4, 1), Literal("number", XTYPE_SMALLINT, 8, 2),
									  Literal("colid", XTYPE_INT, 10, 3), Literal("name", XTYPE_NVARCHAR, -1, 4, 256),
									  Literal("xtype", XTYPE_TINYINT, 14, 5), Literal("utype", XTYPE_INT, 15, 6),
									  Literal("length", XTYPE_SMALLINT, 19, 7), Literal("prec", XTYPE_TINYINT, 21, 8),
									  Literal("scale", XTYPE_TINYINT, 22, 9), Literal("collationid", XTYPE_INT, 23, 10),
									  Literal("status", XTYPE_INT, 27, 11)})},
		{"sysrscols",
		 LiteralLayout("sysrscols",
					   {Literal("rsid", XTYPE_BIGINT, 4, 1), Literal("rscolid", XTYPE_INT, 12, 2),
						Literal("hbcolid", XTYPE_INT, 16, 3), Literal("ti", XTYPE_INT, 28, 5),
						Literal("cid", XTYPE_INT, 32, 6), Literal("ordkey", XTYPE_SMALLINT, 36, 7),
						Literal("status", XTYPE_INT, 40, 9), Literal("offset", XTYPE_INT, 44, 10),
						Literal("nullbit", XTYPE_INT, 48, 11), Literal("bitpos", XTYPE_SMALLINT, 52, 12)})},
	};
	return literals;
}

const char *const BOOTSTRAP_ORDER[] = {"sysallocunits", "sysrowsets", "sysschobjs", "syscolpars", "sysrscols"};

std::string XtypeName(uint8_t xtype) {
	return "xtype " + std::to_string(xtype);
}

std::string ColumnName(const RowsetLayout &layout, size_t column) {
	return layout.table + "." + layout.columns[column].name;
}

uint16_t SlotOffset(const Page &page, uint16_t slot) {
	const size_t at = PAGE_SIZE - 2 - 2 * static_cast<size_t>(slot);
	return static_cast<uint16_t>(page.bytes[at] | (page.bytes[at + 1] << 8));
}

// CheckedSlotOffsets' body.
std::vector<uint16_t> SlotOffsets(const Page &page, const std::string &what, bool cd_records) {
	if (page.bytes.size() != PAGE_SIZE) {
		throw FormatError("backup: " + what + " holds " + std::to_string(page.bytes.size()) + " bytes, not a page's " +
						  std::to_string(PAGE_SIZE));
	}
	if (static_cast<size_t>(page.header.slot_count) * 2 + PAGE_HEADER_SIZE > PAGE_SIZE) {
		throw FormatError("backup: " + what + " has " + std::to_string(page.header.slot_count) +
						  " slots, more than an 8 KB page holds");
	}
	std::vector<uint16_t> by_slot(page.header.slot_count, 0);
	std::vector<uint16_t> live;
	live.reserve(page.header.slot_count);
	for (uint16_t s = 0; s < page.header.slot_count; s++) {
		const uint16_t offset = SlotOffset(page, s);
		if (offset >= PAGE_HEADER_SIZE) {
			by_slot[s] = offset;
			live.push_back(offset);
		}
	}
	// Two slots at one record would hand it out twice (and a crafted page could alias every slot).
	std::sort(live.begin(), live.end());
	if (std::adjacent_find(live.begin(), live.end()) != live.end()) {
		throw FormatError("backup: " + what + " has two slots pointing to one record");
	}
	if (cd_records) {
		return by_slot;	 // a CD record's end is checked as it is read (CompressedPageRows, the scan)
	}
	// Records lie apart: a FixedVar record ends at or before the next record's start (its variable
	// columns are bounded by the slot array alone otherwise, so one could take the next record's bytes
	// as its own value; review of #549).
	for (size_t i = 0; i + 1 < live.size(); i++) {
		const RecordView record =
			ReadRecord(page.bytes.data(), PAGE_SIZE, PAGE_SIZE - 2u * page.header.slot_count, live[i], what.c_str());
		const uint32_t end = static_cast<uint32_t>(live[i]) + record.End();
		if (record.End() != 0 && end > live[i + 1]) {
			throw FormatError("backup: " + what + " has a record at offset " + std::to_string(live[i]) +
							  " that runs past the next record's start (" + std::to_string(live[i + 1]) + ")");
		}
	}
	return by_slot;
}

//! A record with a version tag (accelerated database recovery) as its row is without the aborted transactions: false
//! for no row; `rebuilt` when it is in `out.bytes`. One whose version is not found is read as it lies, and noted.
bool ResolveRow(const Page &page, PageVersions &versions, uint16_t offset, TaggedForm form, const std::string &what,
				ResolvedRecord &out, bool &rebuilt, const PageCompression *ci = nullptr) {
	rebuilt = false;
	const uint8_t *record = page.bytes.data() + offset;
	VersionResolver *resolver = PageVersions::Tagged(record, form) ? versions.Of(page) : nullptr;
	if (!resolver) {
		return true;
	}
	resolver->Resolve(record, PAGE_SIZE - 2u * page.header.slot_count - offset, form, what.c_str(), out, nullptr, ci);
	if (out.outcome == ResolvedRecord::Outcome::NotFound) {
		page.versions->NoteUnresolved(what + ": " + out.why);
	}
	rebuilt = out.outcome == ResolvedRecord::Outcome::Rebuilt;
	return out.outcome != ResolvedRecord::Outcome::NoRow;
}

//! The rows of a ROW- or PAGE-compressed rowset's page (spec 086): CD records, each value put in its uncompressed
//! form by CdRow -- the scan's reading -- a PAGE page's symbols and prefixes through its compression information
//! (header flag 0x80). Ghosts and stubs skipped, as the FixedVar path skips them; `offsets` the live records'
//! starts, sorted: a record ends at or before the next one's start.
void CompressedPageRows(const Page &page, const RowsetLayout &layout, const std::vector<uint16_t> &offsets,
						const std::string &what, const std::function<void(const SystemRow &)> &row) {
	const size_t slot_array = PAGE_SIZE - 2u * page.header.slot_count;
	PageCompression ci;
	if (layout.compression == 2 && (page.header.type_flags & 0x80)) {
		ReadPageCompression(page.bytes.data(), PAGE_SIZE, slot_array, what.c_str(), ci);
		if (!offsets.empty() && offsets.front() < ci.end) {
			throw FormatError("backup: " + what + " has a record at offset " + std::to_string(offsets.front()) +
							  " inside its compression information (to " + std::to_string(ci.end) + ")");
		}
	}
	CdRecord cd;
	CdRow values;
	PageVersions versions;
	ResolvedRecord resolved;
	SystemRow out;
	for (uint16_t s = 0; s < page.header.slot_count; s++) {
		const uint16_t offset = SlotOffset(page, s);
		if (offset < PAGE_HEADER_SIZE) {
			continue;  // a freed slot
		}
		ReadCdRecord(page.bytes.data(), PAGE_SIZE, slot_array, offset, what.c_str(), cd);
		if (CdRoundTripChecked()) {	 // test-only (spec 090 PR 4c)
			CheckCdRoundTrip(cd, ci.present ? &ci : nullptr, what.c_str());
		}
		auto next = std::upper_bound(offsets.begin(), offsets.end(), offset);
		if (next != offsets.end() && static_cast<uint32_t>(offset) + cd.end > *next) {
			throw FormatError("backup: " + what + " has a record at offset " + std::to_string(offset) +
							  " that runs past the next record's start (" + std::to_string(*next) + ")");
		}
		bool rebuilt = false;
		if (!ResolveRow(page, versions, offset, TaggedForm::Compressed, what, resolved, rebuilt, &ci)) {
			continue;
		}
		if (rebuilt) {
			ReadCdBytes(resolved.bytes.data(), resolved.bytes.size(), what.c_str(), cd);
		}
		if (cd.kind == CdRecord::Kind::Ghost || cd.kind == CdRecord::Kind::Stub) {
			continue;  // ghosts, stubs (the row is read where it lives)
		}
		const bool page_form = ci.present && !(rebuilt && resolved.row_form);
		values.Read(cd, layout, nullptr, page_form ? &ci : nullptr);
		out.values = DecodeRow(RowRecord::Compressed(cd, values), layout);
		out.page = page.header.page_id;
		out.slot = s;
		row(out);
	}
}

// The data records of one page through `layout`, each handed to `row`: FixedVar ones, or a compressed
// rowset's CD ones (CompressedPageRows).
void PageRows(const Page &page, const RowsetLayout &layout, const std::function<void(const SystemRow &)> &row) {
	const std::string what = layout.table + " page " + page.header.page_id.ToString();
	const bool cd = layout.compression == 1 || layout.compression == 2;
	const std::vector<uint16_t> by_slot = SlotOffsets(page, what, cd);
	if (cd) {
		std::vector<uint16_t> offsets;
		for (uint16_t offset : by_slot) {
			if (offset != 0) {
				offsets.push_back(offset);
			}
		}
		std::sort(offsets.begin(), offsets.end());
		CompressedPageRows(page, layout, offsets, what, row);
		return;
	}
	PageVersions versions;
	ResolvedRecord resolved;
	SystemRow out;
	for (uint16_t s = 0; s < page.header.slot_count; s++) {
		if (by_slot[s] == 0) {
			continue;  // a freed slot
		}
		RecordView record = ReadSlot(page.bytes.data(), PAGE_SIZE, page.header.slot_count, s, what.c_str());
		bool rebuilt = false;
		if (!ResolveRow(page, versions, by_slot[s], TaggedForm::FixedVar, what, resolved, rebuilt)) {
			continue;
		}
		if (rebuilt) {
			record = ReadRecordBytes(resolved.bytes.data(), resolved.bytes.size(), 0, what.c_str());
		}
		if (record.Type() != 0 && record.Type() != 1) {
			continue;  // ghosts, stubs, index and LOB records
		}
		out.values = DecodeRecord(record, layout);
		out.page = page.header.page_id;
		out.slot = s;
		row(out);
	}
}

// The live level-0 data pages of `unit`'s IAM chain, each handed to `page_fn`; `table` names it.
void ForEachDataPage(const PageStore &store, const SysAllocUnit &unit, const std::string &table,
					 const std::function<void(const Page &)> &page_fn) {
	const std::vector<PagePointer> pages = UnitPages(store, unit);
	// Spec 097 D8: an extent read once (the chain lists an extent's pages together), its pages taken from it -- a
	// container block decoded once, not per page --, the extents read side by side a window at a time (RunSideBySide:
	// DuckDB's ASYNC pool; over a remote file each its own fetch, where they followed one another: the open's and a
	// columnstore's metadata 0.2 s a page at 100 ms), then handed over in the chain's order. An extent's error is
	// raised where its pages come, as the read one after another raised it.
	struct Run {
		uint16_t file;
		uint32_t first;
		size_t from;
		size_t to;	// its pages in `pages`: [from, to)
	};
	std::vector<Run> runs;
	for (size_t i = 0; i < pages.size(); i++) {
		const uint32_t first = pages[i].page - pages[i].page % PAGES_PER_EXTENT;
		if (runs.empty() || runs.back().file != pages[i].file || runs.back().first != first) {
			runs.push_back(Run{pages[i].file, first, i, i + 1});
		} else {
			runs.back().to = i + 1;
		}
	}
	// Spec 090 over recovered pages: a page the tail last laid out for no rows -- an index's interior page a split
	// laid out (the oracle's ddl_window: a catalog table's) -- that recovery holds no state of is passed over, as a
	// recovered table's scan passes it (RecoveredPages::rowless), and so is any of a catalog table read as copied
	// (`as_copied`, as the copy's catalog is read). Any other page with no state and no copy of its own is refused:
	// passed over, its rows would be missing from the final catalog (review of PR 2). A page that does not decrypt is
	// no such page.
	const RecoveredPages *recovered = store.Recovered();
	if (recovered) {
		auto u = recovered->Meta().unrecovered.find(unit.auid);
		if (u != recovered->Meta().unrecovered.end()) {
			throw FormatError("backup: the catalog table " + table + " " + CATALOG_NOT_RECOVERED + " (" + u->second +
							  "): the final catalog would hold its rows as copied beside recovered ones");
		}
	}
	const bool as_copied = recovered && recovered->Meta().as_copied.count(unit.auid);
	// A FormatError, not a pending page's: the recovered pages do not change, so the recovery keeps it.
	auto passed_over = [&](const PagePointer &at, const FormatError &e) {
		if (!as_copied && !recovered->Meta().rowless.count(RecoveredPages::Key(at.file, at.page))) {
			throw FormatError("backup: " + table + ": page " + at.ToString() +
							  " holds rows of it that recovery has no state of (" + e.what() + ")");
		}
		return false;
	};
	// Spec 090 C2a: a log version's copies (LogVersionCopy) are no state -- it is read under recovery only, its final
	// catalog over recovered pages --, and its path's log backups may carry allocation pages newer than them (a
	// BULK_LOGGED window's extent 0): a page the path laid out after them is pending there, passed over -- the copy's
	// catalog then holds the base's rows of the table, the recovered one every row.
	const bool log_copy = store.LogVersionCopy();
	auto read_in = [&](const ExtentCopy &extent, const PagePointer &at, Page &out) {
		if (!recovered && !log_copy) {
			return ReadUnitDataPageIn(store, extent, unit, at, table, out);
		}
		try {
			return ReadUnitDataPageIn(store, extent, unit, at, table, out);
		} catch (UnreadablePageError &) {
			throw;
		} catch (PendingPageError &e) {
			return recovered ? passed_over(at, e) : false;
		} catch (ZeroCopyError &e) {
			if (!recovered) {
				throw;
			}
			return passed_over(at, e);
		}
	};
	constexpr size_t WINDOW = 32;  // extents: 2 MB of pages held at once
	Page page;
	for (size_t w = 0; w < runs.size(); w += WINDOW) {
		const size_t n = std::min(WINDOW, runs.size() - w);
		std::vector<ExtentCopy> copies(n);
		std::vector<char> live(n, 0);
		std::vector<std::exception_ptr> errors(n);
		std::vector<std::function<void()>> jobs;
		for (size_t k = 0; k < n; k++) {
			jobs.push_back([&, k]() {
				const Run &r = runs[w + k];
				try {
					live[k] = store.LoadExtent(r.file, pages[r.from].page, copies[k]) ? 1 : 0;
				} catch (...) {
					errors[k] = std::current_exception();
				}
			});
		}
		RunSideBySide(jobs);
		for (size_t k = 0; k < n; k++) {
			const Run &r = runs[w + k];
			if (errors[k]) {
				try {
					std::rethrow_exception(errors[k]);
				} catch (FormatError &e) {
					e.AddContext(" (reading " + table + ")");
					throw;
				}
			}
			if (live[k]) {
				for (size_t i = r.from; i < r.to; i++) {
					if (read_in(copies[k], pages[i], page)) {
						page_fn(page);
					}
				}
				continue;
			}
			// Its first listed page not live: the rest of its pages one at a time, as before.
			ExtentCopy extent;
			bool have_extent = false;
			for (size_t i = r.from + 1; i < r.to; i++) {
				if (!have_extent) {
					try {
						if (!store.LoadExtent(pages[i].file, pages[i].page, extent)) {
							continue;  // not live
						}
					} catch (FormatError &e) {
						e.AddContext(" (reading " + table + ")");
						throw;
					}
					have_extent = true;
				}
				if (read_in(extent, pages[i], page)) {
					page_fn(page);
				}
			}
		}
	}
}

// The value of a NOT NULL bootstrap field.
const SystemValue &Required(const RowsetLayout &layout, const SystemRow &row, size_t column) {
	const SystemValue &v = row.values[column];
	if (v.is_null) {
		throw FormatError("backup: " + ColumnName(layout, column) + " is NULL in the row at " + row.page.ToString() +
						  " slot " + std::to_string(row.slot) + ", a column the server never leaves NULL");
	}
	return v;
}

int64_t RequiredInt(const RowsetLayout &layout, const SystemRow &row, size_t column) {
	return ValueInt(layout, column, Required(layout, row, column));
}

void RequireSize(const RowsetLayout &layout, size_t column, const SystemValue &value, size_t size) {
	if (value.bytes.size() != size) {
		throw FormatError("backup: " + ColumnName(layout, column) + " holds " + std::to_string(value.bytes.size()) +
						  " bytes, where its type takes " + std::to_string(size));
	}
}

//! How a type's fixed width is found: its own bytes, a time part's by its scale (and `bytes` beside it),
//! a decimal's by its precision, the declared length, none (a variable type), or a type not known here.
enum class WidthRule : uint8_t { Unknown, Bytes, Time, Decimal, Declared, Variable };

struct FixedWidth {
	WidthRule rule = WidthRule::Unknown;
	uint8_t bytes = 0;
};

//! Each xtype's rule, so a width is one lookup.
struct FixedWidths {
	FixedWidth of[256];
	void Set(std::initializer_list<uint8_t> xtypes, WidthRule rule, uint8_t bytes = 0) {
		for (const uint8_t xtype : xtypes) {
			of[xtype].rule = rule;
			of[xtype].bytes = bytes;
		}
	}
	FixedWidths() {
		Set({XTYPE_TINYINT, XTYPE_BIT}, WidthRule::Bytes, 1);
		Set({XTYPE_SMALLINT}, WidthRule::Bytes, 2);
		Set({XTYPE_DATE}, WidthRule::Bytes, 3);
		Set({XTYPE_INT, XTYPE_SMALLDATETIME, XTYPE_REAL, XTYPE_SMALLMONEY}, WidthRule::Bytes, 4);
		Set({XTYPE_BIGINT, XTYPE_DATETIME, XTYPE_FLOAT, XTYPE_MONEY, XTYPE_TIMESTAMP}, WidthRule::Bytes, 8);
		Set({XTYPE_UNIQUEIDENTIFIER}, WidthRule::Bytes, 16);
		Set({XTYPE_TIME}, WidthRule::Time, 0);
		Set({XTYPE_DATETIME2}, WidthRule::Time, 3);
		Set({XTYPE_DATETIMEOFFSET}, WidthRule::Time, 5);
		Set({XTYPE_DECIMAL, XTYPE_NUMERIC}, WidthRule::Decimal);
		Set({XTYPE_BINARY, XTYPE_CHAR, XTYPE_NCHAR}, WidthRule::Declared);
		Set({XTYPE_VARBINARY, XTYPE_VARCHAR, XTYPE_NVARCHAR, XTYPE_IMAGE, XTYPE_TEXT, XTYPE_NTEXT, XTYPE_SQL_VARIANT,
			 XTYPE_XML},
			WidthRule::Variable);
		// XTYPE_CLR is in neither set. A user type of Format.Native is stored at a fixed offset, but sysrscols
		// describes it as binary of its size, so its width is binary's (measured on 2022 and 2025;
		// CheckDeclaredType); the other CLR types are variable columns. Were a CLR xtype ever at a fixed offset,
		// it would take the length sysrscols gives it (WidthRule::Unknown), as a type the reader does not know.
	}
};

//! Built at its first use, not at load: a layout can be asked for its widths from another file's
//! initializer.
const FixedWidth &FixedWidthOf(uint8_t xtype) {
	static const FixedWidths widths;
	return widths.of[xtype];
}

//! A time part's bytes by its scale (fractional digits 0-7), the server's storage sizes.
uint16_t TimePartBytes(const PhysicalColumn &c, const std::string &table) {
	if (c.scale > 7) {
		throw FormatError("backup: " + table + "." + c.name + " is a " + XtypeName(c.xtype) + " of scale " +
						  std::to_string(c.scale) + ", past 7");
	}
	return c.scale <= 2 ? 3 : c.scale <= 4 ? 4 : 5;
}

//! A decimal's bytes: a sign byte, then the mantissa in 4, 8, 12 or 16 bytes by precision.
uint16_t DecimalBytes(const PhysicalColumn &c, const std::string &table) {
	if (c.precision < 1 || c.precision > 38 || c.scale > c.precision) {
		throw FormatError("backup: " + table + "." + c.name + " is a " + XtypeName(c.xtype) + " of precision " +
						  std::to_string(c.precision) + " and scale " + std::to_string(c.scale));
	}
	return c.precision <= 9 ? 5 : c.precision <= 19 ? 9 : c.precision <= 28 ? 13 : 17;
}

}  // namespace

std::vector<uint16_t> CheckedSlotOffsets(const Page &page, const std::string &what, bool cd_records) {
	return SlotOffsets(page, what, cd_records);
}

uint16_t PhysicalColumn::FixedLength(const std::string &table) const {
	const FixedWidth width = FixedWidthOf(xtype);
	switch (width.rule) {
	case WidthRule::Bytes:
		return width.bytes;
	case WidthRule::Time:
		return static_cast<uint16_t>(TimePartBytes(*this, table) + width.bytes);
	case WidthRule::Decimal:
		return DecimalBytes(*this, table);
	case WidthRule::Declared:
		return length;
	case WidthRule::Variable:
		// A variable type is never at a fixed offset: named, not read as `length` bytes of the fixed part
		// (the system tables' decoder takes the width from here too; review of #552).
		throw FormatError("backup: " + table + "." + name + " is a " + XtypeName(xtype) +
						  ", a variable type, at a fixed offset");
	case WidthRule::Unknown:
		break;
	}
	if (length > 0) {
		return length;	// a type the reader does not know: its bytes, as wide as sysrscols says
	}
	throw FormatError("backup: " + table + "." + name + " is a fixed column of " + XtypeName(xtype) +
					  ", a type the record decoder does not know, with no length given");
}

bool KnownVariableXtype(uint8_t xtype) {
	switch (xtype) {
	case XTYPE_VARBINARY:
	case XTYPE_VARCHAR:
	case XTYPE_NVARCHAR:
	case XTYPE_TEXT:
	case XTYPE_NTEXT:
	case XTYPE_IMAGE:
	case XTYPE_SQL_VARIANT:
	case XTYPE_XML:
	case XTYPE_CLR:
		return true;
	default:
		return false;
	}
}

bool KnownFixedXtype(uint8_t xtype) {
	// The types FixedLength has a width for: every rule but a variable type's and a type not known.
	const WidthRule rule = FixedWidthOf(xtype).rule;
	return rule != WidthRule::Unknown && rule != WidthRule::Variable;
}

uint16_t CiphertextLength(int32_t max_length) {
	// A value is encrypted in a form of its own, at most 17 bytes for a type of a fixed width (a decimal's; an int's is
	// the 8 of a bigint), which this bounds.
	const int32_t plain = std::max(max_length, 17);
	const int32_t cipher = 1 + 32 + 16 + (plain / 16 + 1) * 16;
	return max_length < 0 || cipher > 8000 ? 0 : static_cast<uint16_t>(cipher);
}

void SetTypeInfo(PhysicalColumn &column, uint32_t ti) {
	column.xtype = static_cast<uint8_t>(ti & 0xFF);
	column.length = 0;
	column.precision = 0;
	column.scale = 0;
	switch (column.xtype) {
	case XTYPE_DECIMAL:
	case XTYPE_NUMERIC:
		column.precision = static_cast<uint8_t>((ti >> 8) & 0xFF);
		column.scale = static_cast<uint8_t>((ti >> 16) & 0xFF);
		break;
	case XTYPE_TIME:
	case XTYPE_DATETIME2:
	case XTYPE_DATETIMEOFFSET:
		column.scale = static_cast<uint8_t>((ti >> 8) & 0xFF);
		break;
	default:
		column.length = static_cast<uint16_t>((ti >> 8) & 0xFFFF);
	}
}

const PhysicalColumn *RowsetLayout::Find(const std::string &name) const {
	for (const auto &c : columns) {
		if (c.name == name) {
			return &c;
		}
	}
	return nullptr;
}

size_t RowsetLayout::IndexOf(const std::string &name) const {
	for (size_t i = 0; i < columns.size(); i++) {
		if (columns[i].name == name) {
			return i;
		}
	}
	throw FormatError("backup: " + table + " has no column " + name);
}

size_t RowVarCount(const RecordView &record, const std::string &table) {
	const size_t var_count = record.HasVariableColumns() ? record.var_count : 0;
	if (record.Type() != RECORD_FORWARDED) {
		return var_count;
	}
	// A forwarded record: its last variable column is the back pointer (spec 085 § Rules, records).
	const size_t last = var_count - 1;
	if (var_count == 0 || !record.VarComplex(last) ||
		record.VarEnd(last) - record.VarStart(last) != BACK_POINTER_BYTES ||
		record.Var(last, "a back pointer").U16(0) != BACK_POINTER_TAG) {
		throw FormatError("backup: a forwarded record of " + table + " at offset " + std::to_string(record.offset) +
						  " has no back pointer as its last variable column");
	}
	return last;
}

RowLocation ForwardedFrom(const RecordView &record, const std::string &table) {
	const size_t last = RowVarCount(record, table);	 // checks the back pointer
	if (record.Type() != RECORD_FORWARDED) {
		throw FormatError("backup: the record of " + table + " at offset " + std::to_string(record.offset) +
						  " is of type " + std::to_string(record.Type()) + ", not a forwarded record");
	}
	const ByteReader b = record.Var(last, "a back pointer");
	RowLocation at;
	at.page.page = b.U32(2);
	at.page.file = b.U16(6);
	at.slot = b.U16(8);
	return at;
}

void IndexSparse(RowsetLayout &layout) {
	layout.sparse = false;
	layout.var_null_bits.clear();
	layout.sparse_hbcolids.clear();
	for (const auto &c : layout.columns) {
		layout.sparse = layout.sparse || c.Sparse();
		if (c.Sparse()) {
			layout.sparse_hbcolids.push_back(c.hbcolid);
		}
		if (c.offset < 0) {
			const size_t i = static_cast<size_t>(-static_cast<int32_t>(c.offset)) - 1;
			if (layout.var_null_bits.size() <= i) {
				layout.var_null_bits.resize(i + 1, 0);
			}
			// The uniquifier is not stored when it is 0, whatever its null bit says (a uniquifier is 4 bytes, not
			// complex: the vector's tag tells them apart).
			layout.var_null_bits[i] = c.Uniquifier() ? 0 : c.null_bit;
		}
	}
	std::sort(layout.sparse_hbcolids.begin(), layout.sparse_hbcolids.end());
}

namespace {

constexpr uint16_t SPARSE_VECTOR_TAG = 0x0005;
constexpr size_t SPARSE_VECTOR_HEADER = 4;	 // the tag, the count
constexpr uint16_t ROOT_POINTER_BYTES = 16;	 // a pointer to a LOB root record (E21)

// Variable index `i`'s regular column holds a value in `record`: its null bit says so (a column added after
// the record, past its column count, holds none; a record without a null bitmap holds every column).
bool VarHoldsValue(const RecordView &record, const RowsetLayout &layout, size_t i) {
	const uint16_t bit = layout.var_null_bits[i];
	if (bit == 0) {
		return false;  // no column at this index
	}
	if (!record.HasNullBitmap()) {
		return true;
	}
	return bit <= record.column_count && !record.IsNull(bit - 1);
}

uint16_t SparseU16(const uint8_t *data, size_t at) {
	return static_cast<uint16_t>(data[at] | (data[at + 1] << 8));
}

}  // namespace

SparseVector FindSparseVector(const RecordView &record, size_t var_count, const RowsetLayout &layout) {
	SparseVector s;
	if (!layout.sparse || var_count == 0) {
		return s;
	}
	// The vector follows every regular variable column stored (E24: with r1 and r2 NULL it is variable column 0,
	// with both set column 2), so it can only be the last one.
	const size_t last = var_count - 1;
	const uint16_t start = record.VarStart(last);
	const uint16_t size = static_cast<uint16_t>(record.VarEnd(last) - start);
	const uint8_t *data = record.data + start;
	const bool tagged =
		record.VarComplex(last) && size >= SPARSE_VECTOR_HEADER && SparseU16(data, 0) == SPARSE_VECTOR_TAG;
	if (!tagged) {
		if (last < layout.var_null_bits.size()) {
			return s;  // a regular column's value or NULL, kept: no vector
		}
		throw FormatError("backup: the record of " + layout.table + " at offset " + std::to_string(record.offset) +
						  " has a variable column past its table's that is not a sparse vector");
	}
	// Tagged, it is the vector whatever the null bitmap says of the regular column at its index: an empty value
	// ('', N'', 0x) closing the regular ones is not stored, as a NULL is not, and the vector takes its index
	// (review of #626, fixture sparse.sql; so does a uniquifier of 0). A regular column's complex form starts with
	// kind 2 or 4 (E24); a 16-byte root pointer (text / ntext / image, and a MAX type or xml under `large value
	// types out of row`, E21) with its blob id, whose low 16 bits were 0 in every value (E21). Where the bitmap
	// says that column holds a value, the vector must also be whole by stricter checks -- every id a sparse
	// column's of the layout, its last value ending at its end --, else, when it is a root pointer's 16 bytes, it
	// is that column; any other size is a damaged vector, refused by name (review of #626: read as no vector, the
	// row's sparse columns were NULL with nothing said).
	const bool regular_here = last < layout.var_null_bits.size() && VarHoldsValue(record, layout, last);
	const uint16_t count = SparseU16(data, 2);
	const size_t values = SPARSE_VECTOR_HEADER + 4 * static_cast<size_t>(count);
	std::string why;
	if (count == 0 || values > size) {
		why = "of " + std::to_string(count) + " columns in " + std::to_string(size) + " bytes";
	}
	size_t previous_end = values;
	for (size_t i = 0; why.empty() && i < count; i++) {
		if (i > 0 &&
			SparseU16(data, SPARSE_VECTOR_HEADER + 2 * i) <= SparseU16(data, SPARSE_VECTOR_HEADER + 2 * (i - 1))) {
			why = "whose column ids do not ascend";
			break;
		}
		const size_t end = SparseU16(data, SPARSE_VECTOR_HEADER + 2 * (count + i)) & 0x7FFF;
		if (end < previous_end || end > size) {
			why = "whose value " + std::to_string(i) + " ends at " + std::to_string(end) + ", outside " +
				  std::to_string(previous_end) + " to " + std::to_string(size);
			break;
		}
		if (regular_here && !std::binary_search(layout.sparse_hbcolids.begin(), layout.sparse_hbcolids.end(),
												static_cast<int32_t>(SparseU16(data, SPARSE_VECTOR_HEADER + 2 * i)))) {
			why = "whose column id " + std::to_string(SparseU16(data, SPARSE_VECTOR_HEADER + 2 * i)) +
				  " is no sparse column's";
			break;
		}
		previous_end = end;
	}
	if (why.empty() && regular_here && previous_end != size) {
		why = "whose values end at " + std::to_string(previous_end) + ", not at its end " + std::to_string(size);
	}
	if (!why.empty()) {
		if (regular_here && size == ROOT_POINTER_BYTES) {
			return s;
		}
		throw FormatError("backup: the record of " + layout.table + " at offset " + std::to_string(record.offset) +
						  " has a sparse vector " + why);
	}
	s.data = data;
	s.size = size;
	s.count = count;
	return s;
}

ValueRef SparseVector::Find(int32_t hbcolid) const {
	ValueRef v;
	if (!data || hbcolid < 0 || hbcolid > 0xFFFF) {
		return v;
	}
	// The ids ascend (checked by FindSparseVector): a binary search.
	size_t lo = 0;
	size_t hi = count;
	while (lo < hi) {
		const size_t mid = (lo + hi) / 2;
		const uint16_t id = SparseU16(data, SPARSE_VECTOR_HEADER + 2 * mid);
		if (id == hbcolid) {
			const size_t ends = SPARSE_VECTOR_HEADER + 2 * static_cast<size_t>(count);
			const uint16_t raw = SparseU16(data, ends + 2 * mid);
			const size_t start =
				mid == 0 ? ends + 2 * static_cast<size_t>(count) : SparseU16(data, ends + 2 * (mid - 1)) & 0x7FFF;
			v.state = (raw & 0x8000) ? ValueState::OffRow : ValueState::Inline;
			v.data = data + start;
			v.size = static_cast<uint32_t>((raw & 0x7FFF) - start);
			return v;
		}
		if (id < hbcolid) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return v;
}

ValueRef LocateValue(const RecordView &record, size_t var_count, const SparseVector &sparse, const RowsetLayout &layout,
					 size_t k) {
	const PhysicalColumn &c = layout.columns[k];
	ValueRef v;
	if (c.Dropped()) {
		return v;
	}
	if (c.Sparse()) {
		// No null bit, no place of its own: the vector's entry of its hbcolid (E24), absent = NULL. An entry
		// of a dropped column's hbcolid (DROP SPARSE, a dropped column) is never asked for.
		v = sparse.Find(c.hbcolid);
		// A type the reader does not know is read as its bytes, as at a variable index; a fixed one it knows has
		// its whole width.
		const bool fixed = KnownFixedXtype(c.xtype);
		if (v.state == ValueState::OffRow && fixed) {
			throw FormatError("backup: " + layout.table + "." + c.name + ", a sparse " + XtypeName(c.xtype) +
							  ", is off row in the record at offset " + std::to_string(record.offset));
		}
		if (v.state == ValueState::Inline && fixed) {
			// A fixed type's entry is its whole width (E24: a bit one byte, a char padded), which the stager's
			// fixed arms copy without a test.
			const uint16_t width = c.FixedLength(layout.table);
			if (v.size != width) {
				throw FormatError("backup: " + layout.table + "." + c.name + "'s sparse entry is " +
								  std::to_string(v.size) + " bytes, where its type takes " + std::to_string(width));
			}
		}
		if (v.state == ValueState::Inline) {
			v.size = c.Unpadded(v.data, v.size);
		}
		return v;
	}
	if (record.HasNullBitmap() && c.null_bit > record.column_count) {
		// Added after the record was written (a metadata-only ADD COLUMN): its default, else NULL.
		if (c.has_default) {
			v.state = ValueState::Default;
			v.data = reinterpret_cast<const uint8_t *>(c.default_bytes.data());
			v.size = c.Unpadded(v.data, static_cast<uint32_t>(c.default_bytes.size()));
		} else if (c.HasDefaultStatus()) {
			throw FormatError("backup: " + layout.table + "." + c.name +
							  " was added after a record was written, with a default the reader was not given");
		}
		return v;
	}
	if (record.HasNullBitmap() && c.null_bit >= 1 && record.IsNull(c.null_bit - 1)) {
		return v;
	}
	if (c.offset > 0) {
		const uint16_t length = c.FixedLength(layout.table);
		if (c.offset < 4) {
			throw FormatError("backup: " + layout.table + "." + c.name + " is described at offset " +
							  std::to_string(c.offset) + ", inside the record's 4-byte header");
		}
		if (c.offset + length > record.fixed_end) {
			throw FormatError("backup: " + layout.table + "." + c.name + " (" + std::to_string(length) +
							  " bytes at offset " + std::to_string(c.offset) +
							  ") lies past the fixed part of the record at offset " + std::to_string(record.offset) +
							  ", which ends at " + std::to_string(record.fixed_end));
		}
		if (c.xtype == XTYPE_BIT && c.bit_position > 7) {
			throw FormatError("backup: " + layout.table + "." + c.name + " has bit position " +
							  std::to_string(c.bit_position));
		}
		v.state = ValueState::Inline;
		v.data = record.data + c.offset;
		v.size = length;
		v.size = c.Unpadded(v.data, v.size);  // ANSI_PADDING OFF: stored padded, returned without it (E22)
		return v;
	}
	if (c.offset < 0) {
		const size_t i = static_cast<size_t>(-static_cast<int32_t>(c.offset)) - 1;
		v.state = ValueState::Inline;
		if (i >= var_count) {
			v.data = record.data;  // past the record's variable count: empty (spec 085 § Rules, records)
			return v;
		}
		const ByteReader bytes = record.Var(i, c.name.c_str());
		v.data = bytes.Data();
		v.size = static_cast<uint32_t>(bytes.Size());
		if (record.VarComplex(i)) {
			v.state = ValueState::OffRow;
		}
		return v;
	}
	throw FormatError("backup: " + layout.table + "." + c.name + " has neither a fixed offset nor a variable index");
}

std::vector<SystemValue> DecodeRecord(const RecordView &record, const RowsetLayout &layout) {
	return DecodeRow(RowRecord::Fixed(record, layout), layout);
}

std::vector<SystemValue> DecodeRow(const RowRecord &row, const RowsetLayout &layout) {
	std::vector<SystemValue> values(layout.columns.size());
	for (size_t k = 0; k < layout.columns.size(); k++) {
		const PhysicalColumn &c = layout.columns[k];
		if (c.Uniquifier()) {
			continue;
		}
		const ValueRef ref = row.Locate(layout, k);
		SystemValue &v = values[k];
		if (ref.state == ValueState::Null) {
			continue;
		}
		v.is_null = false;
		v.off_row = ref.state == ValueState::OffRow;
		// A bit in its byte at bit_position: a FixedVar record's shared byte, or a compressed row's, which CdRow
		// puts there as the uncompressed record holds it.
		if (c.xtype == XTYPE_BIT && (row.cd || c.offset > 0) && ref.state == ValueState::Inline) {
			v.bytes.assign(1, static_cast<char>((ref.data[0] >> c.bit_position) & 1));
		} else {
			v.bytes.assign(reinterpret_cast<const char *>(ref.data), ref.size);
		}
	}
	return values;
}

int64_t ValueInt(const RowsetLayout &layout, size_t column, const SystemValue &v, int64_t null_value) {
	if (v.is_null) {
		return null_value;
	}
	if (v.off_row) {
		throw FormatError("backup: " + ColumnName(layout, column) + " is stored off-row");
	}
	const PhysicalColumn &c = layout.columns[column];
	const uint8_t *b = reinterpret_cast<const uint8_t *>(v.bytes.data());
	ByteReader r(b, v.bytes.size(), c.name.c_str());
	switch (c.xtype) {
	case XTYPE_TINYINT:
	case XTYPE_BIT:
		RequireSize(layout, column, v, 1);
		return r.U8(0);
	case XTYPE_SMALLINT:
		RequireSize(layout, column, v, 2);
		return r.I16(0);
	case XTYPE_INT:
		RequireSize(layout, column, v, 4);
		return r.I32(0);
	case XTYPE_BIGINT:
		RequireSize(layout, column, v, 8);
		return r.I64(0);
	default:
		throw FormatError("backup: " + ColumnName(layout, column) + " is " + XtypeName(c.xtype) + ", not an integer");
	}
}

std::string ValueText(const RowsetLayout &layout, size_t column, const SystemValue &v) {
	const PhysicalColumn &c = layout.columns[column];
	if (v.is_null) {
		return std::string();
	}
	if (v.off_row) {
		throw FormatError("backup: " + ColumnName(layout, column) + " is stored off-row");
	}
	switch (c.xtype) {
	case XTYPE_NVARCHAR:
	case XTYPE_NCHAR:
		if (v.bytes.size() % 2) {
			throw FormatError("backup: " + ColumnName(layout, column) + " holds an odd number of bytes of UTF-16");
		}
		return Utf16LeToUtf8(reinterpret_cast<const uint8_t *>(v.bytes.data()), v.bytes.size(), false);
	case XTYPE_VARCHAR:
	case XTYPE_CHAR:
		return v.bytes;
	default:
		throw FormatError("backup: " + ColumnName(layout, column) + " is " + XtypeName(c.xtype) + ", not a string");
	}
}

PagePointer ValuePointer(const RowsetLayout &layout, size_t column, const SystemValue &v) {
	const PhysicalColumn &c = layout.columns[column];
	if (v.is_null) {
		return PagePointer();
	}
	if (v.off_row) {
		throw FormatError("backup: " + ColumnName(layout, column) + " is stored off-row");
	}
	if (c.xtype != XTYPE_BINARY) {
		throw FormatError("backup: " + ColumnName(layout, column) + " is " + XtypeName(c.xtype) +
						  ", not a page pointer");
	}
	RequireSize(layout, column, v, 6);
	ByteReader r(reinterpret_cast<const uint8_t *>(v.bytes.data()), 6, c.name.c_str());
	return ReadPagePointer(r, 0);
}

// Spec 101 E15: `rows` with one of those of a key.
template <class T, class KEY>
static void DropRepeats(std::vector<T> &rows, const KEY &key) {
	std::set<decltype(key(rows.front()))> seen;
	rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const T &r) { return !seen.insert(key(r)).second; }),
			   rows.end());
}

void BootstrapTables::BuildIndexes(bool copies) {
	if (copies) {
		DropRepeats(allocation_units, [](const SysAllocUnit &a) { return a.auid; });
		DropRepeats(objects, [](const SysObject &o) { return o.id; });
		DropRepeats(rowsets, [](const SysRowset &r) { return r.rowset_id; });
		DropRepeats(columns, [](const SysColumn &c) {
			return std::make_pair(c.object_id,
								  std::make_pair(static_cast<int64_t>(c.number), static_cast<int64_t>(c.column_id)));
		});
		DropRepeats(rscols,
					[](const SysRsCol &c) { return std::make_pair(c.rowset_id, static_cast<int64_t>(c.rscolid)); });
	}
	au_index_.clear();
	object_index_.clear();
	system_object_index_.clear();
	rowsets_by_object_.clear();
	column_index_.clear();
	rscol_order_.clear();
	in_row_index_.clear();
	units_by_owner_.clear();
	for (size_t i = 0; i < allocation_units.size(); i++) {
		const SysAllocUnit &a = allocation_units[i];
		if (!au_index_.emplace(a.auid, i).second) {
			throw FormatError("backup: sysallocunits lists allocation unit " + std::to_string(a.auid) + " twice");
		}
		units_by_owner_[a.owner_id].push_back(i);
		if (a.type == 1 && !in_row_index_.emplace(a.owner_id, i).second && !copies) {
			throw FormatError("backup: sysallocunits gives rowset " + std::to_string(a.owner_id) +
							  " two in-row allocation units");
		}
	}
	for (size_t i = 0; i < objects.size(); i++) {
		if (!object_index_.emplace(objects[i].id, i).second) {
			throw FormatError("backup: sysschobjs lists object " + std::to_string(objects[i].id) + " twice");
		}
		if (objects[i].type == "S " && !system_object_index_.emplace(objects[i].name, i).second) {
			throw FormatError("backup: sysschobjs lists system table " + objects[i].name + " twice");
		}
	}
	std::set<uint64_t> rowset_ids;
	for (size_t i = 0; i < rowsets.size(); i++) {
		if (!rowset_ids.insert(rowsets[i].rowset_id).second) {
			throw FormatError("backup: sysrowsets lists rowset " + std::to_string(rowsets[i].rowset_id) + " twice");
		}
		rowsets_by_object_[rowsets[i].object_id].push_back(i);
	}
	for (size_t i = 0; i < columns.size(); i++) {
		const SysColumn &c = columns[i];
		if (c.number == 0 && !column_index_.emplace(std::make_pair(c.object_id, c.column_id), i).second) {
			throw FormatError("backup: syscolpars lists column " + std::to_string(c.column_id) + " of object " +
							  std::to_string(c.object_id) + " twice");
		}
	}
	rscol_order_.resize(rscols.size());
	for (size_t i = 0; i < rscols.size(); i++) {
		rscol_order_[i] = i;
	}
	const std::vector<SysRsCol> &rc = rscols;
	std::sort(rscol_order_.begin(), rscol_order_.end(), [&rc](size_t a, size_t b) {
		return rc[a].rowset_id != rc[b].rowset_id ? rc[a].rowset_id < rc[b].rowset_id : rc[a].rscolid < rc[b].rscolid;
	});
	for (size_t i = 1; i < rscol_order_.size(); i++) {
		const SysRsCol &a = rc[rscol_order_[i - 1]], &b = rc[rscol_order_[i]];
		if (a.rowset_id == b.rowset_id && a.rscolid == b.rscolid) {
			throw FormatError("backup: sysrscols lists physical column " + std::to_string(b.rscolid) + " of rowset " +
							  std::to_string(b.rowset_id) + " twice");
		}
	}
}

const SysAllocUnit *BootstrapTables::AllocationUnit(uint64_t auid) const {
	auto it = au_index_.find(auid);
	return it == au_index_.end() ? nullptr : &allocation_units[it->second];
}

const SysObject *BootstrapTables::Object(int32_t id) const {
	auto it = object_index_.find(id);
	return it == object_index_.end() ? nullptr : &objects[it->second];
}

const SysObject *BootstrapTables::SystemObject(const std::string &name) const {
	auto it = system_object_index_.find(name);
	return it == system_object_index_.end() ? nullptr : &objects[it->second];
}

const SysAllocUnit *BootstrapTables::FindInRowUnit(uint64_t rowset_id) const {
	auto it = in_row_index_.find(rowset_id);
	return it == in_row_index_.end() ? nullptr : &allocation_units[it->second];
}

const SysAllocUnit *BootstrapTables::FindLobUnit(uint64_t rowset_id) const {
	auto it = units_by_owner_.find(rowset_id);
	if (it == units_by_owner_.end()) {
		return nullptr;
	}
	for (size_t i : it->second) {
		if (allocation_units[i].type == 2) {
			return &allocation_units[i];
		}
	}
	return nullptr;
}

std::vector<const SysRowset *> BootstrapTables::RowsetsOf(int32_t object_id) const {
	std::vector<const SysRowset *> out;
	auto it = rowsets_by_object_.find(object_id);
	if (it != rowsets_by_object_.end()) {
		for (size_t i : it->second) {
			out.push_back(&rowsets[i]);
		}
	}
	return out;
}

std::vector<const SysAllocUnit *> BootstrapTables::UnitsOf(uint64_t rowset_id) const {
	std::vector<const SysAllocUnit *> out;
	auto it = units_by_owner_.find(rowset_id);
	if (it != units_by_owner_.end()) {
		for (size_t i : it->second) {
			out.push_back(&allocation_units[i]);
		}
	}
	return out;
}

const SysAllocUnit &BootstrapTables::InRowUnit(uint64_t rowset_id, const std::string &table) const {
	const SysAllocUnit *unit = FindInRowUnit(rowset_id);
	if (!unit) {
		throw FormatError("backup: " + table + "'s rowset " + std::to_string(rowset_id) +
						  " has no in-row allocation unit in sysallocunits");
	}
	return *unit;
}

RowsetLayout BootstrapTables::BaseLayout(int32_t object_id) const {
	const SysObject *object = Object(object_id);
	const std::string name = object ? object->name : "object " + std::to_string(object_id);
	size_t base_rowsets = 0;
	std::vector<const SysRowset *> live;
	auto found = rowsets_by_object_.find(object_id);
	if (found != rowsets_by_object_.end()) {
		for (size_t i : found->second) {
			const SysRowset &r = rowsets[i];
			if (r.index_id != 0 && r.index_id != 1) {
				continue;
			}
			base_rowsets++;
			if (FindInRowUnit(r.rowset_id)) {
				live.push_back(&r);	 // one with no in-row unit is a deferred drop
			}
		}
	}
	if (live.empty()) {
		throw FormatError(
			"backup: " + name + " has no live base rowset (index 0 or 1) in sysrowsets" +
			(base_rowsets ? " (" + std::to_string(base_rowsets) + " with no in-row allocation unit)" : std::string()));
	}
	if (live.size() > 1) {
		throw FormatError(
			"backup: " + name + " has " + std::to_string(live.size()) +
			" live base rowsets: a system table has one (a partitioned or columnstore one is not read here)");
	}
	return LayoutOf(object_id, *live[0]);
}

void BootstrapTables::EncryptedColumns(uint64_t rowset_id, std::set<int32_t> &marked,
									   std::map<int32_t, uint16_t> &varbinary) const {
	const std::vector<SysRsCol> &rc = rscols;
	auto it = std::lower_bound(rscol_order_.begin(), rscol_order_.end(), rowset_id,
							   [&rc](size_t i, uint64_t rowset) { return rc[i].rowset_id < rowset; });
	for (; it != rscol_order_.end() && rc[*it].rowset_id == rowset_id; ++it) {
		PhysicalColumn c;
		c.status = rc[*it].status;
		if (c.Dropped()) {
			continue;
		}
		if (c.Encrypted()) {
			marked.insert(rc[*it].rscolid);
		} else if ((static_cast<uint32_t>(rc[*it].ti) & 0xFF) == XTYPE_VARBINARY) {
			varbinary[rc[*it].rscolid] = static_cast<uint16_t>(static_cast<uint32_t>(rc[*it].ti) >> 8);
		}
	}
}

RowsetLayout BootstrapTables::LayoutOf(int32_t object_id, const SysRowset &base) const {
	const SysObject *object = Object(object_id);
	const std::string name = object ? object->name : "object " + std::to_string(object_id);
	RowsetLayout layout;
	layout.table = name;
	layout.rowset_id = base.rowset_id;
	// Its records' form: a compressed rowset's (ROW / PAGE, spec 086) are CD records, read through CdRow by the
	// scan and by PageRows alike (a system table's too: oracle lane, 2017's syscsrowgroups).
	layout.compression = base.compression;
	const bool cd = base.compression == 1 || base.compression == 2;
	// rscol_order_ is sorted by (rowset, rscolid): the rowset's columns are one range of it.
	const std::vector<SysRsCol> &rc = rscols;
	auto first = std::lower_bound(rscol_order_.begin(), rscol_order_.end(), base.rowset_id,
								  [&rc](size_t i, uint64_t rowset) { return rc[i].rowset_id < rowset; });
	for (auto it = first; it != rscol_order_.end() && rc[*it].rowset_id == base.rowset_id; ++it) {
		const SysRsCol &r = rc[*it];
		if (layout.columns.size() == MAX_PHYSICAL_COLUMNS) {
			throw FormatError("backup: " + name + "'s base rowset lists more than " +
							  std::to_string(MAX_PHYSICAL_COLUMNS) + " physical columns, more than a null bit numbers");
		}
		PhysicalColumn c;
		c.rscolid = r.rscolid;
		c.hbcolid = r.hbcolid;
		SetTypeInfo(c, static_cast<uint32_t>(r.ti));
		if ((cd || r.offset < 0) && (c.xtype == XTYPE_DECIMAL || c.xtype == XTYPE_NUMERIC)) {
			// A compressed rowset's ti, and a vardecimal's, carries 0x80 in a decimal's precision above 18 (E22: 19 ->
			// 147, 38 -> 166).
			c.precision &= 0x7F;
		}
		c.collation = r.collation;
		c.status = r.status;
		c.offset = r.offset;
		if (c.Encrypted()) {
			// Always Encrypted (spec 101, E10): ti is the declared type's, the value a varbinary: the ciphertext. Its
			// longest is the model's to say (CatalogColumn::max_length).
			SetTypeInfo(c, XTYPE_VARBINARY);
			c.collation = 0;
		}
		c.null_bit = r.null_bit;
		// A sparse bit is a byte of its own in its entry (E24: bitpos 0 measured): no position to shift by.
		c.bit_position = (r.status & 0x100) ? 0 : r.bit_position;
		c.ordkey = r.ordkey;
		// A columnstore's own rowsets (spec 088 task 6): a delete bitmap's (ownertype 2) columns are its
		// (rowgroup, tuple), no column of the table; a delta store's (ownertype 3) rscolid 0 is its hidden key, its
		// others the table's columns by colid -- a TOMBSTONE's kept as it was, a column dropped since not marked
		// (measured: cs_basic's gone): unnamed, which no reader of the table's columns takes.
		if (!c.Dropped() && !c.Uniquifier() && base.owner_type != 2) {
			auto named = column_index_.find(std::make_pair(object_id, r.rscolid));
			// A column the engine adds to a table's rows and to no syscolpars (rscolid 0x08000000 and up): change
			// tracking's 8-byte one (measured on 2017-2025: 0x08000002, a bigint after the table's own) -- unnamed too.
			if (named == column_index_.end() && (base.owner_type == 3 || r.rscolid >= INTERNAL_RSCOLID)) {
				layout.engine_columns = layout.engine_columns || r.rscolid >= INTERNAL_RSCOLID;
				layout.columns.push_back(std::move(c));
				continue;
			}
			if (named == column_index_.end()) {
				throw FormatError("backup: " + name + "'s physical column " + std::to_string(r.rscolid) +
								  " has no column in syscolpars");
			}
			c.name = columns[named->second].name;
		}
		layout.columns.push_back(std::move(c));
	}
	if (layout.columns.empty()) {
		throw FormatError("backup: " + name + "'s base rowset has no column in sysrscols");
	}
	IndexSparse(layout);
	return layout;
}

//! The model's base tables the bootstrap warms by their object ids, as they are on 2019, 2022 and 2025 (sysseobjvalues,
//! sysscalartypes, sysclsobjs), the ones every model reads: once an opened backup, where the model is built every
//! statement.
static const int32_t BOOTSTRAP_WARMED_IDS[] = {9, 50, 64};

static bool WarmedWithBootstrap(int32_t object_id) {
	for (const int32_t id : BOOTSTRAP_WARMED_IDS) {
		if (id == object_id) {
			return true;
		}
	}
	return false;
}

//! `jobs` side by side, every error of theirs left to the reads that follow (RunSideBySide lets none escape a job).
//! Each range a warm-up reads they read too -- but a wrong id's (WarmedWithBootstrap), which no read needs --, so an
//! error that matters is raised there: a format error named by its table, an interrupt, an internal error, a failed
//! fetch after the read's own retries. Raised here, a fetch that failed once would fail an open whose read of the
//! range succeeds, or one that never reads it (the review of #725). Those that are no format error are reported
//! (ReportWarmUpErrors: the DuckDB layer logs the first that is not I/O, which the reads may not meet again).
static void RunWarmUp(std::vector<std::function<void()>> &jobs) {
	std::mutex lock;
	std::vector<std::exception_ptr> errors;
	for (auto &job : jobs) {
		std::function<void()> warm = std::move(job);
		job = [warm, &lock, &errors]() {
			try {
				warm();
			} catch (FormatError &) {
				// The table's own read names it.
			} catch (...) {
				std::lock_guard<std::mutex> guard(lock);
				errors.push_back(std::current_exception());
			}
		};
	}
	RunSideBySide(jobs);
	ReportWarmUpErrors(errors);
}

//! The extents `pages` lie in, ascending, each once.
static std::vector<ExtentId> ExtentsOf(const std::vector<PagePointer> &pages) {
	std::vector<ExtentId> out;
	out.reserve(pages.size());
	for (const auto &p : pages) {
		ExtentId e;
		e.file = p.file;
		e.extent = p.page / PAGES_PER_EXTENT;
		out.push_back(e);
	}
	std::sort(out.begin(), out.end());
	out.erase(std::unique(out.begin(), out.end()), out.end());
	return out;
}

void WarmUnits(const PageStore &store, const std::vector<const SysAllocUnit *> &units, size_t max_extents) {
	if (!WarmUpsPay()) {
		return;	 // read one after another, or kept by nothing: the tables' own reads read them once
	}
	std::vector<std::vector<PagePointer>> pages(units.size());
	std::vector<std::function<void()>> jobs;
	// With the IAM chains, the extents of each unit's first and root pages (sysallocunits names them): a small table's
	// pages, which its IAM page would name a round of fetches later.
	std::set<std::pair<uint16_t, uint32_t>> named;
	for (size_t i = 0; i < units.size(); i++) {
		if (units[i]) {
			jobs.push_back([&, i]() { pages[i] = UnitPages(store, *units[i]); });
			for (const PagePointer *p : {&units[i]->first_page, &units[i]->root_page}) {
				if (!p->IsNull() &&
					named.insert(std::make_pair(p->file, p->page - p->page % PAGES_PER_EXTENT)).second) {
					const PagePointer at = *p;
					jobs.push_back([&store, at]() {
						ExtentCopy copy;
						store.LoadExtent(at.file, at.page, copy);
					});
				}
			}
		}
	}
	RunWarmUp(jobs);
	// Spec 097 task 6: every extent the chains list, asked of the index -- spread over half the pass's cache blocks
	// with what was read, the pass is swept, and what the chains list there is then placed and fetched. The second
	// round below runs all the same (the review of #736): the extents in a pass no sweep read -- a stripe's other
	// family under the half, a differential's full, a pass mapped by its headers -- are warmed as with none, and a
	// swept pass's are decoded from the cache, or fetched side by side again where the cache let them go (a pass
	// swept explicitly, larger than the cache).
	std::vector<PagePointer> listed;
	for (const auto &unit_pages : pages) {
		listed.insert(listed.end(), unit_pages.begin(), unit_pages.end());
	}
	const std::vector<ExtentId> wanted = ExtentsOf(listed);
	// Nothing escapes the sweeper but an interrupt (SweepSearchedPasses, PassSweeper's contract), which ends the open:
	// were it caught here, the reads that follow, which ask for none, would read on one round trip at a time (the
	// second review of #736).
	if (!wanted.empty()) {
		SweepWhenWanted(store.Index(), wanted);
	}
	// Each extent's pages the chains list, an extent once: LoadExtent reads one for a live page of it. The extents
	// read with the chains are not read again.
	std::map<std::pair<uint16_t, uint32_t>, std::vector<PagePointer>> extents;
	for (const auto &unit_pages : pages) {
		size_t taken = 0;
		for (const auto &p : unit_pages) {
			auto key = std::make_pair(p.file, p.page - p.page % PAGES_PER_EXTENT);
			if (named.count(key)) {
				continue;
			}
			auto it = extents.find(key);
			if (it == extents.end()) {
				if (taken == max_extents) {
					continue;
				}
				taken++;
				it = extents.emplace(key, std::vector<PagePointer>()).first;
			}
			it->second.push_back(p);
		}
	}
	jobs.clear();
	for (const auto &e : extents) {
		const std::vector<PagePointer> *listed = &e.second;
		jobs.push_back([&store, listed]() {
			ExtentCopy copy;
			for (const auto &p : *listed) {
				if (store.LoadExtent(p.file, p.page, copy)) {
					return;
				}
			}
		});
	}
	RunWarmUp(jobs);
}

void WarmSystemTables(const PageStore &store, const BootstrapTables &tables, const std::vector<std::string> &names) {
	if (!WarmUpsPay()) {
		return;	 // before the layouts are described for it
	}
	std::vector<const SysAllocUnit *> units;
	for (const auto &name : names) {
		const SysObject *object = tables.SystemObject(name);
		if (!object || WarmedWithBootstrap(object->id)) {
			continue;
		}
		try {
			units.push_back(tables.FindInRowUnit(tables.BaseLayout(object->id).rowset_id));
		} catch (FormatError &) {
			// Its description is the table's own read's to refuse.
		}
	}
	WarmUnits(store, units);
}

AuPages ReadUnitChain(const PageStore &store, const SysAllocUnit &unit) {
	const RecoveredPages *recovered = store.Recovered();
	AuPages pages = ReadIamChain(store, unit.first_iam, unit.auid, recovered != nullptr || store.LogVersionCopy());
	// An IAM page whose bits are all set lists 511,232 pages: no unit lists more pages than the backup
	// carries (review of #549), and the list is built once at its size. Over recovered pages, its bits redone, a unit
	// lists the extents the tail took too, each holding a page the tail laid out (the oracle lane's 2017 load_full:
	// 50,576 pages listed, 44,800 carried by its one data pass).
	const uint64_t capacity = store.PageCapacity() + (recovered ? 8 * recovered->Meta().owner.size() : 0);
	if (pages.PageCount() > capacity) {
		throw FormatError(
			"backup: allocation unit " + std::to_string(unit.auid) + "'s IAM chain lists " +
			std::to_string(pages.PageCount()) + " pages, more than the backup's " +
			std::to_string(store.PageCapacity()) +
			(recovered ? " and the tail's " + std::to_string(8 * recovered->Meta().owner.size()) : std::string()));
	}
	return pages;
}

uint64_t UnitPagesBound(const PageStore &store, const SysAllocUnit &unit, const AuPages &chain) {
	const RecoveredPages *recovered = store.Recovered();
	const std::vector<PagePointer> *formatted = recovered ? recovered->Formatted(unit.auid) : nullptr;
	return chain.PageCount() + (formatted ? formatted->size() : 0);
}

std::vector<PagePointer> UnitPages(const PageStore &store, const SysAllocUnit &unit) {
	return UnitPages(store, unit, ReadUnitChain(store, unit));
}

std::vector<PagePointer> UnitPages(const PageStore &store, const SysAllocUnit &unit, const AuPages &pages) {
	const RecoveredPages *recovered = store.Recovered();
	std::vector<PagePointer> out;
	out.reserve(static_cast<size_t>(UnitPagesBound(store, unit, pages)));
	out.insert(out.end(), pages.single_pages.begin(), pages.single_pages.end());
	for (const auto &run : pages.extents) {
		for (uint64_t e = run.first; e < static_cast<uint64_t>(run.first) + run.count; e++) {
			for (uint32_t k = 0; k < 8; k++) {
				PagePointer p;
				p.file = run.file;
				p.page = static_cast<uint32_t>(e * 8 + k);
				out.push_back(p);
			}
		}
	}
	if (!recovered) {
		return out;
	}
	// Spec 090: a recovered unit's pages are its chain's -- the IAM pages the tail laid out among them; up to one that
	// is pending (RecoveredPages::laid_out) -- with the pages the tail laid out for it, less those it freed (their PFS
	// byte) or gave to another unit (the last FORMAT_PAGE's), in page order, each once.
	const std::vector<PagePointer> *formatted = recovered->Formatted(unit.auid);
	if (formatted) {
		out.insert(out.end(), formatted->begin(), formatted->end());
	}
	auto gone = [recovered, &unit](const PagePointer &p) {
		const uint64_t key = RecoveredPages::Key(p.file, p.page);
		auto a = recovered->Meta().allocated.find(key);
		if (a != recovered->Meta().allocated.end() && !a->second) {
			return true;
		}
		auto o = recovered->Meta().owner.find(key);
		return o != recovered->Meta().owner.end() && o->second != unit.auid;
	};
	out.erase(std::remove_if(out.begin(), out.end(), gone), out.end());
	std::sort(out.begin(), out.end(), [](const PagePointer &x, const PagePointer &y) {
		return x.file != y.file ? x.file < y.file : x.page < y.page;
	});
	out.erase(
		std::unique(out.begin(), out.end(),
					[](const PagePointer &x, const PagePointer &y) { return x.file == y.file && x.page == y.page; }),
		out.end());
	return out;
}

namespace {

// ReadUnitDataPage's checks of page `out` of `unit`, read.
bool IsUnitDataPage(const SysAllocUnit &unit, const std::string &table, const Page &out);

}  // namespace

bool ReadUnitDataPageIn(const PageStore &store, const ExtentCopy &extent, const SysAllocUnit &unit,
						const PagePointer &at, const std::string &table, Page &out) {
	if (at.file != extent.file) {
		throw FormatError("backup: page " + at.ToString() + " read from an extent of file " +
						  std::to_string(extent.file) + " (reading " + table + ")");
	}
	try {
		if (!store.ReadIn(extent, at.page, out)) {
			return false;  // in one of the unit's extents, and not in use
		}
	} catch (FormatError &e) {
		e.AddContext(" (reading " + table + ")");
		throw;
	}
	return IsUnitDataPage(unit, table, out);
}

bool ReadUnitDataPage(const PageStore &store, const SysAllocUnit &unit, const PagePointer &at, const std::string &table,
					  Page &out) {
	try {
		if (!store.Read(at.file, at.page, out)) {
			return false;  // in one of the unit's extents, and not in use
		}
	} catch (FormatError &e) {
		// Rethrown as it was thrown, the table named: a PendingPageError (the catalog model names it on the
		// objects that need the table, D13) or a ZeroCopyError (the scan asks the log tail about it) stays one.
		e.AddContext(" (reading " + table + ")");
		throw;
	}
	return IsUnitDataPage(unit, table, out);
}

namespace {

bool IsUnitDataPage(const SysAllocUnit &unit, const std::string &table, const Page &out) {
	if (out.header.type != static_cast<uint8_t>(PageType::Data) || out.header.level != 0) {
		return false;  // its IAM pages, a clustered index's upper levels
	}
	if (out.header.AllocationUnit() != unit.auid) {
		throw FormatError("backup: data page " + out.header.page_id.ToString() + ", listed by the IAM chain of " +
						  table + "'s allocation unit " + std::to_string(unit.auid) + ", names allocation unit " +
						  std::to_string(out.header.AllocationUnit()));
	}
	return true;
}

}  // namespace

void ForEachPageRow(const Page &page, const RowsetLayout &layout, const std::function<void(const SystemRow &)> &row) {
	if (layout.columns.size() > MAX_SYSTEM_TABLE_COLUMNS) {
		throw FormatError("backup: " + layout.table + " is described with " + std::to_string(layout.columns.size()) +
						  " physical columns, more than a table that is not wide has (" +
						  std::to_string(MAX_SYSTEM_TABLE_COLUMNS) + "): its description is damaged");
	}
	PageRows(page, layout, row);
}

const RowsetLayout &BootstrapLayout(const std::string &name) {
	auto it = Literals().find(name);
	if (it == Literals().end()) {
		throw FormatError("backup: " + name + " is not a bootstrap table");
	}
	return it->second;
}

void ForEachRowsetRow(const PageStore &store, const SysAllocUnit &unit, const RowsetLayout &layout,
					  const std::function<void(const SystemRow &)> &row) {
	if (layout.columns.size() > MAX_SYSTEM_TABLE_COLUMNS) {
		throw FormatError("backup: " + layout.table + " is described with " + std::to_string(layout.columns.size()) +
						  " physical columns, more than a table that is not wide has (" +
						  std::to_string(MAX_SYSTEM_TABLE_COLUMNS) + "): its description is damaged");
	}
	ForEachDataPage(store, unit, layout.table, [&](const Page &page) { PageRows(page, layout, row); });
}

std::vector<SystemRow> ReadRowsetRows(const PageStore &store, const SysAllocUnit &unit, const RowsetLayout &layout) {
	std::vector<SystemRow> rows;
	ForEachRowsetRow(store, unit, layout, [&](const SystemRow &r) { rows.push_back(r); });
	return rows;
}

void AddBootstrapRow(BootstrapTables &out, const std::string &table, const SystemRow &r) {
	if (r.values.size() != BootstrapLayout(table).columns.size()) {
		throw FormatError("backup: a row of " + std::to_string(r.values.size()) + " values given as one of " + table +
						  ", whose layout has " + std::to_string(BootstrapLayout(table).columns.size()));
	}
	if (table == "sysallocunits") {
		static const RowsetLayout &l = BootstrapLayout("sysallocunits");
		static const size_t auid = l.IndexOf("auid"), type = l.IndexOf("type"), owner = l.IndexOf("ownerid"),
							status = l.IndexOf("status"), fgid = l.IndexOf("fgid"), first = l.IndexOf("pgfirst"),
							root = l.IndexOf("pgroot"), iam = l.IndexOf("pgfirstiam");
		SysAllocUnit a;
		a.auid = static_cast<uint64_t>(RequiredInt(l, r, auid));
		a.type = static_cast<uint8_t>(RequiredInt(l, r, type));
		a.owner_id = static_cast<uint64_t>(RequiredInt(l, r, owner));
		a.status = static_cast<int32_t>(RequiredInt(l, r, status));
		a.filegroup_id = static_cast<int16_t>(RequiredInt(l, r, fgid));
		a.first_page = ValuePointer(l, first, r.values[first]);
		a.root_page = ValuePointer(l, root, r.values[root]);
		a.first_iam = ValuePointer(l, iam, r.values[iam]);
		out.allocation_units.push_back(a);
	} else if (table == "sysrowsets") {
		static const RowsetLayout &l = BootstrapLayout("sysrowsets");
		static const size_t id = l.IndexOf("rowsetid"), owner = l.IndexOf("ownertype"), major = l.IndexOf("idmajor"),
							minor = l.IndexOf("idminor"), part = l.IndexOf("numpart"), status = l.IndexOf("status"),
							rows = l.IndexOf("rcrows"), cmpr = l.IndexOf("cmprlevel");
		SysRowset s;
		s.rowset_id = static_cast<uint64_t>(RequiredInt(l, r, id));
		s.owner_type = static_cast<uint8_t>(RequiredInt(l, r, owner));
		s.object_id = static_cast<int32_t>(RequiredInt(l, r, major));
		s.index_id = static_cast<int32_t>(RequiredInt(l, r, minor));
		s.partition_number = static_cast<int32_t>(RequiredInt(l, r, part));
		s.status = static_cast<int32_t>(RequiredInt(l, r, status));
		s.rows = RequiredInt(l, r, rows);
		s.compression = static_cast<uint8_t>(RequiredInt(l, r, cmpr));
		out.rowsets.push_back(s);
	} else if (table == "sysschobjs") {
		static const RowsetLayout &l = BootstrapLayout("sysschobjs");
		static const size_t id = l.IndexOf("id"), name = l.IndexOf("name"), nsid = l.IndexOf("nsid"),
							status = l.IndexOf("status"), type = l.IndexOf("type"), pid = l.IndexOf("pid"),
							created = l.IndexOf("created"), modified = l.IndexOf("modified"),
							status2 = l.IndexOf("status2");
		SysObject o;
		o.id = static_cast<int32_t>(RequiredInt(l, r, id));
		o.name = ValueText(l, name, Required(l, r, name));
		o.schema_id = static_cast<int32_t>(RequiredInt(l, r, nsid));
		o.status = static_cast<int32_t>(RequiredInt(l, r, status));
		o.type = Required(l, r, type).bytes;
		o.parent_id = static_cast<int32_t>(RequiredInt(l, r, pid));
		o.created = Required(l, r, created).bytes;
		o.modified = Required(l, r, modified).bytes;
		// Not required: the record's last column, NULL in a row written before the server had it. Such an object is not
		// memory-optimized; refusing the row would refuse the whole backup (review of #845).
		o.status2 = static_cast<int32_t>(ValueInt(l, status2, r.values[status2]));
		out.objects.push_back(std::move(o));
	} else if (table == "syscolpars") {
		static const RowsetLayout &l = BootstrapLayout("syscolpars");
		static const size_t id = l.IndexOf("id"), number = l.IndexOf("number"), colid = l.IndexOf("colid"),
							name = l.IndexOf("name"), xtype = l.IndexOf("xtype"), utype = l.IndexOf("utype"),
							length = l.IndexOf("length"), prec = l.IndexOf("prec"), scale = l.IndexOf("scale"),
							coll = l.IndexOf("collationid"), status = l.IndexOf("status");
		SysColumn c;
		c.object_id = static_cast<int32_t>(RequiredInt(l, r, id));
		c.number = static_cast<int16_t>(RequiredInt(l, r, number));
		c.column_id = static_cast<int32_t>(RequiredInt(l, r, colid));
		c.name = ValueText(l, name, r.values[name]);  // nullable: a parameter's return value has none
		c.xtype = static_cast<uint8_t>(RequiredInt(l, r, xtype));
		c.user_type = static_cast<int32_t>(RequiredInt(l, r, utype));
		c.length = static_cast<int16_t>(RequiredInt(l, r, length));
		c.precision = static_cast<uint8_t>(RequiredInt(l, r, prec));
		c.scale = static_cast<uint8_t>(RequiredInt(l, r, scale));
		c.collation_id = static_cast<uint32_t>(RequiredInt(l, r, coll));
		c.status = static_cast<int32_t>(RequiredInt(l, r, status));
		out.columns.push_back(std::move(c));
	} else if (table == "sysrscols") {
		static const RowsetLayout &l = BootstrapLayout("sysrscols");
		static const size_t rsid = l.IndexOf("rsid"), rscolid = l.IndexOf("rscolid"), hbcolid = l.IndexOf("hbcolid"),
							ti = l.IndexOf("ti"), cid = l.IndexOf("cid"), ordkey = l.IndexOf("ordkey"),
							status = l.IndexOf("status"), offset = l.IndexOf("offset"), nullbit = l.IndexOf("nullbit"),
							bitpos = l.IndexOf("bitpos");
		SysRsCol c;
		c.rowset_id = static_cast<uint64_t>(RequiredInt(l, r, rsid));
		c.rscolid = static_cast<int32_t>(RequiredInt(l, r, rscolid));
		c.hbcolid = static_cast<int32_t>(RequiredInt(l, r, hbcolid));
		c.ti = static_cast<uint32_t>(RequiredInt(l, r, ti));
		c.collation = static_cast<uint32_t>(RequiredInt(l, r, cid));
		c.ordkey = static_cast<int16_t>(RequiredInt(l, r, ordkey));
		c.status = static_cast<uint32_t>(RequiredInt(l, r, status));
		// offset, nullbit and bitpos are the low 16 / 16 / 8 bits of their int columns.
		c.offset = static_cast<int16_t>(static_cast<uint32_t>(RequiredInt(l, r, offset)) & 0xFFFF);
		c.null_bit = static_cast<uint16_t>(static_cast<uint32_t>(RequiredInt(l, r, nullbit)) & 0xFFFF);
		c.bit_position = static_cast<uint8_t>(RequiredInt(l, r, bitpos) & 0xFF);
		out.rscols.push_back(c);
	} else {
		throw FormatError("backup: " + table + " is not a bootstrap table");
	}
}

namespace {

BootstrapTables ReadBootstrapTablesThroughLiterals(const PageStore &store, const BootPage &boot, uint64_t &self_au);

}  // namespace

static void CheckBootstrapUnits(const BootstrapTables &out, uint64_t self_au);

BootstrapTables ReadBootstrapTables(const PageStore &store, const BootPage &boot) {
	// The five are decoded through literal layouts before their own description can be read, and the
	// literals are checked against it only once all five are in (the description IS those tables). A
	// version that moved a field fails on the way, and says so: the failure is named with the
	// database's version and whether the reader was measured on it (review of #549).
	uint64_t self_au = 0;
	BootstrapTables out;
	try {
		out = ReadBootstrapTablesThroughLiterals(store, boot, self_au);
		CheckBootstrapLayouts(out);
		CheckBootstrapUnits(out, self_au);
	} catch (LeftOutPageError &) {
		throw;	// a file of the primary filegroup the backup leaves out: no layout is in doubt
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &e) {
		const bool measured = boot.version == 869 || boot.version == 904 || boot.version == 957 || boot.version == 998;
		throw FormatError(std::string(e.what()) +
						  " (reading the bootstrap system tables through the layouts the reader "
						  "knows, measured on database versions 869, 904, 957 and 998: this "
						  "database is version " +
						  std::to_string(boot.version) +
						  (measured ? ")" : ", which the reader has not been checked on: a layout it may not know)"));
	}
	return out;
}

namespace {

BootstrapTables ReadBootstrapTablesThroughLiterals(const PageStore &store, const BootPage &boot, uint64_t &self_au) {
	BootstrapTables out;
	// sysallocunits along its leaf chain from dbi_firstSysIndexes.
	std::set<std::pair<uint16_t, uint32_t>> chain;
	{
		const RowsetLayout &l = BootstrapLayout("sysallocunits");
		auto add = [&](const SystemRow &r) { AddBootstrapRow(out, "sysallocunits", r); };

		PagePointer at = boot.first_sys_indexes;
		Page page;
		const bool tolerant = store.Recovered() || store.LogVersionCopy();
		while (!at.IsNull()) {
			if (!chain.insert(std::make_pair(at.file, at.page)).second) {
				throw FormatError("backup: the leaf chain of sysallocunits loops at page " + at.ToString());
			}
			if (tolerant && chain.size() > 1) {
				// Spec 090 over recovered pages: recovery redoes the rows, not the pages' links, so the chain past its
				// first page may name a leaf the tail freed or gave away (review of #738): it ends there, and the rows
				// are read by the IAM below. So in a log version's copies, whose allocation a log backup of its path
				// may carry newer than them (LogVersionCopy; review of #852): a leaf freed along the path.
				try {
					if (!store.Read(at.file, at.page, page) ||
						page.header.type != static_cast<uint8_t>(PageType::Data) || page.header.level != 0 ||
						page.header.AllocationUnit() != self_au) {
						chain.erase(std::make_pair(at.file, at.page));
						break;
					}
				} catch (FileChangedError &) {
					throw;	// the file changed under the statement: no page's answer
				} catch (FormatError &) {
					chain.erase(std::make_pair(at.file, at.page));
					break;
				}
				PageRows(page, l, add);
				at = page.header.next;
				continue;
			}
			store.ReadLive(at.file, at.page, page, "the leaf chain of sysallocunits");
			if (page.header.type != static_cast<uint8_t>(PageType::Data) || page.header.level != 0) {
				throw FormatError("backup: page " + at.ToString() +
								  " of the leaf chain of sysallocunits is not a data page of level 0 (type " +
								  std::to_string(page.header.type) + ", level " + std::to_string(page.header.level) +
								  ")");
			}
			if (chain.size() == 1) {
				self_au = page.header.AllocationUnit();
			} else if (page.header.AllocationUnit() != self_au) {
				throw FormatError(
					"backup: page " + at.ToString() + " of the leaf chain of sysallocunits names allocation unit " +
					std::to_string(page.header.AllocationUnit()) + ", its first page " + std::to_string(self_au));
			}
			const size_t before = out.allocation_units.size();
			PageRows(page, l, add);
			if (chain.size() == 1 && WarmUpsPay()) {
				// Spec 097 task 6: its own row, on its first page (the units by id, its own among the first), names its
				// IAM chain: where its extents lie spread over the file's cache blocks -- a catalog grown with its
				// data: 266 pages of 20000 tables walked in 78 rounds of fetches, 17 of the open's 21 s at 100 ms --
				// they are warmed side by side (WarmUnits, which may sweep the pass). Not where they lie together: the
				// walk reads them in a few rounds, and searches side by side read up to two cache blocks more (measured
				// on one whose catalog lies at the file's head: 4 MB, 0.6 s of a 2.8 s open over R2).
				constexpr uint64_t SPREAD_REGIONS = 8;
				for (size_t i = before; i < out.allocation_units.size(); i++) {
					if (out.allocation_units[i].auid == self_au && !out.allocation_units[i].first_iam.IsNull()) {
						const SysAllocUnit self = out.allocation_units[i];
						bool spread = false;
						try {
							// Its IAM chain, read here rather than by the check below, which says what fails.
							spread = store.Index().RegionsUnread(ExtentsOf(UnitPages(store, self))) >= SPREAD_REGIONS;
						} catch (...) {
						}
						if (spread) {
							WarmUnits(store, {&self}, std::numeric_limits<size_t>::max());
						}
						break;
					}
				}
			}
			at = page.header.next;
		}
		if (chain.empty()) {
			throw FormatError("backup: the boot page points to no sysallocunits page");
		}
	}
	out.BuildIndexes(store.LogVersionCopy());
	// Its own row: the first page the boot page names, and an IAM chain listing the leaf chain's pages.
	const SysAllocUnit *self = out.AllocationUnit(self_au);
	if (!self) {
		throw FormatError("backup: sysallocunits has no row for its own allocation unit " + std::to_string(self_au));
	}
	if (!(self->first_page == boot.first_sys_indexes)) {
		throw FormatError("backup: sysallocunits' own row names " + self->first_page.ToString() +
						  " as its first page, the boot page " + boot.first_sys_indexes.ToString());
	}
	{
		std::set<std::pair<uint16_t, uint32_t>> by_iam;
		std::vector<Page> iam_pages;
		// Over recovered pages, or a log version's copies (LogVersionCopy: a leaf laid out or freed along its path).
		const bool by_iam_rows = store.Recovered() || store.LogVersionCopy();
		const std::string which = store.Recovered() ? "recovered " : "";
		ForEachDataPage(store, *self, "sysallocunits", [&](const Page &page) {
			by_iam.insert(std::make_pair(page.header.page_id.file, page.header.page_id.page));
			if (by_iam_rows) {
				iam_pages.push_back(page);
			}
		});
		if (by_iam_rows && by_iam != chain) {
			// Spec 090 PR 2, over recovered pages: the leaf chain is not redone (recovery redoes the rows, not the
			// pages' links) -- a split in the tail laid out a leaf it does not reach, or it names one the tail freed
			// (review of #738) --, so the rows are read by the IAM, as a recovered table's are; the boot page's first
			// page among them.
			if (!by_iam.count(std::make_pair(boot.first_sys_indexes.file, boot.first_sys_indexes.page))) {
				throw FormatError("backup: the " + which + "IAM chain of sysallocunits does not list its first page " +
								  boot.first_sys_indexes.ToString());
			}
			out.allocation_units.clear();
			const RowsetLayout &l = BootstrapLayout("sysallocunits");
			auto add = [&](const SystemRow &r) { AddBootstrapRow(out, "sysallocunits", r); };
			for (const auto &page : iam_pages) {
				PageRows(page, l, add);
			}
			out.BuildIndexes(store.LogVersionCopy());
			self = out.AllocationUnit(self_au);
			if (!self) {
				throw FormatError("backup: sysallocunits has no row for its own allocation unit " +
								  std::to_string(self_au));
			}
			if (!(self->first_page == boot.first_sys_indexes)) {
				throw FormatError("backup: sysallocunits' own " + which + "row names " + self->first_page.ToString() +
								  " as its first page, the boot page " + boot.first_sys_indexes.ToString());
			}
		} else if (by_iam != chain) {
			throw FormatError("backup: the IAM chain of sysallocunits lists " + std::to_string(by_iam.size()) +
							  " level-0 data pages, its leaf chain " + std::to_string(chain.size()) +
							  ", and the two sets differ");
		}
	}
	// The other four, decoded page by page straight into their structs.
	auto read = [&](const char *name, uint64_t au) {
		const SysAllocUnit *unit = out.AllocationUnit(au);
		if (!unit) {
			throw FormatError(std::string("backup: sysallocunits has no row for ") + name + "'s allocation unit " +
							  std::to_string(au));
		}
		ForEachRowsetRow(store, *unit, BootstrapLayout(name),
						 [&](const SystemRow &r) { AddBootstrapRow(out, name, r); });
	};
	read("sysrowsets", AU_SYSROWSETS);
	// Spec 097 task 5: the other three warmed side by side, and with them the base tables every catalog model reads
	// next -- sysseobjvalues, sysscalartypes, sysclsobjs, by their ids on 2019, 2022 and 2025 (BOOTSTRAP_WARMED_IDS),
	// their units through sysrowsets: over a remote file one warm-up where the bootstrap's tables took one and the
	// model's another, a table's extents read past the file's head. An id that is another table's warms what the model
	// does not read (its IAM chain, at most WarmUnits' extents of it); the model finds its tables by name and warms
	// those whose id is none of these (WarmSystemTables). The rowsets are looked through as read, not indexed: the
	// index's checks ("listed twice") stay where they were, after the four (the review of #725); the units were
	// indexed with sysallocunits.
	std::vector<const SysAllocUnit *> warm = {out.AllocationUnit(AU_SYSSCHOBJS), out.AllocationUnit(AU_SYSCOLPARS),
											  out.AllocationUnit(AU_SYSRSCOLS)};
	for (const SysRowset &r : out.rowsets) {
		if (r.index_id <= 1 && WarmedWithBootstrap(r.object_id)) {
			warm.push_back(out.FindInRowUnit(r.rowset_id));
		}
	}
	WarmUnits(store, warm);
	read("sysschobjs", AU_SYSSCHOBJS);
	read("syscolpars", AU_SYSCOLPARS);
	read("sysrscols", AU_SYSRSCOLS);
	out.BuildIndexes(store.LogVersionCopy());
	return out;
}

}  // namespace

static void CheckBootstrapUnits(const BootstrapTables &out, uint64_t self_au) {
	// The units the reader found the four by are their base rowsets' in-row units.
	const std::pair<const char *, uint64_t> units_of[] = {{"sysrowsets", AU_SYSROWSETS},
														  {"sysschobjs", AU_SYSSCHOBJS},
														  {"syscolpars", AU_SYSCOLPARS},
														  {"sysrscols", AU_SYSRSCOLS},
														  {"sysallocunits", self_au}};
	for (const auto &u : units_of) {
		const RowsetLayout layout = out.BaseLayout(out.SystemObject(u.first)->id);
		const uint64_t in_row = out.InRowUnit(layout.rowset_id, u.first).auid;
		if (in_row != u.second) {
			throw FormatError(std::string("backup: ") + u.first + " was read from allocation unit " +
							  std::to_string(u.second) + ", and sysallocunits gives its rowset the unit " +
							  std::to_string(in_row));
		}
	}
}

void CheckBootstrapLayouts(const BootstrapTables &tables) {
	for (const char *name : BOOTSTRAP_ORDER) {
		const SysObject *object = tables.SystemObject(name);
		if (!object) {
			throw FormatError(std::string("backup: sysschobjs has no system table ") + name);
		}
		const RowsetLayout described = tables.BaseLayout(object->id);
		for (const auto &literal : BootstrapLayout(name).columns) {
			const PhysicalColumn *d = described.Find(literal.name);
			auto describe = [](const PhysicalColumn &c) {
				return XtypeName(c.xtype) + (c.length ? " of " + std::to_string(c.length) + " bytes" : std::string()) +
					   (c.offset > 0 ? " at offset " + std::to_string(c.offset)
									 : " as variable column " + std::to_string(-c.offset)) +
					   ", null bit " + std::to_string(c.null_bit);
			};
			const bool sized = literal.xtype == XTYPE_BINARY || literal.xtype == XTYPE_CHAR ||
							   literal.xtype == XTYPE_NCHAR || literal.offset < 0;
			if (!d || d->Dropped() || d->xtype != literal.xtype || d->offset != literal.offset ||
				d->null_bit != literal.null_bit || (sized && d->length != literal.length)) {
				throw FormatError(std::string("backup: the database describes ") + name + "." + literal.name + " as " +
								  (d ? describe(*d) : std::string("absent")) + ", where the reader reads " +
								  describe(literal) + ": a layout of the system tables this reader does not know");
			}
		}
	}
}

SystemTable ReadSystemTable(const PageStore &store, const BootstrapTables &tables, const std::string &name) {
	const SysObject *object = tables.SystemObject(name);
	if (!object) {
		throw FormatError("backup: the database has no system table " + name);
	}
	SystemTable t;
	t.layout = tables.BaseLayout(object->id);
	t.layout.table = name;
	t.rows = ReadRowsetRows(store, tables.InRowUnit(t.layout.rowset_id, name), t.layout);
	return t;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
