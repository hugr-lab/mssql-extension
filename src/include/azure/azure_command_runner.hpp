//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_command_runner.hpp
//
// How the `cli` token source starts `az`. No DuckDB here: the Windows job of
// ci.yml builds it and its test by themselves.
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <functional>
#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! The command ran, and how it ended could not be learnt (the host process
//! ignores SIGCHLD, or collects its children itself): not a failure of the command.
static constexpr int EXIT_CODE_UNKNOWN = -1;
//! It ran longer than the runner's limit and was stopped, with what it had started.
static constexpr int EXIT_CODE_TIMED_OUT = -2;
//! Stopped the same way, because `interrupted` said so.
static constexpr int EXIT_CODE_INTERRUPTED = -3;

//! How long a command may take. `az` answers in a second or so (spec 096, M9); one that hangs would hold its login, and
//! every later one that starts another, for good (§ D1).
static constexpr int COMMAND_LIMIT_SECONDS = 60;

//! Runs a command through the shell, with an empty stdin: its stdout in `output` (stderr too when the
//! command redirects it there), and in `exit_code` the code it exited with (not
//! a wait status; 255 for a Windows process whose code is one of the above), 128 + the signal
//! that ended it, or one of the above. `interrupted` is asked while the command runs, from the calling thread; it may
//! be empty. False when the shell could not be started; a command the shell does not find is started, and exits 127 on
//! POSIX. Once the command has ended, what it left running is not killed, nor waited for past half a second if it holds
//! the output open: that output is then closed. The `cli` source's seam: production runs ProcessCommandRunner.
using CommandRunner = std::function<bool(const std::string &command, const std::function<bool()> &interrupted,
										 std::string &output, int &exit_code)>;

//! POSIX: /bin/sh, in a process group of its own, so that what it started is stopped with it. A Ctrl-C at the terminal
//! does not reach that group: `interrupted` does. Nor does a hang-up, or a signal to the host's own group: a command
//! still running when the host dies goes on with no limit. Windows: the system directory's cmd.exe by its full path,
//! started IN that directory (spec 103 D12), in a job. cmd.exe looks for a command in the current directory before
//! PATH, so in the process's own one an `az.cmd` lying there ran.
CommandRunner ProcessCommandRunner(std::chrono::milliseconds limit = std::chrono::seconds(COMMAND_LIMIT_SECONDS));

//! Whether an `az` command that exited with `exit_code` failed because there is no Azure CLI. Windows only: cmd.exe
//! exits 1 or 9009 for a command it does not find, with a text in the system's language, and az exits 1 for errors of
//! its own too, so where.exe is asked. False when that cannot be told, and on POSIX, whose shell exits 127.
bool AzureCliIsMissing(const CommandRunner &run_command, int exit_code,
					   const std::function<bool()> &interrupted = nullptr);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
