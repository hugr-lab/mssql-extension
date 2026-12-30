//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_command_runner.cpp
//===----------------------------------------------------------------------===//

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// STARTUPINFOEX and its attribute list are Windows Vista's.
#if defined(_WIN32_WINNT) && _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#endif

#include "azure/azure_command_runner.hpp"

#include <array>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <cerrno>
#include <cstdio>
#endif

namespace duckdb {
namespace mssql {
namespace azure {

#ifdef _WIN32

namespace {

struct OwnedHandle {
	HANDLE handle = nullptr;

	OwnedHandle() = default;
	OwnedHandle(const OwnedHandle &) = delete;
	OwnedHandle &operator=(const OwnedHandle &) = delete;
	~OwnedHandle() {
		Close();
	}
	bool IsValid() const {
		return handle && handle != INVALID_HANDLE_VALUE;
	}
	void Close() {
		if (IsValid()) {
			CloseHandle(handle);
		}
		handle = nullptr;
	}
};

//! The handles a child of ours inherits, and no other: a second one started at the same moment would otherwise hold
//! the first one's pipe open, and its end would not be seen until both had exited.
//! A process that other code of the host starts in that moment, inheriting every handle, can still hold it, as with
//! _popen.
class InheritedHandles {
public:
	explicit InheritedHandles(std::vector<HANDLE> handles) : handles_(std::move(handles)) {
		SIZE_T size = 0;
		InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
		if (size == 0) {
			return;
		}
		buffer_.resize(size);
		auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer_.data());
		if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) {
			return;
		}
		list_ = list;
		valid_ = UpdateProcThreadAttribute(list_, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles_.data(),
										   handles_.size() * sizeof(HANDLE), nullptr, nullptr) != 0;
	}
	InheritedHandles(const InheritedHandles &) = delete;
	InheritedHandles &operator=(const InheritedHandles &) = delete;
	~InheritedHandles() {
		if (list_) {
			DeleteProcThreadAttributeList(list_);
		}
	}
	bool IsValid() const {
		return valid_;
	}
	LPPROC_THREAD_ATTRIBUTE_LIST List() const {
		return list_;
	}

private:
	std::vector<HANDLE> handles_;  // the list keeps a pointer to them
	std::vector<char> buffer_;
	LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
	bool valid_ = false;
};

//! C:\Windows\System32, from the system and not from %SystemRoot%, which the process's environment can change.
bool SystemDirectory(std::wstring &directory) {
	std::array<wchar_t, MAX_PATH + 1> buffer;
	const UINT length = GetSystemDirectoryW(buffer.data(), static_cast<UINT>(buffer.size()));
	if (length == 0 || length >= buffer.size()) {
		return false;
	}
	directory.assign(buffer.data(), length);
	return true;
}

bool Widen(const std::string &text, std::wstring &wide) {
	const int size = static_cast<int>(text.size());
	const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
	if (length <= 0) {
		return false;
	}
	wide.resize(static_cast<size_t>(length));
	return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, &wide[0], length) == length;
}

bool RunInSystemDirectory(const std::string &command, std::string &output, int &exit_code) {
	output.clear();
	std::wstring directory;
	std::wstring wide_command;
	if (!SystemDirectory(directory) || !Widen(command, wide_command)) {
		return false;
	}

	SECURITY_ATTRIBUTES inheritable = {};
	inheritable.nLength = sizeof(inheritable);
	inheritable.bInheritHandle = TRUE;
	OwnedHandle read_end;
	OwnedHandle write_end;
	if (!CreatePipe(&read_end.handle, &write_end.handle, &inheritable, 0) ||
		!SetHandleInformation(read_end.handle, HANDLE_FLAG_INHERIT, 0)) {
		return false;
	}
	// stdin is empty: nobody answers a prompt here. stderr goes nowhere unless the command sends it to stdout.
	OwnedHandle nul;
	nul.handle = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
							 OPEN_EXISTING, 0, nullptr);
	if (!nul.IsValid()) {
		return false;
	}
	InheritedHandles inherited({write_end.handle, nul.handle});
	if (!inherited.IsValid()) {
		return false;
	}

