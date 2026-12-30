//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_arc.hpp
//
// Spec 096 § D4: an Azure Arc-enabled server's challenge. Its agent answers a
// token request with 401 and the path of a file it has just written; the file's
// content on the second request shows that this process may read it. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>
#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! Where the agent writes its keys, and its program, which says that a process that was not given the agent's
//! variables (a login shell's, M8) runs on such a server. "" where the platform does not say.
std::string ArcKeyDirectory();
std::string ArcAgentProgram();

bool FileExists(const std::string &path);

enum class ArcKeyResult {
	Read,
	NotAllowed,	 //! this process's user may not read the key: the ordinary case outside the agent's group
	Refused
};

//! Reads the key `challenge` (a WWW-Authenticate value, `Basic realm=<path>`) names: a regular file of at most 4096
//! bytes, `<name>.key`, directly in `directory`. The path is built from `directory`, never taken from the challenge,
//! and the file is checked on the handle that is read; on Windows no directory above it may be a link either. `error`
//! never holds the key.
ArcKeyResult ReadArcKey(const std::string &challenge, const std::string &directory, std::string &key,
						std::string &error);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
