// test/cpp/test_tls_ca_bundle.cpp
//
// The distribution's CA bundle on Linux (tds/tls/tls_ca_bundle): the first candidate that is a regular, non-empty
// file; nothing when SSL_CERT_FILE / SSL_CERT_DIR is set (the user's choice stands). Spec 096's lab found Azure Linux
// images, which keep neither /etc/ssl/cert.pem nor hashed links, verifying no certificate through OpenSSL's defaults.
//
// Part of STANDALONE_TEST_SOURCES (`make test-cpp`), which CI runs.

#ifdef _WIN32
#include <cstdio>
int main() {
	std::printf("test_tls_ca_bundle: not built on Windows (CI runs the standalone list on POSIX)\n");
	return 0;
}
#else

#include "tds/tls/tls_ca_bundle.hpp"

#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

using duckdb::tds::tls::FindCaBundle;
using duckdb::tds::tls::LinuxCaBundleCandidates;

static int failures = 0;

static void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	failures += ok ? 0 : 1;
}

int main() {
	char tmpl[] = "/tmp/ca_bundle_XXXXXX";
	const std::string dir = mkdtemp(tmpl);
	const std::string empty = dir + "/empty.pem", full = dir + "/full.pem", second = dir + "/second.pem",
					  missing = dir + "/missing.pem", subdir = dir + "/certs", unreadable = dir + "/unreadable.pem",
					  link = dir + "/link.pem", dangling = dir + "/dangling.pem";
	std::ofstream(empty).close();
	std::ofstream(full) << "-----BEGIN CERTIFICATE-----\n";
	std::ofstream(second) << "-----BEGIN CERTIFICATE-----\n";
	mkdir(subdir.c_str(), 0700);
	std::ofstream(unreadable) << "-----BEGIN CERTIFICATE-----\n";
	chmod(unreadable.c_str(), 0000);
	symlink(full.c_str(), link.c_str());
	symlink(missing.c_str(), dangling.c_str());
	unsetenv("SSL_CERT_FILE");
	unsetenv("SSL_CERT_DIR");

	Check(FindCaBundle({missing, subdir, empty, full, second}) == full,
		  "the first regular, non-empty file: a missing path, a directory and an empty file passed over");
	Check(FindCaBundle({missing, empty}).empty(), "none found: nothing");
	Check(FindCaBundle({dangling, link}) == link,
		  "a symlink to a file taken (the RHEL layout), a dangling one passed over");
	if (geteuid() != 0) {
		Check(FindCaBundle({unreadable, second}) == second,
			  "a file this process cannot read passed over (it would fail every token request)");
	}
	setenv("SSL_CERT_FILE", "/somewhere/else.pem", 1);
	Check(FindCaBundle({full}).empty(), "SSL_CERT_FILE set: nothing added (the user's choice stands)");
	unsetenv("SSL_CERT_FILE");
	setenv("SSL_CERT_DIR", "/somewhere/else", 1);
	Check(FindCaBundle({full}).empty(), "SSL_CERT_DIR set: nothing added");
	unsetenv("SSL_CERT_DIR");
	setenv("SSL_CERT_FILE", "", 1);
	Check(FindCaBundle({full}) == full, "SSL_CERT_FILE set empty: as unset");
	unsetenv("SSL_CERT_FILE");

	const auto &candidates = LinuxCaBundleCandidates();
	Check(!candidates.empty() && candidates.front() == "/etc/ssl/certs/ca-certificates.crt" &&
			  candidates.back() == "/etc/ssl/cert.pem",
		  "Go's list, Debian's bundle first, Alpine's last");

	chmod(unreadable.c_str(), 0600);
	std::remove(unreadable.c_str());
	std::remove(link.c_str());
	std::remove(dangling.c_str());
	std::remove(empty.c_str());
	std::remove(full.c_str());
	std::remove(second.c_str());
	rmdir(subdir.c_str());
	rmdir(dir.c_str());
	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("all checks passed")) << std::endl;
	return failures ? 1 : 0;
}

#endif
