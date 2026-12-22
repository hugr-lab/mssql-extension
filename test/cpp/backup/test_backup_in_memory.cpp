// Spec 101 part 2 step B: a memory-optimized table's bytes (backup_in_memory, backup_in_memory_value). Its values
// converted between types against the server's own answers (test/data/backup/in_memory_conversions.txt: every pair of
// types an ALTER COLUMN takes, SQL Server 2022); a LOP_HK record's operations, laid out by hand as the log holds them;
// a row read through the version it was written in.

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_in_memory.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::string Hex(const uint8_t *data, size_t size) {
	static const char *const DIGITS = "0123456789ABCDEF";
	std::string out;
	for (size_t i = 0; i < size; i++) {
		out += DIGITS[data[i] >> 4];
		out += DIGITS[data[i] & 15];
	}
	return out.empty() ? "-" : out;
}

std::vector<uint8_t> Bytes(const std::string &hex) {
	std::vector<uint8_t> out;
	for (size_t i = 0; hex != "-" && i + 1 < hex.size(); i += 2) {
		out.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
	}
	return out;
}

std::string Converted(const InMemoryType &from, const InMemoryType &to, const std::vector<uint8_t> &value) {
	const InMemoryConversion conversion(from, to);
	if (!conversion.Known()) {
		return "no conversion";
	}
	// A buffer of the value's own size: ASan sees a read past it.
	const std::vector<uint8_t> own(value.begin(), value.end());
	std::string scratch;
	const uint8_t *data = nullptr;
	uint32_t size = 0;
	return conversion.Convert(own.data(), own.size(), scratch, data, size) ? Hex(data, size) : "no value";
}

void TestMeasuredConversions() {
	std::ifstream in("test/data/backup/in_memory_conversions.txt");
	std::map<int, InMemoryType> from, to;
	std::map<int, std::string> from_name;
	size_t cells = 0;
	size_t wrong = 0;
	std::string line;
	while (std::getline(in, line)) {
		std::istringstream f(line);
		std::string first;
		f >> first;
		if (first.empty() || first[0] == '#') {
			continue;
		}
		if (first == "from") {
			int n = 0;
			CheckpointColumn c;
			f >> n >> c.type >> c.precision >> c.scale >> c.max_length >> c.collation;
			Check(InMemoryType::OfCheckpoint(c, from[n]), "a checkpoint's type " + c.type);
			from_name[n] = c.type;
		} else if (first == "to") {
			int n = 0, xtype = 0, precision = 0, scale = 0, length = 0, collation = 0;
			f >> n >> xtype >> precision >> scale >> length >> collation;
			Check(InMemoryType::OfCatalog(static_cast<uint8_t>(xtype), precision, scale, length, collation, to[n]),
				  "the catalog's type " + std::to_string(xtype));
		} else {
			int t = 0;
			std::string value, expected;
			f >> t >> value >> expected;
			const int s = std::stoi(first);
			const std::string got = Converted(from[s], to[t], Bytes(value));
			cells++;
			if (got != expected && wrong++ < 10) {
				std::cout << "       " << from_name[s] << " " << value << " to " << t << ": " << got << ", not "
						  << expected << std::endl;
			}
		}
	}
	Check(cells > 1700, "the measured conversions are read: " + std::to_string(cells));
	Check(wrong == 0, "every one as the server's: " + std::to_string(wrong) + " wrong");
}

InMemoryType Catalog(uint8_t xtype, uint32_t precision, uint32_t scale, int32_t length) {
	InMemoryType type;
	Check(InMemoryType::OfCatalog(xtype, precision, scale, length, 872468488, type), "a type of the catalog");
	return type;
}

InMemoryType Checkpoint(const char *name, uint32_t precision = 0, uint32_t scale = 0, uint32_t length = 0) {
	CheckpointColumn c;
	c.type = name;
	c.precision = precision;
	c.scale = scale;
	c.max_length = length;
	c.collation = 872468488;
	InMemoryType type;
	Check(InMemoryType::OfCheckpoint(c, type), std::string("a type of a checkpoint: ") + name);
	return type;
}

