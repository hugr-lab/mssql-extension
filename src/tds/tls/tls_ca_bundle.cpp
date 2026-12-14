#include "tds/tls/tls_ca_bundle.hpp"

#include <cstdio>
#include <cstdlib>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace duckdb {
namespace tds {
namespace tls {

const std::vector<std::string> &LinuxCaBundleCandidates() {
	static const std::vector<std::string> candidates = {
		"/etc/ssl/certs/ca-certificates.crt",				  // Debian, Ubuntu, Gentoo, Arch; Azure Linux 3
		"/etc/pki/tls/certs/ca-bundle.crt",					  // Fedora, RHEL 6
		"/etc/ssl/ca-bundle.pem",							  // openSUSE
		"/etc/pki/tls/cacert.pem",							  // OpenELEC
		"/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // CentOS, RHEL 7
		"/etc/ssl/cert.pem",								  // Alpine
	};
	return candidates;
}

static bool Set(const char *name) {
	const char *value = std::getenv(name);
	return value && *value;
}

std::string FindCaBundle(const std::vector<std::string> &candidates) {
	if (Set("SSL_CERT_FILE") || Set("SSL_CERT_DIR")) {
		return std::string();
	}
	for (const auto &path : candidates) {
#ifndef _WIN32
		// A regular file (a symlink to one counts: the RHEL family's layout), not a directory or a FIFO.
		struct stat st;
		if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0) {
			continue;
		}
#endif
		// And one that reads: a file this process may not read would fail every token request (httplib refuses
		// the whole request when its CA file does not load), so the next is taken, as Go does.
		FILE *f = std::fopen(path.c_str(), "rb");
		if (!f) {
			continue;
		}
		const bool reads = std::fgetc(f) != EOF;
		std::fclose(f);
		if (reads) {
			return path;
		}
	}
	return std::string();
}

std::string SystemCaBundle() {
#if defined(__linux__)
	return FindCaBundle(LinuxCaBundleCandidates());
#else
	return std::string();
#endif
}

}  // namespace tls
}  // namespace tds
}  // namespace duckdb
