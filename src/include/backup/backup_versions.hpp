//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_versions.hpp
//
// Rows of a database under accelerated database recovery (ADR; specs/085-backup-reader-core/research/adr). A large
// rollback there is logical: the pages keep the aborted transaction's rows, and the server finds each row's earlier
// version as it reads. This is that search, over a record's bytes, before a column of it is read: which transactions'
// changes are not the database's (UndoneTransactions, the caller's to fill), and the record a row has without them
// (VersionResolver). A record's 14-byte version tag (statusA 0x40) names the transaction that wrote it and says where
// the version before it is: in the row, beside it as a difference, or a row of sys.persistent_version_store at a
// physical address, so no catalog is needed and the system tables' rows are resolved the same way. Measured on SQL
// Server 2019, 2022 and 2025. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_cd_record.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_record.hpp"

#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

constexpr size_t VERSION_TAG_BYTES = 14;

//! A record's version tag: u32 `address`, u16 `form`, u16 `slot`, the transaction (6 bytes, as LogRecord::transaction).
struct VersionTag {
	enum class Kind : uint8_t {
		Stored,		 // the version before is in the version store, at File() : Page() : slot
		Same,		 // the record itself (Length() 0: a delete that changed no byte), or whole after the tag
		Difference,	 // the bytes it replaced follow the tag
		Inserted,	 // none: the transaction inserted the row
		Other,		 // a form not met: never taken for one of the others
	};
	uint32_t address = 0;
	uint16_t form = 0;
	uint16_t slot = 0;
	uint64_t transaction = 0;

	//! Stored by the address's top bit alone: `form` is then a file id, and the version store may lie in any file.
	Kind Which() const;
	uint32_t Page() const {
		return address & 0x7FFFFFFF;
	}
	uint16_t File() const {
		return form;
	}
	//! The bytes that follow the tag and are the version before: a whole record, or a difference. Not a Stored one's.
	size_t Length() const {
		return form >> 5;
	}
	//! The nested id that made the change; of a Stored one it is in the version store's row instead (subid_push).
	uint32_t Nested() const {
		return address;
	}
};
VersionTag ReadVersionTag(const uint8_t *tag);

//! The transactions whose changes a state of the database does not have. The caller says which: a backup's aborted
//! ones (AbortedTransactions), and for a state read as RESTORE leaves it the ones open at its end, a chain version's
//! end being its own LastLSN. Empty (every database without ADR): no record needs a look, which the caller asks once.
class UndoneTransactions {
public:
	//! Every change of `transaction`: aborted whole, or open at the end.
	void Add(uint64_t transaction);
	//! The changes of its nested ids `first` to `last`: rolled back to a savepoint.
	void AddNested(uint64_t transaction, uint32_t first, uint32_t last);
	//! Every one `other` names: what a log backup's own log adds to its base's.
	void Merge(const UndoneTransactions &other);
	//! `transaction`'s undone changes are on no page any more: what is still tagged with it is committed.
	void Forget(uint64_t transaction);
	bool Empty() const {
		return whole_.empty() && nested_.empty();
	}
	//! `transaction` has undone changes, some or all: what a page is asked by (VersionResolver::PageHolds).
	bool Names(uint64_t transaction) const {
		return whole_.count(transaction) || nested_.count(transaction);
	}
	bool Undone(uint64_t transaction, uint32_t nested) const;
	size_t MemoryBytes() const;

private:
	std::unordered_set<uint64_t> whole_;
	std::unordered_map<uint64_t, std::vector<std::pair<uint32_t, uint32_t>>> nested_;
};

//! Where the version store's pages are read: the page store of the state the record is of, so that a page recovery has
//! redone is followed into the version store recovery has redone.
class VersionPages {
public:
	virtual ~VersionPages() {}
	//! Page `file`:`page` (PAGE_SIZE bytes) into `out`; false, with `why`, when the backup does not give it.
	virtual bool ReadPage(uint16_t file, uint32_t page, std::vector<uint8_t> &out, std::string &why) = 0;
};

//! How a record is laid out, which says where its tag is and how a deleted one is marked.
enum class TaggedForm : uint8_t {
	FixedVar,
	Compressed,	 // ROW and PAGE: a CD record
	Lob,		 // a LOB fragment, which an update may change in place: what its reader resolves before it reads one
};

//! Where a record lies.
struct RecordPlace {
	uint16_t file = 0;
	uint32_t page = 0;
	uint16_t slot = 0;
	bool operator==(const RecordPlace &o) const {
		return file == o.file && page == o.page && slot == o.slot;
	}
};

//! Why a version was not found.
enum class VersionMissing : uint8_t {
	None,
	Unknown,	 // a tag, a difference or a version store row of a form not met
	Cleaned,	 // the version store has another row, or none, where the tag points
	Unreadable,	 // the backup does not give the version store's page, or the one a heap's row was moved from
	OffRow,		 // the version is kept off row in the version store
};

struct ResolvedRecord {
	enum class Outcome : uint8_t {
		AsStored,  // the record as it lies in its page
		NoRow,	   // deleted, or never inserted
		Rebuilt,   // `bytes`: the version before, a record of the same form without a tag, not deleted
		NotFound,  // the row has another version and it was not found, `why`: never the stored one silently
	};
	Outcome outcome = Outcome::AsStored;
	std::vector<uint8_t> bytes;	 // the caller's, reused from a record to the next
	//! A Compressed record rebuilt from the version store, or from what lies beside it on a PAGE page: in ROW form
	//! whatever its page's (measured on PAGE tables), so the page's anchor and dictionary are not to be applied to it.
	bool row_form = false;
	//! The record is what a deleted moved row left (a ghost forwarded record): `home` is where the row was first, its
	//! place whatever form the version is of (a version from before the move has no back pointer).
	bool moved = false;
	RecordPlace home;
	VersionMissing missing = VersionMissing::None;
	std::string why;
};