//! SQL Server 2017 and 2019 leave a text's rows under an ALTER to a date or a time: read as the server's own CAST reads
//! them.
void TestTextDates() {
	std::ifstream in("test/data/backup/in_memory_text_dates.txt");
	const InMemoryType text = Checkpoint("HkVarChar", 0, 0, 80), unicode = Checkpoint("HkVarWChar", 0, 0, 160);
	std::map<int, InMemoryType> to;
	size_t cells = 0;
	size_t wrong = 0;
	std::string line;
	while (std::getline(in, line)) {
		std::istringstream f(line);
		std::string first, expected;
		f >> first;
		if (first == "to") {
			int n = 0, xtype = 0, precision = 0, scale = 0, length = 0;
			f >> n >> xtype >> precision >> scale >> length;
			to[n] = Catalog(static_cast<uint8_t>(xtype), precision, scale, length);
		} else if (!first.empty() && first[0] != '#') {
			f >> expected;
			const size_t open = line.find('[');
			const std::string value = line.substr(open + 1, line.rfind(']') - open - 1);
			const std::vector<uint8_t> bytes(value.begin(), value.end());
			std::vector<uint8_t> wide;
			for (const uint8_t c : bytes) {
				wide.push_back(c);
				wide.push_back(0);
			}
			const auto &type = to[std::stoi(first)];
			const std::string got = Converted(text, type, bytes);
			cells++;
			if ((got != expected || Converted(unicode, type, wide) != expected) && wrong++ < 10) {
				std::cout << "       " << line << ": " << got << std::endl;
			}
		}
	}
	Check(cells > 1000, "the measured texts are read: " + std::to_string(cells));
	Check(wrong == 0, "every one as the server's: " + std::to_string(wrong) + " wrong");
	const auto datetime2 = Catalog(42, 27, 7, 8);
	auto read = [&](const std::string &s) {
		return Converted(text, datetime2, std::vector<uint8_t>(s.begin(), s.end()));
	};
	for (const char *none : {"abc", "2026-13-02", "2025-02-29", "0000-01-01", "24:00", "14:60", "2026-01", ":", "Jan",
							 "Jan Feb 2026", "14:51 14:52", "99999999999999999999", "1/2/3/4", "am"}) {
		Check(read(none) == "no value", std::string("no date: ") + none);
	}
}

//! What an ALTER to a shorter type leaves (measured with ALTERs of a memory-optimized table).
void TestShortened() {
	const auto integer = Checkpoint("HkInt");
	const std::vector<uint8_t> n = {0x39, 0x30, 0, 0};	// 12345
	Check(Converted(integer, Catalog(167, 0, 0, 2), n) == "2A", "an int past a varchar(2) is '*'");
	Check(Converted(integer, Catalog(165, 0, 0, 2), n) == "3039", "an int in a varbinary(2): its last bytes");
	Check(Converted(Checkpoint("HkNumeric", 9, 2), Catalog(165, 0, 0, 6), {0x87, 0xD6, 0x12, 0, 0, 0, 0, 0}) ==
			  "0902000187D6",
		  "a decimal in a varbinary(6): its first bytes");
	Check(Converted(Checkpoint("HkVarChar", 0, 0, 10), Catalog(167, 0, 0, 3), {'a', 'b', 'c', ' ', ' '}) == "616263",
		  "a varchar's spaces past a shorter one");
	Check(Converted(Checkpoint("HkWChar", 0, 0, 12), Catalog(231, 0, 0, 6), Bytes("610062002000200020002000")) ==
			  "610062002000",
		  "an nchar(6) as an nvarchar(3)");
	Check(Converted(Checkpoint("HkVarBin", 0, 0, 8), Catalog(165, 0, 0, 2), Bytes("0102000000")) == "0102",
		  "a varbinary's zeros past a shorter one");
}

//===----------------------------------------------------------------------===//
// Operations
//===----------------------------------------------------------------------===//

