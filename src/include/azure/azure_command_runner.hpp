//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_command_runner.hpp
//
// How the `cli` token source starts `az`. No DuckDB here: the Windows job of
// ci.yml builds it and its test by themselves.
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>
#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! The command ran, and how it ended could not be learnt (the host process
//! ignores SIGCHLD, or collects its children itself): not a failure of the command.
static constexpr int EXIT_CODE_UNKNOWN = -1;

//! Runs a command through the shell: its stdout in `output` (stderr too when the
//! command redirects it there), and in `exit_code` the code it exited with (not
//! a wait status; 255 for a Windows process that exits -1), 128 + the signal
//! that ended it, or EXIT_CODE_UNKNOWN. False when the shell could not be
//! started; a command the shell does not find is started, and exits 127 on
//! POSIX. The `cli` source's seam: production runs ProcessCommandRunner.
using CommandRunner = std::function<bool(const std::string &command, std::string &output, int &exit_code)>;

//! POSIX: popen. Windows: the system directory's cmd.exe by its full path, started
//! IN that directory (spec 103 D12). cmd.exe looks for a command in the current
//! directory before PATH, so in the process's own one an `az.cmd` lying there ran.
CommandRunner ProcessCommandRunner();

//! Whether an `az` command that exited with `exit_code` failed because there is no Azure CLI. Windows only: cmd.exe
//! exits 1 or 9009 for a command it does not find, with a text in the system's language, and az exits 1 for errors of
//! its own too, so where.exe is asked. False when that cannot be told, and on POSIX, whose shell exits 127.
bool AzureCliIsMissing(const CommandRunner &run_command, int exit_code);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
