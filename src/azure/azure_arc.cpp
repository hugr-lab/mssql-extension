//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_arc.cpp
//===----------------------------------------------------------------------===//

#include "azure/azure_arc.hpp"
#include "azure/azure_url.hpp"

#include <cerrno>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <shlobj.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace duckdb {
namespace mssql {
namespace azure {

static constexpr size_t ARC_KEY_MAX_BYTES = 4096;

#ifdef _WIN32
static std::string Utf8(const wchar_t *text) {
	const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
	std::string result(size > 0 ? size : 1, '\0');
	WideCharToMultiByte(CP_UTF8, 0, text, -1, &result[0], size, nullptr, nullptr);
	result.resize(result.size() - 1);
	return result;
}

//! The path as Windows takes it without reading anything into it: no device name (CON.key), no share.
static std::wstring Wide(const std::string &path) {
	const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
	std::wstring result(size > 0 ? size : 1, L'\0');
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, &result[0], size);
	result.resize(result.size() - 1);
	return L"\\\\?\\" + result;
}

//! Asked of Windows, not of ProgramData and ProgramFiles: whoever sets those could name a share, and opening a file
//! there signs in to it.
static std::string Under(const KNOWNFOLDERID &folder, const std::string &path) {
	PWSTR found = nullptr;
	const std::string root = SUCCEEDED(SHGetKnownFolderPath(folder, 0, nullptr, &found)) ? Utf8(found) : std::string();
	CoTaskMemFree(found);
	return root.empty() ? root : root + path;
}

std::string ArcKeyDirectory() {
	return Under(FOLDERID_ProgramData, "\\AzureConnectedMachineAgent\\Tokens");
}

std::string ArcAgentProgram() {
	return Under(FOLDERID_ProgramFiles, "\\AzureConnectedMachineAgent\\himds.exe");
}

bool FileExists(const std::string &path) {
	return !path.empty() && GetFileAttributesW(Wide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

//! Whether the open file is where `path` says: a junction above it leads elsewhere, and ordinary users may make
//! directories in ProgramData.
static bool IsAt(HANDLE file, const std::wstring &path) {
	std::wstring found(path.size() + 2, L'\0');
	const DWORD size = GetFinalPathNameByHandleW(file, &found[0], static_cast<DWORD>(found.size()), 0);
	return size == path.size() && CompareStringOrdinal(found.c_str(), static_cast<int>(size), path.c_str(),
													   static_cast<int>(size), TRUE) == CSTR_EQUAL;
}

//! Up to `limit` bytes of a regular file reached through no link. 0, or the system's error.
static unsigned long ReadRegularFile(const std::string &path, size_t limit, std::string &content, bool &regular) {
	const std::wstring wide = Wide(path);
	HANDLE file = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
							  nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return GetLastError();
	}
	BY_HANDLE_FILE_INFORMATION info;
	regular = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
			  (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
			  IsAt(file, wide);
	unsigned long error = 0;
	content.resize(regular ? limit : 0);
	size_t size = 0;
	while (size < content.size()) {
		DWORD count = 0;
		if (!ReadFile(file, &content[size], static_cast<DWORD>(content.size() - size), &count, nullptr)) {
			error = GetLastError();
			break;
		}
		if (count == 0) {
			break;
		}
		size += count;
	}
	content.resize(size);
	CloseHandle(file);
	return error;
}

static bool IsNotAllowed(unsigned long error) {
	return error == ERROR_ACCESS_DENIED;
}

static const char *WhoMayRead() {
	return "it can be read by an elevated administrator and by members of the group 'Hybrid Agent Extension "
		   "Applications'";
}

//! Windows compares paths without case, and takes either slash.
static char PathCharacter(char c) {
	return c == '/' ? '\\' : (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

static constexpr char SEPARATOR = '\\';
#else
std::string ArcKeyDirectory() {
	return "/var/opt/azcmagent/tokens";
}

std::string ArcAgentProgram() {
	return "/opt/azcmagent/bin/himds";
}

bool FileExists(const std::string &path) {
	struct stat info;
	return !path.empty() && stat(path.c_str(), &info) == 0;
}

//! Up to `limit` bytes of a regular file that is no link. 0, or the system's error.
static int ReadRegularFile(const std::string &path, size_t limit, std::string &content, bool &regular) {
	// O_NONBLOCK: opening a pipe nobody writes to would wait for ever
	const int file = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (file < 0) {
		regular = errno != ELOOP;
		return regular ? errno : 0;
	}
	struct stat info;
	regular = fstat(file, &info) == 0 && S_ISREG(info.st_mode);
	int error = 0;
	content.resize(regular ? limit : 0);
	size_t size = 0;
	while (size < content.size()) {
		const ssize_t count = read(file, &content[size], content.size() - size);
		if (count < 0 && errno == EINTR) {
			continue;
		}
		if (count <= 0) {
			error = count < 0 ? errno : 0;
			break;
		}
		size += static_cast<size_t>(count);
	}
	content.resize(size);
	close(file);
	return error;
}

static bool IsNotAllowed(int error) {
	return error == EACCES;
}

static const char *WhoMayRead() {
	return "it can be read by root and by members of the group 'himds', and a service can be given that group "
		   "(SupplementaryGroups=himds)";
}

static char PathCharacter(char c) {
	return c;
}

static constexpr char SEPARATOR = '/';
#endif

//! `Basic realm=<path>`, the path in quotes or not; "" for anything else.
static std::string Realm(const std::string &challenge) {
	static const std::string PREFIX = "basic realm=";
	if (challenge.size() <= PREFIX.size()) {
		return "";
	}
	for (size_t i = 0; i < PREFIX.size(); i++) {
		const char c = challenge[i];
		if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c) != PREFIX[i]) {
			return "";
		}
	}
	std::string realm = challenge.substr(PREFIX.size());
	if (realm.size() >= 2 && realm[0] == '"' && realm[realm.size() - 1] == '"') {
		realm = realm.substr(1, realm.size() - 2);
	}
	return realm;
}

//! The file's name when `path` is `<directory>/<name>.key`, else "". A name of these characters leads nowhere else:
//! no separator, no Windows stream, and with its extension it is neither "." nor "..".
static std::string KeyName(const std::string &path, const std::string &directory) {
	static const std::string EXTENSION = ".key";
	if (directory.empty() || path.size() <= directory.size() + 1 + EXTENSION.size()) {
		return "";
	}
	for (size_t i = 0; i <= directory.size(); i++) {
		if (PathCharacter(path[i]) != (i == directory.size() ? SEPARATOR : PathCharacter(directory[i]))) {
			return "";
		}
	}
	const std::string name = path.substr(directory.size() + 1);
	if (name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.") !=
			std::string::npos ||
		name.compare(name.size() - EXTENSION.size(), EXTENSION.size(), EXTENSION) != 0) {
		return "";
	}
	return name;
}

ArcKeyResult ReadArcKey(const std::string &challenge, const std::string &directory, std::string &key,
						std::string &error) {
	key.clear();
	const std::string realm = Realm(challenge);
	if (realm.empty()) {
		error = "the agent's 401 names no key file";
		return ArcKeyResult::Refused;
	}
	const std::string name = KeyName(realm, directory);
	if (name.empty()) {
		error = "the agent named '" + ForMessage(realm) + "', which is not a .key file directly in " +
				(directory.empty() ? "the agent's directory (Windows does not say where ProgramData is)"
								   : "'" + directory + "'");
		return ArcKeyResult::Refused;
	}
	const std::string path = directory + SEPARATOR + name;
	const std::string whose = "the agent's key file '" + path + "' ";
	bool regular = true;
	const auto failed = ReadRegularFile(path, ARC_KEY_MAX_BYTES + 1, key, regular);
	if (IsNotAllowed(failed)) {
		key.clear();
		error = whose + "is closed to this process's user: " + WhoMayRead() +
				". Who can read it can sign in as this server";
		return ArcKeyResult::NotAllowed;
	}
	if (!regular) {
		error = whose + "is not a file, or is reached through a link";
	} else if (failed) {
		error = whose + "cannot be read (system error " + std::to_string(failed) + ")";
	} else if (key.size() > ARC_KEY_MAX_BYTES) {
		error = whose + "is larger than 4096 bytes: not a key";
	} else {
		key.resize(key.find_last_not_of(" \t\r\n") + 1);
		if (!key.empty() && IsVisibleAscii(key)) {
			return ArcKeyResult::Read;
		}
		error = whose + "holds no key";
	}
	key.clear();
	return ArcKeyResult::Refused;
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
