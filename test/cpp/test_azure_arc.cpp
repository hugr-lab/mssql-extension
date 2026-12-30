// test/cpp/test_azure_arc.cpp
//
// Spec 096 § D4: Azure Arc's key file, where the platform has it and what is refused in its place
// (azure/azure_arc.hpp). The Windows part is built and run by the `windows-sspi-test` job of ci.yml, on every pull
// request; what POSIX refuses is in test_managed_identity.cpp. No agent and no network.

#include <cstdio>
#include <iostream>
#include <string>

#include "azure/azure_arc.hpp"

using namespace duckdb::mssql::azure;

static int g_failures = 0;

static void Check(bool ok, const std::string &what) {
	if (!ok) {
		++g_failures;
		std::cerr << "FAIL: " << what << std::endl;
	}
}

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdlib>

static std::string Utf8(const std::wstring &text) {
	std::string result(text.size() * 3 + 1, '\0');
	const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &result[0],
										 static_cast<int>(result.size()), nullptr, nullptr);
	result.resize(size);
	return result;
}

static bool Has(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

static void Write(const std::wstring &path, const std::string &text) {
	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
	DWORD written = 0;
	Check(file != INVALID_HANDLE_VALUE &&
			  WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
			  written == text.size(),
		  "writes " + Utf8(path));
	CloseHandle(file);
}

static bool RunQuietly(const std::wstring &command) {
	return _wsystem((command + L" >NUL 2>&1").c_str()) == 0;
}

static void TestFolders() {
	const std::string keys = ArcKeyDirectory(), program = ArcAgentProgram();
	Check(keys.size() > 3 && keys[1] == ':' && Has(keys, "\\AzureConnectedMachineAgent\\Tokens"), "keys: " + keys);
	Check(program.size() > 3 && program[1] == ':' && Has(program, "\\AzureConnectedMachineAgent\\himds.exe"),
		  "program: " + program);
	_putenv_s("ProgramData", "\\\\host.invalid\\share");
	_putenv_s("ProgramFiles", "\\\\host.invalid\\share");
	Check(ArcKeyDirectory() == keys && ArcAgentProgram() == program, "the environment does not move them");
}

static void TestKey() {
	wchar_t buffer[MAX_PATH + 1], full[1024];
	Check(GetTempPathW(MAX_PATH + 1, buffer) > 0 && GetLongPathNameW(buffer, full, 1024) > 0, "a temporary directory");
	// a name outside the code page: the path goes to Windows in UTF-16
	const std::wstring root = std::wstring(full) + L"mssql_arc_\x017C\x4E2D_" + std::to_wstring(GetCurrentProcessId());
	const std::wstring tokens = root + L"\\Tokens", junction = root + L"\\Linked";
	Check(CreateDirectoryW(root.c_str(), nullptr) && CreateDirectoryW(tokens.c_str(), nullptr), "directories");
	const std::string directory = Utf8(tokens);
	std::string key, error;
	const auto read = [&](const std::string &path, const std::string &where) {
		error.clear();
		return ReadArcKey("Basic realm=" + path, where, key, error);
	};

	Write(tokens + L"\\a-1.key", "secret\r\n");
	Check(FileExists(directory + "\\a-1.key") && !FileExists(directory + "\\b.key"), "FileExists");
	Check(read(directory + "\\a-1.key", directory) == ArcKeyResult::Read && key == "secret", "the key: " + error);
	Check(read(directory + "/A-1.key", directory) == ArcKeyResult::Read, "another case and slash: " + error);

	for (const char *name : {"\\..\\a-1.key", "\\a-1.key:s.key", "\\a.txt", "\\sub\\a.key"}) {
		Check(read(directory + name, directory) == ArcKeyResult::Refused && Has(error, "not a .key file directly in"),
			  std::string("not the agent's: ") + name + ": " + error);
	}
	for (const char *name : {"\\CON.key", "\\NUL.key", "\\COM1.key", "\\none.key"}) {
		Check(read(directory + name, directory) == ArcKeyResult::Refused && key.empty() &&
				  Has(error, "cannot be read (system error 2)"),
			  std::string("a device's name is a file's: ") + name + ": " + error);
	}

	Write(tokens + L"\\large.key", std::string(4097, 'k'));
	Check(read(directory + "\\large.key", directory) == ArcKeyResult::Refused && Has(error, "larger than 4096"),
		  "too large: " + error);

	Check(RunQuietly(L"mklink /J \"" + junction + L"\" \"" + tokens + L"\""), "a junction");
	Check(read(Utf8(junction) + "\\a-1.key", Utf8(junction)) == ArcKeyResult::Refused && key.empty() &&
			  Has(error, "reached through a link"),
		  "a junction in the directory's place: " + error);

	Check(RunQuietly(L"icacls \"" + tokens + L"\\a-1.key\" /deny *S-1-1-0:(R)"), "closes the file");
	Check(read(directory + "\\a-1.key", directory) == ArcKeyResult::NotAllowed && key.empty() &&
			  Has(error, "Hybrid Agent Extension Applications"),
		  "closed to this user: " + error);

	RemoveDirectoryW(junction.c_str());
	DeleteFileW((tokens + L"\\a-1.key").c_str());
	DeleteFileW((tokens + L"\\large.key").c_str());
	RemoveDirectoryW(tokens.c_str());
	RemoveDirectoryW(root.c_str());
}

#else

static void TestFolders() {
	Check(ArcKeyDirectory() == "/var/opt/azcmagent/tokens" && ArcAgentProgram() == "/opt/azcmagent/bin/himds",
		  "where the agent is (measured/M8.md)");
}

static void TestKey() {}

#endif

int main() {
	TestFolders();
	TestKey();
	if (g_failures) {
		std::cerr << g_failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "ALL AZURE ARC TESTS PASSED" << std::endl;
	return 0;
}
