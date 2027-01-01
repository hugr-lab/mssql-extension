// test/cpp/test_azure_command_runner.cpp
// How the `cli` token source starts `az` (azure/azure_command_runner.hpp).
//
// Windows, spec 103 D12: an `az.cmd` in the process's working directory must not run, where cmd.exe looks before PATH.
// That part is built and run by the `windows-sspi-test` job of ci.yml, on every pull request; the rest by
// `make test-cpp`. No Azure CLI and no network: `az` is a script the test writes.

#include <chrono>
#include <functional>
#include <iostream>
#include <string>
#include <thread>

#include "azure/azure_command_runner.hpp"

using namespace duckdb::mssql::azure;

static int g_failures = 0;

static void Check(const std::string &what, bool ok, const std::string &got = "") {
	if (!ok) {
		++g_failures;
		std::cerr << "FAIL: " << what << (got.empty() ? "" : "; got: " + got) << std::endl;
	}
}

struct Run {
	bool started;
	std::string output;
	int exit_code;

	std::string Text() const {
		return std::string(started ? "" : "not started, ") + "exit " + std::to_string(exit_code) + ", \"" + output +
			   "\"";
	}
};

static Run RunCommand(const std::string &command) {
	Run run{false, "what was there before", 99};
	run.started = ProcessCommandRunner()(command, nullptr, run.output, run.exit_code);
	return run;
}

