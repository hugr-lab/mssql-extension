#include "tds/tds_connection.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

// Get local hostname for LOGIN7 HostName field (client workstation name)
std::string GetClientHostname() {
#if defined(_WIN32)
	char hostname[256];
	DWORD size = sizeof(hostname);
	if (GetComputerNameExA(ComputerNameDnsHostname, hostname, &size)) {
		return std::string(hostname);
	}
	// Fallback to NetBIOS name
	size = sizeof(hostname);
	if (GetComputerNameA(hostname, &size)) {
		return std::string(hostname);
	}
	return "DuckDB-Client";
#else
	char hostname[256];
	if (gethostname(hostname, sizeof(hostname)) == 0) {
		hostname[sizeof(hostname) - 1] = '\0';	// Ensure null termination
		return std::string(hostname);
	}
	return "DuckDB-Client";	 // Fallback if hostname lookup fails
#endif
}

}  // anonymous namespace

// Debug logging
static int GetMssqlDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_CONN_DEBUG_LOG(lvl, fmt, ...)                           \
	do {                                                              \
		if (GetMssqlDebugLevel() >= lvl)                              \
			fprintf(stderr, "[MSSQL CONN] " fmt "\n", ##__VA_ARGS__); \
	} while (0)

namespace duckdb {

// Connection state-transition logging (issue #356). Its own switch rather than a
// level of MSSQL_DEBUG: that one's logging runs inside the phases it reports on
// and distorts exactly the timing a race needs, which is documented in CLAUDE.md
// for the counters and is doubly true here. MSSQL_CONN_STATE=1 prints one short
// line per transition and nothing else.
static int GetConnStateLogLevel() {
	static int level = []() {
		const char *env = std::getenv("MSSQL_CONN_STATE");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

static uint64_t CurrentThreadTag() {
	return static_cast<uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xFFFFFF);
}

#define MSSQL_CONN_STATE_LOG(...)                   \
	do {                                            \
		if (GetConnStateLogLevel() > 0) {           \
			fprintf(stderr, "[MSSQL CONN STATE] "); \
			fprintf(stderr, __VA_ARGS__);           \
			fprintf(stderr, "\n");                  \
		}                                           \
	} while (0)

namespace tds {

TdsConnection::TdsConnection()
	: socket_(new TdsSocket()),
	  state_(ConnectionState::Disconnected),
	  port_(0),
	  spid_(0),
	  created_at_(std::chrono::steady_clock::now()),
	  last_used_at_(created_at_),
	  tls_enabled_(false),
	  next_packet_id_(1),
	  negotiated_packet_size_(TDS_DEFAULT_PACKET_SIZE) {}

TdsConnection::~TdsConnection() noexcept {
	try {
		Close();
	} catch (const std::exception &e) {
		// PR #118 review M1: debug-gated stderr so silent destructor swallow
		// doesn't hide TLS/socket teardown errors in production diagnosis paths.
		MSSQL_CONN_DEBUG_LOG(1, "~TdsConnection: swallowed exception during Close: %s", e.what());
	} catch (...) {
		MSSQL_CONN_DEBUG_LOG(1, "~TdsConnection: swallowed unknown exception during Close");
	}
}

// NOTE: these move operations carry most, but not all, of the object. Several
// members predating spec 068 -- requested_packet_size_, request_utf8_support_,
// needs_reset_, fedauth_echo_, tds_server_name_ -- are not carried, and that is
// an omission rather than a decision. Nothing moves a TdsConnection today (the
// pool holds shared_ptr and the stack-local ones in mssql_storage.cpp are never
// moved), which is why it has stayed harmless. connect_timeout_seconds_ IS
// carried: it is a policy the caller asked for, and dropping it would silently
// restore the compiled-in default for any later hop.
TdsConnection::TdsConnection(TdsConnection &&other) noexcept
	: socket_(std::move(other.socket_)),
	  state_(other.state_.load()),
	  security_(std::move(other.security_)),
	  request_utf8_support_(other.request_utf8_support_),
	  request_vector_support_(other.request_vector_support_),
	  vector_support_version_(other.vector_support_version_),
	  host_(std::move(other.host_)),
	  port_(other.port_),
	  database_(std::move(other.database_)),
	  spid_(other.spid_),
	  created_at_(other.created_at_),
	  last_used_at_(other.last_used_at_),
	  last_error_(std::move(other.last_error_)),
	  next_packet_id_(other.next_packet_id_),
	  tls_enabled_(other.tls_enabled_),
	  connect_timeout_seconds_(other.connect_timeout_seconds_),
	  requested_packet_size_(other.requested_packet_size_),
	  negotiated_packet_size_(other.negotiated_packet_size_) {
	other.state_.store(ConnectionState::Disconnected);
	other.spid_ = 0;
	other.tls_enabled_ = false;
	other.negotiated_packet_size_ = TDS_DEFAULT_PACKET_SIZE;
}

TdsConnection &TdsConnection::operator=(TdsConnection &&other) noexcept {
	if (this != &other) {
		Close();
		socket_ = std::move(other.socket_);
		state_.store(other.state_.load());
		host_ = std::move(other.host_);
		port_ = other.port_;
		database_ = std::move(other.database_);
		spid_ = other.spid_;
		created_at_ = other.created_at_;
		last_used_at_ = other.last_used_at_;
		last_error_ = std::move(other.last_error_);
		tls_enabled_ = other.tls_enabled_;
		next_packet_id_ = other.next_packet_id_;
		connect_timeout_seconds_ = other.connect_timeout_seconds_;
		negotiated_packet_size_ = other.negotiated_packet_size_;
		security_ = std::move(other.security_);
		request_utf8_support_ = other.request_utf8_support_;
		request_vector_support_ = other.request_vector_support_;
		vector_support_version_ = other.vector_support_version_;
		requested_packet_size_ = other.requested_packet_size_;

		other.state_.store(ConnectionState::Disconnected);
		other.spid_ = 0;
		other.tls_enabled_ = false;
		other.negotiated_packet_size_ = TDS_DEFAULT_PACKET_SIZE;
	}
	return *this;
}

bool TdsConnection::Connect(const std::string &host, uint16_t port, int timeout_seconds) {
	// Can only connect from Disconnected state
	ConnectionState expected = ConnectionState::Disconnected;
	if (!state_.compare_exchange_strong(expected, ConnectionState::Authenticating)) {
		last_error_ = "Invalid state for Connect: " + std::string(ConnectionStateToString(expected));
		return false;
	}

	// Spec 073 review: `mssql_connection_timeout` is registered non-negative, so
	// 0 is legal, and since W3 the value reaches the dial and every login-phase
	// read -- where a literal 0 is poll(fd, 1, 0), an instant "Socket timeout"
	// on every pooled connection. 0 (or less) means the compiled-in default at
	// this one boundary every path crosses. Not "wait forever": a dial or a
	// login read that never completes must not hang a pool refill.
	if (timeout_seconds <= 0) {
		timeout_seconds = DEFAULT_CONNECTION_TIMEOUT;
	}

	host_ = host;
	port_ = port;
	connect_timeout_seconds_ = timeout_seconds;
	last_error_.clear();

	if (!socket_->Connect(host, port, timeout_seconds)) {
		last_error_ = socket_->GetLastError();
		state_.store(ConnectionState::Disconnected);
		return false;
	}

	// Stay in Authenticating state - caller must call Authenticate
	return true;
}

bool TdsConnection::Authenticate(const std::string &username, const std::string &password, const std::string &database,
								 const std::string &app_name) {
	// Must be in Authenticating state
	if (state_.load() != ConnectionState::Authenticating) {
		last_error_ = "Cannot authenticate: not in Authenticating state";
		return false;
	}

	// Initialize the LOGIN7 ServerName to the host we dialled; a routing hop
	// replaces it with the routed "hostname\instance" form.
	tds_server_name_ = host_;
	// Set before the driver runs, so the successful attempt publishes
	// state_ == Idle with database_ already correct -- the driver stores Idle
	// itself, and other threads observe the connection through that atomic.
	database_ = database;

	// Spec 068: SQL auth follows ROUTING like every other path. Azure SQL with
	// the Redirect connection policy (the DEFAULT for traffic originating
	// inside Azure), Azure SQL Managed Instance, and on-prem AlwaysOn
	// read-intent routing all answer LOGIN7 with an ENVCHANGE 20. Before this,
	// such an answer either failed as "Authentication failed" (no LOGINACK) or
	// -- worse, because it was silent -- "succeeded" against a gateway that had
	// just told us to go elsewhere.
	const bool ok = RunWithRoutingHops([&]() -> LoginAttemptOutcome {
		// Step 1: PRELOGIN handshake (negotiates encryption)
		if (!EstablishSession(PreloginRequest())) {
			return LoginAttemptOutcome::Failure;
		}
		// Step 2: LOGIN7 authentication
		// Note: If TLS was enabled during PRELOGIN, all subsequent traffic is encrypted
		return DoLogin7(username, password, database, app_name);
	});
	if (!ok) {
		// The login failed, so this connection is not "in" any database. Leaving
		// the attempted name behind would weaken GetDatabase() from "the database
		// this connection is logged into" to "the last one tried".
		database_.clear();
		return false;
	}

	UpdateLastUsed();
	return true;
}

// Spec 098 D2a: the one place that decides in which order PRELOGIN and TLS happen. It returns with the
// socket ready for LOGIN7. Each authentication's attempt calls it (and a routing hop runs the attempt again).
bool TdsConnection::EstablishSession(const PreloginRequest &request) {
	if (security_.encrypt == EncryptMode::Strict && !StartStrictTls(request)) {
		return false;
	}
	EncryptionOption answer = EncryptionOption::ENCRYPT_NOT_SUP;
	if (!ExchangePrelogin(request, answer)) {
		return false;
	}
	return ApplyEncryptionDecision(DecideEncryption(security_.encrypt, answer), request);
}

// TDS 8.0: TLS on the socket before any TDS byte, offering ALPN "tds/8.0"; PRELOGIN goes inside it. There is
// no fallback to TDS 7.4 from here: one would be a downgrade anyone on the path could force by dropping this
// handshake.
bool TdsConnection::StartStrictTls(const PreloginRequest &request) {
	TlsOptions tls = security_.tls;
	tls.alpn = TDS_8_ALPN;
	// Strict always identifies the server, HERE and not only where the options are parsed: whatever a
	// future source of TrustServerCertificate hands over (an ATTACH option, a new secret provider), a strict
	// session is never made on an unverified certificate (review of #728). A pinned certificate still
	// replaces the chain and name checks (TlsImpl::Initialize): that is an identification too.
	tls.verify_certificate = true;
	if (!socket_->EnableTls(next_packet_id_, connect_timeout_seconds_ * 1000, request.sni_hostname, tls,
							TlsFraming::Direct)) {
		last_error_ = socket_->GetLastError();	// worded by the socket, strict's causes named
		return false;
	}
	tls_enabled_ = true;
	MSSQL_CONN_DEBUG_LOG(1, "EstablishSession: strict (TDS 8.0), TLS on before PRELOGIN, ALPN selected '%s'",
						 socket_->GetTlsAlpnSelected().c_str());
	return true;
}

// TDS 7.x: TLS goes on after PRELOGIN and BEFORE LOGIN7, its handshake inside PRELOGIN packets;
// next_packet_id_ so those packets continue the sequence. An empty SNI name means the host dialled (after a
// routing hop, the routed host).
bool TdsConnection::StartWrappedTls(const PreloginRequest &request) {
	if (!socket_->EnableTls(next_packet_id_, connect_timeout_seconds_ * 1000, request.sni_hostname, security_.tls)) {
		// The socket words a failed handshake itself ("TLS handshake failed: ..."), and says so; only its other
		// errors (the context could not be made) get the prefix. It was doubled (review of #734).
		const std::string reason = socket_->GetLastError();
		last_error_ = socket_->LastErrorIsHandshakeFailure() ? reason : "TLS handshake failed: " + reason;
		return false;
	}
	tls_enabled_ = true;
	MSSQL_CONN_DEBUG_LOG(1, "EstablishSession: TLS enabled%s", request.sni_hostname.empty() ? "" : " (SNI override)");
	return true;
}

// What DecideEncryption said about the server's ENCRYPTION answer, carried out.
bool TdsConnection::ApplyEncryptionDecision(const EncryptionDecision &decision, const PreloginRequest &request) {
	switch (decision.action) {
	case EncryptionAction::Refuse:
		last_error_ = decision.reason;
		return false;
	case EncryptionAction::StartTls:
		return StartWrappedTls(request);
	case EncryptionAction::AlreadyEncrypted:
		return true;  // strict: tls_enabled_ was set with the handshake before PRELOGIN
	case EncryptionAction::Plain:
	default:
		tls_enabled_ = false;
		return true;
	}
}

TlsSessionInfo TdsConnection::GetTlsSessionInfo() const {
	TlsSessionInfo info;
	if (!tls_enabled_ || !socket_ || !socket_->IsTlsEnabled()) {
		return info;
	}
	info.encrypted = true;
	info.version = socket_->GetTlsVersion();
	info.cipher = socket_->GetTlsCipherSuite();
	info.key_exchange = socket_->GetTlsKeyExchangeGroup();
	return info;
}

void TdsConnection::NoteAcknowledgedVersion(uint32_t acknowledged) {
	login_warning_.clear();
	if (!AcknowledgedVersionExpected(security_.encrypt, acknowledged)) {
		// Reported, not refused (tds_encryption.hpp says why). Kept for whoever has a log to put it in.
		login_warning_ = AcknowledgedVersionWarning(acknowledged);
		MSSQL_CONN_DEBUG_LOG(1, "WARNING: %s", login_warning_.c_str());
	}
}

// MSSQL_DEBUG >= 2: the PRELOGIN's bytes.
static void LogPreloginPayload(const TdsPacket &prelogin) {
	if (GetMssqlDebugLevel() < 2) {
		return;
	}
	const auto &payload = prelogin.GetPayload();
	std::string hex_dump;
	for (size_t i = 0; i < payload.size(); i++) {
		char buf[4];
		snprintf(buf, sizeof(buf), "%02x ", payload[i]);
		hex_dump += buf;
	}
	MSSQL_CONN_DEBUG_LOG(2, "ExchangePrelogin: PRELOGIN payload (%zu bytes): %s", payload.size(), hex_dump.c_str());
}

// What a PRELOGIN is sent with, for the debug log.
static std::string DescribePreloginRequest(const PreloginRequest &request) {
	std::string text = request.fedauth_required ? " with FEDAUTHREQUIRED" : "";
	if (!request.sni_hostname.empty()) {
		text += ", sni_override=" + request.sni_hostname;
	}
	return text;
}

// The server's PRELOGIN response into `response`. A server with Force Strict Encryption on closes a TDS 7.x
// client here (measured, E2), so a close under a 7.x mode says so.
bool TdsConnection::ReceivePreloginResponse(std::vector<uint8_t> &response) {
	if (socket_->ReceiveMessage(response, connect_timeout_seconds_ * 1000, TDS_CONTROL_MESSAGE_MAX)) {
		return true;
	}
	last_error_ = "Failed to receive PRELOGIN response: " + socket_->GetLastError();
	if (security_.encrypt != EncryptMode::Strict && last_error_.find("closed") != std::string::npos) {
		last_error_ += ". If the server accepts only strict connections (TDS 8.0), use Encrypt=Strict";
	}
	return false;
}

// One PRELOGIN round trip: send, receive, parse. `answer` is the server's ENCRYPTION option.
bool TdsConnection::ExchangePrelogin(const PreloginRequest &request, EncryptionOption &answer) {
	MSSQL_CONN_DEBUG_LOG(1, "ExchangePrelogin: sending PRELOGIN%s", DescribePreloginRequest(request).c_str());

	TdsPacket prelogin = TdsProtocol::BuildPrelogin(EncryptionToSend(security_.encrypt), request);
	prelogin.SetPacketId(next_packet_id_++);
	LogPreloginPayload(prelogin);

	if (!socket_->SendPacket(prelogin)) {
		last_error_ = "Failed to send PRELOGIN: " + socket_->GetLastError();
		return false;
	}

	std::vector<uint8_t> response;
	if (!ReceivePreloginResponse(response)) {
		return false;
	}

	PreloginResponse prelogin_response = TdsProtocol::ParsePreloginResponse(response);
	if (!prelogin_response.success) {
		last_error_ = "PRELOGIN failed: " + prelogin_response.error_message;
		return false;
	}

	if (request.fedauth_required) {
		// A non-zero FEDAUTHREQUIRED from the server must be echoed back in LOGIN7.
		fedauth_echo_ = prelogin_response.fedauth_echo;
	}

	MSSQL_CONN_DEBUG_LOG(1, "ExchangePrelogin: server version=%d.%d.%d, encryption=%d, fedauth_echo=%d",
						 prelogin_response.version_major, prelogin_response.version_minor,
						 prelogin_response.version_build, static_cast<int>(prelogin_response.encryption),
						 static_cast<int>(fedauth_echo_));

	answer = prelogin_response.encryption;
	return true;
}

//===----------------------------------------------------------------------===//
// Login-time routing -- spec 068
//
// ENVCHANGE type 20 tells the client "this session is not usable, log in over
// there instead". It arrives during login, before the connection is ever Idle,
// so no query or ATTENTION interaction exists here. The loop below was
// originally inline in AuthenticateWithFedAuth, where it was built and proven
// against the Azure SQL / Fabric gateways; spec 068 lifted it out so SQL auth
// and integrated auth get the same behaviour instead of two different wrong
// ones.
//===----------------------------------------------------------------------===//

void TdsConnection::NormalizeRoutedTarget(const std::string &routed_server, uint16_t routed_port, std::string &out_host,
										  uint16_t &out_port) {
	// Format from Azure Fabric: "hostname.pbidedicated.windows.net\INSTANCE-NAME:port".
	// We need (1) the bare hostname for DNS resolution, (2) the port from after
	// the instance name if present, else the ROUTING ENVCHANGE port.
	std::string next_server = routed_server;
	uint16_t next_port = routed_port;

	MSSQL_CONN_DEBUG_LOG(2, "NormalizeRoutedTarget: parsing routed server '%s', envchange_port=%d", next_server.c_str(),
						 next_port);

	// A trailing ":digits" is a port suffix and wins over the ENVCHANGE port.
	// Scanning the decoded UTF-8 for ':' and '\\' is safe: every continuation
	// byte of a multi-byte sequence is >= 0x80, so neither can appear inside one.
	size_t last_colon = next_server.rfind(':');
	if (last_colon != std::string::npos) {
		std::string port_str = next_server.substr(last_colon + 1);
		bool is_port = !port_str.empty();
		for (char c : port_str) {
			if (!std::isdigit(static_cast<unsigned char>(c))) {
				is_port = false;
				break;
			}
		}
		if (is_port) {
			try {
				int parsed_port = std::stoi(port_str);
				if (parsed_port > 0 && parsed_port <= 65535) {
					next_port = static_cast<uint16_t>(parsed_port);
					next_server = next_server.substr(0, last_colon);
					MSSQL_CONN_DEBUG_LOG(2, "NormalizeRoutedTarget: extracted port %d from server string", next_port);
				}
			} catch (...) {
				// Ignore parse errors -- keep the ENVCHANGE port.
			}
		}
	}

	// Server name (with instance, without port) for the LOGIN7 ServerName field.
	// Per [MS-TDS] and go-mssqldb: ServerName is "hostname\instance", no port.
	tds_server_name_ = next_server;

	// Strip the instance name for DNS/TCP. We do not consult the SQL Browser on
	// a hop (see the header comment); the routed target carries its own port.
	size_t backslash_pos = next_server.find('\\');
	if (backslash_pos != std::string::npos) {
		MSSQL_CONN_DEBUG_LOG(2, "NormalizeRoutedTarget: stripping instance name, keeping hostname '%s'",
							 next_server.substr(0, backslash_pos).c_str());
		next_server = next_server.substr(0, backslash_pos);
	}

	MSSQL_CONN_DEBUG_LOG(1, "NormalizeRoutedTarget: final routed target: %s:%d (tds_name=%s)", next_server.c_str(),
						 next_port, tds_server_name_.c_str());

	out_host = next_server;
	out_port = next_port;
}

bool TdsConnection::RunWithRoutingHops(const std::function<LoginAttemptOutcome()> &attempt) {
	// Azure SQL / Fabric may route through several layers of gateway
	// infrastructure. Each hop is a full reconnect + PRELOGIN + LOGIN7.
	constexpr int MAX_ROUTING_HOPS = 5;
	int routing_hop = 0;

	while (routing_hop <= MAX_ROUTING_HOPS) {
		MSSQL_CONN_DEBUG_LOG(1, "RunWithRoutingHops: authentication attempt %d on %s:%d", routing_hop + 1,
							 host_.c_str(), port_);

		// Per-attempt state, cleared before EVERY attempt including the first.
		// Hops 2..N obviously need it. The first attempt needs it too: Close()
		// resets state_ but not next_packet_id_, so a reused TdsConnection
		// (Close -> Connect -> Authenticate) would otherwise open its LOGIN7
		// with a stale sequence id, and would inherit a stale route from the
		// previous login. tls_enabled_/fedauth_echo_ are self-correcting (both
		// PRELOGIN flavours assign them unconditionally) but are reset here
		// anyway, so the whole per-attempt set lives in one place.
		has_routing_ = false;
		routed_server_.clear();
		routed_port_ = 0;
		last_error_number_ = 0;
		last_error_state_ = 0;
		next_packet_id_ = 1;
		tls_enabled_ = false;
		fedauth_echo_ = false;

		const LoginAttemptOutcome outcome = attempt();

		if (outcome == LoginAttemptOutcome::Success) {
			state_.store(ConnectionState::Idle);
			MSSQL_CONN_DEBUG_LOG(1, "RunWithRoutingHops: login successful after %d routing hop(s)", routing_hop);
			return true;
		}

		if (outcome == LoginAttemptOutcome::Failure) {
			// last_error_ was set by the attempt.
			state_.store(ConnectionState::Disconnected);
			socket_->Close();
			return false;
		}

		// Route. The session on this socket is dead either way -- whether or
		// not a LOGINACK came with it.
		routing_hop++;
		MSSQL_CONN_DEBUG_LOG(1, "RunWithRoutingHops: routing hop %d -> %s:%d", routing_hop, routed_server_.c_str(),
							 routed_port_);

		if (routing_hop > MAX_ROUTING_HOPS) {
			last_error_ = "Too many routing hops (" + std::to_string(routing_hop) +
						  ") - aborting; last routed target " + "was " + routed_server_ + ":" +
						  std::to_string(routed_port_);
			state_.store(ConnectionState::Disconnected);
			socket_->Close();
			return false;
		}

		std::string next_server;
		uint16_t next_port = 0;
		NormalizeRoutedTarget(routed_server_, routed_port_, next_server, next_port);

		// Close the current connection and reset everything that is per-socket.
		// Note we call socket_->Connect() rather than TdsConnection::Connect():
		// the latter demands the Disconnected state, and the state machine must
		// stay in Authenticating across a hop.
		socket_->Close();

		// host_ is the stripped hostname for TCP/DNS and for TLS SNI (per
		// go-mssqldb, SNI follows the routed host, not the original gateway);
		// tds_server_name_ carries the full name for LOGIN7.
		host_ = next_server;
		port_ = next_port;

		// The caller's timeout, not the compiled-in default: a hop is part of the
		// same connection attempt and must not silently cost more than asked.
		if (!socket_->Connect(next_server, next_port, connect_timeout_seconds_)) {
			last_error_ = "Failed to connect to routed server " + next_server + ":" + std::to_string(next_port) + ": " +
						  socket_->GetLastError();
			state_.store(ConnectionState::Disconnected);
			return false;
		}

		MSSQL_CONN_DEBUG_LOG(1, "RunWithRoutingHops: connected to routed server %s:%d", next_server.c_str(), next_port);
		// Loop continues with a fresh handshake on the new server.
	}

	// Unreachable: the hop-limit check above returns first.
	last_error_ = "Routing hop loop exited unexpectedly";
	state_.store(ConnectionState::Disconnected);
	socket_->Close();
	return false;
}

//===----------------------------------------------------------------------===//
// Azure AD FEDAUTH Authentication (T018/T020)
//===----------------------------------------------------------------------===//

bool TdsConnection::AuthenticateWithFedAuth(const std::string &database, const std::vector<uint8_t> &fedauth_token,
											const std::string &app_name) {
	// Must be in Authenticating state
	if (state_.load() != ConnectionState::Authenticating) {
		last_error_ = "Cannot authenticate: not in Authenticating state";
		return false;
	}

	MSSQL_CONN_DEBUG_LOG(1, "AuthenticateWithFedAuth: starting Azure AD authentication for db='%s', token_size=%zu",
						 database.c_str(), fedauth_token.size());

	// Initialize TDS server name to host - may be updated if routing includes instance name
	tds_server_name_ = host_;
	// See Authenticate(): set before the driver publishes state_ == Idle.
	database_ = database;

	// The hop loop that used to live inline here is now RunWithRoutingHops
	// (spec 068 D2) -- same behaviour, shared with the other two auth paths.
	// Per go-mssqldb: after routing, TLS SNI follows the NEW routed hostname,
	// not the original gateway. The driver has already retargeted host_ by the
	// time this lambda runs, and EstablishSession defaults its SNI to host_.
	const bool ok = RunWithRoutingHops([&]() -> LoginAttemptOutcome {
		// Step 1: PRELOGIN handshake with FEDAUTHREQUIRED
		PreloginRequest request;
		request.fedauth_required = true;  // SNI stays the host dialled
		if (!EstablishSession(request)) {
			return LoginAttemptOutcome::Failure;
		}
		// Step 2: LOGIN7 with FEDAUTH feature extension
		return DoLogin7WithFedAuth(database, fedauth_token, app_name);
	});
	if (!ok) {
		// The login failed, so this connection is not "in" any database. Leaving
		// the attempted name behind would weaken GetDatabase() from "the database
		// this connection is logged into" to "the last one tried".
		database_.clear();
		return false;
	}

	UpdateLastUsed();
	MSSQL_CONN_DEBUG_LOG(1, "AuthenticateWithFedAuth: Azure AD authentication successful");
	return true;
}

LoginAttemptOutcome TdsConnection::DoLogin7WithFedAuth(const std::string &database,
													   const std::vector<uint8_t> &fedauth_token,
													   const std::string &app_name) {
	// Get local hostname for LOGIN7 HostName field (per go-mssqldb: HostName = client workstation)
	std::string client_hostname = GetClientHostname();
	// Spec 047 FR-014: LOGIN7 program_name from caller (already clamped). Empty
	// preserves the prior extension default.
	const std::string login7_app_name = app_name.empty() ? "DuckDB MSSQL Extension" : app_name;

	// ADAL workflow (per go-mssqldb):
	// 1. Send LOGIN7 with small ADAL FEDAUTH extension (no token)
	// 2. Server responds with FEDAUTHINFO token containing STS URL
	// 3. Client sends token in separate FEDAUTH_TOKEN packet
	// 4. Server responds with LOGINACK or ROUTING

	MSSQL_CONN_DEBUG_LOG(
		1, "DoLogin7WithFedAuth: sending LOGIN7 with ADAL FEDAUTH, db='%s', echo=%d, client='%s', server='%s'",
		database.c_str(), fedauth_echo_ ? 1 : 0, client_hostname.c_str(), tds_server_name_.c_str());

	// Step 1: Send LOGIN7 with ADAL FEDAUTH extension (no token embedded)
	TdsPacket login = TdsProtocol::BuildLogin7WithADAL(client_hostname, tds_server_name_, database, fedauth_echo_,
													   login7_app_name, requested_packet_size_, RequestedFeatures());
	login.SetPacketId(next_packet_id_++);

	// Debug: dump LOGIN7 payload (last 20 bytes should contain FEDAUTH extension)
	if (GetMssqlDebugLevel() >= 2) {
		const auto &payload = login.GetPayload();
		MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: LOGIN7 payload size=%zu", payload.size());
		if (payload.size() > 20) {
			std::string hex_dump;
			// Last 20 bytes (feature extension area)
			for (size_t i = payload.size() - 20; i < payload.size(); i++) {
				char buf[4];
				snprintf(buf, sizeof(buf), "%02x ", payload[i]);
				hex_dump += buf;
			}
			MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: LOGIN7 last 20 bytes: %s", hex_dump.c_str());
		}
	}

	if (!socket_->SendPacket(login)) {
		last_error_ = "Failed to send LOGIN7: " + socket_->GetLastError();
		return LoginAttemptOutcome::Failure;
	}

	MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: LOGIN7 with ADAL sent, waiting for FEDAUTHINFO response...");

	// Step 2: Receive response (should contain FEDAUTHINFO token)
	std::vector<uint8_t> response;
	if (!socket_->ReceiveMessage(response, connect_timeout_seconds_ * 1000, TDS_CONTROL_MESSAGE_MAX)) {
		last_error_ = "Failed to receive LOGIN7 response: " + socket_->GetLastError();
		MSSQL_CONN_DEBUG_LOG(1, "DoLogin7WithFedAuth: ReceiveMessage failed: %s", last_error_.c_str());
		return LoginAttemptOutcome::Failure;
	}

	MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: received %zu bytes response", response.size());

	// Debug: dump first 150 bytes of LOGIN7 response
	if (GetMssqlDebugLevel() >= 2) {
		std::string hex_dump;
		for (size_t i = 0; i < std::min<size_t>(150, response.size()); i++) {
			char buf[4];
			snprintf(buf, sizeof(buf), "%02x ", response[i]);
			hex_dump += buf;
		}
		MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: response bytes (first 150): %s", hex_dump.c_str());
	}

	LoginResponse login_response = TdsProtocol::ParseLoginResponse(response);
	NoteFeatureAcks(login_response);

	// Check if we received FEDAUTHINFO token (ADAL workflow)
	if (login_response.has_fedauth_info) {
		MSSQL_CONN_DEBUG_LOG(1, "DoLogin7WithFedAuth: received FEDAUTHINFO, STS_URL='%s', SPN='%s'",
							 login_response.sts_url.c_str(), login_response.server_spn.c_str());

		// Step 3: Send token in FEDAUTH_TOKEN packet(s)
		// Use multi-packet function to handle large tokens that exceed TDS packet size limit
		MSSQL_CONN_DEBUG_LOG(1, "DoLogin7WithFedAuth: sending FEDAUTH_TOKEN packet(s), token_size=%zu",
							 fedauth_token.size());

		std::vector<TdsPacket> token_packets = TdsProtocol::BuildFedAuthTokenMultiPacket(fedauth_token);
		// Per go-mssqldb: packet sequence resets to 1 for each new message type
		uint8_t packet_id = 1;
		for (auto &pkt : token_packets) {
			pkt.SetPacketId(packet_id++);
		}

		MSSQL_CONN_DEBUG_LOG(1, "DoLogin7WithFedAuth: FEDAUTH_TOKEN split into %zu packet(s)", token_packets.size());

		// Debug: dump first FEDAUTH_TOKEN packet (header + first 20 bytes of payload)
		if (GetMssqlDebugLevel() >= 2 && !token_packets.empty()) {
			auto serialized = token_packets[0].Serialize();
			std::string hex_header;
			for (size_t i = 0; i < std::min<size_t>(8, serialized.size()); i++) {
				char buf[4];
				snprintf(buf, sizeof(buf), "%02x ", serialized[i]);
				hex_header += buf;
			}
			MSSQL_CONN_DEBUG_LOG(2,
								 "DoLogin7WithFedAuth: FEDAUTH_TOKEN[0] TDS header: %s (type=0x%02x, status=0x%02x, "
								 "len=%d, pktid=%d)",
								 hex_header.c_str(), static_cast<uint8_t>(token_packets[0].GetType()),
								 static_cast<uint8_t>(token_packets[0].GetStatus()), token_packets[0].GetLength(),
								 token_packets[0].GetPacketId());

			// Do NOT log token payload bytes - even partial hex of the JWT is a credential
			// leak per security audit. Log size only.
			const auto &payload = token_packets[0].GetPayload();
			MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: FEDAUTH_TOKEN[0] payload size=%zu bytes (contents redacted)",
								 payload.size());
		}

		// Send all packets
		for (size_t i = 0; i < token_packets.size(); i++) {
			if (!socket_->SendPacket(token_packets[i])) {
				last_error_ =
					"Failed to send FEDAUTH_TOKEN packet " + std::to_string(i) + ": " + socket_->GetLastError();
				return LoginAttemptOutcome::Failure;
			}
		}

		MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: FEDAUTH_TOKEN sent, waiting for LOGINACK...");

		// Step 4: Receive final response (LOGINACK or ROUTING)
		response.clear();
		if (!socket_->ReceiveMessage(response, connect_timeout_seconds_ * 1000, TDS_CONTROL_MESSAGE_MAX)) {
			last_error_ = "Failed to receive LOGINACK after FEDAUTH_TOKEN: " + socket_->GetLastError();
			MSSQL_CONN_DEBUG_LOG(1, "DoLogin7WithFedAuth: ReceiveMessage after token failed: %s", last_error_.c_str());
			return LoginAttemptOutcome::Failure;
		}

		MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: received %zu bytes final response", response.size());

		// Debug dump final response
		if (GetMssqlDebugLevel() >= 2) {
			std::string hex_dump;
			for (size_t i = 0; i < std::min<size_t>(150, response.size()); i++) {
				char buf[4];
				snprintf(buf, sizeof(buf), "%02x ", response[i]);
				hex_dump += buf;
			}
			MSSQL_CONN_DEBUG_LOG(2, "DoLogin7WithFedAuth: final response bytes (first 150): %s", hex_dump.c_str());
		}

		// Parse final response
		login_response = TdsProtocol::ParseLoginResponse(response);
		NoteFeatureAcks(login_response);
	}

	// Routing is checked BEFORE success (spec 068 D1). A gateway may answer the
	// token with ROUTING + DONE and no LOGINACK -- legal per [MS-TDS], and the
	// session on this socket is unusable either way. Reading `success` first (as
	// this did until spec 068) turned that answer into "Azure AD authentication
	// failed" and the hop loop never saw the redirect.
	if (login_response.has_routing) {
		has_routing_ = true;
		routed_server_ = login_response.routed_server;
		routed_port_ = login_response.routed_port;
		MSSQL_CONN_DEBUG_LOG(1, "DoLogin7WithFedAuth: ROUTING requested to %s:%d (loginack=%d)", routed_server_.c_str(),
							 routed_port_, login_response.success ? 1 : 0);
		return LoginAttemptOutcome::Route;
	}

	// Check for success
	if (!login_response.success) {
		last_error_number_ = login_response.error_number;
		last_error_state_ = login_response.error_state;
		if (login_response.error_number > 0) {
			last_error_ = "Azure AD authentication failed (error " + std::to_string(login_response.error_number) +
						  "): " + login_response.error_message;
		} else {
			last_error_ = "Azure AD authentication failed: " + login_response.error_message;
		}
		return LoginAttemptOutcome::Failure;
	}

	NoteAcknowledgedVersion(login_response.tds_version);
	spid_ = login_response.spid;
	negotiated_packet_size_ = login_response.negotiated_packet_size;
	ApplyNegotiatedFraming();

	MSSQL_CONN_DEBUG_LOG(1, "DoLogin7WithFedAuth: Azure AD login successful, spid=%d, packet_size=%d", spid_,
						 negotiated_packet_size_);

	return LoginAttemptOutcome::Success;
}

//===----------------------------------------------------------------------===//
// AuthenticateIntegrated -- Spec 042 (Phase 2 scaffolding)
//
// Drives the SPNEGO / Kerberos / SSPI login flow:
//   1. PRELOGIN (encryption negotiation; same as SQL auth)
//   2. LOGIN7 with fIntSecurity bit set and InitialBytes() in SSPI field
//   3. While server returns a 0xED SSPI token: call NextBytes(blob), if the
//      returned blob is non-empty send it in an SSPI Message packet and read
//      the next response.
//   4. Terminate on LOGINACK + DONE, surfacing any 0xAA ERROR token verbatim.
//
// Phase 2 wires the loop and validates the LOGIN7 builder + 0xED parser.
// Phase 3/4 provides the concrete Krb5Authenticator / WinSspiAuthenticator
// implementations. Without one, this returns a clear error per FR-012.
//
// Spec 068 D3: the authenticator arrives as a FACTORY, not an instance. The
// credential is bound to the target's SPN, so a routing hop must obtain a
// service ticket for the ROUTED host -- reusing the gateway's blob would fail
// validation on the new server. The factory is called once per attempt; a
// non-routed login therefore behaves exactly as before (one fresh authenticator
// per connection, spec 042 semantics preserved).
//===----------------------------------------------------------------------===//
bool TdsConnection::AuthenticateIntegrated(const std::string &database, AuthenticatorFactory authenticator_factory,
										   const std::string &app_name, size_t login7_max_packet, bool explicit_spn) {
	// Validate the (DuckDB-setting-sourced) fragmentation boundary. 0 or an
	// out-of-range value falls back to the 4096 pre-negotiation default; small
	// in-range values are the TEST hook to force the multi-packet path. The
	// floor leaves room for the 8-byte TDS header. (issue #138)
	const size_t login7_fragment_size = (login7_max_packet >= 256 && login7_max_packet <= TDS_MAX_PACKET_SIZE)
											? login7_max_packet
											: TDS_DEFAULT_PACKET_SIZE;
	if (state_.load() != ConnectionState::Authenticating) {
		last_error_ = "Cannot authenticate: not in Authenticating state";
		return false;
	}

	// Initialize the LOGIN7 ServerName to the host we dialled; a routing hop
	// replaces it with the routed "hostname\instance" form.
	tds_server_name_ = host_;
	// See Authenticate(): set before the driver publishes state_ == Idle.
	database_ = database;

	bool first_attempt = true;
	const bool ok = RunWithRoutingHops([&]() -> LoginAttemptOutcome {
		// Step 0: a fresh authenticator for THIS target. On a hop the SPN
		// follows the routed host (an explicit service_principal_name= override
		// is honoured verbatim by the strategy factory, so it survives hops).
		if (!first_attempt && !explicit_spn && IsNumericAddress(host_)) {
			last_error_ = "MSSQL Kerberos auth failed: the login was routed to the IP address " + host_ + ":" +
						  std::to_string(port_) +
						  ", and integrated authentication asks for a ticket by the server's name. Give it: "
						  "service_principal_name=MSSQLSvc/<fqdn>:<port>";
			return LoginAttemptOutcome::Failure;
		}
		std::shared_ptr<IAuthenticator> authenticator;
		if (authenticator_factory) {
			authenticator = authenticator_factory(host_, port_);
		}
		if (!authenticator) {
			if (first_attempt) {
				last_error_ =
					"MSSQL Error: This build of the mssql extension was compiled without Kerberos / SSPI support. "
					"Rebuild with -DENABLE_KRB5=ON or use SQL authentication.";
			} else {
				// A hop-specific failure: the ticket for the routed host could
				// not be obtained. Name the target so a field report is
				// diagnosable in one round (the default SPN derivation is
				// MSSQLSvc/<host>:<port>; an explicit service_principal_name=
				// overrides it).
				last_error_ = "MSSQL Kerberos auth failed: could not build an authenticator for routed server " +
							  host_ + ":" + std::to_string(port_) + " (expected SPN MSSQLSvc/" + host_ + ":" +
							  std::to_string(port_) + " unless service_principal_name= overrides it)";
			}
			return LoginAttemptOutcome::Failure;
		}
		first_attempt = false;

		// Step 1: PRELOGIN (encryption only; integrated auth does NOT set FEDAUTHREQUIRED)
		if (!EstablishSession(PreloginRequest())) {
			return LoginAttemptOutcome::Failure;
		}

		// Step 2: Initial SPNEGO blob from the authenticator.
		std::vector<uint8_t> initial_blob;
		try {
			initial_blob = authenticator->InitialBytes();
		} catch (const std::exception &e) {
			// Authenticator already prefixes with "MSSQL Kerberos auth failed:";
			// just propagate verbatim to avoid double-prefixing.
			last_error_ = e.what();
			return LoginAttemptOutcome::Failure;
		}
		if (initial_blob.empty()) {
			last_error_ = "MSSQL Kerberos auth failed: authenticator returned empty initial SPNEGO blob";
			return LoginAttemptOutcome::Failure;
		}

		// Step 3: LOGIN7 with SSPI field populated. The HostName field is the
		// CLIENT workstation name (per [MS-TDS] 2.2.6.4 -- surfaces in
		// sys.dm_exec_sessions.host_name, sp_who, audit logs); the ServerName
		// field is the destination. Passing host_ (the destination) into both
		// positions makes DBA tooling see every connection as if the server were
		// connecting to itself. spec 042 ultrareview bug_029.
		const std::string client_hostname = GetClientHostname();
		MSSQL_CONN_DEBUG_LOG(
			1, "AuthenticateIntegrated: sending LOGIN7 with SSPI blob (%zu bytes), client_host='%s', db='%s'",
			initial_blob.size(), client_hostname.c_str(), database.c_str());
		// Spec 047 FR-014: LOGIN7 program_name from caller (already clamped). Empty
		// preserves the prior extension default.
		const std::string login7_app_name = app_name.empty() ? "DuckDB MSSQL Extension" : app_name;
		TdsPacket login = TdsProtocol::BuildLogin7WithSSPI(
			client_hostname, tds_server_name_.empty() ? host_ : tds_server_name_, database, initial_blob,
			login7_app_name, requested_packet_size_, RequestedFeatures());

		// A Kerberos LOGIN7 carrying a real Active Directory PAC routinely exceeds
		// the 4096-byte pre-negotiation packet size. LOGIN7 is sent before
		// packet-size negotiation completes, so it MUST be fragmented to the default
		// packet size with EOM on the last packet only -- otherwise SQL Server
		// TCP-resets the connection while we read the response. issue #138.
		std::vector<TdsPacket> login_packets = TdsProtocol::SplitIntoPackets(login, login7_fragment_size);
		MSSQL_CONN_DEBUG_LOG(1,
							 "AuthenticateIntegrated: LOGIN7 payload=%zu bytes -> %zu TDS packet(s) (max_packet=%zu)",
							 login.GetPayload().size(), login_packets.size(), login7_fragment_size);
		for (size_t i = 0; i < login_packets.size(); i++) {
			TdsPacket &pkt = login_packets[i];
			pkt.SetPacketId(next_packet_id_++);
			if (!socket_->SendPacket(pkt)) {
				last_error_ = "Failed to send LOGIN7 (integrated) packet " + std::to_string(i + 1) + "/" +
							  std::to_string(login_packets.size()) + ": " + socket_->GetLastError();
				return LoginAttemptOutcome::Failure;
			}
		}

		// Step 4: Continuation loop on 0xED SSPI tokens.
		constexpr int MAX_SSPI_ROUNDS = 8;	// SPNEGO with cross-realm trust typically 2-3 rounds
		for (int round = 0; round < MAX_SSPI_ROUNDS; round++) {
			std::vector<uint8_t> response;
			if (!socket_->ReceiveMessage(response, connect_timeout_seconds_ * 1000, TDS_CONTROL_MESSAGE_MAX)) {
				last_error_ = "Failed to receive LOGIN7 response (integrated): " + socket_->GetLastError();
				return LoginAttemptOutcome::Failure;
			}

			LoginResponse login_response = TdsProtocol::ParseLoginResponse(response);
			NoteFeatureAcks(login_response);

			// Routing outranks BOTH the success branch and the no-SSPI-token
			// rejection below (spec 068 D1). A routed answer can arrive at any
			// round, and one without an SSPI token would otherwise be reported
			// as "auth rejected by server (no SSPI token, no LOGINACK)".
			if (login_response.has_routing) {
				has_routing_ = true;
				routed_server_ = login_response.routed_server;
				routed_port_ = login_response.routed_port;
				MSSQL_CONN_DEBUG_LOG(1, "AuthenticateIntegrated: ROUTING requested to %s:%d (loginack=%d)",
									 routed_server_.c_str(), routed_port_, login_response.success ? 1 : 0);
				// Release this hop's GSSAPI/SSPI context before the next hop
				// builds its own -- otherwise every hop leaks one.
				authenticator->Free();
				return LoginAttemptOutcome::Route;
			}

			if (login_response.success) {
				NoteAcknowledgedVersion(login_response.tds_version);
				spid_ = login_response.spid;
				negotiated_packet_size_ = login_response.negotiated_packet_size;
				ApplyNegotiatedFraming();
				MSSQL_CONN_DEBUG_LOG(1, "AuthenticateIntegrated: success after %d round(s), spid=%d, packet_size=%d",
									 round + 1, spid_, negotiated_packet_size_);
				authenticator->Free();
				return LoginAttemptOutcome::Success;
			}

			if (!login_response.has_sspi_token) {
				// No continuation requested and no LOGINACK -- server rejected the auth.
				last_error_number_ = login_response.error_number;
				last_error_state_ = login_response.error_state;
				if (login_response.error_number > 0) {
					last_error_ = "MSSQL Kerberos auth rejected by server (error " +
								  std::to_string(login_response.error_number) + "): " + login_response.error_message;
				} else if (!login_response.error_message.empty()) {
					last_error_ = "MSSQL Kerberos auth rejected: " + login_response.error_message;
				} else {
					last_error_ = "MSSQL Kerberos auth rejected by server (no SSPI token, no LOGINACK)";
				}
				return LoginAttemptOutcome::Failure;
			}

			// Continue the SPNEGO negotiation.
			std::vector<uint8_t> next_blob;
			try {
				next_blob = authenticator->NextBytes(login_response.sspi_token);
			} catch (const std::exception &e) {
				// Authenticator already prefixes; just propagate verbatim.
				last_error_ = e.what();
				return LoginAttemptOutcome::Failure;
			}

			if (next_blob.empty()) {
				// SPNEGO complete on our side but server hasn't sent LOGINACK yet --
				// just read the next message in the next loop iteration.
				MSSQL_CONN_DEBUG_LOG(2, "AuthenticateIntegrated: round %d -- authenticator complete, awaiting LOGINACK",
									 round + 1);
				continue;
			}

			MSSQL_CONN_DEBUG_LOG(2, "AuthenticateIntegrated: round %d -- sending continuation blob (%zu bytes)",
								 round + 1, next_blob.size());
			// Continuation tokens are usually small, but fragment defensively to the
			// same boundary as the initial LOGIN7 for the same reason (#138).
			TdsPacket sspi_msg = TdsProtocol::BuildSSPIMessage(next_blob);
			std::vector<TdsPacket> sspi_packets = TdsProtocol::SplitIntoPackets(sspi_msg, login7_fragment_size);
			for (size_t i = 0; i < sspi_packets.size(); i++) {
				TdsPacket &pkt = sspi_packets[i];
				pkt.SetPacketId(next_packet_id_++);
				if (!socket_->SendPacket(pkt)) {
					last_error_ = "Failed to send SSPI continuation packet " + std::to_string(i + 1) + "/" +
								  std::to_string(sspi_packets.size()) + ": " + socket_->GetLastError();
					return LoginAttemptOutcome::Failure;
				}
			}
		}

		last_error_ = "MSSQL Kerberos auth failed: SPNEGO did not converge in " + std::to_string(MAX_SSPI_ROUNDS) +
					  " rounds (possible cross-realm misconfiguration)";
		return LoginAttemptOutcome::Failure;
	});
	if (!ok) {
		// The login failed, so this connection is not "in" any database. Leaving
		// the attempted name behind would weaken GetDatabase() from "the database
		// this connection is logged into" to "the last one tried".
		database_.clear();
		return false;
	}

	UpdateLastUsed();
	return true;
}

LoginAttemptOutcome TdsConnection::DoLogin7(const std::string &username, const std::string &password,
											const std::string &database, const std::string &app_name) {
	MSSQL_CONN_DEBUG_LOG(1, "DoLogin7: starting authentication for user='%s', db='%s'", username.c_str(),
						 database.c_str());
	// Spec 047 FR-014: LOGIN7 program_name from caller (already clamped). Empty
	// preserves the prior extension default.
	const std::string login7_app_name = app_name.empty() ? "DuckDB MSSQL Extension" : app_name;
	// ServerName goes in as its own argument rather than by overwriting `host`:
	// BuildLogin7 mirrors its first argument into BOTH HostName and ServerName,
	// so passing the routed "hostname\instance" form as `host` would have moved
	// HostName too -- a different field with a different meaning ([MS-TDS]
	// 2.2.6.4: client workstation, not destination). A routing hop leaves the
	// instance form in tds_server_name_ while host_ holds the instance-STRIPPED
	// name used for DNS/TCP; before spec 068 only host_ existed here, so a
	// routed named instance received the wrong ServerName. On a first attempt
	// the driver sets tds_server_name_ = host_, leaving a non-routed login
	// byte-identical to the pre-068 packet.
	//
	// tds_server_name_ is passed RAW: an empty one means "mirror host", and
	// that rule lives in BuildLogin7 alone. Re-applying it here as well would
	// put the same fallback in two places, free to disagree the moment a caller
	// passes a `host` that is not host_.
	// Request our configured frame size. The server answers with
	// min(requested, its own maximum) via the PACKETSIZE ENVCHANGE — it never
	// raises the value on its own, so asking for the 4096 default (as this did
	// unconditionally before spec 055) pinned every packet in both directions
	// at 4096 for the life of the connection.
	TdsPacket login = TdsProtocol::BuildLogin7(host_, username, password, database, login7_app_name,
											   requested_packet_size_, RequestedFeatures(), tds_server_name_);
	login.SetPacketId(next_packet_id_++);

	if (!socket_->SendPacket(login)) {
		last_error_ = "Failed to send LOGIN7: " + socket_->GetLastError();
		return LoginAttemptOutcome::Failure;
	}

	std::vector<uint8_t> response;
	if (!socket_->ReceiveMessage(response, connect_timeout_seconds_ * 1000, TDS_CONTROL_MESSAGE_MAX)) {
		last_error_ = "Failed to receive LOGIN7 response: " + socket_->GetLastError();
		return LoginAttemptOutcome::Failure;
	}

	// Debug dump of the login response, mirroring DoLogin7WithFedAuth. The
	// fedauth-path dump is what cracked the Synapse DONEINPROC-before-LOGINACK
	// case (issues #88/#164); SQL-auth failures had no byte-level view at all.
	MSSQL_CONN_DEBUG_LOG(2, "DoLogin7: received %zu bytes response", response.size());
	if (GetMssqlDebugLevel() >= 2) {
		std::string hex_dump;
		for (size_t i = 0; i < std::min<size_t>(150, response.size()); i++) {
			char buf[4];
			snprintf(buf, sizeof(buf), "%02x ", response[i]);
			hex_dump += buf;
		}
		MSSQL_CONN_DEBUG_LOG(2, "DoLogin7: response bytes (first 150): %s", hex_dump.c_str());
	}

	LoginResponse login_response = TdsProtocol::ParseLoginResponse(response);
	NoteFeatureAcks(login_response);

	// Routing outranks success (spec 068 D1). Azure SQL under the Redirect
	// connection policy, Azure SQL Managed Instance and AlwaysOn read-intent
	// routing all answer a SQL-auth LOGIN7 with ENVCHANGE 20 -- with or without
	// a LOGINACK beside it. Before spec 068 this code never read the routing
	// fields at all: the with-LOGINACK shape "succeeded" against the gateway,
	// silently, and the without-LOGINACK shape failed as a login error.
	if (login_response.has_routing) {
		has_routing_ = true;
		routed_server_ = login_response.routed_server;
		routed_port_ = login_response.routed_port;
		MSSQL_CONN_DEBUG_LOG(1, "DoLogin7: ROUTING requested to %s:%d (loginack=%d)", routed_server_.c_str(),
							 routed_port_, login_response.success ? 1 : 0);
		return LoginAttemptOutcome::Route;
	}

	if (!login_response.success) {
		last_error_number_ = login_response.error_number;
		last_error_state_ = login_response.error_state;
		if (login_response.error_number > 0) {
			// Include the ERROR-token State byte: for 18456 it is the only field
			// that distinguishes a bad password from an inaccessible default/initial
			// database or a disabled login (issue #164).
			last_error_ = "Authentication failed (error " + std::to_string(login_response.error_number) + ", state " +
						  std::to_string(login_response.error_state) + "): " + login_response.error_message;
		} else {
			last_error_ = "Authentication failed: " + login_response.error_message;
		}
		return LoginAttemptOutcome::Failure;
	}

	NoteAcknowledgedVersion(login_response.tds_version);
	spid_ = login_response.spid;
	// Use server-negotiated packet size from ENVCHANGE, or keep default if not received
	negotiated_packet_size_ = login_response.negotiated_packet_size;
	ApplyNegotiatedFraming();
	MSSQL_CONN_DEBUG_LOG(1, "DoLogin7: authentication successful, spid=%d, packet_size=%d", spid_,
						 negotiated_packet_size_);

	return LoginAttemptOutcome::Success;
}

void TdsConnection::ApplyNegotiatedFraming() {
	if (!socket_) {
		return;
	}
	// Keep the staging buffer at a fixed byte budget rather than a fixed frame
	// count: at the 4096 default that is many frames per recv(), and at the
	// 32767 maximum it is still two, so a larger frame never costs more memory
	// per connection than a small one. With a pool of 64 connections the budget
	// below is the whole receive-side footprint.
	uint32_t packet_size = negotiated_packet_size_;
	if (packet_size < TDS_MIN_PACKET_SIZE) {
		packet_size = static_cast<uint32_t>(TDS_DEFAULT_PACKET_SIZE);
	}
	uint32_t frames = static_cast<uint32_t>(TDS_RECV_BUFFER_TARGET_BYTES / packet_size);
	if (frames < TDS_RECV_MIN_FRAMES) {
		frames = TDS_RECV_MIN_FRAMES;
	}
	socket_->SetReceiveFraming(packet_size, frames);
	MSSQL_CONN_DEBUG_LOG(1, "ApplyNegotiatedFraming: frame=%u bytes, %u frames per read", packet_size, frames);
}

bool TdsConnection::IsAlive() const {
	ConnectionState current = state_.load(std::memory_order_acquire);
	return current != ConnectionState::Disconnected && socket_ && socket_->IsConnected();
}

bool TdsConnection::Ping(int timeout_ms) {
	// Can only ping from Idle state
	ConnectionState expected = ConnectionState::Idle;
	if (!state_.compare_exchange_strong(expected, ConnectionState::Executing)) {
		return state_.load() == ConnectionState::Executing;	 // Already executing is "alive"
	}

	TdsPacket ping = TdsProtocol::BuildPing();
	ping.SetPacketId(next_packet_id_++);

	bool success = false;
	if (socket_->SendPacket(ping)) {
		std::vector<uint8_t> response;
		if (socket_->ReceiveMessage(response, timeout_ms, TDS_CONTROL_MESSAGE_MAX)) {
			success = TdsProtocol::IsSuccessResponse(response);
		}
	}

	if (success) {
		state_.store(ConnectionState::Idle);
		UpdateLastUsed();
	} else {
		last_error_ = "Ping failed: " + socket_->GetLastError();
		state_.store(ConnectionState::Disconnected);
	}

	return success;
}

bool TdsConnection::HasPendingInput() const {
	return socket_ && socket_->HasPendingInput();
}

bool TdsConnection::ValidateWithPing() {
	// Quick check first
	if (!IsAlive()) {
		return false;
	}

	// Full ping validation
	return Ping();
}

void TdsConnection::Close() {
	ConnectionState current = state_.load();
	if (current == ConnectionState::Disconnected) {
		return;
	}

	// If executing, try to cancel first
	if (current == ConnectionState::Executing) {
		try {
			SendAttention();
			WaitForAttentionAck(CANCELLATION_TIMEOUT * 1000);
		} catch (...) {
			// No memory to read the answer. A connection being closed needs none, and what closes it -- a destructor,
			// the pool under its lock -- must go on (spec 103 D6).
		}
	}

	if (socket_) {
		socket_->Close();
	}

	state_.store(ConnectionState::Disconnected);
	spid_ = 0;
	// This connection is no longer logged in anywhere, so it is no longer "in"
	// a database either -- same reason spid_ is zeroed here.
	//
	// Scope, precisely: database_ is cleared on the DELIBERATE teardown (here)
	// and on the failed-login paths. It is NOT a class-wide invariant that
	// state_ == Disconnected implies an empty GetDatabase(): Ping, SendAttention,
	// WaitForAttentionAck, ExecuteBatch and ReceiveData all store Disconnected
	// directly, and the early return above means a connection that died
	// mid-query still reports its last database. Making that invariant real
	// would mean funnelling every one of those through a MarkDisconnected()
	// helper -- worth doing, but it is not this change's business.
	database_.clear();
}

bool TdsConnection::SendAttention() {
	ConnectionState expected = ConnectionState::Executing;
	if (!state_.compare_exchange_strong(expected, ConnectionState::Cancelling)) {
		return false;
	}

	TdsPacket attention = TdsProtocol::BuildAttention();
	attention.SetPacketId(next_packet_id_++);

	if (!socket_->SendPacket(attention)) {
		last_error_ = "Failed to send ATTENTION: " + socket_->GetLastError();
		state_.store(ConnectionState::Disconnected);
		return false;
	}

	return true;
}

bool TdsConnection::WaitForAttentionAck(int timeout_ms) {
	if (state_.load() != ConnectionState::Cancelling) {
		return false;
	}

	// What the cancelled statement still had to send comes first, and can be large: it is read a packet at a time and
	// not kept. The acknowledgement is a message's last token, so its last bytes are enough, whatever packets they came
	// in.
	uint8_t tail[TdsProtocol::DONE_TOKEN_SIZE];
	size_t tail_size = 0;
	auto start = std::chrono::steady_clock::now();

	while (true) {
		auto elapsed =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

		if (elapsed >= timeout_ms) {
			// Timeout - force disconnect
			last_error_ = "ATTENTION acknowledgment timeout";
			state_.store(ConnectionState::Disconnected);
			return false;
		}

		int remaining = timeout_ms - static_cast<int>(elapsed);
		TdsPacket packet;
		if (!socket_->ReceivePacket(packet, remaining)) {
			// Error receiving
			last_error_ = "No ATTENTION acknowledgment: " + socket_->GetLastError();
			state_.store(ConnectionState::Disconnected);
			return false;
		}
		const auto &payload = packet.GetPayload();
		const size_t taken = std::min(payload.size(), sizeof(tail));
		const size_t kept = std::min(tail_size, sizeof(tail) - taken);
		std::memmove(tail, tail + tail_size - kept, kept);
		std::copy(payload.end() - static_cast<std::ptrdiff_t>(taken), payload.end(), tail + kept);
		tail_size = kept + taken;
		if (!packet.IsEndOfMessage()) {
			continue;
		}
		if (TdsProtocol::EndsInAttentionAck(tail, tail_size)) {
			state_.store(ConnectionState::Idle);
			UpdateLastUsed();
			return true;
		}
		tail_size = 0;
	}
}

void TdsConnection::NoteExecutingHolder(const char *reason) {
	const char *label = reason ? reason : "(unnamed)";
	last_executing_reason_.store(label, std::memory_order_relaxed);
	last_executing_thread_.store(CurrentThreadTag(), std::memory_order_relaxed);
	MSSQL_CONN_STATE_LOG("conn=%p spid=%u -> Executing by '%s' thread=%llu", (void *)this, spid_, label,
						 (unsigned long long)LastExecutingThread());
}

bool TdsConnection::TransitionState(ConnectionState from, ConnectionState to, const char *reason) {
	const ConnectionState requested_from = from;
	const bool ok = state_.compare_exchange_strong(from, to);
	if (ok) {
		if (to == ConnectionState::Executing) {
			NoteExecutingHolder(reason);
		} else {
			MSSQL_CONN_STATE_LOG("conn=%p spid=%u %s -> %s by '%s' thread=%llu", (void *)this, spid_,
								 ConnectionStateToString(requested_from), ConnectionStateToString(to),
								 reason ? reason : "(unnamed)", (unsigned long long)CurrentThreadTag());
		}
		return true;
	}
	// `from` now holds what the state actually was — the CAS wrote it back.
	MSSQL_CONN_STATE_LOG("conn=%p spid=%u REFUSED %s -> %s by '%s' thread=%llu; state is %s, held by '%s' thread=%llu",
						 (void *)this, spid_, ConnectionStateToString(requested_from), ConnectionStateToString(to),
						 reason ? reason : "(unnamed)", (unsigned long long)CurrentThreadTag(),
						 ConnectionStateToString(from), LastExecutingReason() ? LastExecutingReason() : "(nobody)",
						 (unsigned long long)LastExecutingThread());
	return false;
}

bool TdsConnection::IsLongIdle() const {
	auto now = std::chrono::steady_clock::now();
	auto idle_duration = std::chrono::duration_cast<std::chrono::seconds>(now - last_used_at_).count();
	return idle_duration > LONG_IDLE_THRESHOLD;
}

void TdsConnection::SetTransactionDescriptor(const uint8_t *descriptor) {
	if (descriptor) {
		std::memcpy(transaction_descriptor_, descriptor, 8);
		has_transaction_descriptor_ = true;
		MSSQL_CONN_DEBUG_LOG(1, "SetTransactionDescriptor: %02x %02x %02x %02x %02x %02x %02x %02x",
							 transaction_descriptor_[0], transaction_descriptor_[1], transaction_descriptor_[2],
							 transaction_descriptor_[3], transaction_descriptor_[4], transaction_descriptor_[5],
							 transaction_descriptor_[6], transaction_descriptor_[7]);
	} else {
		std::memset(transaction_descriptor_, 0, 8);
		has_transaction_descriptor_ = false;
		MSSQL_CONN_DEBUG_LOG(1, "SetTransactionDescriptor: cleared");
	}
}

const uint8_t *TdsConnection::GetTransactionDescriptor() const {
	if (!has_transaction_descriptor_) {
		return nullptr;
	}
	return transaction_descriptor_;
}

void TdsConnection::ClearTransactionDescriptor() {
	std::memset(transaction_descriptor_, 0, 8);
	has_transaction_descriptor_ = false;
	MSSQL_CONN_DEBUG_LOG(1, "ClearTransactionDescriptor: cleared");
}

bool TdsConnection::ExecuteBatch(const std::string &sql, const char *reason) {
	return SendRequest(&sql, nullptr, reason);
}

bool TdsConnection::ExecuteRequest(const Request &request, const char *reason) {
	return SendRequest(&request.sql, request.BodyFor(vector_support_version_), reason);
}

bool TdsConnection::SendRequest(const std::string *sql_p, const std::vector<uint8_t> *rpc_body, const char *reason) {
	const std::string &sql = *sql_p;
	MSSQL_CONN_DEBUG_LOG(1, "ExecuteBatch: starting, state=%d, socket_connected=%d", static_cast<int>(state_.load()),
						 socket_ ? socket_->IsConnected() : -1);

	// Can only execute from Idle state
	ConnectionState expected = ConnectionState::Idle;
	if (!state_.compare_exchange_strong(expected, ConnectionState::Executing)) {
		// Name the holder. Without it this error says only that someone else has
		// the connection, which is where issue #356 spent five wrong hypotheses.
		last_error_ =
			"Cannot execute: connection not in Idle state (current: " + std::string(ConnectionStateToString(expected)) +
			")";
		if (const char *holder = LastExecutingReason()) {
			last_error_ += "; it was taken to Executing by '" + std::string(holder) + "' on thread " +
						   std::to_string(LastExecutingThread()) + ", this is thread " +
						   std::to_string(CurrentThreadTag());
		}
		MSSQL_CONN_STATE_LOG("conn=%p spid=%u REFUSED batch: state is %s, held by '%s' thread=%llu, this thread=%llu",
							 (void *)this, spid_, ConnectionStateToString(expected),
							 LastExecutingReason() ? LastExecutingReason() : "(nobody)",
							 (unsigned long long)LastExecutingThread(), (unsigned long long)CurrentThreadTag());
		MSSQL_CONN_DEBUG_LOG(1, "ExecuteBatch: FAILED - wrong state: %d", static_cast<int>(expected));
		return false;
	}
	NoteExecutingHolder(reason);

	// Build SQL_BATCH packet(s) using the server-negotiated packet size
	// This was received via ENVCHANGE during LOGIN7
	// Pass the transaction descriptor if one is set (from BEGIN TRANSACTION response)
	const uint8_t *txn_desc = has_transaction_descriptor_ ? transaction_descriptor_ : nullptr;
	std::vector<TdsPacket> packets =
		rpc_body ? TdsProtocol::BuildRpcMultiPacket(*rpc_body, negotiated_packet_size_, txn_desc)
				 : TdsProtocol::BuildSqlBatchMultiPacket(sql, negotiated_packet_size_, txn_desc);

	MSSQL_CONN_DEBUG_LOG(1, "ExecuteBatch: using transaction descriptor: %s",
						 has_transaction_descriptor_ ? "yes" : "no");

	MSSQL_CONN_DEBUG_LOG(1, "ExecuteBatch: sql_size=%zu, packet_count=%zu", sql.size(), packets.size());

	// If connection needs reset, set RESET_CONNECTION flag on the first packet
	if (needs_reset_ && !packets.empty()) {
		auto &first = packets[0];
		auto status = static_cast<uint8_t>(first.GetStatus()) | static_cast<uint8_t>(PacketStatus::RESET_CONNECTION);
		first.SetStatus(static_cast<PacketStatus>(status));
		needs_reset_ = false;
		MSSQL_CONN_DEBUG_LOG(1, "ExecuteBatch: RESET_CONNECTION flag set on first packet");
	}

	// For multi-packet messages:
	// - Over TLS: send each packet individually (some SQL Server versions have issues with combined)
	// - Over plain TCP: combine and send at once for efficiency
	if (packets.size() > 1) {
		bool use_combined = !socket_->IsTlsEnabled();
		uint8_t pkt_id = 1;

		if (use_combined) {
			// Plain TCP: combine all packets and send at once
			std::vector<uint8_t> combined;
			size_t total_size = 0;
			for (size_t i = 0; i < packets.size(); i++) {
				auto &packet = packets[i];
				packet.SetPacketId(pkt_id++);
				MSSQL_CONN_DEBUG_LOG(2,
									 "ExecuteBatch: preparing packet %zu/%zu, type=0x%02x, status=0x%02x, length=%u, "
									 "payload_size=%zu, eom=%d, pkt_id=%u",
									 i + 1, packets.size(), static_cast<unsigned>(packet.GetType()),
									 static_cast<unsigned>(packet.GetStatus()), packet.GetLength(),
									 packet.GetPayload().size(), packet.IsEndOfMessage(), packet.GetPacketId());
				std::vector<uint8_t> serialized = packet.Serialize();
				combined.insert(combined.end(), serialized.begin(), serialized.end());
				total_size += serialized.size();
			}
			MSSQL_CONN_DEBUG_LOG(2, "ExecuteBatch: sending %zu combined bytes", total_size);
			if (!socket_->Send(combined)) {
				last_error_ = "Failed to send multi-packet SQL_BATCH: " + socket_->GetLastError();
				state_.store(ConnectionState::Disconnected);
				return false;
			}
		} else {
			// TLS: send packets individually
			for (size_t i = 0; i < packets.size(); i++) {
				auto &packet = packets[i];
				packet.SetPacketId(pkt_id++);
				MSSQL_CONN_DEBUG_LOG(2,
									 "ExecuteBatch: sending TLS packet %zu/%zu, type=0x%02x, status=0x%02x, length=%u, "
									 "payload_size=%zu, eom=%d, pkt_id=%u",
									 i + 1, packets.size(), static_cast<unsigned>(packet.GetType()),
									 static_cast<unsigned>(packet.GetStatus()), packet.GetLength(),
									 packet.GetPayload().size(), packet.IsEndOfMessage(), packet.GetPacketId());
				if (!socket_->SendPacket(packet)) {
					last_error_ = "Failed to send TLS packet " + std::to_string(i + 1) + "/" +
								  std::to_string(packets.size()) + ": " + socket_->GetLastError();
					state_.store(ConnectionState::Disconnected);
					return false;
				}
			}
		}
	} else {
		// Single packet - send normally
		for (size_t i = 0; i < packets.size(); i++) {
			auto &packet = packets[i];
			packet.SetPacketId(next_packet_id_++);
			MSSQL_CONN_DEBUG_LOG(2,
								 "ExecuteBatch: sending packet %zu/%zu, type=0x%02x, status=0x%02x, length=%u, "
								 "payload_size=%zu, eom=%d, pkt_id=%u",
								 i + 1, packets.size(), static_cast<unsigned>(packet.GetType()),
								 static_cast<unsigned>(packet.GetStatus()), packet.GetLength(),
								 packet.GetPayload().size(), packet.IsEndOfMessage(), packet.GetPacketId());
			// Dump packet framing (TDS header + ALL_HEADERS) only -- this is what's
			// needed to debug packet boundaries / MARS / transaction descriptors.
			// We deliberately stop at 30 bytes (8-byte TDS header + 22-byte
			// ALL_HEADERS = full framing metadata, ZERO bytes of SQL text), so an
			// admin who enables MSSQL_DEBUG=3 cannot accidentally capture a
			// fragment of inline SQL containing credentials (e.g. `CREATE LOGIN
			// ... PASSWORD '...'`). See spec 042 security follow-up.
			if (i == 0 && GetMssqlDebugLevel() >= 3) {
				std::vector<uint8_t> serialized = packet.Serialize();
				std::string hex_dump;
				constexpr size_t kHeaderFramingBytes = 30;	// TDS header (8) + ALL_HEADERS (22)
				for (size_t j = 0; j < std::min<size_t>(kHeaderFramingBytes, serialized.size()); j++) {
					char buf[4];
					snprintf(buf, sizeof(buf), "%02x ", serialized[j]);
					hex_dump += buf;
				}
				MSSQL_CONN_DEBUG_LOG(3,
									 "ExecuteBatch: packet framing (TDS hdr + ALL_HEADERS, first %zu bytes): %s "
									 "(SQL text deliberately omitted)",
									 kHeaderFramingBytes, hex_dump.c_str());
			}
			if (!socket_->SendPacket(packet)) {
				last_error_ = "Failed to send SQL_BATCH: " + socket_->GetLastError();
				state_.store(ConnectionState::Disconnected);
				return false;
			}
		}
	}

	MSSQL_CONN_DEBUG_LOG(1, "ExecuteBatch: all packets sent");

	// Connection is now in Executing state, ready to receive response
	return true;
}

ssize_t TdsConnection::ReceiveData(uint8_t *buffer, size_t buffer_size, int timeout_ms) {
	ConnectionState current = state_.load();

	// Can receive data in Executing or Cancelling states
	if (current != ConnectionState::Executing && current != ConnectionState::Cancelling) {
		last_error_ = "Cannot receive: connection not in Executing or Cancelling state";
		return -1;
	}

	if (!socket_) {
		last_error_ = "Socket is null";
		return -1;
	}

	// Use the socket's receive method with timeout
	ssize_t received = socket_->Receive(buffer, buffer_size, timeout_ms);

	if (received < 0) {
		last_error_ = "Receive error: " + socket_->GetLastError();
		state_.store(ConnectionState::Disconnected);
	} else if (received == 0) {
		// Connection closed
		state_.store(ConnectionState::Disconnected);
	}

	return received;
}

}  // namespace tds
}  // namespace duckdb
