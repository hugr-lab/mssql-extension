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

#include <algorithm>
#include <array>
#include <mutex>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <thread>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char **environ;
#endif
#endif

namespace duckdb {
namespace mssql {
namespace azure {

namespace {

//! How often a running command is looked at.
constexpr int POLL_MILLISECONDS = 20;

//! How long the output of a command that has ended is still read. All it wrote is there by then; the pipe ends later,
//! or never, where a process it left behind holds it.
constexpr std::chrono::milliseconds AFTER_ITS_END(500);
//! What is waiting then is read whatever the time, up to this: more than a pipe holds, so none of the command's is
//! lost.
constexpr size_t AFTER_ITS_END_BYTES = 2 * 1024 * 1024;

//! Reading after the command's end. Neither the limit nor an interrupt is asked by then: the result is there, and this
//! is short.
class LastOutput {
public:
	void Begin(size_t size) {
		begun_ = true;
		until_ = std::chrono::steady_clock::now() + AFTER_ITS_END;
		size_ = size;
	}
	bool Begun() const {
		return begun_;
	}
	//! Only what is waiting is read now: a process that writes a little now and then would hold a wait for more for
	//! good.
	bool IsLate() const {
		return begun_ && std::chrono::steady_clock::now() >= until_;
	}
	//! `size`: the output's; `late`: what IsLate() said before the last read, which found nothing if `idle`.
	bool IsDone(size_t size, bool late, bool idle) const {
		return size - size_ > AFTER_ITS_END_BYTES || (late && idle);
	}

private:
	bool begun_ = false;
	std::chrono::steady_clock::time_point until_;
	size_t size_ = 0;
};

//! Why a running command is to be stopped: 0 while it is not.
class StopRule {
public:
	StopRule(std::chrono::milliseconds limit, const std::function<bool()> &interrupted)
		: deadline_(std::chrono::steady_clock::now() + limit), interrupted_(interrupted) {}
	int Reason() const {
		if (interrupted_ && interrupted_()) {
			return EXIT_CODE_INTERRUPTED;
		}
		return std::chrono::steady_clock::now() >= deadline_ ? EXIT_CODE_TIMED_OUT : 0;
	}

private:
	std::chrono::steady_clock::time_point deadline_;
	const std::function<bool()> &interrupted_;
};

}  // namespace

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

//! A job for the command and all it starts. Not one that ends them when it is closed: `az` may leave a process of its
//! own behind, as it could before. Null where there can be none.
HANDLE CreateCommandJob() {
	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job) {
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
		// A child that asks to leave the job may, or its start would fail.
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;
		SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
	}
	return job;
}

bool RunInSystemDirectory(const std::string &command, std::chrono::milliseconds limit,
						  const std::function<bool()> &interrupted, std::string &output, int &exit_code) {
	const StopRule stop(limit, interrupted);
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
	const DWORD flags = CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | (GetConsoleCP() == 0 ? CREATE_NO_WINDOW : 0);
	PROCESS_INFORMATION started = {};
	if (!CreateProcessW(shell.c_str(), &command_line[0], nullptr, nullptr, TRUE, flags, nullptr, directory.c_str(),
						&startup.StartupInfo, &started)) {
		return false;
	}
	OwnedHandle process;
	OwnedHandle thread;
	process.handle = started.hProcess;
	thread.handle = started.hThread;
	// Before it runs: what it starts is in the job too. Without a job cmd.exe alone can be stopped.
	OwnedHandle job;
	job.handle = CreateCommandJob();
	const bool in_job = job.IsValid() && AssignProcessToJobObject(job.handle, process.handle) != 0;
	if (ResumeThread(thread.handle) == static_cast<DWORD>(-1)) {
		TerminateProcess(process.handle, 1);
		return false;
	}
	// The child holds the only write end now: the pipe ends when it, and what it started, are done.
	write_end.Close();

	// The pipe is asked first: a read of an anonymous pipe cannot be given up.
	std::array<char, 4096> buffer;
	int stopped = 0;
	bool open = true;
	LastOutput last;
	while (open || !last.Begun()) {
		const bool late = last.IsLate();
		DWORD available = 0;
		DWORD count = 0;
		if (open && !PeekNamedPipe(read_end.handle, nullptr, 0, nullptr, &available, nullptr)) {
			open = false;
		}
		if (available > 0) {
			open = ReadFile(read_end.handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) != 0;
			output.append(buffer.data(), count);
		} else if (open || WaitForSingleObject(process.handle, POLL_MILLISECONDS) == WAIT_FAILED) {
			Sleep(POLL_MILLISECONDS);
		}
		if (last.Begun()) {
			open = open && !last.IsDone(output.size(), late, available == 0);
		} else if (WaitForSingleObject(process.handle, 0) == WAIT_OBJECT_0) {
			last.Begin(output.size());
		} else {
			stopped = stop.Reason();
			if (stopped != 0) {
				break;
			}
		}
	}
	// Lines end in \n, as in a pipe read as text.
	size_t kept = 0;
	for (size_t at = 0; at < output.size(); at++) {
		if (output[at] != '\r' || at + 1 == output.size() || output[at + 1] != '\n') {
			output[kept++] = output[at];
		}
	}
	output.resize(kept);
	if (stopped != 0) {
		if (!in_job || !TerminateJobObject(job.handle, 1)) {
			TerminateProcess(process.handle, 1);
		}
		exit_code = stopped;
		return true;
	}
	DWORD status = 0;
	if (!GetExitCodeProcess(process.handle, &status)) {
		exit_code = EXIT_CODE_UNKNOWN;
		return true;
	}
	exit_code = static_cast<int>(status);
	if (exit_code == EXIT_CODE_UNKNOWN || exit_code == EXIT_CODE_TIMED_OUT || exit_code == EXIT_CODE_INTERRUPTED) {
		// exit(-1) is a failure whose code is known: 255, as POSIX has it.
		exit_code = 255;
	}
	return true;
}

}  // namespace

CommandRunner ProcessCommandRunner(std::chrono::milliseconds limit) {
	return [limit](const std::string &command, const std::function<bool()> &interrupted, std::string &output,
				   int &exit_code) { return RunInSystemDirectory(command, limit, interrupted, output, exit_code); };
}

#else

namespace {

struct OwnedDescriptor {
	int fd = -1;

