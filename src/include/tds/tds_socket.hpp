#pragma once

#include <chrono>
#include <memory>
#include <string>
#include "mssql_memory_hook.hpp"
#include "tds/tds_platform.hpp"
#include "tds/tls/tds_tls_context.hpp"
#include "tds_packet.hpp"
#include "tds_types.hpp"

struct addrinfo;

namespace duckdb {
namespace tds {

// Low-level TCP socket wrapper for TDS connections
// Supports both plaintext and TLS-encrypted communication
// Pure C++ with no DuckDB dependencies
class TdsSocket {
public:
	TdsSocket();
	// noexcept (spec 047 T046k): destructor body wraps Close().
	~TdsSocket() noexcept;

	// Non-copyable
	TdsSocket(const TdsSocket &) = delete;
	TdsSocket &operator=(const TdsSocket &) = delete;

	// Movable
	TdsSocket(TdsSocket &&other) noexcept;
	TdsSocket &operator=(TdsSocket &&other) noexcept;

	// Connection management
	bool Connect(const std::string &host, uint16_t port, int timeout_seconds);
	void Close();
	bool IsConnected() const;
	//! Whether anything waits to be read, not waiting for it: one poll() of the descriptor. On an idle connection,
	//! to which the server sends nothing unasked, that is the server's close (FIN, RST, a TLS close_notify) or bytes
	//! no reader took (issue #752: a session ended while it sat in the pool -- KILL, a restart, a failover -- was
	//! handed out, and its next request failed). Changes nothing: the caller decides (ConnectionPool's ping).
	bool HasPendingInput() const;

	// TLS support
	// Enable TLS encryption on an existing connected socket
	// Must be called after Connect() and before sending any encrypted data
	// The packet_id parameter is used to continue the TDS packet sequence during TLS handshake
	// (TLS handshake is wrapped in TDS PRELOGIN packets which need sequential packet IDs)
	// Optional sni_hostname overrides the default (host_) for TLS SNI - useful for Azure routing
	// Returns true on success, false on failure (check GetLastError())
	// tls_options (spec 074): whether and against which name the server certificate
	// is verified. The default verifies against the host dialled.
	bool EnableTls(uint8_t &packet_id, int timeout_ms = 30000, const std::string &sni_hostname = "",
				   const TlsOptions &tls_options = TlsOptions(), TlsFraming framing = TlsFraming::PreloginWrapped);
	// framing (spec 098): PreloginWrapped is the above. Direct is TDS 8.0's order -- the handshake on the
	// socket itself, before any TDS byte; packet_id is then not touched.
	// The ALPN protocol the server selected in the handshake ("" for none, or when TLS is off).
	std::string GetTlsAlpnSelected() const;

	// Check if TLS is currently enabled
	bool IsTlsEnabled() const;

	// Get TLS information (only valid when TLS is enabled)
	std::string GetTlsCipherSuite() const;
	std::string GetTlsVersion() const;
	std::string GetTlsKeyExchangeGroup() const;

	// Data transfer
	bool Send(const uint8_t *data, size_t length);
	bool Send(const std::vector<uint8_t> &data);
	bool SendPacket(const TdsPacket &packet);

	// Receive with timeout
	// Returns number of bytes received, 0 on timeout, -1 on error
	ssize_t Receive(uint8_t *buffer, size_t max_length, int timeout_ms);

	// Receive a complete TDS packet with timeout
	// Returns true if packet received, false on timeout/error
	bool ReceivePacket(TdsPacket &packet, int timeout_ms);

	//! View of the next packet's PAYLOAD, valid until the next receive call on
	//! this socket. Lets the streaming read path skip the copy into
	//! TdsPacket::payload_, which it immediately copied again.
	bool ReceivePayloadView(const uint8_t *&payload, size_t &payload_length, int timeout_ms);

	// Receive all packets until EOM (End Of Message)
	// Returns accumulated payload from all packets
	// timeout_ms is each read's, not the message's. A message past max_bytes ends the connection: the server decides
	// how long it is, and it is held whole.
	bool ReceiveMessage(std::vector<uint8_t> &message, int timeout_ms, size_t max_bytes);

	// Connection info
	const std::string &GetHost() const {
		return host_;
	}
	uint16_t GetPort() const {
		return port_;
	}
	int GetSocketFd() const {
		return fd_;
	}

	// Error handling
	const std::string &GetLastError() const {
		return last_error_;
	}
	//! True when EnableTls failed IN the handshake and GetLastError() is its full wording ("TLS handshake
	//! failed ..."), so a caller adds no prefix of its own. False for EnableTls's other failures.
	bool LastErrorIsHandshakeFailure() const {
		return handshake_failure_worded_;
	}

