#include "tds/tds_socket.hpp"

#include "tds/tds_tls_handshake_transport.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#ifdef _WIN32
// NOMINMAX must be defined before including winsock2.h (which includes windows.h)
// to prevent min/max macros that conflict with std::min/std::max
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
// After winsock2.h, which defines the types it uses -- its own block, so the
// formatter's include sorting cannot move it first (it did: MinGW then knew no
// u_long, MSVC no SOCKET_DEFAULT2_QM_POLICY).
#include <mstcpip.h>  // SIO_KEEPALIVE_VALS
#pragma comment(lib, "ws2_32.lib")
#define CLOSE_SOCKET closesocket
#define SOCKET_ERROR_CODE WSAGetLastError()
#define poll WSAPoll
typedef int socklen_t;
// Windows socket functions use char* instead of void*
#define SOCK_OPT_CAST(x) reinterpret_cast<char *>(x)
#define SOCK_OPT_CONST_CAST(x) reinterpret_cast<const char *>(x)
#define SOCK_BUF_CAST(x) reinterpret_cast<char *>(x)
#define SOCK_BUF_CONST_CAST(x) reinterpret_cast<const char *>(x)
// MSG_NOSIGNAL prevents SIGPIPE on Linux; Windows doesn't have SIGPIPE
#define MSG_NOSIGNAL 0

// One-time Winsock initialization (required before any socket API call on Windows)
static std::once_flag winsock_init_flag;
static bool winsock_initialized = false;

static void InitializeWinsock() {
	WSADATA wsaData;
	int result = WSAStartup(MAKEWORD(2, 2), &wsaData);
	if (result == 0) {
		winsock_initialized = true;
		atexit([]() { WSACleanup(); });
	}
}
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#define CLOSE_SOCKET close
#define SOCKET_ERROR_CODE errno
// POSIX socket functions use void* - no cast needed
#define SOCK_OPT_CAST(x) (x)
#define SOCK_OPT_CONST_CAST(x) (x)
#define SOCK_BUF_CAST(x) (x)
#define SOCK_BUF_CONST_CAST(x) (x)

// MSG_NOSIGNAL prevents SIGPIPE on Linux; macOS uses SO_NOSIGPIPE instead
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