static double Since(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

//! `slow` prints "first", and would take many seconds more, in it and in a child of its own that would then write
//! `marker`, some 3 s after its start.
static void TestStopping(const std::string &slow, const std::function<bool()> &marked) {
	auto start = std::chrono::steady_clock::now();
	Run run{false, "", 99};
	run.started = ProcessCommandRunner(std::chrono::milliseconds(1000))(slow, nullptr, run.output, run.exit_code);
	Check("the limit", run.started && run.exit_code == EXIT_CODE_TIMED_OUT, run.Text());
	Check("the output up to it", run.output == "first\n", run.Text());
	Check("the limit's time", Since(start) >= 1 && Since(start) < 10, std::to_string(Since(start)));
	std::this_thread::sleep_for(std::chrono::seconds(4));
	Check("its child is stopped too", !marked());

	start = std::chrono::steady_clock::now();
	run.started = ProcessCommandRunner()(
		slow, [start]() { return Since(start) > 0.5; }, run.output, run.exit_code);
	Check("an interrupt", run.started && run.exit_code == EXIT_CODE_INTERRUPTED, run.Text());
	Check("the interrupt's time", Since(start) < 10, std::to_string(Since(start)));
	std::this_thread::sleep_for(std::chrono::seconds(4));
	Check("its child is stopped by an interrupt too", !marked());

	run.started = ProcessCommandRunner()(
		"echo out", []() { return false; }, run.output, run.exit_code);
	Check("not interrupted", run.started && run.exit_code == 0 && run.output == "out\n", run.Text());
}

//! `command` prints "out" and exits 0, and what it started holds the output open for 20 s more.
static void TestLeftRunning(const std::string &command) {
	const auto start = std::chrono::steady_clock::now();
	const Run run = RunCommand(command);
	Check("ended, its output held open", run.started && run.exit_code == 0 && run.output == "out\n", run.Text());
	Check("it is not waited for", Since(start) < 10, std::to_string(Since(start)));
}

//! The same with exit code 7, and what it started goes on writing to that output.
static void TestLeftWriting(const std::string &command) {
	const auto start = std::chrono::steady_clock::now();
	const Run run = RunCommand(command);
	Check("ended, its output written to",
		  run.started && run.exit_code == 7 && run.output.find("out\n") != std::string::npos,
		  "exit " + std::to_string(run.exit_code) + ", " + std::to_string(run.output.size()) + " bytes");
	Check("the writer is not waited for", Since(start) < 8, std::to_string(Since(start)));
	Check("nor read to its end", run.output.size() < 4000000, std::to_string(run.output.size()));
}

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

static bool Contains(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

static const char *const AZ = "az account get-access-token --query accessToken 2>&1";

static bool Exists(const std::string &path) {
	return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static void WriteScript(const std::string &path, const std::string &text) {
	std::ofstream file(path, std::ios::binary);
	file << "@echo off\r\n" << text;
	file.close();
	Check("wrote " + path, file.good());
}

static void TestAz() {
	char buffer[MAX_PATH + 1];
	Check("the temporary directory", GetTempPathA(sizeof(buffer), buffer) > 0);
	const std::string root = std::string(buffer) + "mssql_az_" + std::to_string(GetCurrentProcessId());
	const std::string here = root + "\\working";
	const std::string installed = root + "\\Azure CLI (x64)\\wbin";
	Check("directories", CreateDirectoryA(root.c_str(), nullptr) && CreateDirectoryA(here.c_str(), nullptr) &&
							 CreateDirectoryA((root + "\\Azure CLI (x64)").c_str(), nullptr) &&
							 CreateDirectoryA(installed.c_str(), nullptr));
	const std::string marker = root + "\\marker.txt";
	WriteScript(here + "\\az.cmd", "echo ran> \"" + marker + "\"\r\necho planted\r\n");
	WriteScript(installed + "\\az.cmd",
				"echo installed %*\r\necho its error 1>&2\r\necho in %CD%\r\nset /p answer=\r\nexit /b 3\r\n");
	Check("the working directory", SetCurrentDirectoryA(here.c_str()) != 0);
	const std::string path = std::getenv("PATH");

	// The test can fail: a shell started here, as _popen starts one, runs the planted script.
	_putenv_s("PATH", (installed + ";" + path).c_str());
	if (std::getenv("NoDefaultCurrentDirectoryInExePath")) {
		std::cout << "SKIPPED: _popen's az.cmd (NoDefaultCurrentDirectoryInExePath is set)" << std::endl;
	} else {
		FILE *pipe = _popen("az", "r");
		Check("_popen", pipe != nullptr);
		if (pipe) {
			_pclose(pipe);
		}
		Check("_popen runs the planted az.cmd", Exists(marker));
	}
	DeleteFileA(marker.c_str());
	Check("the marker is gone", !Exists(marker));

	// The one on PATH runs, is given the arguments, and its code and stderr come back; a question gets no answer.
	Run run = RunCommand(AZ);
	Check("az on PATH", run.started && run.exit_code == 3, run.Text());
	Check("its output",
		  Contains(run.output, "installed account get-access-token --query accessToken") &&
			  Contains(run.output, "its error"),
		  run.output);
	Check("az is not missing", !AzureCliIsMissing(ProcessCommandRunner(), 1));
	Check("the planted az.cmd did not run", !Exists(marker) && !Contains(run.output, "planted"), run.output);
	wchar_t system_directory[MAX_PATH + 1];
	GetSystemDirectoryW(system_directory, MAX_PATH);
	std::string expected;
	for (const wchar_t *c = system_directory; *c; c++) {
		expected += static_cast<char>(*c);
	}
	const size_t in = run.output.find("in ");
	Check("it runs in the system directory",
		  in != std::string::npos &&
			  _stricmp(run.output.substr(in + 3, run.output.find('\n', in) - in - 3).c_str(), expected.c_str()) == 0,
		  run.output);
	Check("lines end in \\n", !Contains(run.output, "\r\n"));

	// The real az.cmd ends in a block with no `exit /b`: the code of its last command is the one that comes back.
	WriteScript(installed + "\\az.cmd", "IF EXIST \"%~f0\" (\r\n  cmd /c exit 1\r\n) ELSE (\r\n  echo none\r\n)\r\n");
	run = RunCommand(AZ);
	Check("a script that runs off its end", run.started && run.exit_code == 1 && run.output.empty(), run.Text());

	// None on PATH: the planted one is not taken, and the answer does not depend on cmd.exe's text.
	_putenv_s("PATH", (expected + ";" + root).c_str());
	run = RunCommand(AZ);
	Check("no az on PATH", run.started && (run.exit_code == 1 || run.exit_code == 9009) && !run.output.empty(),
		  run.Text());
	Check("the planted az.cmd did not run either", !Exists(marker));
	Check("az is missing", AzureCliIsMissing(ProcessCommandRunner(), run.exit_code));
	Check("both codes of cmd.exe",
		  AzureCliIsMissing(ProcessCommandRunner(), 1) && AzureCliIsMissing(ProcessCommandRunner(), 9009));
	Check("another code is az's own", !AzureCliIsMissing(ProcessCommandRunner(), 3));
	Check("no where.exe either: not known",
		  !AzureCliIsMissing(
			  [](const std::string &, const std::function<bool()> &, std::string &output, int &code) {
				  output = "'where' is not recognized";
				  code = 1;
				  return true;
			  },
			  1));
	_putenv_s("PATH", path.c_str());

	SetCurrentDirectoryA(buffer);
	DeleteFileA((here + "\\az.cmd").c_str());
	DeleteFileA((installed + "\\az.cmd").c_str());
	RemoveDirectoryA(installed.c_str());
	RemoveDirectoryA((root + "\\Azure CLI (x64)").c_str());
	RemoveDirectoryA(here.c_str());
	RemoveDirectoryA(root.c_str());
}

static void TestRunner() {
	Run run = RunCommand("echo out");
	Check("echo", run.started && run.exit_code == 0 && run.output == "out\n", run.Text());
	run = RunCommand("exit 3");
	Check("an exit code", run.started && run.exit_code == 3 && run.output.empty(), run.Text());
	run = RunCommand("exit -1");
	Check("exit(-1) is a failure, not an unknown end", run.started && run.exit_code == 255, run.Text());
	run = RunCommand("exit -2");
	Check("exit(-2) is a failure, not the limit", run.started && run.exit_code == 255, run.Text());
	run = RunCommand("echo \"a b\" & echo hidden 1>&2");
	Check("quotes are kept, stderr is not read", run.exit_code == 0 && run.output == "\"a b\" \n", run.Text());
	run = RunCommand("for /l %i in (1,1,5000) do @echo 0123456789");
	Check("an output longer than the pipe", run.output.size() == 5000 * 11, std::to_string(run.output.size()));

	// One child does not hold another's pipe open: short commands end while long ones, started beside them, run.
	std::vector<std::thread> others;
	std::vector<Run> slow(6);
	for (auto &one : slow) {
		others.emplace_back([&one]() { one = RunCommand("ping -n 11 127.0.0.1 >nul & echo slow"); });
	}
	const auto start = std::chrono::steady_clock::now();
	for (int i = 0; i < 12; i++) {
		run = RunCommand("echo quick");
		Check("a command beside others", run.output == "quick\n", run.Text());
	}
	Check("it did not wait for them", std::chrono::steady_clock::now() - start < std::chrono::seconds(8));
	for (size_t i = 0; i < slow.size(); i++) {
		others[i].join();
		Check("a long one", slow[i].output == "slow\n", slow[i].Text());
	}
}

static void TestStoppingHere() {
	char buffer[MAX_PATH + 1];
	GetTempPathA(sizeof(buffer), buffer);
	const std::string marker = std::string(buffer) + "mssql_az_stop_" + std::to_string(GetCurrentProcessId());
	const std::string script = marker + ".cmd";
	WriteScript(script, "ping -n 4 127.0.0.1 >nul\r\necho ran> \"" + marker + "\"\r\nping -n 20 127.0.0.1 >nul\r\n");
	TestStopping("echo first& cmd /c \"" + script + "\"", [marker]() { return Exists(marker); });
	DeleteFileA(script.c_str());
	DeleteFileA(marker.c_str());
}

int main() {
	TestRunner();
	TestStoppingHere();
	TestLeftRunning("echo out& start /b cmd /c \"ping -n 21 127.0.0.1 >nul\"");
	TestLeftWriting("echo out& start /b cmd /c \"for /l %i in (1,1,500000) do @echo 0123456789\"& exit 7");
	TestAz();
	std::cout << (g_failures ? "FAILED" : "All tests passed") << std::endl;
	return g_failures ? 1 : 0;
}

#else

#include <fcntl.h>
#include <signal.h>
#include <sys/time.h>
#include <unistd.h>
#include <csignal>

int main() {
	Run run = RunCommand("echo out");
	Check("echo", run.started && run.exit_code == 0 && run.output == "out\n", run.Text());
	run = RunCommand("exit 3");
	Check("an exit code, not a wait status", run.exit_code == 3, run.Text());
	run = RunCommand("mssql_no_such_command_096 2>&1");
	Check("no such command", run.started && run.exit_code == 127, run.Text());
	run = RunCommand("kill -9 $$");
	Check("a signal", run.exit_code == 128 + 9, run.Text());

	// a host that ignores SIGCHLD: the output is whole, the status is not known
	auto previous = std::signal(SIGCHLD, SIG_IGN);
	run = RunCommand("echo out");
	std::signal(SIGCHLD, previous);
	Check("SIGCHLD ignored", run.exit_code == EXIT_CODE_UNKNOWN && run.output == "out\n", run.Text());

	// a signal that interrupts the read loses nothing of the output
	struct sigaction on_alarm = {}, before = {};
	on_alarm.sa_handler = [](int) {};  // no SA_RESTART: the read returns EINTR
	sigaction(SIGALRM, &on_alarm, &before);
	struct itimerval timer = {};
	timer.it_value.tv_usec = 100000;
	setitimer(ITIMER_REAL, &timer, nullptr);
	run = RunCommand("printf AAAA; sleep 0.4; printf BBBB");
	sigaction(SIGALRM, &before, nullptr);
	Check("an interrupted read", run.exit_code == 0 && run.output == "AAAABBBB", run.Text());

	// a question gets no answer, and a host without a stdin and a stdout loses nothing
	run = RunCommand("cat; echo asked");
	Check("stdin is empty", run.exit_code == 0 && run.output == "asked\n", run.Text());
	const int kept_in = dup(STDIN_FILENO);
	const int kept_out = dup(STDOUT_FILENO);
	close(STDIN_FILENO);
	close(STDOUT_FILENO);
	run = RunCommand("echo out");
	dup2(kept_in, STDIN_FILENO);
	dup2(kept_out, STDOUT_FILENO);
	close(kept_in);
	close(kept_out);
	Check("no stdin and no stdout", run.exit_code == 0 && run.output == "out\n", run.Text());

	const std::string marker = "/tmp/mssql_az_stop_" + std::to_string(getpid());
	TestStopping("echo first; (sleep 3; echo ran >" + marker + "; sleep 20) & sleep 20",
				 [marker]() { return access(marker.c_str(), F_OK) == 0; });
	// one that does not listen is killed a second later
	const auto start = std::chrono::steady_clock::now();
	run.started = ProcessCommandRunner(std::chrono::milliseconds(200))("trap '' TERM; sleep 20; sleep 20", nullptr,
																	   run.output, run.exit_code);
	Check("SIGTERM ignored", run.exit_code == EXIT_CODE_TIMED_OUT && Since(start) < 10, run.Text());
	// one that closes its output and goes on is stopped as well
	run.started = ProcessCommandRunner(std::chrono::milliseconds(200))("exec >&- 2>&-; sleep 20", nullptr, run.output,
																	   run.exit_code);
	Check("its output closed", run.exit_code == EXIT_CODE_TIMED_OUT, run.Text());
	// and has its second to put its files in order, whatever the host does with its own signals
	const std::string saving =
		"trap 'sleep 0.3; echo saved >" + marker + "; exit' TERM; exec >&- 2>&-; while :; do sleep 0.05; done";
	const auto saves = [&](const std::string &what) {
		unlink(marker.c_str());
		run.started = ProcessCommandRunner(std::chrono::milliseconds(500))(saving, nullptr, run.output, run.exit_code);
		Check(what, run.exit_code == EXIT_CODE_TIMED_OUT && access(marker.c_str(), F_OK) == 0, run.Text());
		unlink(marker.c_str());
	};
	saves("time to end by itself");
	previous = std::signal(SIGTERM, SIG_IGN);
	saves("the host ignores SIGTERM");
	std::signal(SIGTERM, previous);
	previous = std::signal(SIGCHLD, SIG_IGN);
	saves("the host ignores SIGCHLD");
	std::signal(SIGCHLD, previous);
	sigset_t blocked;
	sigset_t mask;
	sigemptyset(&blocked);
	sigaddset(&blocked, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &blocked, &mask);
	saves("the host blocks SIGTERM");
	pthread_sigmask(SIG_SETMASK, &mask, nullptr);

	TestLeftRunning("sleep 20 2>/dev/null & echo out");
	TestLeftWriting("echo out; yes 2>/dev/null & exit 7");
	// a little at a time: for some 12 s, were it waited for
	TestLeftWriting(
		"echo out; (i=0; while [ $i -lt 2000 ]; do echo x; sleep 0.005; i=$((i+1)); done) 2>/dev/null & exit 7");

	Check("a missing az is told by 127", !AzureCliIsMissing(ProcessCommandRunner(), 1));
	std::cout << (g_failures ? "FAILED" : "All tests passed") << std::endl;
	return g_failures ? 1 : 0;
}

#endif