	OwnedDescriptor() = default;
	OwnedDescriptor(const OwnedDescriptor &) = delete;
	OwnedDescriptor &operator=(const OwnedDescriptor &) = delete;
	~OwnedDescriptor() {
		Close();
	}
	void Close() {
		if (fd >= 0) {
			close(fd);
		}
		fd = -1;
	}
};

//! A pipe no other child of the process inherits, its ends above 2: a host may have closed its own stdin or stdout,
//! whose number an end would get.
bool OpenPipe(OwnedDescriptor &read_end, OwnedDescriptor &write_end) {
	int ends[2];
#ifdef __linux__
	if (pipe2(ends, O_CLOEXEC) != 0) {
		return false;
	}
#else
	if (pipe(ends) != 0) {
		return false;
	}
#endif
	read_end.fd = ends[0];
	write_end.fd = ends[1];
	for (OwnedDescriptor *end : {&read_end, &write_end}) {
		if (end->fd <= STDERR_FILENO) {
			const int moved = fcntl(end->fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
			end->Close();
			end->fd = moved;
		}
		if (end->fd < 0 || fcntl(end->fd, F_SETFD, FD_CLOEXEC) != 0) {
			return false;
		}
	}
	return true;
}

char **ProcessEnvironment() {
#ifdef __APPLE__
	return *_NSGetEnviron();  // a loaded library has no `environ` there
#else
	return environ;
#endif
}

//! Starts `sh -c command` as the leader of a process group of its own, its stdout the pipe. False when it cannot.
bool StartShell(const std::string &command, int write_end, pid_t &child) {
	posix_spawn_file_actions_t actions;
	posix_spawnattr_t attributes;
	if (posix_spawn_file_actions_init(&actions) != 0) {
		return false;
	}
	if (posix_spawnattr_init(&attributes) != 0) {
		posix_spawn_file_actions_destroy(&actions);
		return false;
	}
	short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
	// No signal the host blocks is blocked in the command, and these four are not ignored there: SIGTERM has to reach
	// it, and `az` waits for children of its own. An ignored SIGHUP stays so: `nohup` means it for all under it.
	sigset_t blocked;
	sigset_t defaults;
	sigemptyset(&blocked);
	sigemptyset(&defaults);
	for (const int number : {SIGTERM, SIGINT, SIGPIPE, SIGCHLD}) {
		sigaddset(&defaults, number);
	}
	// stdin is empty: nobody answers a prompt here, and a group in the background that read the terminal would be
	// stopped by it.
	bool ready = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0 &&
				 posix_spawn_file_actions_adddup2(&actions, write_end, STDOUT_FILENO) == 0;
#ifdef __APPLE__
	// There is no pipe2: a child started between pipe() and fcntl() would hold this one's pipe. Ours take nothing they
	// are not given.
	flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
	if (fcntl(STDERR_FILENO, F_GETFD) != -1) {
		ready = ready && posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO) == 0;
	}
#endif
	ready = ready && posix_spawnattr_setflags(&attributes, flags) == 0 &&
			posix_spawnattr_setpgroup(&attributes, 0) == 0 && posix_spawnattr_setsigmask(&attributes, &blocked) == 0 &&
			posix_spawnattr_setsigdefault(&attributes, &defaults) == 0;
	const char *const arguments[] = {"sh", "-c", command.c_str(), nullptr};
	const bool started = ready && posix_spawn(&child, "/bin/sh", &actions, &attributes,
											  const_cast<char *const *>(arguments), ProcessEnvironment()) == 0;
	posix_spawnattr_destroy(&attributes);
	posix_spawn_file_actions_destroy(&actions);
	return started;
}

//! Reads what there is, waiting for it for so long. False once the pipe has ended.
bool ReadSome(int fd, std::string &output, int wait_milliseconds = POLL_MILLISECONDS) {
	struct pollfd waited = {};
	waited.fd = fd;
	waited.events = POLLIN;
	const int ready = poll(&waited, 1, wait_milliseconds);
	if (ready == 0 || (ready < 0 && errno == EINTR)) {
		return true;
	}
	if (ready < 0) {
		return false;
	}
	std::array<char, 4096> buffer;
	const ssize_t count = read(fd, buffer.data(), buffer.size());
	if (count > 0) {
		output.append(buffer.data(), static_cast<size_t>(count));
		return true;
	}
	return count < 0 && errno == EINTR;
}

//! Whether the child has ended. It is not collected: its number, and its group's, stay its own.
bool IsOver(pid_t child) {
	siginfo_t ended = {};
	if (waitid(P_PID, static_cast<id_t>(child), &ended, WEXITED | WNOHANG | WNOWAIT) != 0) {
		return errno != EINTR;
	}
	return ended.si_pid != 0;
}

//! Collects the child if it has ended: whether it has, and its exit code. Unknown for a host that ignores SIGCHLD or
//! reaps every child itself, which leaves waitpid() with ECHILD: az may have succeeded.
bool HasEnded(pid_t child, int &exit_code) {
	int status = 0;
	const pid_t ended = waitpid(child, &status, WNOHANG);
	if (ended == 0 || (ended < 0 && errno == EINTR)) {
		return false;
	}
	if (ended < 0) {
		exit_code = EXIT_CODE_UNKNOWN;
	} else {
		exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
	}
	return true;
}

//! Children that had not ended a second after SIGKILL (one in a system call that cannot be interrupted, on a file
//! system that does not answer): waiting for them would hang the statement, so a later command collects them.
class LeftBehind {
public:
	static void Add(pid_t child) {
		std::lock_guard<std::mutex> guard(Lock());
		Children().push_back(child);
	}
	static void Collect() {
		std::lock_guard<std::mutex> guard(Lock());
		auto &children = Children();
		children.erase(std::remove_if(children.begin(), children.end(),
									  [](pid_t child) {
										  int exit_code = 0;
										  return HasEnded(child, exit_code);
									  }),
					   children.end());
	}

private:
	static std::mutex &Lock() {
		static std::mutex lock;
		return lock;
	}
	static std::vector<pid_t> &Children() {
		static std::vector<pid_t> children;
		return children;
	}
};

//! Ends the child's group: asked first, for `az` may be writing its token cache, then killed. The child is collected
//! last: until then its number is nobody else's.
void StopGroup(pid_t child, int read_end) {
	const std::chrono::seconds patience(1);
	kill(-child, SIGTERM);
	std::string ignored;
	auto until = std::chrono::steady_clock::now() + patience;
	while (ReadSome(read_end, ignored) && std::chrono::steady_clock::now() < until) {
		ignored.clear();
	}
	// It may have closed its output long before: looked at, not collected.
	while (!IsOver(child) && std::chrono::steady_clock::now() < until) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	kill(-child, SIGKILL);
	int exit_code = 0;
	until = std::chrono::steady_clock::now() + patience;
	while (!HasEnded(child, exit_code)) {
		if (std::chrono::steady_clock::now() >= until) {
			LeftBehind::Add(child);
			return;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

bool RunInGroup(const std::string &command, std::chrono::milliseconds limit, const std::function<bool()> &interrupted,
				std::string &output, int &exit_code) {
	const StopRule stop(limit, interrupted);
	output.clear();
	LeftBehind::Collect();
	OwnedDescriptor read_end;
	OwnedDescriptor write_end;
	pid_t child = 0;
	if (!OpenPipe(read_end, write_end) || !StartShell(command, write_end.fd, child)) {
		return false;
	}
	// The child holds the only write end now: the pipe ends when it, and what it started, are done.
	write_end.Close();

	bool open = true;
	LastOutput last;
	std::chrono::milliseconds pause(1);
	while (true) {
		const size_t before = output.size();
		const bool late = last.IsLate();
		if (open) {
			open = ReadSome(read_end.fd, output, late ? 0 : POLL_MILLISECONDS);
		} else if (HasEnded(child, exit_code)) {
			return true;
		} else {
			std::this_thread::sleep_for(pause);
			pause = std::min(pause * 2, std::chrono::milliseconds(int(POLL_MILLISECONDS)));
		}
		if (last.Begun()) {
			open = open && !last.IsDone(output.size(), late, output.size() == before);
			continue;
		}
		if (IsOver(child)) {
			last.Begin(output.size());
			continue;
		}
		const int stopped = stop.Reason();
		if (stopped != 0) {
			StopGroup(child, read_end.fd);
			exit_code = stopped;
			return true;
		}
	}
}

}  // namespace

CommandRunner ProcessCommandRunner(std::chrono::milliseconds limit) {
	return [limit](const std::string &command, const std::function<bool()> &interrupted, std::string &output,
				   int &exit_code) { return RunInGroup(command, limit, interrupted, output, exit_code); };
}

#endif

bool AzureCliIsMissing(const CommandRunner &run_command, int exit_code, const std::function<bool()> &interrupted) {
#ifdef _WIN32
	if (exit_code != 1 && exit_code != 9009) {
		return false;
	}
	// 1 with no text: no such file. With one, it is cmd.exe's, which found no where.exe.
	std::string output;
	int where_code = 0;
	return run_command("where /q az 2>&1", interrupted, output, where_code) && where_code == 1 && output.empty();
#else
	(void)run_command;
	(void)interrupted;
	(void)exit_code;
	return false;
#endif
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
