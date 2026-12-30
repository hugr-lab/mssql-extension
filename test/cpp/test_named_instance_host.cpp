// test/cpp/test_named_instance_host.cpp
// Spec 103 D10: the SQL Server Browser's reply gives MSSQLConnectionInfo a port, not a host.
//
// The reply is one unauthenticated UDP datagram. Its ServerName used to replace the host the user named, and
// with it the name the server's certificate and its Kerberos SPN are checked against. A mock Browser on
// loopback names another host here; test_instance_resolver.cpp has the resolver alone, without DuckDB.
//
// POSIX only, like that test's mock. Build + run: make test-cpp (STANDALONE_TEST_SOURCES).

#include <iostream>

#ifdef _WIN32
int main() {
	std::cout << "test_named_instance_host: skipped on Windows" << std::endl;
	return 0;
}
#else

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cstring>
#include <string>
#include <thread>

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "mssql_extension.hpp"
#include "mssql_storage.hpp"

using namespace duckdb;

namespace {

int g_checks = 0;

#define CHECK(cond)                                                                                             \
	do {                                                                                                        \
		g_checks++;                                                                                             \
		if (!(cond)) {                                                                                          \
			std::cerr << "ASSERT FAILED: " << #cond << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; \
			std::exit(1);                                                                                       \
		}                                                                                                       \
	} while (0)

// Answers one query, on a free port of the address `host` resolves to first (`localhost` may be ::1).
class OneReplyBrowser {
public:
	OneReplyBrowser(const std::string &host, const std::string &body) {
		reply_.push_back('\x05');
		reply_.push_back(static_cast<char>(body.size() & 0xFF));
		reply_.push_back(static_cast<char>(body.size() >> 8));
		reply_ += body;
		addrinfo hints = {};
		hints.ai_family = AF_UNSPEC;
		hints.ai_socktype = SOCK_DGRAM;
		addrinfo *found = nullptr;
		CHECK(::getaddrinfo(host.c_str(), "0", &hints, &found) == 0);
		socket_ = ::socket(found->ai_family, SOCK_DGRAM, 0);
		CHECK(socket_ >= 0);
		CHECK(::bind(socket_, found->ai_addr, found->ai_addrlen) == 0);
		::freeaddrinfo(found);
		sockaddr_storage addr = {};
		socklen_t len = sizeof(addr);
		CHECK(::getsockname(socket_, reinterpret_cast<sockaddr *>(&addr), &len) == 0);
		port_ = ntohs(addr.ss_family == AF_INET6 ? reinterpret_cast<sockaddr_in6 *>(&addr)->sin6_port
												 : reinterpret_cast<sockaddr_in *>(&addr)->sin_port);
		timeval limit = {10, 0};  // no query: the thread ends, and the caller's check fails
		CHECK(::setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0);
		thread_ = std::thread([this] {
			char query[64];
			sockaddr_storage peer = {};
			socklen_t peer_len = sizeof(peer);
			if (::recvfrom(socket_, query, sizeof(query), 0, reinterpret_cast<sockaddr *>(&peer), &peer_len) > 0) {
				::sendto(socket_, reply_.data(), reply_.size(), 0, reinterpret_cast<sockaddr *>(&peer), peer_len);
			}
		});
	}
	~OneReplyBrowser() {
		thread_.join();
		::close(socket_);
	}
	uint16_t Port() const {
		return port_;
	}

private:
	std::string reply_;
	int socket_ = -1;
	uint16_t port_ = 0;
	std::thread thread_;
};

void CheckDialled(ClientContext &context, const std::string &server, const std::string &expected_host) {
	OneReplyBrowser browser(
		expected_host, "ServerName;evil.example.com;InstanceName;SQLEXPRESS;IsClustered;No;Version;15.0;tcp;14330;;");
	auto info = MSSQLConnectionInfo::FromConnectionString("Server=" + server + ";Database=d;User Id=u;Password=p");
	info->ResolveNamedInstance(context, browser.Port());
	CHECK(info->host == expected_host);
	CHECK(info->port == 14330);
	std::cout << "  [ok] " << server << " -> " << info->host << ":" << info->port << std::endl;
}

}  // namespace

int main() {
	std::cout << "test_named_instance_host (spec 103 D10)" << std::endl;
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	Connection con(db);
	con.BeginTransaction();	 // the settings are read through the context

	CheckDialled(*con.context, "127.0.0.1\\SQLEXPRESS", "127.0.0.1");
	// TCP does not know the aliases for this machine; the advertised name used to hide that.
	CheckDialled(*con.context, ".\\SQLEXPRESS", "localhost");
	CheckDialled(*con.context, "(local)\\sqlexpress", "localhost");

	con.Rollback();
	std::cout << "All " << g_checks << " checks passed." << std::endl;
	return 0;
}
#endif