	STARTUPINFOEXW startup = {};
	startup.StartupInfo.cb = sizeof(startup);
	startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	startup.StartupInfo.hStdInput = nul.handle;
	startup.StartupInfo.hStdOutput = write_end.handle;
	startup.StartupInfo.hStdError = nul.handle;
	startup.lpAttributeList = inherited.List();

	// /d: no AutoRun command of the registry. /s: exactly the outer quotes are taken off the command.
	const std::wstring shell = directory + L"\\cmd.exe";
	std::wstring command_line = L"\"" + shell + L"\" /d /s /c \"" + wide_command + L"\"";
	// A host with no console gets no window; one that has a console shares it, so Ctrl-C reaches the command.
	const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | (GetConsoleCP() == 0 ? CREATE_NO_WINDOW : 0);
	PROCESS_INFORMATION started = {};
	if (!CreateProcessW(shell.c_str(), &command_line[0], nullptr, nullptr, TRUE, flags, nullptr, directory.c_str(),
						&startup.StartupInfo, &started)) {
		return false;
	}
	OwnedHandle process;
	OwnedHandle thread;
	process.handle = started.hProcess;
	thread.handle = started.hThread;
	// The child holds the only write end now: the read below ends when it, and what it started, are done.
	write_end.Close();

	std::array<char, 4096> buffer;
	DWORD count = 0;
	while (ReadFile(read_end.handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) && count > 0) {
		output.append(buffer.data(), count);
	}
	// Lines end in \n, as in a pipe read as text.
	for (size_t at = output.find("\r\n"); at != std::string::npos; at = output.find("\r\n", at)) {
		output.erase(at, 1);
	}
	DWORD status = 0;
	const bool known = WaitForSingleObject(process.handle, INFINITE) == WAIT_OBJECT_0 &&
					   GetExitCodeProcess(process.handle, &status) != 0;
	if (!known) {
		exit_code = EXIT_CODE_UNKNOWN;
	} else if (status == static_cast<DWORD>(EXIT_CODE_UNKNOWN)) {
		// exit(-1) is a failure whose code is known: 255, as POSIX has it.
		exit_code = 255;
	} else {
		exit_code = static_cast<int>(status);
	}
	return true;
}

}  // namespace

CommandRunner ProcessCommandRunner() {
	return RunInSystemDirectory;
}

#else

//! What pclose() returned as CommandRunner's exit code.
static int ExitCodeOf(int status) {
	if (status == -1) {
		// The child's status could not be collected: a host that ignores SIGCHLD
		// or reaps every child itself leaves pclose() with ECHILD. az may have succeeded.
		return EXIT_CODE_UNKNOWN;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

CommandRunner ProcessCommandRunner() {
	return [](const std::string &command, std::string &output, int &exit_code) {
		FILE *pipe = popen(command.c_str(), "r");
		if (!pipe) {
			return false;
		}
		std::array<char, 4096> buffer;
		output.clear();
		while (true) {
			// fread, not fgets: it says how much it read before a signal cut it short
			errno = 0;
			const size_t count = fread(buffer.data(), 1, buffer.size(), pipe);
			const bool interrupted = ferror(pipe) && errno == EINTR;
			output.append(buffer.data(), count);
			if (interrupted) {
				clearerr(pipe);
			} else if (count < buffer.size()) {
				break;
			}
		}
		exit_code = ExitCodeOf(pclose(pipe));
		return true;
	};
}

#endif

bool AzureCliIsMissing(const CommandRunner &run_command, int exit_code) {
#ifdef _WIN32
	if (exit_code != 1 && exit_code != 9009) {
		return false;
	}
	// 1 with no text: no such file. With one, it is cmd.exe's, which found no where.exe.
	std::string output;
	int where_code = 0;
	return run_command("where /q az 2>&1", output, where_code) && where_code == 1 && output.empty();
#else
	(void)run_command;
	(void)exit_code;
	return false;
#endif
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
