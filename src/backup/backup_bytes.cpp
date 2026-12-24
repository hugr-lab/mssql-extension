#include "backup/backup_bytes.hpp"

#include <atomic>

namespace duckdb {
namespace mssql {
namespace backup {

void ByteReader::Fail(size_t offset, const std::string &message) const {
	// An offset past the view is not a place in the file (base_ + offset can wrap): name it in the view.
	const std::string where =
		offset <= size_ ? "at file offset " + std::to_string(base_ + offset)
						: "at offset " + std::to_string(offset) + " of its " + std::to_string(size_) + "-byte span";
	throw FormatError(std::string("backup file: ") + what_ + " " + where + ": " + message);
}

void ByteReader::ThrowOutOfBounds(size_t offset, size_t count) const {
	Fail(offset, "a read of " + std::to_string(count) + " byte(s) runs past the end of its " + std::to_string(size_) +
					 "-byte span");
}

static void AppendUtf8(std::string &out, uint32_t cp) {
	if (cp < 0x80) {
		out += static_cast<char>(cp);
	} else if (cp < 0x800) {
		out += static_cast<char>(0xC0 | (cp >> 6));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else if (cp < 0x10000) {
		out += static_cast<char>(0xE0 | (cp >> 12));
		out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else {
		out += static_cast<char>(0xF0 | (cp >> 18));
		out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
		out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	}
}

std::string Utf16LeToUtf8(const uint8_t *data, size_t bytes, bool drop_trailing_nuls) {
	size_t units = bytes / 2;
	while (drop_trailing_nuls && units > 0 && data[2 * (units - 1)] == 0 && data[2 * (units - 1) + 1] == 0) {
		units--;
	}
	std::string out;
	out.reserve(units);
	for (size_t i = 0; i < units; i++) {
		uint32_t u = static_cast<uint32_t>(data[2 * i] | (data[2 * i + 1] << 8));
		if (u >= 0xD800 && u <= 0xDBFF && i + 1 < units) {
			uint32_t v = static_cast<uint32_t>(data[2 * i + 2] | (data[2 * i + 3] << 8));
			if (v >= 0xDC00 && v <= 0xDFFF) {
				AppendUtf8(out, 0x10000 + ((u - 0xD800) << 10) + (v - 0xDC00));
				i++;
				continue;
			}
		}
		AppendUtf8(out, (u >= 0xD800 && u <= 0xDFFF) ? 0xFFFD : u);
	}
	return out;
}

// Set at every load of the extension, by any instance, to the same runner: atomic, so two loading at once do not race
// (the review of #719).
static std::atomic<SideBySideRunner> side_by_side{nullptr};

void SetSideBySideRunner(SideBySideRunner runner) {
	side_by_side.store(runner);
}

static thread_local bool serial_side_by_side = false;

SerialSideBySide::SerialSideBySide(bool serial) : previous_(serial_side_by_side) {
	serial_side_by_side = previous_ || serial;
}

SerialSideBySide::~SerialSideBySide() {
	serial_side_by_side = previous_;
}

bool IsSerialSideBySide() {
	return serial_side_by_side;
}

static thread_local bool direct_reads = false;

DirectReads::DirectReads() : previous_(direct_reads) {
	direct_reads = true;
}

DirectReads::~DirectReads() {
	direct_reads = previous_;
}

bool AreReadsDirect() {
	return direct_reads;
}

static std::atomic<WarmUpGate> warm_up_gate{nullptr};

void SetWarmUpGate(WarmUpGate gate) {
	warm_up_gate.store(gate);
}

bool WarmUpsPay() {
	if (serial_side_by_side) {
		return false;
	}
	const WarmUpGate gate = warm_up_gate.load();
	return !gate || gate();
}

static std::atomic<WarmUpErrorSink> warm_up_error_sink{nullptr};

void SetWarmUpErrorSink(WarmUpErrorSink sink) {
	warm_up_error_sink.store(sink);
}

void ReportWarmUpErrors(const std::vector<std::exception_ptr> &errors, std::atomic<bool> *said) {
	const WarmUpErrorSink sink = warm_up_error_sink.load();
	bool first = false;
	if (!sink || (said && !said->compare_exchange_strong(first, true))) {
		return;
	}
	for (const auto &error : errors) {
		try {
			if (sink(error)) {
				return;
			}
		} catch (...) {
			break;	// a log that fails fails no open
		}
	}
	if (said) {
		said->store(false);	 // nothing said: the next one's to say
	}
}

void RunSideBySide(std::vector<std::function<void()>> &jobs) {
	const SideBySideRunner runner = side_by_side.load();
	if (runner && jobs.size() > 1 && !serial_side_by_side) {
		runner(jobs);
		return;
	}
	for (auto &job : jobs) {
		job();
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