struct Record {
	std::vector<uint8_t> bytes = std::vector<uint8_t>(62, 0);

	Record &Put(uint64_t value, size_t size) {
		for (size_t i = 0; i < size; i++) {
			bytes.push_back(static_cast<uint8_t>(value >> (8 * i)));
		}
		return *this;
	}
	Record &Text(const std::string &s) {
		bytes.insert(bytes.end(), s.begin(), s.end());
		return *this;
	}
	//! The header's length of the operations, from its byte 44, and commit TS.
	const Record &Close(uint64_t ts) {
		const uint32_t length = static_cast<uint32_t>(bytes.size() - 44);
		for (size_t i = 0; i < 8; i++) {
			bytes[44 + i] = static_cast<uint8_t>(ts >> (8 * i));
			if (i < 4) {
				bytes[40 + i] = static_cast<uint8_t>(length >> (8 * i));
			}
		}
		return *this;
	}
};

//! An operation a line, so that a test compares text.
std::string OpsOf(const std::vector<uint8_t> &bytes) {
	std::string out;
	try {
		ForEachInMemoryOp(bytes.data(), bytes.size(), "the record", [&](const InMemoryOp &op) {
			const std::string data(reinterpret_cast<const char *>(op.data), op.data ? op.size : 0);
			switch (op.kind) {
			case InMemoryOp::Kind::Insert:
				out += "insert " + std::to_string(op.xtp_id) + " " + std::to_string(op.commit_ts) + "/" +
					   std::to_string(op.seq) + " " + data + ";";
				break;
			case InMemoryOp::Kind::End:
				out += "end " + std::to_string(op.xtp_id) + " " + std::to_string(op.old_begin_ts) + "/" +
					   std::to_string(op.old_seq) + ";";
				break;
			case InMemoryOp::Kind::Large:
				out += "large " + std::to_string(op.xtp_id) + " " + std::to_string(op.handle) + "@" +
					   std::to_string(op.value_offset) + (op.last ? " last " : " ") + data + ";";
				break;
			case InMemoryOp::Kind::Commit:
				out += "commit;";
				break;
			}
		});
	} catch (FormatError &e) {
		out += std::string("error: ") + e.what();
	}
	return out;
}

void TestOperations() {
	Record r;
	r.Put(1, 1).Put(0, 8).Put(0, 8);								   // begin
	r.Put(3, 1).Put(7, 4).Put(5, 4).Put(3, 2).Text("row");			   // insert
	r.Put(4, 1).Put(7, 4).Put(90, 8).Put(2, 4).Put(3, 2).Text("key");  // delete, its key of three bytes
	r.Put(5, 1).Put(7, 4).Put(91, 8).Put(3, 4).Put(8, 2).Put(6, 4).Put(4, 2).Text("8bytekeyrow2");	// update
	r.Put(5, 1).Put(7, 4).Put(92, 8).Put(4, 4).Put(4, 2).Put(9, 4).Put(4, 2).Text(
		"4keyrow3");  // one whose key is an int's
	r.Put(0x16, 1).Put(8, 4).Put(1624, 4).Put(1, 2).Put(8, 2).Put(2, 2).Put(5, 2).Put(77, 8).Text("..value");
	r.Put(2, 1);
	const std::string expected =
		"insert 7 1000/5 row;end 7 90/2;end 7 91/3;insert 7 1000/6 row2;end 7 92/4;insert 7 1000/9 row3;"
		"large 8 77@1624 last value;commit;";
	const std::vector<uint8_t> whole = r.Close(1000).bytes;
	Check(OpsOf(whole) == expected, "a record's operations: " + OpsOf(whole));
	Check(InMemoryCommitTs(whole.data(), whole.size(), "the record") == 1000, "its commit timestamp");
	// Cut anywhere, it is refused: its header says where its operations end.
	size_t refused = 0;
	for (size_t size = 0; size < whole.size(); size++) {
		refused +=
			OpsOf(std::vector<uint8_t>(whole.begin(), whole.begin() + size)).find("error: ") != std::string::npos;
	}
	Check(refused == whole.size(), "cut at any byte: refused");
	Record unknown;
	unknown.Put(0x44, 1);
	Check(OpsOf(unknown.Close(1).bytes).find("operation of code 68") != std::string::npos,
		  "an unknown operation: " + OpsOf(unknown.bytes));
}

