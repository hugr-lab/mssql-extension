#include "backup/backup_files.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/callback_async_task.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

StatementFiles::StatementFiles(ClientContext &context, std::unique_ptr<ByteSource> source)
	: context_(context), source_(std::move(source)) {
	for (size_t i = 0; i < source_->FileCount(); i++) {
		accesses_.emplace_back(new SourceAccess(*source_, i));
	}
}

size_t StatementFiles::FileOf(const std::string &path) const {
	for (size_t i = 0; i < source_->FileCount(); i++) {
		if (source_->Path(i) == path) {
			return i;
		}
	}
	return source_->FileCount();
}

//! The innermost binding scope of this thread.
static thread_local const BindFiles *innermost = nullptr;

BindFiles::BindFiles(const FileBinding &binding) : binding_(binding), previous_(innermost) {
	innermost = this;
}

BindFiles::~BindFiles() {
	innermost = previous_;
}

std::vector<const FileBinding *> BindFiles::Current() {
	std::vector<const FileBinding *> out;
	for (const BindFiles *scope = innermost; scope; scope = scope->previous_) {
		out.insert(out.begin(), &scope->binding_);
	}
	return out;
}

void RunOnAsyncPool(std::vector<std::function<void()>> &jobs) {
	const std::vector<const FileBinding *> bindings = BindFiles::Current();
	if (bindings.empty() || !bindings.back()->files) {
		for (auto &job : jobs) {
			job();
		}
		return;
	}
	vector<unique_ptr<AsyncTask>> tasks;
	for (auto &job : jobs) {
		auto *one = &job;
		tasks.push_back(make_uniq<CallbackAsyncTask>([one, bindings]() {
			// The calling thread's bindings, outermost first, so the innermost wins as it does there.
			std::vector<std::unique_ptr<BindFiles>> scopes;
			for (const FileBinding *b : bindings) {
				scopes.emplace_back(new BindFiles(*b));
			}
			(*one)();
			while (!scopes.empty()) {
				scopes.pop_back();	// innermost first, as scopes end
			}
		}));
	}
	auto result = AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
	result.ExecuteTasksSynchronously(bindings.back()->files->Context());
}

BoundFile::BoundFile(uint64_t backup, size_t number, std::string path, uint64_t size, const FileBinding *own)
	: backup_(backup), number_(number), path_(std::move(path)), size_(size), own_(own) {}

const FileBinding &BoundFile::Binding() const {
	for (const BindFiles *scope = innermost; scope; scope = scope->previous_) {
		for (const FileBinding *b = &scope->binding_; b; b = b->also) {
			if (b->backup == backup_) {
				return *b;
			}
		}
	}
	if (own_) {
		return *own_;
	}
	throw InternalException("mssql backup: \"%s\" read outside the statement that opened its files", path_);
}

const StatementFiles &BoundFile::Files(size_t &file) const {
	const auto &binding = Binding();
	file = binding.file_of[number_];
	return *binding.files;
}

void BoundFile::ReadAt(uint64_t offset, uint8_t *dest, size_t count) const {
	size_t file = 0;
	Files(file).Access(file).ReadAt(offset, dest, count);
}

PassMapper BoundPassMapper(const PassScanOptions &options) {
	return [options](const RandomAccess &stream, uint64_t offset, uint64_t length, uint32_t number) {
		auto bound = dynamic_cast<const BoundFile *>(&stream);
		if (!bound) {
			return BuildPassMap(stream, offset, length, number);
		}
		size_t file = 0;
		const auto &files = bound->Files(file);
		return BuildPassMapInRanges(files.Context(), files.Source(), file, offset, length, number, options);
	};
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