//! The record a row has without the undone transactions' changes. One per thread: it keeps the pages it
//! read last, at most MAX_PAGES of them, and no transaction's rows.
class VersionResolver {
public:
	static constexpr size_t MAX_PAGES = 64;

	VersionResolver(const UndoneTransactions &undone, VersionPages &pages) : undone_(undone), pages_(pages) {}

	//! The record at `record`, of at most `limit` bytes (to its page's slot array), a heap's or a leaf's row: not a
	//! forwarding stub, whose row is resolved where it lives. `place` is where it lies: a ghost forwarded record is
	//! left both by a delete of a heap's moved row and by its move to a third place, and only the stub where the row
	//! was first, naming this place or another, tells whose the row is (without `place` such a record is NotFound). A
	//! malformed one is a FormatError naming `what`. `ci`: a Compressed record's page's compression information,
	//! against whose ROW form its difference is (the page may have been compressed after the change).
	void Resolve(const uint8_t *record, size_t limit, TaggedForm form, const char *what, ResolvedRecord &out,
				 const RecordPlace *place = nullptr, const PageCompression *ci = nullptr);
	//! Whether a record of the page (PAGE_SIZE bytes) has a tag naming one of the transactions, nothing resolved: what
	//! a reader that passes over pages of the same bytes asks first.
	bool PageHolds(const uint8_t *page, TaggedForm form, const char *what);
	//! Whether a live forwarded record at `place`, of the row first at `home`, is a copy the row has left: a second
	//! move by an aborted transaction may leave the first one's record live, tagged or not, with no delete of it in the
	//! log (measured on 2019: 2 of 77 such moves, both rows put back by the version cleaner before). The server
	//! finds a moved row by its stub and never meets that record. Left when `home` holds no stub (the row is back
	//! there, or gone), or its stub names another place that holds the row. Not when a page is not read, or the place
	//! named does not hold the row: pages copied at two moments, with no recovery, and this record the only one.
	bool Left(const RecordPlace &home, const RecordPlace &place, TaggedForm form);

private:
	//! A record's parts the search needs.
	struct Parts {
		bool row = false;  // a row's record, deleted or not: not a stub, a LOB fragment or an index record
		//! A ghost forwarded record, its row's place before it moved in `home`: deleted here, or moved on (IsHere).
		bool ghost_forwarded = false;
		RecordPlace home;
		bool deleted = false;
		bool whole = false;	 // its values are there (a version ghost has none)
		size_t body = 0;	 // the bytes before the tag
		bool tagged = false;
		VersionTag tag;
	};
	Parts Read(const uint8_t *record, size_t limit, TaggedForm form, const char *what);
	//! The version store's row `tag` points to: its row_version into `step_`, its nested id into `nested`.
	bool Follow(const VersionTag &tag, const char *what, uint32_t &nested, ResolvedRecord &out);
	bool StoreRow(uint16_t file, uint32_t page_id, uint16_t slot, uint64_t transaction, const char *what,
				  RecordView &row, ResolvedRecord &out);
	//! Whether the stub at `home` names `place`; false in `out` (NotFound) when it is not read.
	bool IsHere(const RecordPlace &home, const RecordPlace *place, TaggedForm form, ResolvedRecord &out);
	//! The record of `at` in its page's bytes, null for a freed slot or a page not read (`read` false, with `why`).
	const uint8_t *RecordAt(const RecordPlace &at, bool &read, std::string &why);
	//! The place the stub at `home` names, into `named` (of zeros when no stub is there); false when it is not read.
	bool StubAt(const RecordPlace &home, TaggedForm form, RecordPlace &named, std::string &why);
	//! A page of the state, a version store's or a moved row's first one, kept; null, with `why`, when it is not read.
	const std::vector<uint8_t> *KeptPage(uint16_t file, uint32_t page, std::string &why);

	const UndoneTransactions &undone_;
	VersionPages &pages_;
	std::list<std::pair<uint64_t, std::vector<uint8_t>>> kept_;	 // the page read last first
	std::vector<uint8_t> step_;
	std::vector<uint8_t> row_form_;	 // a PAGE record put in ROW form (its rebuilt values below), or a moved row's
									 // without its back pointer
	std::vector<std::vector<uint8_t>> values_;
	CdRecord cd_;
};

//! The resolver of the state a page is of (Page::versions), made when a page of it is met: none, and nothing done,
//! where that state undoes nothing. One a thread, as the resolver.
class PageVersions {
public:
	VersionResolver *Of(const Page &page);
	//! VersionResolver::Left of a live forwarded record of `store`'s state; false, nothing read, where the database
	//! keeps no row versions.
	bool Left(const PageStore &store, const RecordPlace &home, const RecordPlace &place, TaggedForm form);
	//! Whether the record at `record` has a version tag: only such a one is worth resolving.
	static bool Tagged(const uint8_t *record, TaggedForm form) {
		return (*record & (form == TaggedForm::Compressed ? 0x02 : 0x40)) != 0;
	}

private:
	VersionResolver &ResolverOf(const PageStore &store);

	const PageStore *store_ = nullptr;
	std::unique_ptr<VersionPages> pages_;
	std::unique_ptr<VersionResolver> resolver_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