//===----------------------------------------------------------------------===//
// Rows
//===----------------------------------------------------------------------===//

CheckpointColumn Column(int32_t id, const char *name, const char *type, bool nullable, uint32_t length = 0,
						uint32_t off_row = 0) {
	CheckpointColumn c;
	c.column_id = id;
	c.name = name;
	c.type = type;
	c.nullable = nullable;
	c.max_length = length;
	c.collation = 872468488;
	c.off_row_table_id = off_row;
	return c;
}

void TestRows() {
	CheckpointTable old;
	old.schema = "dbo";
	old.name = "t";
	old.columns = {Column(1, "id", "HkInt", false), Column(2, "v", "HkVarChar", true, 20),
				   Column(3, "b", "HkBigInt", true), Column(4, "doc", "HkMaxVarChar", true, 0, 0x80000009),
				   Column(5, "s", "HkVarWChar", false, 20)};
	CheckpointTable now = old;
	now.columns.push_back(Column(6, "added", "HkInt", false));
	now.columns.back().has_default = true;
	now.columns.back().default_value = std::string("\x07\0\0\0\0\0\0\0", 8);
	now.columns.push_back(Column(7, "empty", "HkInt", true));
	const std::vector<InMemoryColumn> columns = {
		{1, "id", Catalog(56, 10, 0, 4)},	{2, "v", Catalog(56, 10, 0, 4)},  {3, "b", Catalog(127, 19, 0, 8)},
		{4, "doc", Catalog(167, 0, 0, -1)}, {5, "s", Catalog(231, 0, 0, 20)}, {6, "added", Catalog(56, 10, 0, 4)},
		{7, "empty", Catalog(56, 10, 0, 4)}};
	const InMemoryRowLayout layout({&now, &old}, 1, columns);
	// b, doc's handle, id, the null bits (v, b, doc), a pad, the ends of v and s, their bytes.
	auto row = [](uint8_t nulls, uint16_t second) {
		Record r;
		r.bytes.clear();
		r.Put(static_cast<uint64_t>(-3), 8).Put(77, 8).Put(42, 4).Put(nulls, 1).Put(0, 1);
		r.Put(28, 2).Put(second, 2).Put(second + 4, 2).Text("123").Text(std::string("a\0b\0", 4));
		return r.bytes;
	};
	auto value = [&](const std::vector<uint8_t> &bytes, size_t column) -> std::string {
		std::string scratch;
		try {
			const auto v = layout.Value(bytes.data(), bytes.size(), column, scratch);
			switch (v.state) {
			case InMemoryValue::State::Null:
				return "NULL";
			case InMemoryValue::State::OffRow:
				return "off row " + std::to_string(v.off_row_table_id) + "/" + std::to_string(v.handle);
			case InMemoryValue::State::Unread:
				return "unread";
			case InMemoryValue::State::Value:
				break;
			}
			return Hex(v.data, v.size);
		} catch (FormatError &e) {
			return e.what();
		}
	};
	const auto whole = row(0, 31);
	Check(value(whole, 0) == "2A000000", "a fixed column: " + value(whole, 0));
	Check(value(whole, 1) == "7B000000", "a varchar read as the int it was altered to: " + value(whole, 1));
	Check(value(whole, 2) == "FDFFFFFFFFFFFFFF", "a bigint: " + value(whole, 2));
	Check(value(whole, 3) == "off row 2147483657/77", "a value off row: " + value(whole, 3));
	Check(value(whole, 4) == "61006200", "the last variable column: " + value(whole, 4));
	Check(value(whole, 5) == "07000000", "a column added since: its default: " + value(whole, 5));
	Check(value(whole, 6) == "NULL", "one added since with none");
	const auto nulls = row(7, 31);
	Check(value(nulls, 1) == "NULL" && value(nulls, 2) == "NULL" && value(nulls, 3) == "NULL" &&
			  value(nulls, 0) != "NULL",
		  "the null bits");
	Check(value(row(0, 200), 4).find("outside its values") != std::string::npos, "an end past the row");
	Check(value(row(0, 3), 1).find("outside its values") != std::string::npos, "an end before the values");
	Check(
		value(std::vector<uint8_t>(whole.begin(), whole.begin() + 20), 0).find("does not fit it") != std::string::npos,
		"a short row");
	Check(value({}, 0).find("does not fit it") != std::string::npos, "an empty one");
}