	// Clear receive buffer (useful before starting a new query)
	void ClearReceiveBuffer() {
		receive_len_ = 0;
		receive_pos_ = 0;
	}

	// Spec 055: size the receive staging buffer from the negotiated frame size.
	// Called once after login, when the frame size is actually known.
	//
	// Two things depended on the old fixed 4096 scratch: a 32 KB frame was
	// reassembled from eight recv() calls (the syscall count the larger frame was
	// meant to remove), and every completed packet triggered an erase() from the
	// front of receive_buffer_ — an O(n) memmove of everything still buffered.
	// Reading whole frames at a time and consuming through a cursor removes both.
	void SetReceiveFraming(uint32_t packet_size, uint32_t frames);

	//! What the receive buffer is allocated from (spec 102 D4; null: operator new). Before Connect. It may refuse
	//! until SetReceiveFraming has sized the buffer -- the connection is then not opened --, never after: a cancel
	//! reads through it.
	void SetMemory(std::shared_ptr<mssql::MemoryHook> memory);

private:
	// TDS 7.x: the TLS handshake inside PRELOGIN packets (EnableTls, TlsFraming::PreloginWrapped).
	bool HandshakeInPreloginPackets(uint8_t &packet_id, int timeout_ms, const TlsOptions &tls_options);

	int fd_;								 // Socket file descriptor (-1 if closed)
	std::string host_;						 // Remote hostname
	uint16_t port_;							 // Remote port
	bool connected_;						 // Connection status
	std::string last_error_;				 // Last error message
	bool handshake_failure_worded_ = false;	 // see LastErrorIsHandshakeFailure()

	// TLS context for encrypted connections (null when TLS is not enabled)
	std::unique_ptr<TlsTdsContext> tls_context_;

	// Internal receive buffer for partial packet handling.
	//
	// Its vector SIZE is capacity, not content — `receive_len_` says how much is
	// valid and `receive_pos_` how much has been consumed. Letting the vector's
	// own size track the content would mean resize() before every recv(), and
	// resize() value-initialises the bytes the recv() is about to overwrite:
	// a whole extra pass over the read buffer, every read, for nothing.
	//
	// A completed packet only advances the cursor; the tail is compacted to the
	// front once, when the cursor has caught up with the end (spec 055).
	std::shared_ptr<mssql::MemoryHook> memory_;	 // the buffer's; declared before it, so it outlives it
	mssql::HookedBuffer receive_buffer_;
	size_t receive_len_ = 0;
	size_t receive_pos_ = 0;

	//! Bytes per recv(). Not a buffer: reads go straight into the tail of
	//! receive_buffer_, which SetReceiveFraming sizes to hold one read plus a
	//! straddling frame.
	size_t recv_read_size_ = TDS_DEFAULT_PACKET_SIZE;

	//! Frame assembly. NextPacket is the single place TDS framing happens.
	const uint8_t *NextPacket(size_t &packet_length, int timeout_ms);
	//! recv() one read's worth into the tail of the assembly buffer.
	bool FillReceiveBuffer(int timeout_ms);
	//! NextPacket's two steps: the whole frame at the cursor, if the buffer holds one (`invalid`: its
	//! declared length is shorter than a header, the connection is done); the unread tail moved to the
	//! front before more is read.
	bool BufferedPacket(const uint8_t *&head, size_t &packet_length, bool &invalid);
	void CompactReceiveBuffer();

	//! Connect's steps: one resolved address tried (the socket left open on success), the wait for a
	//! connection under way, and the options every connected socket gets.
	bool ConnectAddress(const struct addrinfo &address, int addr_index, int timeout_seconds);
	bool AwaitConnect(int addr_index, int timeout_seconds);
	//! A failed dial's error as last_error_, unless it is a local failure (no route, no address of the
	//! family) and an address tried before left a reason already.
	void NoteDialError(int error);
	void ConfigureConnectedSocket();

	//! Send and Receive through the TLS layer, once it is enabled.
	bool SendTls(const uint8_t *data, size_t length);
	ssize_t ReceiveTls(uint8_t *buffer, size_t max_length, int timeout_ms);

	// Helper to set non-blocking mode
	bool SetNonBlocking(bool enable);

	// Helper to wait for socket ready (select/poll)
	bool WaitForReady(bool for_write, int timeout_ms);
};

// Would Connect dial `host` as an address, with no name lookup? getaddrinfo's own
// answer, so it covers every form the dial takes (10.1.2.3, ::1, fe80::1%en0, and
// the numeric spellings of an IPv4 address: 010.1.2.3, 167838211), where another
// parser would let one of them pass for a name. On Windows, after a Connect.
bool IsNumericAddress(const std::string &host);

}  // namespace tds
}  // namespace duckdb