// Debug logging
static int GetMssqlDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_SOCKET_DEBUG_LOG(lvl, fmt, ...)                           \
	do {                                                                \
		if (GetMssqlDebugLevel() >= lvl)                                \
			fprintf(stderr, "[MSSQL SOCKET] " fmt "\n", ##__VA_ARGS__); \
	} while (0)

namespace duckdb {
namespace tds {

TdsSocket::TdsSocket() : fd_(-1), port_(0), connected_(false) {}

TdsSocket::~TdsSocket() noexcept {
	try {
		Close();
	} catch (const std::exception &e) {
		// PR #118 review M1: debug-gated stderr surfaces the swallow.
		MSSQL_SOCKET_DEBUG_LOG(1, "~TdsSocket: swallowed exception during Close: %s", e.what());
	} catch (...) {
		MSSQL_SOCKET_DEBUG_LOG(1, "~TdsSocket: swallowed unknown exception during Close");
	}
}

TdsSocket::TdsSocket(TdsSocket &&other) noexcept
	: fd_(other.fd_),
	  host_(std::move(other.host_)),
	  port_(other.port_),
	  connected_(other.connected_),
	  last_error_(std::move(other.last_error_)),
	  handshake_failure_worded_(other.handshake_failure_worded_),
	  tls_context_(std::move(other.tls_context_)),
	  memory_(std::move(other.memory_)),
	  receive_buffer_(std::move(other.receive_buffer_)),
	  receive_len_(other.receive_len_),
	  receive_pos_(other.receive_pos_),
	  recv_read_size_(other.recv_read_size_) {
	other.fd_ = -1;
	other.connected_ = false;
	other.receive_len_ = 0;
	other.receive_pos_ = 0;
}

TdsSocket &TdsSocket::operator=(TdsSocket &&other) noexcept {
	if (this != &other) {
		Close();
		fd_ = other.fd_;
		host_ = std::move(other.host_);
		port_ = other.port_;
		connected_ = other.connected_;
		last_error_ = std::move(other.last_error_);
		handshake_failure_worded_ = other.handshake_failure_worded_;
		tls_context_ = std::move(other.tls_context_);
		receive_buffer_ = std::move(other.receive_buffer_);	 // the old one freed by its own memory_
		memory_ = std::move(other.memory_);
		receive_len_ = other.receive_len_;
		receive_pos_ = other.receive_pos_;
		recv_read_size_ = other.recv_read_size_;
		other.fd_ = -1;
		other.connected_ = false;
		other.receive_len_ = 0;
		other.receive_pos_ = 0;
	}
	return *this;
}

//! connect() on a non-blocking socket answered that the connection is under way.
static bool ConnectInProgress(int error) {
#ifdef _WIN32
	return error == WSAEWOULDBLOCK;
#else
	return error == EINPROGRESS || error == EWOULDBLOCK;
#endif
}

//! A socket error's text. On Windows strerror() knows no Winsock code ("Unknown error" for every one), so
//! the codes a dial ends on are named as POSIX names them -- the words MSSQLTranslateConnectionError
//! classifies (review of #610).
static std::string SocketErrorText(int error) {
#ifdef _WIN32
	static const struct {
		int code;
		const char *text;
	} NAMES[] = {{WSAECONNREFUSED, "Connection refused"},
				 {WSAETIMEDOUT, "Connection timed out"},
				 {WSAEHOSTUNREACH, "No route to host"},
				 {WSAENETUNREACH, "Network is unreachable"},
				 {WSAEHOSTDOWN, "Host is down"},
				 {WSAEADDRNOTAVAIL, "Cannot assign requested address"},
				 {WSAEAFNOSUPPORT, "Address family not supported by protocol"},
				 {WSAECONNRESET, "Connection reset by peer"},
				 {WSAECONNABORTED, "Software caused connection abort"},
				 {WSAEINTR, "Interrupted system call"}};
	for (const auto &name : NAMES) {
		if (name.code == error) {
			return name.text;
		}
	}
	return "socket error " + std::to_string(error);
#else
	return strerror(error);
#endif
}

//! The error of the socket call that just failed is read through SOCKET_ERROR_CODE, never errno: Winsock
//! does not set errno, so on Windows errno is whatever an earlier C call left -- a real socket error worded
//! by it, and one left at EINTR / EAGAIN retried forever.
//!
//! A signal cut the call short: no answer of the socket's, the call is made again.
static bool IsInterruptedCall(int error) {
#ifdef _WIN32
	return error == WSAEINTR;
#else
	return error == EINTR;
#endif
}

//! A non-blocking socket has nothing to give or take right now.
static bool WouldBlock(int error) {
#ifdef _WIN32
	return error == WSAEWOULDBLOCK;
#else
	return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

//! poll() on one descriptor for up to `timeout_ms` (negative: no limit); poll()'s own answer. A signal ends
//! poll() early (EINTR, whatever SA_RESTART says); that is not the wait's answer -- it read as a timeout,
//! or as an error, before the time was up -- so the wait goes on for what is left of it.
static int PollOne(struct pollfd &pfd, int timeout_ms) {
	const auto start = std::chrono::steady_clock::now();
	int wait_ms = timeout_ms;
	while (true) {
		pfd.revents = 0;
		const int ret = poll(&pfd, 1, wait_ms);
		if (ret >= 0 || !IsInterruptedCall(SOCKET_ERROR_CODE)) {
			return ret;
		}
		if (timeout_ms < 0) {
			continue;
		}
		const auto elapsed =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		if (elapsed >= timeout_ms) {
			return 0;
		}
		wait_ms = static_cast<int>(timeout_ms - elapsed);
	}
}

//! A dial that failed before reaching the network: this host has no route or address of that family
//! (an AAAA address on a host without IPv6, say). On a name of several addresses it says nothing about
//! the server, so it must not replace what an address actually tried reported (review of #610).
static bool IsLocalDialFailure(int error) {
#ifdef _WIN32
	return error == WSAENETUNREACH || error == WSAEADDRNOTAVAIL || error == WSAEAFNOSUPPORT;
#else
	return error == ENETUNREACH || error == EADDRNOTAVAIL || error == EAFNOSUPPORT;
#endif
}

void TdsSocket::NoteDialError(int error) {
	if (IsLocalDialFailure(error) && !last_error_.empty()) {
		return;
	}
	last_error_ = "Connection failed: " + SocketErrorText(error);
}

static const char *AddressFamilyName(int family) {
	if (family == AF_INET) {
		return "IPv4";
	}
	return family == AF_INET6 ? "IPv6" : "other";
}

bool TdsSocket::AwaitConnect(int addr_index, int timeout_seconds) {
	MSSQL_SOCKET_DEBUG_LOG(2, "Connect: waiting for connection (timeout=%ds)...", timeout_seconds);
	// Wait for connection with timeout. The wait ends on a socket error too -- a refused port is one -- so
	// whether it timed out is asked of the socket, not of the wait: SO_ERROR is 0 when nothing came back in
	// time. (Every failed wait used to be worded "Connection timed out", and a refusal reached the user as
	// advice about firewalls.)
	//
	// WaitForReady words its own outcome into last_error_ ("Socket error during poll"). That is not a dial's
	// reason, and left there it passed for one: NoteDialError keeps an earlier address's reason over a local
	// failure, found the wait's words, and kept those -- neither the earlier reason nor this one. So the
	// reason from before the wait is put back before this address's is decided.
	const std::string earlier = last_error_;
	const bool ready = WaitForReady(true, timeout_seconds * 1000);
	last_error_ = earlier;
	int error = 0;
	socklen_t len = sizeof(error);
	const bool known = getsockopt(fd_, SOL_SOCKET, SO_ERROR, SOCK_OPT_CAST(&error), &len) == 0;
	if (ready && known && error == 0) {
		MSSQL_SOCKET_DEBUG_LOG(1, "Connect: connected to address %d after wait", addr_index);
		return true;
	}
	if (!ready && (!known || error == 0)) {
		last_error_ = "Connection timed out";
		MSSQL_SOCKET_DEBUG_LOG(1, "Connect: timed out on address %d", addr_index);
		return false;
	}
	NoteDialError(error);
	MSSQL_SOCKET_DEBUG_LOG(1, "Connect: getsockopt SO_ERROR=%d for address %d: %s", error, addr_index,
						   last_error_.c_str());
	return false;
}

bool TdsSocket::ConnectAddress(const struct addrinfo &address, int addr_index, int timeout_seconds) {
	MSSQL_SOCKET_DEBUG_LOG(2, "Connect: trying address %d (%s)", addr_index, AddressFamilyName(address.ai_family));

	fd_ = socket(address.ai_family, address.ai_socktype, address.ai_protocol);
	if (fd_ == -1) {
		MSSQL_SOCKET_DEBUG_LOG(2, "Connect: socket() failed for address %d (error=%d)", addr_index, SOCKET_ERROR_CODE);
		return false;
	}

	// Set non-blocking for timeout support
	bool connected = false;
	if (!SetNonBlocking(true)) {
		MSSQL_SOCKET_DEBUG_LOG(2, "Connect: SetNonBlocking failed for address %d", addr_index);
	} else if (connect(fd_, address.ai_addr, address.ai_addrlen) == 0) {
		// Connected immediately
		MSSQL_SOCKET_DEBUG_LOG(1, "Connect: connected immediately to address %d", addr_index);
		connected = true;
	} else {
		const int connect_error = SOCKET_ERROR_CODE;
		MSSQL_SOCKET_DEBUG_LOG(2, "Connect: connect() failed, error code=%d", connect_error);
		if (ConnectInProgress(connect_error)) {
			connected = AwaitConnect(addr_index, timeout_seconds);
		} else {
			// Refused at once (no wait): the same wording as a refusal that arrives after it.
			NoteDialError(connect_error);
			MSSQL_SOCKET_DEBUG_LOG(1, "Connect: connect failed on address %d with error %d", addr_index, connect_error);
		}
	}
	if (!connected) {
		CLOSE_SOCKET(fd_);
		fd_ = -1;
	}
	return connected;
}

void TdsSocket::ConfigureConnectedSocket() {
	// Set TCP_NODELAY for low latency
	int flag = 1;
	setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, SOCK_OPT_CONST_CAST(&flag), sizeof(flag));

	// TCP keepalive (spec 080 PR 3d): a statement may wait as long as it takes
	// for its answer (a pushed INSERT ... SELECT has no deadline), so a peer
	// that is gone -- a dropped network, a restarted server -- must end the
	// wait with an error rather than leave it hanging. Probes after 30 s idle,
	// every 10 s, 6 unanswered: about 90 s to notice. Also keeps an idle pooled
	// connection alive through a NAT / load balancer idle timeout. Best effort:
	// a platform refusing an option keeps its defaults.
	setsockopt(fd_, SOL_SOCKET, SO_KEEPALIVE, SOCK_OPT_CONST_CAST(&flag), sizeof(flag));
	{
#ifdef _WIN32
		struct tcp_keepalive keepalive_values;
		keepalive_values.onoff = 1;
		keepalive_values.keepalivetime = 30000;		 // ms
		keepalive_values.keepaliveinterval = 10000;	 // ms; Windows sends 10 probes
		DWORD returned = 0;
		WSAIoctl(fd_, SIO_KEEPALIVE_VALS, &keepalive_values, sizeof(keepalive_values), nullptr, 0, &returned, nullptr,
				 nullptr);
#else
		int idle = 30;
		int interval = 10;
		int count = 6;
#ifdef __APPLE__
		setsockopt(fd_, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#else
		setsockopt(fd_, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
		setsockopt(fd_, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
		setsockopt(fd_, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#endif
	}

#ifdef __APPLE__
	// On macOS, set SO_NOSIGPIPE to prevent SIGPIPE on write to closed socket
	setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, SOCK_OPT_CONST_CAST(&flag), sizeof(flag));
#endif

	// Set back to blocking mode for simpler I/O
	SetNonBlocking(false);
}

bool TdsSocket::Connect(const std::string &host, uint16_t port, int timeout_seconds) {
	MSSQL_SOCKET_DEBUG_LOG(1, "Connect: connecting to %s:%d (timeout=%ds)", host.c_str(), port, timeout_seconds);

	if (connected_) {
		Close();
	}

	host_ = host;
	port_ = port;
	last_error_.clear();

#ifdef _WIN32
	MSSQL_SOCKET_DEBUG_LOG(2, "Connect: initializing Winsock");
	std::call_once(winsock_init_flag, InitializeWinsock);
	if (!winsock_initialized) {
		last_error_ = "Failed to initialize Windows socket library (WSAStartup failed)";
		MSSQL_SOCKET_DEBUG_LOG(1, "Connect: WSAStartup failed");
		return false;
	}
	MSSQL_SOCKET_DEBUG_LOG(2, "Connect: Winsock initialized successfully");
#endif

	// Resolve hostname
	struct addrinfo hints, *result, *rp;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;	  // Allow IPv4 or IPv6
	hints.ai_socktype = SOCK_STREAM;  // TCP
	hints.ai_flags = 0;
	hints.ai_protocol = IPPROTO_TCP;

	MSSQL_SOCKET_DEBUG_LOG(2, "Connect: resolving hostname '%s'", host.c_str());
	std::string port_str = std::to_string(port);
	int ret = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &result);
	if (ret != 0) {
		last_error_ = "Failed to resolve hostname: " + std::string(gai_strerror(ret));
		MSSQL_SOCKET_DEBUG_LOG(1, "Connect: DNS resolution failed: %s", last_error_.c_str());
		return false;
	}
	MSSQL_SOCKET_DEBUG_LOG(2, "Connect: hostname resolved successfully");

	// Try each address until we connect
	int addr_index = 0;
	for (rp = result; rp != nullptr && !connected_; rp = rp->ai_next) {
		connected_ = ConnectAddress(*rp, addr_index, timeout_seconds);
		addr_index++;
	}

	freeaddrinfo(result);

	if (!connected_) {
		if (last_error_.empty()) {
			last_error_ = "Failed to connect to " + host + ":" + std::to_string(port);
		}
		MSSQL_SOCKET_DEBUG_LOG(1, "Connect: FAILED - %s", last_error_.c_str());
		return false;
	}

	ConfigureConnectedSocket();
	return true;
}

void TdsSocket::Close() {
	// Close TLS first if enabled
	if (tls_context_) {
		tls_context_->Close();
		tls_context_.reset();
	}

	if (fd_ >= 0) {
		CLOSE_SOCKET(fd_);
		fd_ = -1;
	}
	connected_ = false;
	receive_len_ = 0;
	receive_pos_ = 0;
}

bool TdsSocket::IsConnected() const {
	return connected_ && fd_ >= 0;
}

bool TdsSocket::HasPendingInput() const {
	if (!IsConnected()) {
		return false;
	}
	struct pollfd pfd;
	pfd.fd = fd_;
	pfd.events = POLLIN;
	return PollOne(pfd, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0;
}

//===----------------------------------------------------------------------===//
// TlsHandshakeTransport: the handshake's bytes inside PRELOGIN packets
//===----------------------------------------------------------------------===//

TlsHandshakeTransport::TlsHandshakeTransport(int fd, uint8_t &packet_id) : fd_(fd), packet_id_(packet_id) {}

int TlsHandshakeTransport::Buffer(const uint8_t *data, size_t len) {
	MSSQL_SOCKET_DEBUG_LOG(2, "TLS-TDS Send: buffering %zu bytes (buffer now has %zu)", len, send_buffer_.size() + len);
	send_buffer_.insert(send_buffer_.end(), data, data + len);
	return static_cast<int>(len);
}

bool TlsHandshakeTransport::Flush() {
	if (send_buffer_.empty()) {
		return true;
	}

	MSSQL_SOCKET_DEBUG_LOG(2, "TLS-TDS Flush: sending %zu bytes in PRELOGIN packet (id=%d)", send_buffer_.size(),
						   packet_id_);

	// Build TDS PRELOGIN packet with accumulated TLS data
	std::vector<uint8_t> tds_packet;
	tds_packet.reserve(8 + send_buffer_.size());

	// TDS header (8 bytes)
	tds_packet.push_back(0x12);	 // Type = PRELOGIN
	tds_packet.push_back(0x01);	 // Status = EOM (last packet)
	uint16_t total_len = static_cast<uint16_t>(8 + send_buffer_.size());
	tds_packet.push_back((total_len >> 8) & 0xFF);	// Length high
	tds_packet.push_back(total_len & 0xFF);			// Length low
	tds_packet.push_back(0x00);						// SPID high
	tds_packet.push_back(0x00);						// SPID low
	tds_packet.push_back(packet_id_++);				// Packet ID
	tds_packet.push_back(0x00);						// Window

	// TLS payload
	tds_packet.insert(tds_packet.end(), send_buffer_.begin(), send_buffer_.end());
	send_buffer_.clear();

	// Send the wrapped packet
	size_t total_sent = 0;
	while (total_sent < tds_packet.size()) {
		ssize_t sent = send(fd_, SOCK_BUF_CONST_CAST(tds_packet.data() + total_sent), tds_packet.size() - total_sent,
							MSG_NOSIGNAL);
		if (sent < 0) {
			const int error = SOCKET_ERROR_CODE;
			if (WouldBlock(error) || IsInterruptedCall(error)) {
				continue;
			}
			MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Flush: socket error %d (%s)", error, SocketErrorText(error).c_str());
			return false;
		}
		total_sent += sent;
	}

	MSSQL_SOCKET_DEBUG_LOG(2, "TLS-TDS Flush: sent %zu bytes total", total_sent);
	return true;
}

size_t TlsHandshakeTransport::TakeBuffered(uint8_t *buf, size_t len) {
	const size_t to_copy = std::min(len, recv_buffer_.size() - recv_pos_);
	std::memcpy(buf, recv_buffer_.data() + recv_pos_, to_copy);
	recv_pos_ += to_copy;
	if (recv_pos_ == recv_buffer_.size()) {
		// Fully drained: reset rather than hold the allocation at an
		// ever-growing offset. Capacity is retained for the next packet.
		recv_buffer_.clear();
		recv_pos_ = 0;
	}
	return to_copy;
}

int TlsHandshakeTransport::ReadSome(uint8_t *to, size_t count, std::chrono::steady_clock::time_point start,
									int timeout_ms, const char *what, const char *closed) {
	while (filled_ < count) {
		// Every read waits first, for what is left of the call's time. The reads used to be plain blocking
		// recv() calls behind ONE wait for the packet's first byte: a server that sent part of a packet and
		// then nothing held the login for as long as it liked, whatever the connection timeout said -- and
		// this is before its certificate is looked at.
		int wait_ms = timeout_ms;
		if (timeout_ms >= 0) {
			const auto elapsed =
				std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
			wait_ms = elapsed >= timeout_ms ? 0 : static_cast<int>(timeout_ms - elapsed);
		}
		struct pollfd pfd;
		pfd.fd = fd_;
		pfd.events = POLLIN;
		const int ready = PollOne(pfd, wait_ms);
		if (ready < 0) {
			const int error = SOCKET_ERROR_CODE;
			MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Recv: poll error %d (%s)", error, SocketErrorText(error).c_str());
			return -1;
		}
		if (ready == 0) {
			return 0;
		}
		ssize_t n = recv(fd_, SOCK_BUF_CAST(to + filled_), count - filled_, 0);
		if (n < 0) {
			const int error = SOCKET_ERROR_CODE;
			if (WouldBlock(error) || IsInterruptedCall(error)) {
				continue;
			}
			MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Recv: %s read error %d (%s)", what, error,
								   SocketErrorText(error).c_str());
			return -1;
		}
		if (n == 0) {
			MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Recv: %s", closed);
			return -1;
		}
		filled_ += static_cast<size_t>(n);
	}
	return 1;
}

int TlsHandshakeTransport::ReadPacket(int timeout_ms) {
	const auto start = std::chrono::steady_clock::now();
	if (!in_payload_) {
		// Read TDS header first (8 bytes)
		const int got = ReadSome(header_, TDS_HEADER_SIZE, start, timeout_ms, "header", "connection closed by server");
		if (got != 1) {
			return got;
		}

		uint8_t pkt_type = header_[0];
		uint16_t pkt_len = (static_cast<uint16_t>(header_[2]) << 8) | header_[3];

		MSSQL_SOCKET_DEBUG_LOG(2, "TLS-TDS Recv: got TDS packet type=0x%02x, total_len=%d", pkt_type, pkt_len);

		if (pkt_type != 0x04 && pkt_type != 0x12) {	 // REPLY or PRELOGIN
			MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Recv: unexpected packet type 0x%02x", pkt_type);
			return -1;
		}

		// Read the payload straight into the buffer that will hold the remainder.
		// This used to allocate a fresh vector per TDS packet — one malloc, one
		// value-initialisation and one free for every 16 KB frame of the result
		// set, all of it discarded a few lines later.
		if (pkt_len < TDS_HEADER_SIZE) {
			// Before the subtraction, because it is unsigned: a declared length of
			// 3 makes payload_len SIZE_MAX-4, and the resize() below then throws
			// std::length_error from inside a std::function that OpenSSL invokes
			// through a C function pointer. This runs during the handshake, before
			// the peer's certificate is validated.
			MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Recv: packet length %u is shorter than the header", pkt_len);
			return -1;
		}
		recv_buffer_.clear();
		recv_pos_ = 0;
		recv_buffer_.resize(pkt_len - TDS_HEADER_SIZE);
		in_payload_ = true;
		filled_ = 0;
	}

	const int got = ReadSome(recv_buffer_.data(), recv_buffer_.size(), start, timeout_ms, "payload",
							 "connection closed during payload");
	if (got != 1) {
		return got;
	}
	in_payload_ = false;
	filled_ = 0;

	MSSQL_SOCKET_DEBUG_LOG(2, "TLS-TDS Recv: read TDS payload of %zu bytes", recv_buffer_.size());
	return 1;
}

int TlsHandshakeTransport::Receive(uint8_t *buf, size_t len, int timeout_ms) {
	MSSQL_SOCKET_DEBUG_LOG(2, "TLS-TDS Recv: request %zu bytes (recv_buffer=%zu, send_buffer=%zu, timeout=%d)", len,
						   PendingReceiveBytes(), send_buffer_.size(), timeout_ms);

	// Like FreeTDS: flush send buffer before trying to receive
	// This ensures all pending TLS data is sent as a single TDS packet
	if (!Flush()) {
		MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Recv: failed to flush send buffer");
		return -1;
	}

	// First, return data from buffer if we have any
	if (PendingReceiveBytes() > 0) {
		const size_t taken = TakeBuffered(buf, len);
		MSSQL_SOCKET_DEBUG_LOG(2, "TLS-TDS Recv: returned %zu bytes from buffer (%zu remaining)", taken,
							   PendingReceiveBytes());
		return static_cast<int>(taken);
	}

	// The call's timeout, cut to what is left of the handshake's (SetDeadline): the caller hands every call
	// the whole timeout, and a peer that sent something just inside each one was never late.
	if (has_deadline_) {
		const auto left =
			std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - std::chrono::steady_clock::now()).count();
		if (left <= 0) {
			MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Recv: the handshake's deadline has passed");
			return 0;
		}
		if (timeout_ms < 0 || left < timeout_ms) {
			timeout_ms = static_cast<int>(left);
		}
	}

	// The next packet, whole, within the timeout. One that is not whole by then is kept as far as it came:
	// 0 like any timeout, and the next call reads on from there.
	const int got = ReadPacket(timeout_ms);
	if (got < 0) {
		return -1;
	}
	if (got == 0) {
		MSSQL_SOCKET_DEBUG_LOG(1, "TLS-TDS Recv: timeout");
		return 0;  // Timeout
	}

	// Hand out what was asked for; the rest stays where it already is, behind
	// the cursor. The old code copied the remainder into a second buffer,
	// which was a full extra pass over almost every byte of every frame.
	const size_t taken = TakeBuffered(buf, len);
	MSSQL_SOCKET_DEBUG_LOG(2, "TLS-TDS Recv: returning %zu bytes of TLS data", taken);
	return static_cast<int>(taken);
}

//! Why the handshake failed, as the connection reports it.
static std::string HandshakeError(const TlsTdsContext &tls) {
	if (tls.GetLastErrorCode() == TlsErrorCode::CERT_VERIFY_FAILED) {
		// Spec 074 D2: OpenSSL's reason verbatim, and the two ways out by name.
		return tls.GetLastError() +
			   ". Set TrustServerCertificate=yes to accept this server's certificate without "
			   "verification, or HostNameInCertificate=<name> if the certificate is valid but issued "
			   "for a different name";
	}
	return "TLS handshake failed: " + tls.GetLastError();
}

// What a refused policy means for the user: the post-quantum policy's, or a group list's.
static std::string KeyExchangeRefusalAdvice(const TlsOptions &options, bool pq) {
	if (!pq) {
		return "The server may share none of these key exchange groups";
	}
	return "The server agreed to no post-quantum key exchange (allowed: " + options.required_groups +
		   ", TLS 1.3 at least). Its TLS library must have ML-KEM: OpenSSL 3.5 or later under SQL Server on "
		   "Linux, the ML-KEM groups enabled in Schannel on Windows. Without TlsKeyExchange=pq the "
		   "connection uses what the server has";
}

// A close has other causes too, which look the same from here; one attempt without the option tells them
// apart. Only a TLS-first connection can meet the two named (review of #732: the hint named Encrypt=Strict
// under Encrypt=true as well).
static std::string ClosedUnderPolicyHint(bool strict) {
	std::string text = ". If the connection also fails without TlsKeyExchange, something else fails first";
	if (strict) {
		text +=
			": under Encrypt=Strict a server older than SQL Server 2022, or one with no certificate "
			"configured for strict connections (errorlog 17821), closes the same way";
	}
	return text + ". Fix that, then try the option again";
}

// Spec 098 D6: a handshake that failed under a key exchange policy (TlsKeyExchange). Two shapes: the
// handshake completed on a group the policy does not allow, or -- the usual one -- the server shared none of
// the offered groups and aborted it, which OpenSSL reports as a bare handshake failure.
static std::string KeyExchangePolicyError(const TlsTdsContext &tls, const TlsOptions &options, bool strict) {
	// A group list of the user's is offered and required as one and the same list, with no minimum version
	// (ApplyKeyExchangePolicy); any other required set is the post-quantum policy's.
	const bool user_list = !options.require_tls13 && !options.groups.empty() &&
						   (options.required_groups.empty() || options.required_groups == options.groups);
	const bool pq = !options.required_groups.empty() && !user_list;
	const std::string policy = pq ? "TlsKeyExchange=pq" : "TlsKeyExchange=" + options.groups;
	const bool closed = tls.GetLastErrorCode() == TlsErrorCode::CLOSED_BEFORE_ANSWER;
	std::string text =
		"TLS handshake failed under " + policy + ": " +
		(closed ? std::string("the server closed the connection before a TLS handshake") : tls.GetLastError()) + ". ";
	text += KeyExchangeRefusalAdvice(options, pq);
	if (closed) {
		text += ClosedUnderPolicyHint(strict);
	}
	return text;
}

// Spec 098: a TLS-first (Encrypt=Strict) handshake fails in two measured ways before the server has sent one
// byte of it, and each has one cause worth naming. Anything else keeps HandshakeError's wording.
static std::string StrictHandshakeError(const TlsTdsContext &tls) {
	if (tls.GetLastErrorCode() == TlsErrorCode::NO_ANSWER) {
		// SQL Server 2017 / 2019 take the ClientHello for a TDS packet header and wait for the rest.
		// Silence does not prove an old server: anything on the path that drops the hello looks the same, and
		// the user must not be talked out of strict on a guess (review of #726).
		return "TLS handshake failed: the server did not answer a TLS handshake (" + tls.GetLastError() +
			   "). Either the server is older than SQL Server 2022 and has no TDS 8.0 (Encrypt=Strict needs it; "
			   "Encrypt=true reaches such a server), or something on the network path dropped the handshake";
	}
	if (tls.GetLastErrorCode() == TlsErrorCode::CLOSED_BEFORE_ANSWER) {
		// Two causes look the same from here (both measured): SQL Server 2022+ closes it, logging 17821, when
		// it has only the certificate it generated at startup; and a server before 2022 may close on a hello
		// it took for a malformed TDS packet (2019 did so with this client's hello, and waited on another's).
		return "TLS handshake failed: the server closed the connection before a TLS handshake. Under "
			   "Encrypt=Strict that means one of two things. The server is older than SQL Server 2022 and has "
			   "no TDS 8.0: use Encrypt=true. Or it has no certificate configured for strict connections "
			   "(network.tlscert / network.tlskey on Linux, a certificate in the computer's store on Windows; "
			   "its errorlog then says 17821)";
	}
	if (tls.GetLastErrorCode() == TlsErrorCode::CERT_VERIFY_FAILED) {
		// Not HandshakeError's advice: TrustServerCertificate is refused under strict (spec 098 D3).
		return tls.GetLastError() +
			   ". Encrypt=Strict always verifies the certificate: name its CA in SSL_CERT_FILE if the system's "
			   "trust store does not have it, set HostNameInCertificate=<name> if the certificate is valid "
			   "but issued for a different name, or give the certificate itself in ServerCertificate=<file> "
			   "if it has no CA";
	}
	return HandshakeError(tls);
}

// Spec 098 D3. No advice to trust the certificate instead: the user named the one to accept.
static std::string PinMismatchError(const TlsTdsContext &tls) {
	return "TLS handshake failed: " + tls.GetLastError() +
		   ". If the server's certificate was replaced, put the new one in the file and ATTACH again (the "
		   "file is read once, at ATTACH); if not, this is not the server the file was taken from";
}

// The failures a key exchange policy can be the cause of. CLOSED_BEFORE_ANSWER too: SQL Server 2025 answers a
// hello that shares no group with it by closing the connection, with no alert (measured: stock 2025 on OpenSSL
// 3.0 under TlsKeyExchange=pq), which without a policy is the shape of an old server or a missing certificate.
static bool CanBeKeyExchangePolicyFailure(TlsErrorCode code) {
	switch (code) {
	case TlsErrorCode::HANDSHAKE_FAILED:
	case TlsErrorCode::KEY_EXCHANGE_REFUSED:
	case TlsErrorCode::CLOSED_BEFORE_ANSWER:
		return true;
	default:
		return false;
	}
}

static bool HasKeyExchangePolicy(const TlsOptions &options) {
	return !options.groups.empty() || !options.required_groups.empty();
}

// The text of a failed handshake. A key exchange policy's failures come first: a bare "handshake failure"
// alert says nothing about the option that caused it.
static std::string HandshakeFailureText(const TlsTdsContext &tls, const TlsOptions &options, bool strict) {
	const TlsErrorCode code = tls.GetLastErrorCode();
	if (code == TlsErrorCode::CERT_PIN_MISMATCH) {
		return PinMismatchError(tls);
	}
	if (HasKeyExchangePolicy(options) && CanBeKeyExchangePolicyFailure(code)) {
		return KeyExchangePolicyError(tls, options, strict);
	}
	return strict ? StrictHandshakeError(tls) : HandshakeError(tls);
}

// TDS 7.x: the handshake's bytes travel inside TDS packets of type PRELOGIN.
bool TdsSocket::HandshakeInPreloginPackets(uint8_t &packet_id, int timeout_ms, const TlsOptions &tls_options) {
	// Set up TDS-wrapped I/O callbacks for the TLS handshake
	// The TLS data must be sent inside TDS PRELOGIN packets (type 0x12)
	MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: setting up TDS-wrapped TLS I/O...");
	auto transport = std::make_shared<TlsHandshakeTransport>(fd_, packet_id);
	if (timeout_ms >= 0) {
		// One deadline for the whole handshake, not a timeout per read (review of #617).
		transport->SetDeadline(std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms));
	}
	TlsSendCallback send_cb = [transport](const uint8_t *data, size_t len) -> int {
		return transport->Buffer(data, len);
	};
	TlsRecvCallback recv_cb = [transport](uint8_t *buf, size_t len, int timeout_ms) -> int {
		return transport->Receive(buf, len, timeout_ms);
	};

	// Set the callbacks
	tls_context_->SetBioCallbacks(std::move(send_cb), std::move(recv_cb));

	// Perform TLS handshake (will use our TDS-wrapped callbacks)
	MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: performing TDS-wrapped TLS handshake...");
	if (!tls_context_->Handshake(timeout_ms)) {
		last_error_ = HandshakeFailureText(*tls_context_, tls_options, false);
		handshake_failure_worded_ = true;
		MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: FAILED - handshake: %s", last_error_.c_str());
		tls_context_->ClearBioCallbacks();
		tls_context_.reset();
		return false;
	}

	// What the handshake wrote last and nothing was read after: in TLS 1.3 the client's Finished. Kept bytes
	// go out when the next read asks, and after the handshake no read comes through here -- it stayed in
	// the buffer, TLS "enabled" and the server still waiting. (TLS 1.2 ends on a read: nothing is kept.)
	if (!transport->Flush()) {
		last_error_ = "TLS handshake failed: its last message could not be sent";
		handshake_failure_worded_ = true;
		MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: FAILED - %s", last_error_.c_str());
		tls_context_->ClearBioCallbacks();
		tls_context_.reset();
		return false;
	}
	return true;
}

bool TdsSocket::EnableTls(uint8_t &packet_id, int timeout_ms, const std::string &sni_hostname,
						  const TlsOptions &tls_options, TlsFraming framing) {
	// For TDS 7.x, TLS handshake data must be wrapped in TDS PRELOGIN packets
	// See MS-TDS spec: "If encryption was negotiated in TDS 7.x, the TDS client MUST
	// initiate a TLS/SSL handshake, send to the server a TLS/SSL message obtained from
	// the TLS/SSL layer encapsulated in TDS packet(s) of type PRELOGIN (0x12)."

	MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: starting (timeout=%dms, fd=%d, packet_id=%d)", timeout_ms, fd_, packet_id);

	// Clear any leftover data in receive buffer before TLS
	if (receive_len_ > receive_pos_) {
		MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: WARNING - clearing %zu leftover bytes in receive buffer",
							   receive_len_ - receive_pos_);
	}
	receive_len_ = 0;
	receive_pos_ = 0;

	handshake_failure_worded_ = false;
	if (!IsConnected()) {
		last_error_ = "Cannot enable TLS: not connected";
		MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: FAILED - not connected");
		return false;
	}

	if (tls_context_) {
		last_error_ = "TLS is already enabled";
		MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: FAILED - already enabled");
		return false;
	}

	// Create and initialize TLS context
	MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: creating TLS context...");
	tls_context_.reset(new TlsTdsContext());

	MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: initializing TLS context...");
	if (!tls_context_->Initialize(tls_options)) {
		last_error_ = "TLS initialization failed: " + tls_context_->GetLastError();
		MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: FAILED - init: %s", last_error_.c_str());
		tls_context_.reset();
		return false;
	}

	// Use provided SNI hostname or fall back to connection host
	// Azure routing may require original hostname as SNI for session tracking
	const std::string &effective_hostname = sni_hostname.empty() ? host_ : sni_hostname;

	// Wrap the existing socket with hostname for SNI
	MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: wrapping socket with hostname=%s...", effective_hostname.c_str());
	if (!tls_context_->WrapSocket(fd_, effective_hostname)) {
		last_error_ = "TLS socket wrap failed: " + tls_context_->GetLastError();
		MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: FAILED - wrap: %s", last_error_.c_str());
		tls_context_.reset();
		return false;
	}

	if (framing == TlsFraming::Direct) {
		// TDS 8.0: the handshake is on the socket itself (TlsImpl does direct socket I/O with no callbacks
		// set), under the one deadline it is given.
		MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: performing TLS handshake on the socket (TDS 8.0)...");
		if (!tls_context_->Handshake(timeout_ms)) {
			last_error_ = HandshakeFailureText(*tls_context_, tls_options, true);
			handshake_failure_worded_ = true;
			MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: FAILED - handshake: %s", last_error_.c_str());
			tls_context_.reset();
			return false;
		}
	} else if (!HandshakeInPreloginPackets(packet_id, timeout_ms, tls_options)) {
		return false;
	}

	// Handshake complete - clear the TDS-wrapped callbacks
	// After handshake, normal TLS I/O goes directly over the socket
	// (the TLS layer is now established, further TDS packets go through it)
	tls_context_->ClearBioCallbacks();

	MSSQL_SOCKET_DEBUG_LOG(1, "EnableTls: SUCCESS - cipher=%s, version=%s, key_exchange=%s, alpn=%s",
						   tls_context_->GetCipherSuite().c_str(), tls_context_->GetTlsVersion().c_str(),
						   tls_context_->GetKeyExchangeGroup().c_str(), tls_context_->GetAlpnSelected().c_str());
	return true;
}

bool TdsSocket::IsTlsEnabled() const {
	return tls_context_ && tls_context_->IsInitialized();
}

std::string TdsSocket::GetTlsCipherSuite() const {
	if (!tls_context_) {
		return "";
	}
	return tls_context_->GetCipherSuite();
}

std::string TdsSocket::GetTlsVersion() const {
	if (!tls_context_) {
		return "";
	}
	return tls_context_->GetTlsVersion();
}

std::string TdsSocket::GetTlsAlpnSelected() const {
	if (!tls_context_) {
		return "";
	}
	return tls_context_->GetAlpnSelected();
}

std::string TdsSocket::GetTlsKeyExchangeGroup() const {
	if (!tls_context_) {
		return "";
	}
	return tls_context_->GetKeyExchangeGroup();
}

bool TdsSocket::SendTls(const uint8_t *data, size_t length) {
	ssize_t sent = tls_context_->Send(data, length);
	if (sent < 0) {
		last_error_ = "TLS send failed: " + tls_context_->GetLastError();
		return false;
	}
	if (static_cast<size_t>(sent) != length) {
		last_error_ = "TLS send incomplete";
		return false;
	}
	return true;
}

bool TdsSocket::Send(const uint8_t *data, size_t length) {
	if (!IsConnected()) {
		last_error_ = "Not connected";
		return false;
	}

	// Route through TLS if enabled
	if (tls_context_) {
		return SendTls(data, length);
	}

	// Plain TCP send
	size_t total_sent = 0;
	while (total_sent < length) {
		ssize_t sent = send(fd_, SOCK_BUF_CONST_CAST(data + total_sent), length - total_sent, MSG_NOSIGNAL);
		if (sent <= 0) {
			const int error = sent < 0 ? SOCKET_ERROR_CODE : 0;
			if (sent < 0 && IsInterruptedCall(error)) {
				// A signal before any byte was taken: the connection is as it was. Reported, this ended a
				// healthy connection in the middle of a message.
				continue;
			}
			if (sent < 0 && WouldBlock(error)) {
				// Would block, wait and retry
				if (!WaitForReady(true, 30000)) {
					last_error_ = "Send timeout";
					return false;
				}
				continue;
			}
			last_error_ = "Send failed: " + (sent < 0 ? SocketErrorText(error) : std::string("no bytes were taken"));
			connected_ = false;
			return false;
		}
		total_sent += sent;
	}
	return true;
}

bool TdsSocket::Send(const std::vector<uint8_t> &data) {
	return Send(data.data(), data.size());
}

bool TdsSocket::SendPacket(const TdsPacket &packet) {
	std::vector<uint8_t> data = packet.Serialize();
	return Send(data);
}

ssize_t TdsSocket::ReceiveTls(uint8_t *buffer, size_t max_length, int timeout_ms) {
	ssize_t received = tls_context_->Receive(buffer, max_length, timeout_ms);
	if (received < 0) {
		// Every TLS read error is fatal: after SSL_ERROR_SYSCALL / SSL_ERROR_SSL
		// OpenSSL allows no further I/O on the connection. Left "connected", a
		// caller that waits in slices (mssql::ExecuteDmlBatch: a pushed DML
		// has no deadline) read again at once, forever (issue #456).
		last_error_ = "TLS receive failed: " + tls_context_->GetLastError();
		connected_ = false;
		return -1;
	}
	if (received == 0 && tls_context_->GetLastErrorCode() == TlsErrorCode::PEER_CLOSED) {
		// TlsImpl::Receive answers 0 for a closed peer as it does for a
		// timeout; only the code tells them apart. Closed is an error, as
		// recv() == 0 is on the plain TCP path below.
		last_error_ = "Connection closed by server: " + tls_context_->GetLastError();
		connected_ = false;
		return -1;
	}
	if (received == 0) {
		// The plain path's words (WaitForReady): a caller tells a timeout from a lost connection by them
		// (MSSQLResultStream::IsTimeoutError, the login's error). Without them a query timeout read as a
		// closed connection.
		last_error_ = "Socket timeout waiting for data";
	}
	return received;
}

ssize_t TdsSocket::Receive(uint8_t *buffer, size_t max_length, int timeout_ms) {
	if (!IsConnected()) {
		last_error_ = "Not connected";
		return -1;
	}

	// Route through TLS if enabled
	if (tls_context_) {
		return ReceiveTls(buffer, max_length, timeout_ms);
	}

	// Plain TCP receive
	// Wait for data with timeout
	if (!WaitForReady(false, timeout_ms)) {
		// If connected_ was set to false, it's an error not timeout
		if (!connected_) {
			return -1;
		}
		return 0;  // Timeout
	}

	ssize_t received;
	int error = 0;
	do {
		// poll() said there is something to read, so a signal that cuts the read short is no answer:
		// read again.
		received = recv(fd_, SOCK_BUF_CAST(buffer), max_length, 0);
		error = received < 0 ? SOCKET_ERROR_CODE : 0;
	} while (received < 0 && IsInterruptedCall(error));
	if (received < 0) {
		if (WouldBlock(error)) {
			return 0;  // No data available
		}
		last_error_ = "Receive failed: " + SocketErrorText(error);
		connected_ = false;
		return -1;
	}
	if (received == 0) {
		last_error_ = "Connection closed by server";
		connected_ = false;
		return -1;
	}

	return received;
}

void TdsSocket::SetMemory(std::shared_ptr<mssql::MemoryHook> memory) {
	receive_buffer_ = mssql::HookedBuffer(mssql::HookedAllocator<uint8_t>(memory.get()));
	memory_ = std::move(memory);
}

void TdsSocket::SetReceiveFraming(uint32_t packet_size, uint32_t frames) {
	if (packet_size < TDS_MIN_PACKET_SIZE) {
		packet_size = static_cast<uint32_t>(TDS_DEFAULT_PACKET_SIZE);
	}
	if (frames == 0) {
		frames = 1;
	}
	const size_t scratch = static_cast<size_t>(packet_size) * frames;
	// Nothing is staged in a scratch buffer any more — recv() reads into the tail
	// of the assembly buffer — so this is only the read granularity.
	recv_read_size_ = scratch;
	receive_len_ = 0;
	receive_pos_ = 0;
	// Sized ONCE, here: one full read plus a whole frame, so a frame split across
	// two reads never forces a growth. resize() rather than reserve() because
	// this vector's size is its capacity — the content length is receive_len_.
	receive_buffer_.resize(scratch + packet_size);
	if (memory_) {
		memory_->NeverRefuse();
	}
	MSSQL_SOCKET_DEBUG_LOG(1, "SetReceiveFraming: packet_size=%u frames=%u read=%zuB", packet_size, frames, scratch);
}

bool TdsSocket::BufferedPacket(const uint8_t *&head, size_t &packet_length, bool &invalid) {
	invalid = false;
	const size_t buffered = receive_len_ - receive_pos_;
	if (buffered < TDS_HEADER_SIZE) {
		return false;
	}
	head = receive_buffer_.data() + receive_pos_;
	const uint16_t expected_length = TdsPacket::GetPacketLength(head);
	// One compare for both bounds: a length below the header's wraps past the largest.
	if (static_cast<uint16_t>(expected_length - TDS_HEADER_SIZE) > TDS_MAX_PACKET_SIZE - TDS_HEADER_SIZE) {
		// A frame cannot be shorter than its own header. Rejected HERE
		// rather than by the caller: `buffered >= expected_length` is
		// trivially true for such a length, so returning it would advance
		// the cursor by 0-7 bytes and park the socket on the same bytes
		// forever, reporting a timeout instead of a malformed stream.
		// Nor longer than the protocol's largest: TdsPacket::Parse throws for
		// one, out of whatever is reading, a destructor's drain included.
		last_error_ = "Invalid TDS packet length: " + std::to_string(expected_length) +
					  (expected_length < TDS_HEADER_SIZE
						   ? " is shorter than the 8-byte header"
						   : " is longer than the largest packet, " + std::to_string(TDS_MAX_PACKET_SIZE) + " bytes");
		// The stream cannot be resynchronised: the connection is done. Left
		// "connected", a caller reading in slices came straight back to
		// these same bytes, forever (issue #456).
		connected_ = false;
		invalid = true;
		return false;
	}
	if (buffered < expected_length) {
		return false;
	}
	packet_length = expected_length;
	receive_pos_ += expected_length;
	return true;
}

void TdsSocket::CompactReceiveBuffer() {
	// Compact before reading more: move the straddling tail to the front so
	// the read always has a full read_size of room. One memmove per read, not
	// one per packet, and it moves at most one frame.
	if (receive_pos_ == 0) {
		return;
	}
	const size_t tail = receive_len_ - receive_pos_;
	if (tail > 0) {
		std::memmove(receive_buffer_.data(), receive_buffer_.data() + receive_pos_, tail);
	}
	receive_len_ = tail;
	receive_pos_ = 0;
}

const uint8_t *TdsSocket::NextPacket(size_t &packet_length, int timeout_ms) {
	// The one frame-assembly loop. Both receive entry points differ only in what
	// they do with the bytes, so the framing lives here once.
	//
	// The returned view points into the assembly buffer and stays valid until the
	// next receive call on this socket: receive_pos_ advances now, but the buffer
	// is only cleared or compacted at the top of the NEXT call.
	while (true) {
		if (receive_pos_ > 0 && receive_pos_ == receive_len_) {
			// Fully drained — rewind instead of walking an ever-growing offset.
			receive_len_ = 0;
			receive_pos_ = 0;
		}

		const uint8_t *head = nullptr;
		bool invalid = false;
		if (BufferedPacket(head, packet_length, invalid)) {
			return head;
		}
		if (invalid) {
			return nullptr;
		}

		CompactReceiveBuffer();
		if (!FillReceiveBuffer(timeout_ms)) {
			return nullptr;
		}
	}
}

bool TdsSocket::ReceivePacket(TdsPacket &packet, int timeout_ms) {
	size_t packet_length = 0;
	const uint8_t *head = NextPacket(packet_length, timeout_ms);
	if (head == nullptr) {
		return false;  // Timeout or error
	}
	// Parse's own length check, which throws, cannot fail here: BufferedPacket has refused such a length.
	return TdsPacket::Parse(head, packet_length, packet) > 0;
}

bool TdsSocket::ReceivePayloadView(const uint8_t *&payload, size_t &payload_length, int timeout_ms) {
	// The streaming read path needs the payload bytes in the token parser and
	// nothing else from the packet. ReceivePacket copied them into
	// TdsPacket::payload_ so the caller could copy them again — two passes over
	// every byte of the result set to move it eight bytes to the left. Handing
	// back a view leaves exactly one copy, the one the parser genuinely needs to
	// assemble tokens across packet boundaries.
	size_t packet_length = 0;
	const uint8_t *head = NextPacket(packet_length, timeout_ms);
	if (head == nullptr) {
		return false;
	}
	payload = head + TDS_HEADER_SIZE;
	payload_length = packet_length - TDS_HEADER_SIZE;
	return true;
}

bool TdsSocket::FillReceiveBuffer(int timeout_ms) {
	// recv() straight into the tail of the assembly buffer, with no resize.
	//
	// Two passes over the read buffer used to happen here for no reason: a
	// scratch buffer that was immediately insert()ed into this one, and then —
	// once that was removed — a resize() that value-initialised the very bytes
	// recv() was about to write. The vector is sized once in SetReceiveFraming
	// and `receive_len_` carries the content length instead.
	const size_t room = receive_buffer_.size() - receive_len_;
	if (room < recv_read_size_) {
		// Only reachable before SetReceiveFraming has run (PRELOGIN/LOGIN7 on the
		// default frame size) or if a peer sent a frame larger than negotiated.
		receive_buffer_.resize(receive_len_ + recv_read_size_);
	}
	const ssize_t received = Receive(receive_buffer_.data() + receive_len_, recv_read_size_, timeout_ms);
	if (received <= 0) {
		return false;
	}
	receive_len_ += static_cast<size_t>(received);
	return true;
}

bool TdsSocket::ReceiveMessage(std::vector<uint8_t> &message, int timeout_ms, size_t max_bytes) {
	message.clear();

	while (true) {
		TdsPacket packet;
		if (!ReceivePacket(packet, timeout_ms)) {
			return false;
		}

		// Append payload
		const auto &payload = packet.GetPayload();
		if (payload.size() > max_bytes - message.size()) {
			last_error_ = "The server's answer is longer than " + std::to_string(max_bytes) + " bytes";
			// What is left of it cannot be told from the next answer.
			connected_ = false;
			return false;
		}
		message.insert(message.end(), payload.begin(), payload.end());

		// Check for end of message
		if (packet.IsEndOfMessage()) {
			return true;
		}
	}
}

bool TdsSocket::SetNonBlocking(bool enable) {
#ifdef _WIN32
	u_long mode = enable ? 1 : 0;
	return ioctlsocket(fd_, FIONBIO, &mode) == 0;
#else
	int flags = fcntl(fd_, F_GETFL, 0);
	if (flags < 0) {
		return false;
	}
	if (enable) {
		flags |= O_NONBLOCK;
	} else {
		flags &= ~O_NONBLOCK;
	}
	return fcntl(fd_, F_SETFL, flags) == 0;
#endif
}

bool TdsSocket::WaitForReady(bool for_write, int timeout_ms) {
	struct pollfd pfd;
	pfd.fd = fd_;
	pfd.events = for_write ? POLLOUT : POLLIN;

	int ret = PollOne(pfd, timeout_ms);
	if (ret < 0) {
		// A signal is waited through (PollOne), so what gets here is poll() itself failing (ENOMEM,
		// EINVAL): the connection is done. Left "connected", Receive answered 0 -- a timeout -- and a caller
		// that waits in slices with no deadline came straight back, forever (review of #617; the same
		// rule as issue #456).
		last_error_ = "Poll failed: " + SocketErrorText(SOCKET_ERROR_CODE);
		connected_ = false;
		return false;
	}
	if (ret == 0) {
		last_error_ = "Socket timeout waiting for data";
		return false;  // Timeout
	}

	// Check for hard errors
	if (pfd.revents & (POLLERR | POLLNVAL)) {
		last_error_ = "Socket error during poll";
		connected_ = false;
		return false;
	}

	// If we're waiting for read and data is available, allow read even if POLLHUP is set
	// This handles the case where server sends an error response and then closes
	if (!for_write && (pfd.revents & POLLIN)) {
		// Data available to read - allow the read even if POLLHUP is also set
		// After reading, the next poll will detect the closed connection
		return true;
	}

	// No data available and connection closed
	if (pfd.revents & POLLHUP) {
		last_error_ = "Connection closed by server (POLLHUP)";
		connected_ = false;
		return false;
	}

	return true;
}

bool IsNumericAddress(const std::string &host) {
	addrinfo hints = {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_NUMERICHOST;
	addrinfo *found = nullptr;
	if (getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0) {
		return false;
	}
	freeaddrinfo(found);
	return true;
}

}  // namespace tds
}  // namespace duckdb