//! A column altered more than once: a value goes through every type it had, and one added reads the default it was
//! added with (measured: spec 101 E5).
void TestSteps() {
	auto version = [](uint32_t precision, uint32_t scale, const char *added) {
		CheckpointTable t;
		t.schema = "dbo";
		t.name = "t";
		t.columns = {Column(1, "a", "HkNumeric", false), Column(2, "c", "HkDateTime2", false)};
		t.columns[0].precision = precision;
		t.columns[0].scale = scale;
		t.columns[1].scale = scale == 2 ? 0 : 7;
		if (added) {
			t.columns.push_back(Column(3, "d", "HkInt", false));
			t.columns.back().has_default = *added != 0;
			t.columns.back().default_value = std::string(added) + std::string(7, '\0');
		}
		return t;
	};
	const CheckpointTable first = version(9, 4, nullptr);
	const CheckpointTable second = version(9, 2, "\x05");
	const CheckpointTable third = version(9, 4, "");
	const std::vector<InMemoryColumn> columns = {
		{1, "a", Catalog(106, 9, 4, 5)}, {2, "c", Catalog(42, 27, 7, 8)}, {3, "d", Catalog(56, 10, 0, 4)}};
	Record r;
	r.bytes.clear();
	// 1.2345, and the second day's last 100 ns: a second of the next one, once rounded to seconds.
	r.Put(12345, 8).Put(2 * 864000000000ULL - 1, 8).Put(5, 4);
	auto value = [&](size_t version, size_t column) {
		const InMemoryRowLayout layout({&third, &second, &first}, version, columns);
		std::string scratch;
		const auto v = layout.Value(r.bytes.data(), r.bytes.size(), column, scratch);
		return v.state == InMemoryValue::State::Value  ? Hex(v.data, v.size)
			   : v.state == InMemoryValue::State::Null ? "NULL"
													   : "unread";
	};
	Check(value(2, 0) == "010C300000", "1.2345 made decimal(9, 2) and (9, 4) again is 1.2300: " + value(2, 0));
	Check(value(0, 0) == "0139300000", "one written since keeps it: " + value(0, 0));
	Check(value(2, 1) == "00000000005D950A", "a datetime2(7) made (0) and (7) again: " + value(2, 1));
	Check(value(2, 2) == "05000000", "a column added since, its default dropped later: " + value(2, 2));
	// A damaged slot, a day before the calendar: no value, not a month out of the table of them.
	const auto day = Checkpoint("HkDateTime");
	for (const int64_t ticks : {int64_t(-700000) * 25920000, int64_t(INT64_MIN), int64_t(INT64_MAX)}) {
		std::vector<uint8_t> slot(8);
		std::memcpy(slot.data(), &ticks, 8);
		Check(Converted(day, Catalog(167, 0, 0, 30), slot) == "no value", "a day out of the calendar has no value");
	}
}

}  // namespace

int main() {
	std::cout << "=== a memory-optimized table's bytes (spec 101 part 2) ===" << std::endl;
	TestMeasuredConversions();
	TestTextDates();
	TestShortened();
	TestOperations();
	TestRows();
	TestSteps();
	std::cout << (failures ? "FAILED (" + std::to_string(failures) + " failure(s))" : "all passed") << std::endl;
	return failures ? 1 : 0;
}
