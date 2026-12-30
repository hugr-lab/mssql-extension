// test/cpp/test_tds_socket.cpp
//
// TdsSocket against loopback peers, with no SQL Server: the dial (Connect), plain send and receive, the
// frame assembly behind ReceivePacket / ReceiveMessage, the TLS handshake carried in PRELOGIN packets
// (EnableTls, against an in-process OpenSSL server that speaks the same framing) and the bytes after it,
// and TlsHandshakeTransport on its own over a socket pair.
//
// Every observation is also printed as a `note:` line, ports replaced. Built with -DTDS_SOCKET_TEST_NO_TRANSPORT
// against the code as it was before TdsSocket was split, the notes were the same but for the two regressions
// marked below, which that code fails (how the split was checked).
//
// Part of STANDALONE_TEST_SOURCES (`make test-cpp`), which CI runs.

#ifdef _WIN32
#include <cstdio>
int main() {
	std::printf("test_tds_socket: not built on Windows (CI runs the standalone list on POSIX)\n");
	return 0;
}
#else

#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <csignal>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "tds/tds_encryption.hpp"
#include "tds/tds_packet.hpp"
#include "tds/tds_socket.hpp"
#ifndef TDS_SOCKET_TEST_NO_TRANSPORT
#include "tds/tds_tls_handshake_transport.hpp"
#endif

using duckdb::tds::TDS_8_ALPN;
using duckdb::tds::TDS_CONTROL_MESSAGE_MAX;
using duckdb::tds::TdsPacket;
using duckdb::tds::TdsSocket;
using duckdb::tds::TlsFraming;
using duckdb::tds::TlsOptions;

namespace {

int failures = 0;
uint16_t noted_port = 0;  // replaced by <port> in the notes

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

void Note(const std::string &label, std::string value) {
	const std::string port = std::to_string(noted_port);
	for (size_t at = value.find(port); noted_port && at != std::string::npos; at = value.find(port)) {
		value.replace(at, port.size(), "<port>");
	}
	std::cout << "note: " << label << " = " << value << std::endl;
}

using Bytes = std::vector<uint8_t>;

bool WriteAll(int fd, const uint8_t *data, size_t length) {
	size_t done = 0;
	while (done < length) {
		const ssize_t n = ::send(fd, data + done, length - done, 0);
		if (n <= 0) {
			return false;
		}
		done += static_cast<size_t>(n);
	}
	return true;
}
bool WriteAll(int fd, const Bytes &b) {
	return WriteAll(fd, b.data(), b.size());
}

//! `length` bytes, or fewer when the peer closes first.
Bytes ReadUpTo(int fd, size_t length) {
	Bytes out(length);
	size_t done = 0;
	while (done < length) {
		const ssize_t n = ::recv(fd, out.data() + done, length - done, 0);
		if (n <= 0) {
			break;
		}
		done += static_cast<size_t>(n);
	}
	out.resize(done);
	return out;
}

//! A TDS packet: type, status, the payload's length in its header.
Bytes Packet(uint8_t type, uint8_t status, const Bytes &payload, uint8_t id = 1) {
	const size_t total = 8 + payload.size();
	Bytes p = {type, status, static_cast<uint8_t>(total >> 8), static_cast<uint8_t>(total), 0, 0, id, 0};
	p.insert(p.end(), payload.begin(), payload.end());
	return p;
}

Bytes Pattern(size_t length, uint8_t seed) {
	Bytes b(length);
	for (size_t i = 0; i < length; i++) {
		b[i] = static_cast<uint8_t>(seed + i * 7);
	}
	return b;
}

//! A listening loopback socket on a port the system picks.
struct Listener {
	int fd = -1;
	uint16_t port = 0;

	Listener() {
		fd = ::socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr;
		std::memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = 0;
		socklen_t len = sizeof(addr);
		if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || ::listen(fd, 8) != 0 ||
			::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
			std::cerr << "listener: could not listen on loopback" << std::endl;
			std::exit(2);
		}
		port = ntohs(addr.sin_port);
	}
	~Listener() {
		Close();
	}
	void Close() {
		if (fd >= 0) {
			::close(fd);
			fd = -1;
		}
	}
	int Accept() const {
		return ::accept(fd, nullptr, nullptr);
	}
};

//! A connected pair: the TdsSocket under test and the peer's descriptor.
struct Pair {
	Listener listener;
	TdsSocket socket;
	int peer = -1;

	Pair() {
		noted_port = listener.port;
		const bool connected = socket.Connect("127.0.0.1", listener.port, 5);
		peer = connected ? listener.Accept() : -1;
		if (peer < 0) {
			std::cerr << "pair: could not connect on loopback: " << socket.GetLastError() << std::endl;
			std::exit(2);
		}
	}
	~Pair() {
		ClosePeer();
	}
	void ClosePeer() {
		if (peer >= 0) {
			::close(peer);
			peer = -1;
		}
	}
};

//------------------------------------------------------------------------------
// Connect
//------------------------------------------------------------------------------
void TestConnect() {
	std::cout << "Connect" << std::endl;
	{
		Listener listener;
		noted_port = listener.port;
		TdsSocket socket;
		Check(!socket.IsConnected() && socket.GetSocketFd() == -1, "a new socket is not connected");
		const bool connected = socket.Connect("127.0.0.1", listener.port, 5);
		const int peer = listener.Accept();
		Check(connected && socket.IsConnected() && peer >= 0, "a listening loopback port is connected to");
		Check(socket.GetHost() == "127.0.0.1" && socket.GetPort() == listener.port && socket.GetSocketFd() >= 0,
			  "the socket keeps the host and the port it dialled");
		Note("connect ok error", socket.GetLastError());

		// Connecting again closes the first connection: its peer reads the end.
		Listener second;
		const bool again = socket.Connect("localhost", second.port, 5);
		const int second_peer = second.Accept();
		Check(again && socket.IsConnected() && second_peer >= 0 && socket.GetHost() == "localhost" &&
				  socket.GetPort() == second.port,
			  "a connected socket connects elsewhere, by name");
		Check(ReadUpTo(peer, 1).empty(), "and the first connection's peer sees it closed");
		socket.Close();
		Check(!socket.IsConnected() && socket.GetSocketFd() == -1, "Close leaves no descriptor");
		Check(ReadUpTo(second_peer, 1).empty(), "Close closes the connection");
		socket.Close();
		Check(!socket.IsConnected(), "closing twice is harmless");
		::close(peer);
		::close(second_peer);
	}
	{
		// A port nothing listens on: taken from a listener that is then closed.
		uint16_t port;
		{
			Listener listener;
			port = listener.port;
		}
		noted_port = port;
		TdsSocket socket;
		const auto start = std::chrono::steady_clock::now();
		const bool connected = socket.Connect("127.0.0.1", port, 5);
		const auto took =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		const std::string error = socket.GetLastError();
		Check(!connected && !socket.IsConnected() && socket.GetSocketFd() == -1, "a refused port is not connected to");
		Check(took < 3000, "and is refused at once, not after the timeout");
		{
			// The same port by name: localhost may resolve to ::1 and 127.0.0.1, every address tried; what is
			// reported is a refusal, not what a later address failed with locally (review of #610).
			TdsSocket by_name;
			const bool named = by_name.Connect("localhost", port, 5);
			Check(!named && by_name.GetLastError() == std::string("Connection failed: ") + std::strerror(ECONNREFUSED),
				  "by name too, the refusal is the reason (" + by_name.GetLastError() + ")");
		}
		// Regression: the wait for the connection sees the refusal as a socket error, and Connect used to
		// word every failed wait as "Connection timed out" -- which the ATTACH error then turned into advice
		// about firewalls. The socket's own error is the reason.
		Check(error == std::string("Connection failed: ") + std::strerror(ECONNREFUSED),
			  "and the error is the refusal, not a timeout (" + error + ")");
		Note("refused", error);
	}
	{
		TdsSocket socket;
		const bool connected = socket.Connect("no-such-host.invalid", 1433, 5);
		Check(!connected && !socket.IsConnected() && socket.GetLastError().find("Failed to resolve hostname: ") == 0,
			  "a name that does not resolve is reported as such (" + socket.GetLastError() + ")");
		Check(socket.GetHost() == "no-such-host.invalid" && socket.GetPort() == 1433,
			  "the host and port asked for are kept after a failure");
	}
	{
		// A failure after a success: the error of the attempt, not the connection kept.
		Listener listener;
		noted_port = listener.port;
		TdsSocket socket;
		const bool first = socket.Connect("127.0.0.1", listener.port, 5);
		const bool second = socket.Connect("no-such-host.invalid", 1433, 5);
		Check(first && !second && !socket.IsConnected(), "a failed reconnect leaves the socket closed");
	}
}

//------------------------------------------------------------------------------
// Plain send and receive
//------------------------------------------------------------------------------
void TestPlainIo() {
	std::cout << "Send / Receive" << std::endl;
	{
		Pair pair;
		const Bytes out = Pattern(100000, 3);  // more than a socket buffer takes at once
		Bytes got;
		std::thread reader([&]() { got = ReadUpTo(pair.peer, out.size()); });
		const bool sent = pair.socket.Send(out);
		if (!sent) {
			pair.socket.Close();  // the reader waits for every byte: end it with the connection (review of #610)
		}
		reader.join();
		Check(sent && got == out, "Send delivers every byte, in order");
		Check(pair.socket.Send(nullptr, 0), "an empty Send succeeds");

		uint8_t buffer[64];
		Check(pair.socket.Receive(buffer, sizeof(buffer), 50) == 0 && pair.socket.IsConnected(),
			  "Receive with nothing to read times out with 0, the connection kept");
		Note("receive timeout error", pair.socket.GetLastError());

		const Bytes in = Pattern(40, 9);
		WriteAll(pair.peer, in);
		const ssize_t n = pair.socket.Receive(buffer, sizeof(buffer), 2000);
		Check(n == 40 && Bytes(buffer, buffer + 40) == in, "Receive returns what the peer sent");
		WriteAll(pair.peer, Pattern(10, 1));
		Check(pair.socket.Receive(buffer, 4, 2000) == 4 && pair.socket.Receive(buffer, 64, 2000) == 6,
			  "Receive hands out no more than asked, the rest on the next call");

		pair.ClosePeer();
		const ssize_t closed = pair.socket.Receive(buffer, sizeof(buffer), 2000);
		Check(closed == -1 && !pair.socket.IsConnected(), "the peer closing is -1, and the socket no longer connected");
		Note("peer closed", pair.socket.GetLastError());
		Check(pair.socket.GetLastError().find("Connection closed by server") == 0, "and says the server closed it");
		Check(!pair.socket.Send(out) && pair.socket.GetLastError() == "Not connected",
			  "Send on it afterwards is refused as not connected");
		Check(pair.socket.Receive(buffer, sizeof(buffer), 10) == -1 && pair.socket.GetLastError() == "Not connected",
			  "and so is Receive");
	}
	{
		TdsSocket socket;
		uint8_t byte = 0;
		Check(!socket.Send(&byte, 1) && socket.GetLastError() == "Not connected" && socket.Receive(&byte, 1, 10) == -1,
			  "a socket never connected sends and receives nothing");
		TdsPacket packet;
		Check(!socket.ReceivePacket(packet, 10), "nor a packet");
	}
}

//------------------------------------------------------------------------------
// Frame assembly: ReceivePacket, ReceivePayloadView, ReceiveMessage
//------------------------------------------------------------------------------
void TestFraming() {
	std::cout << "Packets" << std::endl;
	{
		Pair pair;
		TdsPacket packet;
		Check(!pair.socket.ReceivePacket(packet, 50) && pair.socket.IsConnected(),
			  "no packet within the timeout: false, the connection kept");

		// Two packets in one write, then one split across two writes.
		const Bytes a = Pattern(20, 1), b = Pattern(300, 2), c = Pattern(5000, 3);
		Bytes both = Packet(0x04, 0x00, a);
		const Bytes second = Packet(0x04, 0x01, b);
		both.insert(both.end(), second.begin(), second.end());
		WriteAll(pair.peer, both);
		const Bytes third = Packet(0x04, 0x01, c);
		std::thread writer([&]() {
			WriteAll(pair.peer, third.data(), 3);  // not even a header
			std::this_thread::sleep_for(std::chrono::milliseconds(30));
			WriteAll(pair.peer, third.data() + 3, 2000);
			std::this_thread::sleep_for(std::chrono::milliseconds(30));
			WriteAll(pair.peer, third.data() + 2003, third.size() - 2003);
		});
		TdsPacket p1, p2, p3;
		const bool r1 = pair.socket.ReceivePacket(p1, 2000);
		const bool r2 = pair.socket.ReceivePacket(p2, 2000);
		const bool r3 = pair.socket.ReceivePacket(p3, 2000);
		writer.join();
		Check(r1 && p1.GetPayload() == a && !p1.IsEndOfMessage(), "the first of two packets read at once");
		Check(r2 && p2.GetPayload() == b && p2.IsEndOfMessage(), "the second, from what the first read left");
		Check(r3 && p3.GetPayload() == c, "a packet arriving in three pieces is assembled");

		// A packet one byte short is not a packet yet, nor is a header of seven bytes.
		const Bytes d = Pattern(64, 8);
		const Bytes fourth = Packet(0x04, 0x01, d);
		TdsPacket p4;
		WriteAll(pair.peer, fourth.data(), 7);
		const bool header_short = pair.socket.ReceivePacket(p4, 100);
		WriteAll(pair.peer, fourth.data() + 7, fourth.size() - 8);
		const bool byte_short = pair.socket.ReceivePacket(p4, 100);
		Check(!header_short && !byte_short && pair.socket.IsConnected(),
			  "seven bytes of a header, then a packet less its last byte: no packet yet, the connection kept");
		WriteAll(pair.peer, fourth.data() + fourth.size() - 1, 1);
		Check(pair.socket.ReceivePacket(p4, 2000) && p4.GetPayload() == d, "its last byte completes it");

		// A message of three packets, and the view of a payload.
		const Bytes m1 = Pattern(100, 4), m2 = Pattern(200, 5), m3 = Pattern(7, 6);
		WriteAll(pair.peer, Packet(0x04, 0x00, m1));
		WriteAll(pair.peer, Packet(0x04, 0x00, m2));
		WriteAll(pair.peer, Packet(0x04, 0x01, m3));
		Bytes message;
		Bytes expected = m1;
		expected.insert(expected.end(), m2.begin(), m2.end());
		expected.insert(expected.end(), m3.begin(), m3.end());
		Check(pair.socket.ReceiveMessage(message, 2000, TDS_CONTROL_MESSAGE_MAX) && message == expected,
			  "ReceiveMessage joins the payloads up to the end-of-message packet");
		WriteAll(pair.peer, Packet(0x04, 0x01, m2));
		const uint8_t *view = nullptr;
		size_t view_length = 0;
		Check(pair.socket.ReceivePayloadView(view, view_length, 2000) && view_length == m2.size() &&
				  Bytes(view, view + view_length) == m2,
			  "ReceivePayloadView is the payload, without its header");
		WriteAll(pair.peer, Packet(0x04, 0x01, Bytes()));
		TdsPacket empty;
		Check(pair.socket.ReceivePacket(empty, 2000) && empty.GetPayload().empty(), "a packet of a header alone");

		// A declared length shorter than the header ends the connection.
		const Bytes bad = {0x04, 0x01, 0x00, 0x03, 0, 0, 1, 0};
		WriteAll(pair.peer, bad);
		TdsPacket refused;
		Check(!pair.socket.ReceivePacket(refused, 2000) && !pair.socket.IsConnected(),
			  "a packet length shorter than the header is refused, and the connection done");
		Note("short packet", pair.socket.GetLastError());
		Check(pair.socket.GetLastError() == "Invalid TDS packet length: 3 is shorter than the 8-byte header",
			  "naming the length");
	}
	// Spec 103 D4: a length no packet can have ends the connection, whichever of the three readers meets it.
	for (const int length : {0, 7, 0x8000, 0xFFFF}) {
		for (int reader = 0; reader < 3; reader++) {
			Pair pair;
			// Behind a good packet, so that the reader is already inside the stream; 100 bytes of the bad one.
			Bytes wire = Packet(0x04, 0x00, Pattern(20, 1));
			const Bytes head = {0x04, 0x01, static_cast<uint8_t>(length >> 8), static_cast<uint8_t>(length), 0, 0,
								1,	  0};
			wire.insert(wire.end(), head.begin(), head.end());
			wire.resize(wire.size() + 92);
			WriteAll(pair.peer, wire);
			bool read = true, threw = false;
			try {
				TdsPacket packet;
				const uint8_t *view = nullptr;
				size_t view_length = 0;
				Bytes message;
				if (reader == 0) {
					read = !pair.socket.ReceivePacket(packet, 2000) || pair.socket.ReceivePacket(packet, 2000);
				} else if (reader == 1) {
					read = !pair.socket.ReceivePayloadView(view, view_length, 2000) ||
						   pair.socket.ReceivePayloadView(view, view_length, 2000);
				} else {
					read = pair.socket.ReceiveMessage(message, 2000, TDS_CONTROL_MESSAGE_MAX);
				}
			} catch (...) {
				threw = true;
			}
			const std::string error = pair.socket.GetLastError();
			Check(!threw && !read && !pair.socket.IsConnected() &&
					  error.find("Invalid TDS packet length: " + std::to_string(length) + " is ") == 0,
				  "a packet length of " + std::to_string(length) + ", reader " + std::to_string(reader) + ": " + error);
		}
	}
	{
		// Spec 103 D5: a message up to its cap, and one byte past it, of which the end never comes.
		Pair pair;
		const Bytes a = Pattern(600, 1), b = Pattern(400, 2);
		WriteAll(pair.peer, Packet(0x04, 0x00, a));
		WriteAll(pair.peer, Packet(0x04, 0x01, b));
		Bytes message;
		Check(pair.socket.ReceiveMessage(message, 2000, 1000) && message.size() == 1000,
			  "a message of exactly max_bytes is read whole");
		WriteAll(pair.peer, Packet(0x04, 0x00, a));
		WriteAll(pair.peer, Packet(0x04, 0x00, Pattern(401, 2)));
		Check(!pair.socket.ReceiveMessage(message, 2000, 1000) && !pair.socket.IsConnected() && message.size() == 600,
			  "one byte more is refused, and the connection done");
		Check(pair.socket.GetLastError() == "The server's answer is longer than 1000 bytes", "naming the cap");
	}
	{
		// The timeout is each read's: a message whose packets take longer together is read.
		Pair pair;
		std::thread writer([&]() {
			for (int i = 0; i < 5; i++) {
				std::this_thread::sleep_for(std::chrono::milliseconds(150));
				WriteAll(pair.peer, Packet(0x04, i == 4 ? 0x01 : 0x00, Pattern(10, 1)));
			}
		});
		Bytes message;
		const bool read = pair.socket.ReceiveMessage(message, 500, TDS_CONTROL_MESSAGE_MAX);
		writer.join();
		Check(read && message.size() == 50, "each packet of a message has the whole timeout");
	}
	{
		// The peer closing in the middle of a packet.
		Pair pair;
		const Bytes whole = Packet(0x04, 0x01, Pattern(100, 1));
		WriteAll(pair.peer, whole.data(), 50);
		pair.ClosePeer();
		TdsPacket packet;
		Check(!pair.socket.ReceivePacket(packet, 2000) && !pair.socket.IsConnected(),
			  "the peer closing inside a packet: no packet, the socket no longer connected");
		Note("closed inside a packet", pair.socket.GetLastError());
	}
	// Many packets of every size, written in pieces that ignore packet borders, under several framings.
	const uint32_t framings[][2] = {{0, 0}, {512, 1}, {4096, 4}, {16384, 8}, {32767, 2}};
	for (const auto &framing : framings) {
		Pair pair;
		if (framing[0] || framing[1]) {
			pair.socket.SetReceiveFraming(framing[0], framing[1]);
		}
		std::mt19937 rng(framing[0] * 31 + framing[1]);
		std::vector<Bytes> payloads;
		Bytes stream;
		for (int i = 0; i < 400; i++) {
			const size_t size = i % 50 == 0 ? 32759 : (i % 7 == 0 ? 0 : rng() % 3000);
			payloads.push_back(Pattern(size, static_cast<uint8_t>(i)));
			const Bytes p = Packet(0x04, i % 3 == 0 ? 0x01 : 0x00, payloads.back(), static_cast<uint8_t>(i));
			stream.insert(stream.end(), p.begin(), p.end());
		}
		std::thread writer([&]() {
			std::mt19937 cuts(7);
			size_t at = 0;
			while (at < stream.size()) {
				const size_t piece = std::min<size_t>(stream.size() - at, 1 + cuts() % 9000);
				if (!WriteAll(pair.peer, stream.data() + at, piece)) {
					return;
				}
				at += piece;
			}
		});
		size_t matched = 0;
		for (size_t i = 0; i < payloads.size(); i++) {
			TdsPacket packet;
			if (!pair.socket.ReceivePacket(packet, 5000) || packet.GetPayload() != payloads[i] ||
				packet.IsEndOfMessage() != (i % 3 == 0)) {
				break;
			}
			matched++;
		}
		if (matched != payloads.size()) {
			// The writer blocks on a full socket nobody reads: closing it fails the writer's sends, so the
			// failure is a FAIL line and not a hung run (review of #610).
			pair.socket.Close();
		}
		writer.join();
		Check(matched == payloads.size(), "400 packets in arbitrary pieces, framing " + std::to_string(framing[0]) +
											  " x " + std::to_string(framing[1]) + ": " + std::to_string(matched) +
											  " read as sent");
	}
}

//------------------------------------------------------------------------------
// EnableTls: the handshake inside PRELOGIN packets, against an OpenSSL server
//------------------------------------------------------------------------------
struct ServerIdentity {
	EVP_PKEY *key = nullptr;
	X509 *cert = nullptr;

	//! `rsa`: an RSA key, for the TLS 1.2 suites an EC certificate cannot serve (RSA key transport, DHE-RSA).
	//! `not_before` / `not_after`: seconds from now. `issuer`: who signs it (itself when null).
	explicit ServerIdentity(bool rsa = false, long not_before = -60, long not_after = 3600,
							const ServerIdentity *issuer = nullptr) {
		key = rsa ? EVP_RSA_gen(2048) : EVP_EC_gen("P-256");
		cert = X509_new();
		X509_set_version(cert, 2);
		ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
		X509_gmtime_adj(X509_getm_notBefore(cert), not_before);
		X509_gmtime_adj(X509_getm_notAfter(cert), not_after);
		X509_NAME *name = X509_get_subject_name(cert);
		X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
								   reinterpret_cast<const unsigned char *>("sql.test.invalid"), -1, -1, 0);
		X509_set_issuer_name(cert, issuer ? X509_get_subject_name(issuer->cert) : name);
		X509_set_pubkey(cert, key);
		if (!key || !X509_sign(cert, issuer ? issuer->key : key, EVP_sha256())) {
			std::cerr << "tls: could not make a certificate" << std::endl;
			std::exit(2);
		}
	}
	~ServerIdentity() {
		X509_free(cert);
		EVP_PKEY_free(key);
	}
};

//! How the server misbehaves, for the refusals.
enum class ServerFault {
	None,
	WrongPacketType,
	ShortLength,
	CloseAfterHello,
	CloseInsidePayload,
	Silent,
	StallInsidePacket,
	// Its answer a byte a packet, one every 200 ms: never silent for a whole timeout of 300.
	Drip,
	// A good handshake, then every answer 300 ms late.
	SlowEcho,
	// After a good handshake: TLS closed in order (close_notify), or the socket dropped without it.
	ShutdownAfterHandshake,
	DropAfterHandshake
};

//! What the server saw of the client's handshake packets.
struct ServerSeen {
	std::vector<uint8_t> types, statuses, ids;
	bool handshake_done = false;
	Bytes application;	// what the client sent after the handshake, decrypted
};

//! The server's side of one connection: TLS through memory BIOs, each flight wrapped in a TDS packet as SQL
//! Server wraps it; after the handshake TLS runs on the socket itself, and the server answers what it reads
//! with every byte incremented.
void ServeTls(int fd, const ServerIdentity &identity, ServerFault fault, size_t reply_pieces, int max_version,
			  ServerSeen &seen) {
	SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
	SSL_CTX_use_certificate(ctx, identity.cert);
	SSL_CTX_use_PrivateKey(ctx, identity.key);
	// SQL Server wraps a TLS 1.2 handshake (it takes TLS 1.3 under TDS 8, whose handshake is not wrapped). A
	// TLS 1.3 handshake differs in who speaks last: the client, whose Finished nothing is read after.
	SSL_CTX_set_max_proto_version(ctx, max_version);
	SSL_CTX_set_num_tickets(ctx, 0);  // no post-handshake messages: after the handshake TLS is on the socket
	SSL *ssl = SSL_new(ctx);
	BIO *in = BIO_new(BIO_s_mem());
	BIO *out = BIO_new(BIO_s_mem());
	SSL_set_bio(ssl, in, out);
	SSL_set_accept_state(ssl);

	bool alive = true;
	while (alive && !seen.handshake_done) {
		const Bytes header = ReadUpTo(fd, 8);
		if (header.size() != 8) {
			break;
		}
		const size_t length = (static_cast<size_t>(header[2]) << 8) | header[3];
		const Bytes payload = ReadUpTo(fd, length - 8);
		seen.types.push_back(header[0]);
		seen.statuses.push_back(header[1]);
		seen.ids.push_back(header[6]);
		BIO_write(in, payload.data(), static_cast<int>(payload.size()));
		const int accepted = SSL_accept(ssl);
		seen.handshake_done = accepted == 1;
		Bytes flight(static_cast<size_t>(BIO_ctrl_pending(out)));
		if (!flight.empty()) {
			BIO_read(out, flight.data(), static_cast<int>(flight.size()));
		}
		switch (fault) {
		case ServerFault::WrongPacketType:
			WriteAll(fd, Packet(0x01, 0x01, flight));
			alive = false;
			break;
		case ServerFault::ShortLength: {
			const Bytes bad = {0x04, 0x01, 0x00, 0x05, 0, 0, 1, 0};
			WriteAll(fd, bad);
			alive = false;
			break;
		}
		case ServerFault::CloseAfterHello:
			alive = false;
			break;
		case ServerFault::CloseInsidePayload: {
			const Bytes whole = Packet(0x04, 0x01, flight);
			WriteAll(fd, whole.data(), whole.size() / 2);
			alive = false;
			break;
		}
		case ServerFault::Silent:
			ReadUpTo(fd, 1);  // until the client gives up and closes
			alive = false;
			break;
		case ServerFault::StallInsidePacket: {
			// Half of its answer, and then nothing: the connection stays open.
			const Bytes whole = Packet(0x04, 0x01, flight);
			WriteAll(fd, whole.data(), whole.size() / 2);
			ReadUpTo(fd, 1);  // until the client gives up and closes
			alive = false;
			break;
		}
		case ServerFault::Drip: {
			for (size_t i = 0; i < flight.size() && i < 20; i++) {
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
				if (!WriteAll(fd, Packet(0x04, 0x01, Bytes(1, flight[i])))) {
					break;	// the client gave up and closed
				}
			}
			ReadUpTo(fd, 1);  // until the client gives up and closes
			alive = false;
			break;
		}
		case ServerFault::SlowEcho:
		case ServerFault::ShutdownAfterHandshake:
		case ServerFault::DropAfterHandshake:
		case ServerFault::None: {
			// The flight in `reply_pieces` packets: OpenSSL then asks for records that straddle them.
			const size_t pieces = flight.empty() ? 0 : std::min(reply_pieces, flight.size());
			for (size_t i = 0; i < pieces; i++) {
				const size_t from = flight.size() * i / pieces, to = flight.size() * (i + 1) / pieces;
				WriteAll(fd, Packet(i % 2 ? 0x12 : 0x04, i + 1 == pieces ? 0x01 : 0x00,
									Bytes(flight.begin() + from, flight.begin() + to)));
			}
			break;
		}
		}
	}
	if (alive && seen.handshake_done) {
		// From here TLS is on the socket, with no TDS wrapping.
		BIO *direct = BIO_new_socket(fd, BIO_NOCLOSE);
		SSL_set_bio(ssl, direct, direct);
		uint8_t buffer[4096];
		if (fault == ServerFault::ShutdownAfterHandshake) {
			SSL_shutdown(ssl);
		}
		for (; fault == ServerFault::None || fault == ServerFault::SlowEcho;) {
			const int n = SSL_read(ssl, buffer, sizeof(buffer));
			if (n <= 0) {
				break;
			}
			if (fault == ServerFault::SlowEcho) {
				std::this_thread::sleep_for(std::chrono::milliseconds(300));
			}
			seen.application.insert(seen.application.end(), buffer, buffer + n);
			for (int i = 0; i < n; i++) {
				buffer[i]++;
			}
			if (SSL_write(ssl, buffer, n) != n) {
				break;
			}
		}
	}
	SSL_free(ssl);
	SSL_CTX_free(ctx);
	::close(fd);
}

void TestEnableTls(const ServerIdentity &identity) {
	std::cout << "EnableTls" << std::endl;
	TlsOptions trust;
	trust.verify_certificate = false;
	struct Shape {
		int version;
		const char *name;
		size_t pieces;
	};
	// TLS 1.3 is the regression: its last handshake message is the client's, and it used to stay in the
	// transport's buffer when the handshake ended -- "enabled", and nothing after it understood.
	const Shape shapes[] = {{TLS1_2_VERSION, "TLSv1.2", 1},
							{TLS1_2_VERSION, "TLSv1.2", 2},
							{TLS1_2_VERSION, "TLSv1.2", 7},
							{TLS1_3_VERSION, "TLSv1.3", 1},
							{TLS1_3_VERSION, "TLSv1.3", 3}};
	for (const auto &shape : shapes) {
		const size_t pieces = shape.pieces;
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::None, pieces, shape.version,
						   std::ref(seen));
		pair.peer = -1;	 // the server's now
		uint8_t packet_id = 5;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, "", trust);
		const std::string label =
			std::string(shape.name) + ", server flights in " + std::to_string(pieces) + " packet(s)";
		Check(enabled && pair.socket.IsTlsEnabled(),
			  "the handshake completes, " + label + " (" + pair.socket.GetLastError() + ")");
		Note("tls version, " + label, pair.socket.GetTlsVersion());
		Check(pair.socket.GetTlsVersion() == shape.name && !pair.socket.GetTlsCipherSuite().empty(),
			  std::string("as ") + shape.name + " with a cipher suite");
		// Spec 098: the client restricts no group, so against a server of the same OpenSSL defaults TLS 1.3
		// agrees on the hybrid post-quantum group, and TLS 1.2 (which has none) on a classical curve.
		const std::string group = pair.socket.GetTlsKeyExchangeGroup();
		Note("key exchange group, " + label, group);
		if (shape.version == TLS1_3_VERSION) {
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
			Check(group == "X25519MLKEM768", "TLS 1.3 agrees on X25519MLKEM768 by default");
#else
			// An OpenSSL before 3.5 (a distribution's, never the pinned one) has no ML-KEM.
			Check(!group.empty(), "TLS 1.3 agrees on a group");
#endif
		} else {
			Check(!group.empty() && group.find("MLKEM") == std::string::npos, "TLS 1.2 agrees on a classical group");
		}
		uint8_t unused = 0;
		Check(!pair.socket.EnableTls(unused, 100, "", trust) && pair.socket.GetLastError() == "TLS is already enabled",
			  "TLS cannot be enabled twice");

		// Application bytes now go through TLS, unwrapped: the server answers each byte plus one.
		const Bytes out = Pattern(20000, 11);
		const bool sent = pair.socket.Send(out);
		Bytes back;
		uint8_t buffer[8192];
		while (sent && back.size() < out.size()) {
			const ssize_t n = pair.socket.Receive(buffer, sizeof(buffer), 5000);
			if (n <= 0) {
				break;
			}
			back.insert(back.end(), buffer, buffer + n);
		}
		Bytes expected = out;
		for (auto &b : expected) {
			b++;
		}
		Check(sent && back == expected, "bytes sent after the handshake come back through TLS");
		Check(pair.socket.Receive(buffer, sizeof(buffer), 50) == 0 && pair.socket.IsConnected(),
			  "Receive through TLS with nothing to read times out with 0");
		pair.socket.Close();
		server.join();
		Check(seen.handshake_done && seen.application == out, "the server read them decrypted");
		bool prelogin = !seen.types.empty();
		for (size_t i = 0; i < seen.types.size(); i++) {
			prelogin = prelogin && seen.types[i] == 0x12 && seen.statuses[i] == 0x01 &&
					   seen.ids[i] == static_cast<uint8_t>(5 + i);
		}
		Check(prelogin && packet_id == static_cast<uint8_t>(5 + seen.types.size()),
			  "every handshake packet is a PRELOGIN with end-of-message, the ids following the connection's (" +
				  std::to_string(seen.types.size()) + " sent)");
		Note("client handshake packets, " + label, std::to_string(seen.types.size()));
	}
	struct Refusal {
		ServerFault fault;
		const char *what;
	};
	const Refusal refusals[] = {{ServerFault::WrongPacketType, "an answer that is neither a reply nor a PRELOGIN"},
								{ServerFault::ShortLength, "an answer whose length is shorter than its header"},
								{ServerFault::CloseAfterHello, "the server closing after the client's hello"},
								{ServerFault::CloseInsidePayload, "the server closing inside its answer"}};
	for (const auto &refusal : refusals) {
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), refusal.fault, size_t(1), TLS1_2_VERSION,
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 3000, "", trust);
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && !pair.socket.IsTlsEnabled() && error.find("TLS handshake failed: ") == 0,
			  std::string(refusal.what) + " fails the handshake (" + error + ")");
		Note(refusal.what, error);
	}
	{
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::Silent, size_t(1), TLS1_2_VERSION,
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const auto start = std::chrono::steady_clock::now();
		const bool enabled = pair.socket.EnableTls(packet_id, 300, "", trust);
		const auto took =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && took >= 250 && took < 3000 && error.find("TLS handshake failed: ") == 0,
			  "a server that never answers fails the handshake at the timeout (" + error + ")");
	}
	{
		// Regression: only the wait for a packet's first byte had the timeout, the rest of it was read with
		// blocking reads. A server that stopped inside a packet held the login for as long as it kept the
		// connection open (this case then never returns).
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::StallInsidePacket, size_t(1),
						   TLS1_2_VERSION, std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const auto start = std::chrono::steady_clock::now();
		const bool enabled = pair.socket.EnableTls(packet_id, 300, "", trust);
		const auto took =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && took >= 250 && took < 3000 && error.find("TLS handshake failed: Timeout") == 0,
			  "a server that stops inside a packet fails the handshake at the timeout (" + error + ")");
	}
	{
		// Regression (review of #617): every read was given the whole timeout anew, so a server that sent a
		// little just inside each one was never late -- here a byte every 200 ms under a timeout of 300, which
		// took as long as the server had bytes (4.4 s for these 20). The handshake has one deadline.
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::Drip, size_t(1), TLS1_2_VERSION,
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const auto start = std::chrono::steady_clock::now();
		const bool enabled = pair.socket.EnableTls(packet_id, 300, "", trust);
		const auto took =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && took >= 250 && took < 900 && error.find("TLS handshake failed: Timeout") == 0,
			  "a server that drips its answer fails the handshake at the timeout, not when it runs dry (" +
				  std::to_string(took) + " ms, " + error + ")");
	}
	{
		// The default verifies: a self-signed certificate is refused, with the two ways out named.
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::None, size_t(1), TLS1_2_VERSION,
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 3000);
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && error.find("Set TrustServerCertificate=yes") != std::string::npos &&
				  error.find("HostNameInCertificate=<name>") != std::string::npos,
			  "a certificate that does not verify is refused, both ways out named");
		Note("unverified certificate", error);
	}
	{
		TdsSocket socket;
		uint8_t packet_id = 1;
		Check(
			!socket.EnableTls(packet_id, 100, "", trust) && socket.GetLastError() == "Cannot enable TLS: not connected",
			"TLS is not enabled on a socket that is not connected");
	}
}

//------------------------------------------------------------------------------
// What the cases above leave: moves, SendPacket, the framing's bounds, failures after the dial
//------------------------------------------------------------------------------
//! Spec 098: the server's side of a strict (TDS 8.0) connection -- TLS on the socket from its first byte,
//! no TDS packet around the handshake. `alpn` is what it selects: "" for nothing, else that protocol whether
//! the client offered it or not.
enum class StrictFault { None, Silent, CloseOnHello };

struct StrictSeen {
	int first_byte = -1;  // of the connection: 0x16 is a TLS handshake record
	bool handshake_done = false;
	std::string server_name;  // the SNI the client sent; empty when it sent none
	std::string offered;	  // the client's ALPN list, wire form
	Bytes application;
};

struct StrictAlpn {
	std::string select;
	StrictSeen *seen;
};

int SelectAlpn(SSL *, const unsigned char **out, unsigned char *outlen, const unsigned char *in, unsigned int inlen,
			   void *arg) {
	auto &alpn = *static_cast<StrictAlpn *>(arg);
	alpn.seen->offered.assign(reinterpret_cast<const char *>(in), inlen);
	if (alpn.select.empty()) {
		return SSL_TLSEXT_ERR_NOACK;
	}
	*out = reinterpret_cast<const unsigned char *>(alpn.select.data());
	*outlen = static_cast<unsigned char>(alpn.select.size());
	return SSL_TLSEXT_ERR_OK;
}

//! What a strict test server allows, for the key exchange policy's cases (spec 098 D6). Zero / null = OpenSSL's.
struct StrictSetup {
	int max_version = 0;
	const char *groups = nullptr;
	const char *ciphers = nullptr;	// TLS 1.2 cipher list
	X509 *chain = nullptr;			// sent after the server's own certificate (its issuer)
	// What the server does once the handshake is done. Echo answers every read with every byte incremented.
	// The others send one TLS record of `record_payload` and pace it: StallMidRecord its first half, then
	// nothing for `pause_ms`, then the rest; Trickle one byte every `pause_ms`.
	enum class After { Echo, StallMidRecord, Trickle } after = After::Echo;
	int pause_ms = 0;
	std::string record_payload = "0123456789";
	bool session_tickets = false;  // TLS 1.3 NewSessionTicket messages after the handshake, as SQL Server sends
};

//! One TLS record of `payload`, as the server's SSL object would write it, for sending at a pace of our own.
static std::vector<uint8_t> EncryptRecord(SSL *ssl, const std::string &payload) {
	BIO *memory = BIO_new(BIO_s_mem());
	SSL_set0_wbio(ssl, memory);	 // the SSL takes it; the socket BIO stays the read side
	SSL_write(ssl, payload.data(), static_cast<int>(payload.size()));
	std::vector<uint8_t> record(static_cast<size_t>(BIO_pending(memory)));
	BIO_read(memory, record.data(), static_cast<int>(record.size()));
	return record;
}

static void SendPaced(int fd, const std::vector<uint8_t> &bytes, size_t from, size_t to) {
	if (to > from) {
		::send(fd, bytes.data() + from, to - from, 0);
	}
}

void ServeStrictWith(int fd, const ServerIdentity &identity, StrictFault fault, std::string select, StrictSetup setup,
					 StrictSeen &seen);

//! Records the SNI of the ClientHello (the callback runs only when the client sent one).
int NoteServerName(SSL *ssl, int *, void *arg) {
	const char *name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
	static_cast<StrictSeen *>(arg)->server_name = name ? name : "";
	return SSL_TLSEXT_ERR_OK;
}

void ServeStrict(int fd, const ServerIdentity &identity, StrictFault fault, std::string select, StrictSeen &seen) {
	ServeStrictWith(fd, identity, fault, std::move(select), StrictSetup(), seen);
}

void ServeStrictWith(int fd, const ServerIdentity &identity, StrictFault fault, std::string select, StrictSetup setup,
					 StrictSeen &seen) {
	uint8_t first = 0;
	if (::recv(fd, &first, 1, MSG_PEEK) == 1) {
		seen.first_byte = first;
	}
	if (fault == StrictFault::Silent) {
		// What SQL Server 2017 / 2019 do with a hello they take for a TDS header: wait for the rest.
		std::this_thread::sleep_for(std::chrono::milliseconds(1500));
		::close(fd);
		return;
	}
	if (fault == StrictFault::CloseOnHello) {
		// What SQL Server 2022+ does with no certificate configured for strict (errorlog 17821).
		::close(fd);
		return;
	}
	SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
	SSL_CTX_use_certificate(ctx, identity.cert);
	SSL_CTX_use_PrivateKey(ctx, identity.key);
	SSL_CTX_set_num_tickets(ctx, setup.session_tickets ? 2 : 0);
	if (setup.chain) {
		SSL_CTX_add1_chain_cert(ctx, setup.chain);
	}
	if (setup.max_version) {
		SSL_CTX_set_max_proto_version(ctx, setup.max_version);
	}
	if (setup.groups) {
		SSL_CTX_set1_groups_list(ctx, setup.groups);
	}
	if (setup.ciphers) {
		SSL_CTX_set_cipher_list(ctx, setup.ciphers);
		SSL_CTX_set_dh_auto(ctx, 1);  // finite-field DHE needs parameters
	}
	StrictAlpn alpn{std::move(select), &seen};
	SSL_CTX_set_alpn_select_cb(ctx, SelectAlpn, &alpn);
	SSL_CTX_set_tlsext_servername_callback(ctx, NoteServerName);
	SSL_CTX_set_tlsext_servername_arg(ctx, &seen);
	SSL *ssl = SSL_new(ctx);
	SSL_set_fd(ssl, fd);
	seen.handshake_done = SSL_accept(ssl) == 1;
	if (seen.handshake_done && setup.after != StrictSetup::After::Echo) {
		if (setup.session_tickets) {
			SSL_do_handshake(ssl);	// flushes the tickets before the paced record
		}
		const std::vector<uint8_t> record = EncryptRecord(ssl, setup.record_payload);
		if (setup.after == StrictSetup::After::StallMidRecord) {
			SendPaced(fd, record, 0, record.size() / 2);
			std::this_thread::sleep_for(std::chrono::milliseconds(setup.pause_ms));
			SendPaced(fd, record, record.size() / 2, record.size());
		} else {
			for (size_t i = 0; i < record.size(); i++) {
				SendPaced(fd, record, i, i + 1);
				std::this_thread::sleep_for(std::chrono::milliseconds(setup.pause_ms));
			}
		}
		// Hold the connection until the client leaves, so a close is never what ends its read.
		uint8_t sink[64];
		while (::recv(fd, sink, sizeof(sink), 0) > 0) {
		}
		SSL_free(ssl);
		SSL_CTX_free(ctx);
		::close(fd);
		return;
	}
	uint8_t buffer[4096];
	while (seen.handshake_done) {
		const int n = SSL_read(ssl, buffer, sizeof(buffer));
		if (n <= 0) {
			break;
		}
		seen.application.insert(seen.application.end(), buffer, buffer + n);
		for (int i = 0; i < n; i++) {
			buffer[i]++;
		}
		if (SSL_write(ssl, buffer, n) != n) {
			break;
		}
	}
	SSL_free(ssl);
	SSL_CTX_free(ctx);
	::close(fd);
}

//! The receive timeout after a TLS handshake, on both framings: a read with nothing to read gives up at its
//! timeout (0, the connection kept), and data that arrives later is still read. The question asked in the
//! review of #746: a metadata load on the strict lane once reported a lock held "for 1064097 ms" under a
//! timeout of 300 s. They pass; that run coincided with the Mac's lid closing (clamshell sleep at 08:39:04,
//! 2026-12-08, pmset log), which the elapsed time counted. The trickle case records that the timeout is a
//! wait for the next bytes, as on the plain TCP path, not a bound on a whole record.
static long long Millis(std::chrono::steady_clock::time_point since) {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

void TestTlsReadTimeout(const ServerIdentity &identity) {
	std::cout << "TLS reads after the handshake honour their timeout" << std::endl;
	TlsOptions strict;
	strict.verify_certificate = false;
	strict.alpn = TDS_8_ALPN;
	// One strict connection; `setup` says what the server does once the handshake is done.
	auto with_server = [&](StrictSetup setup, const std::function<void(TdsSocket &)> &client) {
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrictWith, pair.peer, std::cref(identity), StrictFault::None, std::string("tds/8.0"),
						   setup, std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		Check(pair.socket.EnableTls(packet_id, 5000, "", strict, TlsFraming::Direct),
			  "the strict handshake completes (" + pair.socket.GetLastError() + ")");
		client(pair.socket);
		pair.socket.Close();
		server.join();
	};
	uint8_t buffer[256];

	for (const bool tickets : {false, true}) {
		StrictSetup setup;
		setup.session_tickets = tickets;
		with_server(setup, [&](TdsSocket &socket) {
			const auto start = std::chrono::steady_clock::now();
			const ssize_t got = socket.Receive(buffer, sizeof(buffer), 1000);
			const long long took = Millis(start);
			Check(got == 0 && took >= 900 && took < 2500 && socket.IsConnected(),
				  std::string("strict, nothing to read") + (tickets ? ", session tickets sent" : "") +
					  ": the read gives up at its 1 s timeout (" + std::to_string(took) + " ms, got " +
					  std::to_string(got) + ") and the connection stays");
			const uint8_t ping[3] = {1, 2, 3};
			Check(
				socket.Send(ping, sizeof(ping)) && socket.Receive(buffer, sizeof(buffer), 2000) == 3 && buffer[0] == 2,
				"and is used again afterwards");
		});
	}
	{
		// Half a record, then a pause past the timeout: the read gives up with nothing (the half is kept by
		// OpenSSL), and the next read completes the record.
		StrictSetup setup;
		setup.after = StrictSetup::After::StallMidRecord;
		setup.pause_ms = 2500;
		with_server(setup, [&](TdsSocket &socket) {
			auto start = std::chrono::steady_clock::now();
			const ssize_t first = socket.Receive(buffer, sizeof(buffer), 1000);
			const long long first_took = Millis(start);
			Check(first == 0 && first_took >= 900 && first_took < 2000 && socket.IsConnected(),
				  "strict, half a record then a pause: the read gives up at its timeout (" +
					  std::to_string(first_took) + " ms)");
			start = std::chrono::steady_clock::now();
			const ssize_t second = socket.Receive(buffer, sizeof(buffer), 5000);
			Check(second == 10 && std::string(reinterpret_cast<char *>(buffer), 10) == "0123456789",
				  "and the next read gets the whole record (" + std::to_string(second) + " bytes after " +
					  std::to_string(Millis(start)) + " ms)");
		});
	}
	{
		// One byte of a record every 100 ms against a 1 s timeout. The timeout is per wait on the socket
		// (SO_RCVTIMEO), not per call: every byte restarts it, and the call returns when the record is whole.
		// The plain TCP path is the same at the packet level (each recv returns what came; the packet is
		// assembled across calls). This records the behaviour; it is not a requirement.
		StrictSetup setup;
		setup.after = StrictSetup::After::Trickle;
		setup.pause_ms = 100;
		with_server(setup, [&](TdsSocket &socket) {
			const auto start = std::chrono::steady_clock::now();
			const ssize_t got = socket.Receive(buffer, sizeof(buffer), 1000);
			const long long took = Millis(start);
			std::cout << "  (strict, a record one byte every 100 ms, 1 s timeout: the read returned " << got
					  << " bytes after " << took << " ms)" << std::endl;
			Check(got == 10, "strict, a record trickled in faster than the timeout is read whole");
		});
	}
	{
		// TDS 7.x framing: after the handshake inside PRELOGIN packets, reads run on the socket as under strict.
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::None, size_t(1), TLS1_2_VERSION,
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		TlsOptions wrapped;
		wrapped.verify_certificate = false;
		Check(pair.socket.EnableTls(packet_id, 5000, "", wrapped), "the TDS 7.x handshake completes");
		const auto start = std::chrono::steady_clock::now();
		const ssize_t got = pair.socket.Receive(buffer, sizeof(buffer), 1000);
		const long long took = Millis(start);
		Check(
			got == 0 && took >= 900 && took < 2500 && pair.socket.IsConnected(),
			"TDS 7.x framing, nothing to read: the read gives up at its 1 s timeout (" + std::to_string(took) + " ms)");
		pair.socket.Close();
		server.join();
	}
}

void TestStrictTls(const ServerIdentity &identity) {
	std::cout << "EnableTls, TlsFraming::Direct (TDS 8.0)" << std::endl;
	TlsOptions strict;
	strict.verify_certificate = false;	// the certificate policy is test_tls_verification's; one case below
	strict.alpn = TDS_8_ALPN;
	{
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrict, pair.peer, std::cref(identity), StrictFault::None, std::string("tds/8.0"),
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 5;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, "", strict, TlsFraming::Direct);
		Check(enabled && pair.socket.IsTlsEnabled(), "the handshake completes (" + pair.socket.GetLastError() + ")");
		Check(packet_id == 5, "and uses no TDS packet: the packet id is untouched");
		Check(pair.socket.GetTlsVersion() == "TLSv1.3", "as TLS 1.3 (" + pair.socket.GetTlsVersion() + ")");
		Check(pair.socket.GetTlsAlpnSelected() == "tds/8.0", "the server's ALPN selection is reported");
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
		Check(pair.socket.GetTlsKeyExchangeGroup() == "X25519MLKEM768",
			  "on X25519MLKEM768 (" + pair.socket.GetTlsKeyExchangeGroup() + ")");
#endif
		const Bytes out = Pattern(20000, 7);
		const bool sent = pair.socket.Send(out);
		Bytes back;
		uint8_t buffer[8192];
		while (sent && back.size() < out.size()) {
			const ssize_t n = pair.socket.Receive(buffer, sizeof(buffer), 5000);
			if (n <= 0) {
				break;
			}
			back.insert(back.end(), buffer, buffer + n);
		}
		Bytes expected = out;
		for (auto &b : expected) {
			b++;
		}
		pair.socket.Close();
		server.join();
		Check(back == expected && seen.application == out, "application bytes go through it both ways");
		Check(seen.first_byte == 0x16, "the first byte on the wire is a TLS handshake record, not a TDS packet");
		Check(seen.offered == std::string("\x07tds/8.0", 8), "the client offered ALPN tds/8.0 and nothing else");
	}
	{
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrict, pair.peer, std::cref(identity), StrictFault::None, std::string(),
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, "", strict, TlsFraming::Direct);
		const std::string selected = pair.socket.GetTlsAlpnSelected();
		pair.socket.Close();
		server.join();
		Check(enabled && selected.empty(), "a server that selects no ALPN protocol is accepted, as SQL Server 2025 is");
	}
	{
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrict, pair.peer, std::cref(identity), StrictFault::None, std::string("http/1.1"),
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, "", strict, TlsFraming::Direct);
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && !pair.socket.IsTlsEnabled(),
			  "a server that selects another protocol is refused (" + error + ")");
	}
	{
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrict, pair.peer, std::cref(identity), StrictFault::Silent, std::string(),
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const auto start = std::chrono::steady_clock::now();
		const bool enabled = pair.socket.EnableTls(packet_id, 300, "", strict, TlsFraming::Direct);
		const auto took =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && took >= 250 && took < 1400, "a server that never answers fails at the deadline");
		Check(error.find("did not answer a TLS handshake") != std::string::npos &&
				  error.find("older than SQL Server 2022") != std::string::npos &&
				  error.find("network path") != std::string::npos,
			  "and the error names both causes: no TDS 8.0 before 2022, or the path dropping it (" + error + ")");
	}
	{
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrict, pair.peer, std::cref(identity), StrictFault::CloseOnHello, std::string(),
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, "", strict, TlsFraming::Direct);
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && error.find("closed the connection before a TLS handshake") != std::string::npos &&
				  error.find("17821") != std::string::npos &&
				  error.find("older than SQL Server 2022") != std::string::npos,
			  "a server that closes on the hello: both causes named (" + error + ")");
	}
	{
		// The certificate is self-signed for another name: verification fails, and the advice must not be
		// TrustServerCertificate, which Encrypt=Strict refuses.
		TlsOptions verify = strict;
		verify.verify_certificate = true;
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrict, pair.peer, std::cref(identity), StrictFault::None, std::string("tds/8.0"),
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, "sql.test.invalid", verify, TlsFraming::Direct);
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && error.find("certificate verification failed") != std::string::npos &&
				  error.find("SSL_CERT_FILE") != std::string::npos &&
				  error.find("TrustServerCertificate") == std::string::npos,
			  "an unverifiable certificate: SSL_CERT_FILE advised, never TrustServerCertificate (" + error + ")");
	}
	{
		// The wrapped framing's wording is untouched by the new error codes.
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::Silent, size_t(1), TLS1_2_VERSION,
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		TlsOptions trust;
		trust.verify_certificate = false;
		const bool enabled = pair.socket.EnableTls(packet_id, 300, "", trust);
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(
			!enabled && error.find("TLS handshake failed: ") == 0 && error.find("Encrypt=Strict") == std::string::npos,
			"TDS 7.x framing keeps its wording for a silent server (" + error + ")");
	}
}

//! Spec 098 D6: TlsKeyExchange. The policy is three plain values on TlsOptions (a minimum of TLS 1.3, the groups
//! offered, the groups the negotiated one must be among); each case names which of them stops the handshake.
void TestKeyExchangePolicy() {
	std::cout << "TlsKeyExchange (TlsOptions::require_tls13 / groups / required_groups)" << std::endl;
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
	const char *const pq_groups = duckdb::tds::PQ_KEY_EXCHANGE_GROUPS;
	TlsOptions pq;
	pq.verify_certificate = false;
	pq.alpn = TDS_8_ALPN;
	pq.require_tls13 = true;
	pq.groups = pq_groups;
	pq.required_groups = pq_groups;

	struct Run {
		bool enabled;
		std::string error, group, version;
		StrictSeen seen;
	};
	// The TLS 1.2 suites with no named group need an RSA certificate; every case uses it.
	const ServerIdentity rsa_identity(true);
	auto run = [&rsa_identity](const TlsOptions &options, StrictSetup setup) {
		Run result;
		Pair pair;
		std::thread server(ServeStrictWith, pair.peer, std::cref(rsa_identity), StrictFault::None,
						   std::string("tds/8.0"), setup, std::ref(result.seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		result.enabled = pair.socket.EnableTls(packet_id, 5000, "", options, TlsFraming::Direct);
		result.error = pair.socket.GetLastError();
		result.group = pair.socket.GetTlsKeyExchangeGroup();
		result.version = pair.socket.GetTlsVersion();
		if (result.enabled) {
			// What a login would be: it must reach the server only on a connection the policy allowed.
			const Bytes login = Pattern(64, 3);
			pair.socket.Send(login);
			uint8_t buffer[128];
			pair.socket.Receive(buffer, sizeof(buffer), 2000);
		}
		pair.socket.Close();
		server.join();
		return result;
	};

	{
		const Run r = run(pq, StrictSetup());
		Check(r.enabled && r.version == "TLSv1.3" && r.group == "X25519MLKEM768",
			  "pq against a server with ML-KEM: connected on " + r.version + ", " + r.group + " (" + r.error + ")");
		Check(!r.seen.application.empty(), "and the client's bytes arrive");
	}
	{
		StrictSetup classical;
		classical.groups = "x25519:secp256r1:secp384r1";
		const Run r = run(pq, classical);
		Check(!r.enabled && r.seen.application.empty() && !r.seen.handshake_done,
			  "pq against a TLS 1.3 server with classical groups only: no handshake, nothing sent after it");
		Check(r.error.find("TlsKeyExchange=pq") != std::string::npos &&
				  r.error.find("no post-quantum key exchange") != std::string::npos &&
				  r.error.find("ML-KEM") != std::string::npos,
			  "and the error names the option and the server's lack (" + r.error + ")");
	}
	// A TLS 1.2 key exchange names no group, so a group list does not bind it (review 2806-1; measured with
	// OpenSSL 3.5.10's s_client and s_server: a client offering only the ML-KEM groups completed a TLS 1.2
	// handshake on DHE-RSA). Hence the minimum of TLS 1.3, which is what stops these two servers.
	StrictSetup dhe;
	dhe.max_version = TLS1_2_VERSION;
	dhe.ciphers = "DHE-RSA-AES256-GCM-SHA384";
	StrictSetup rsa;
	rsa.max_version = TLS1_2_VERSION;
	rsa.ciphers = "AES256-GCM-SHA384";
	for (const auto &old_server : {dhe, rsa}) {
		const std::string what = std::string("a TLS 1.2 server offering only ") + old_server.ciphers;
		const Run r = run(pq, old_server);
		Check(!r.enabled && r.seen.application.empty() && !r.seen.handshake_done,
			  "pq against " + what + ": refused by the minimum of TLS 1.3 (" + r.error + ")");

		// The hole itself: with only the ML-KEM groups offered and neither the minimum nor the check, the
		// connection is made, on TLS 1.2 and a key exchange that is not post-quantum at all.
		TlsOptions groups_only = pq;
		groups_only.require_tls13 = false;
		groups_only.required_groups.clear();
		const Run hole = run(groups_only, old_server);
		Check(hole.enabled && hole.version == "TLSv1.2" && hole.group.find("MLKEM") == std::string::npos,
			  "the hole: offering only the ML-KEM groups, " + what + " still connects, on " + hole.version +
				  " with group '" + hole.group + "' (" + hole.error + ")");

		// The check on the negotiated group, alone, on a handshake that DOES complete without a group the policy
		// allows: the client offers its defaults, nothing raises the minimum, and only required_groups stands
		// between the completed TLS 1.2 handshake and the login.
		TlsOptions check_only;
		check_only.verify_certificate = false;
		check_only.alpn = TDS_8_ALPN;
		check_only.required_groups = pq_groups;
		const Run checked = run(check_only, old_server);
		Check(!checked.enabled && checked.seen.application.empty(),
			  "the check on the negotiated group refuses a completed handshake with " + what +
				  ", before anything is sent");
		Check(checked.seen.handshake_done, "(the TLS handshake itself had completed: the check is what refused)");
		Check(checked.error.find("TlsKeyExchange=pq") != std::string::npos &&
				  checked.error.find("TLSv1.2") != std::string::npos &&
				  checked.error.find("key exchange used") != std::string::npos,
			  "naming what was negotiated (" + checked.error + ")");
	}
	{
		// SQL Server 2025 answers a hello that shares no group with it by closing, with no alert (measured). The
		// error must then be the policy's, not the one a close means without a policy (an old server, no
		// certificate), and must say how to tell them apart.
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrict, pair.peer, std::cref(rsa_identity), StrictFault::CloseOnHello, std::string(),
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, "", pq, TlsFraming::Direct);
		const std::string error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		Check(!enabled && error.find("TLS handshake failed under TlsKeyExchange=pq") == 0 &&
				  error.find("no post-quantum key exchange") != std::string::npos &&
				  error.find("also fails without TlsKeyExchange") != std::string::npos,
			  "pq against a server that closes on the hello: the policy's wording, and the way to rule it out (" +
				  error + ")");
	}
	{
		// The same check under TLS 1.3: a classical group negotiated where the policy wants a post-quantum one.
		TlsOptions classical_offer;
		classical_offer.verify_certificate = false;
		classical_offer.alpn = TDS_8_ALPN;
		classical_offer.groups = "x25519";
		classical_offer.required_groups = pq_groups;
		const Run r = run(classical_offer, StrictSetup());
		Check(!r.enabled && r.seen.application.empty() && r.error.find("'x25519'") != std::string::npos &&
				  r.error.find("TLSv1.3") != std::string::npos,
			  "a TLS 1.3 handshake on x25519 is refused by the check (" + r.error + ")");
	}
	{
		// HelloRetryRequest: the server has a post-quantum group, and not the one the client sent a key share
		// for (X25519MLKEM768 leads the list). It asks again, the client answers, and the policy holds on the
		// group agreed in the end (review of #732).
		StrictSetup other_pq;
		other_pq.groups = "SecP256r1MLKEM768";
		const Run r = run(pq, other_pq);
		Check(r.enabled && r.version == "TLSv1.3" && r.group == "SecP256r1MLKEM768",
			  "pq against a server with another post-quantum group only: connected after a retry, on " + r.group +
				  " (" + r.error + ")");
	}
	{
		// A group list as ApplyKeyExchangePolicy builds it: offered AND checked, no minimum raised. The case
		// of the review of #732: only ML-KEM names, a TLS 1.2 server. Unchecked, the handshake fell to DHE or
		// to RSA key transport -- weaker than the default the list was to narrow -- and connected.
		TlsOptions list_of_pq;
		list_of_pq.verify_certificate = false;
		list_of_pq.alpn = TDS_8_ALPN;
		list_of_pq.groups = "X25519MLKEM768";
		list_of_pq.required_groups = list_of_pq.groups;
		for (const auto &old_server : {dhe, rsa}) {
			const Run r = run(list_of_pq, old_server);
			Check(!r.enabled && r.seen.application.empty() &&
					  r.error.find("TlsKeyExchange=X25519MLKEM768") != std::string::npos &&
					  r.error.find("TlsKeyExchange=pq") == std::string::npos,
				  std::string("a list of one ML-KEM group against a TLS 1.2 server offering only ") +
					  old_server.ciphers + ": refused, under the list's own name (" + r.error + ")");
		}
		// OpenSSL's other names for a NIST curve are the same group: the check does not refuse its own offer.
		TlsOptions alias;
		alias.verify_certificate = false;
		alias.alpn = TDS_8_ALPN;
		alias.groups = "P-256";
		alias.required_groups = alias.groups;
		const Run named = run(alias, StrictSetup());
		Check(named.enabled && named.group == "secp256r1",
			  "a list naming P-256 connects on what OpenSSL calls " + named.group + " (" + named.error + ")");
	}
	{
		// A group list offered with no check (the TLS layer's plain data; the policy always adds the check).
		TlsOptions listed;
		listed.verify_certificate = false;
		listed.alpn = TDS_8_ALPN;
		listed.groups = "secp384r1";
		const Run r = run(listed, StrictSetup());
		Check(r.enabled && r.group == "secp384r1", "a group list is offered as given: connected on " + r.group);

		StrictSetup other;
		other.groups = "x25519";
		const Run none = run(listed, other);
		Check(!none.enabled && none.error.find("TlsKeyExchange=secp384r1") != std::string::npos,
			  "and a server sharing none of them fails under the option's name (" + none.error + ")");

		listed.groups = "not-a-group";
		Pair pair;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 1000, "", listed, TlsFraming::Direct);
		Check(!enabled &&
				  pair.socket.GetLastError().find("were not accepted by this build's OpenSSL") != std::string::npos,
			  "a name OpenSSL does not know fails in Initialize, before any TLS byte (" + pair.socket.GetLastError() +
				  ")");
	}
#else
	std::cout << "  (skipped: this OpenSSL has no ML-KEM; the pinned one is 3.5 or later)" << std::endl;
#endif
}

//! Spec 098, open question 10: the SNI is HostNameInCertificate when that is set (go-mssqldb's rule), the
//! caller's name otherwise, and in both cases only a DNS host name (RFC 6066): a name that is none is not
//! sent, and with no name at all there is no SNI. Shown on the TLS-first framing; the rule is
//! TlsImpl::WrapSocket's, which both framings go through. The cases are microsoft/mssql-rs's
//! (sni_names_are_dns_host_names_only) and the pattern, which theirs lets through.
void TestServerNameIndication(const ServerIdentity &identity) {
	std::cout << "SNI: HostNameInCertificate when it is set, else the caller's name; DNS host names only" << std::endl;
	// The certificate is not verified here: what is asserted is the name the server was SENT ("" = none: the
	// server's callback runs only for a ClientHello that carries one). The socket is dialled as 127.0.0.1.
	auto sent = [&identity](const std::string &caller_name, const std::string &host_name_in_certificate) {
		Pair pair;
		StrictSeen seen;
		std::thread server(ServeStrict, pair.peer, std::cref(identity), StrictFault::None, std::string("tds/8.0"),
						   std::ref(seen));
		pair.peer = -1;
		TlsOptions options;
		options.verify_certificate = false;
		options.alpn = TDS_8_ALPN;
		options.expected_host = host_name_in_certificate;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, caller_name, options, TlsFraming::Direct);
		pair.socket.Close();
		server.join();
		return enabled ? seen.server_name : std::string("<no handshake: ") + pair.socket.GetLastError() + ">";
	};
	const std::string dialled = "gateway.example.net";	// what the caller passes: the host it connected to

	Check(sent("", "sql.example.com") == "sql.example.com",
		  "HostNameInCertificate set: it is the SNI (" + sent("", "sql.example.com") + ")");
	Check(sent(dialled, "sql.example.com") == "sql.example.com",
		  "and it wins over the caller's name (the host dialled, the routed host, the Azure AD path's)");
	Check(sent(dialled, "") == dialled, "the caller's name is sent when the option is not set");
	Check(sent("localhost", "") == "localhost", "localhost is a host name");

	// An address is no server name, wherever it comes from. Until this, an address that was DIALLED went out
	// as the SNI.
	Check(sent("", "").empty(), "an address dialled and nothing else: no SNI is sent (" + sent("", "") + ")");
	for (const char *address : {"10.1.2.3", "::1", "[::1]", "fe80::1%en0"}) {
		Check(sent(dialled, address) == dialled && sent("", address).empty(),
			  std::string("an address in HostNameInCertificate is not sent: ") + address + " (" +
				  sent(dialled, address) + ")");
		Check(sent(address, "").empty(), std::string("nor as the caller's name: ") + address);
	}

	// A pattern is a value the option takes for verification and names no server: a gateway that routes by
	// SNI must go on getting the name dialled (review of #754).
	Check(sent("myserver.privatelink.example.net", "*.database.windows.net") == "myserver.privatelink.example.net" &&
			  sent("", "*.database.windows.net").empty(),
		  "a wildcard in HostNameInCertificate is not sent as the SNI: the caller's name is");

	Check(sent("", "sql.example.com.") == "sql.example.com" && sent("sql.example.com.", "") == "sql.example.com",
		  "a trailing dot is dropped (" + sent("", "sql.example.com.") + ")");
	Check(sent(dialled, ".") == dialled && sent(".", "").empty(), "a name of dots alone is none");
	Check(sent(dialled,
			   "b\xC3\xBC"
			   "cher.example") == dialled &&
			  sent("b\xC3\xBC"
				   "cher.example",
				   "")
				  .empty(),
		  "a name that is not ASCII is not sent");
	const std::string with_nul("sql\0.example", 12);
	Check(sent(dialled, with_nul) == dialled && sent(with_nul, "").empty(),
		  "a name holding a NUL is not sent, nor its part before the NUL (" + sent(with_nul, "") + ")");
}

//! Spec 098 D3: ServerCertificate. The server's certificate must be the one in the file, byte for byte, and
//! that check replaces the chain and the name.
void TestServerCertificatePin(const ServerIdentity &identity) {
	std::cout << "ServerCertificate (TlsOptions::pinned_certificate_der)" << std::endl;
	char directory[] = "/tmp/mssql_pin_XXXXXX";
	if (!mkdtemp(directory)) {
		Check(false, "a temporary directory for the certificate files");
		return;
	}
	const std::string dir = directory;
	const ServerIdentity other;	 // another key, another certificate, the same subject
	auto write = [](const std::string &path, X509 *certificate, bool pem) {
		BIO *file = BIO_new_file(path.c_str(), "wb");
		const int ok = pem ? PEM_write_bio_X509(file, certificate) : i2d_X509_bio(file, certificate);
		BIO_free(file);
		return ok == 1;
	};
	Check(write(dir + "/server.pem", identity.cert, true) && write(dir + "/server.cer", identity.cert, false) &&
			  write(dir + "/other.pem", other.cert, true),
		  "the certificates written as PEM and DER");
	{
		std::ofstream garbage(dir + "/garbage.pem");
		garbage << "this is not a certificate\n";
	}

	std::string der, der_from_cer, other_der, sha, sha_cer, other_sha, error;
	Check(duckdb::tds::LoadCertificateFile(dir + "/server.pem", der, sha, error) && !der.empty() && sha.size() == 64,
		  "a PEM file is read (" + error + ")");
	Check(duckdb::tds::LoadCertificateFile(dir + "/server.cer", der_from_cer, sha_cer, error) && der_from_cer == der &&
			  sha_cer == sha,
		  "a DER file is read, and is the same certificate");
	Check(duckdb::tds::LoadCertificateFile(dir + "/other.pem", other_der, other_sha, error) && other_der != der &&
			  other_sha != sha,
		  "another certificate has another fingerprint");
	std::string none, none_sha;
	Check(!duckdb::tds::LoadCertificateFile(dir + "/absent.pem", none, none_sha, error) &&
			  error.find("cannot be opened") != std::string::npos && none.empty(),
		  "a file that is not there is refused by name (" + error + ")");
	Check(!duckdb::tds::LoadCertificateFile(dir + "/garbage.pem", none, none_sha, error) &&
			  error.find("holds no certificate") != std::string::npos,
		  "a file with no certificate in it is refused (" + error + ")");

	struct Run {
		bool enabled;
		std::string error;
		StrictSeen seen;
	};
	auto strict_run = [&identity](const TlsOptions &options) {
		Run result;
		Pair pair;
		std::thread server(ServeStrict, pair.peer, std::cref(identity), StrictFault::None, std::string("tds/8.0"),
						   std::ref(result.seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		// The name given is one the certificate does not carry: with a pin, the name is not what is checked.
		result.enabled = pair.socket.EnableTls(packet_id, 5000, "another.name.invalid", options, TlsFraming::Direct);
		result.error = pair.socket.GetLastError();
		if (result.enabled) {
			const Bytes login = Pattern(64, 5);
			pair.socket.Send(login);
			uint8_t buffer[128];
			pair.socket.Receive(buffer, sizeof(buffer), 2000);
		}
		pair.socket.Close();
		server.join();
		return result;
	};

	TlsOptions pinned;
	pinned.alpn = TDS_8_ALPN;
	pinned.verify_certificate = true;  // as Encrypt=Strict has it; the pin stands in for the chain and the name
	pinned.pinned_certificate_der = der;
	pinned.pinned_certificate_source = dir + "/server.pem";
	{
		const Run r = strict_run(pinned);
		Check(r.enabled && !r.seen.application.empty(),
			  "the pinned certificate is accepted, self-signed and for another name as it is (" + r.error + ")");
	}
	{
		TlsOptions wrong = pinned;
		wrong.pinned_certificate_der = other_der;
		wrong.pinned_certificate_source = dir + "/other.pem";
		const Run r = strict_run(wrong);
		Check(!r.enabled && r.seen.application.empty(), "another certificate than the pinned one: nothing is sent");
		Check(r.error.find("is not the one in ServerCertificate") != std::string::npos &&
				  r.error.find(sha) != std::string::npos && r.error.find(other_sha) != std::string::npos &&
				  r.error.find("TrustServerCertificate") == std::string::npos,
			  "the error gives both fingerprints and does not advise trusting it (" + r.error + ")");
	}
	{
		// Without a pin the same server is refused: the certificate is self-signed. The pin is what let it in.
		TlsOptions unpinned = pinned;
		unpinned.pinned_certificate_der.clear();
		const Run r = strict_run(unpinned);
		Check(!r.enabled && r.error.find("certificate verification failed") != std::string::npos,
			  "without the pin the chain is checked, and this certificate fails it");
	}
	{
		// TDS 7.x framing: the same check, the handshake inside PRELOGIN packets.
		for (const bool right : {true, false}) {
			TlsOptions options;
			options.pinned_certificate_der = right ? der : other_der;
			options.pinned_certificate_source = right ? "server.pem" : "other.pem";
			Pair pair;
			ServerSeen seen;
			std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::None, size_t(1), TLS1_2_VERSION,
							   std::ref(seen));
			pair.peer = -1;
			uint8_t packet_id = 1;
			const bool enabled = pair.socket.EnableTls(packet_id, 5000, "another.name.invalid", options);
			const std::string error = pair.socket.GetLastError();
			pair.socket.Close();
			server.join();
			Check(enabled == right && (right || error.find("is not the one in ServerCertificate") != std::string::npos),
				  std::string("TDS 7.x framing: ") +
					  (right ? "the pinned certificate is accepted" : "another is refused") + " (" + error + ")");
		}
	}
	// Review of #734: the cases nothing kept true.
	auto run_as = [](const ServerIdentity &server_identity, StrictSetup setup, const TlsOptions &options) {
		Run result;
		Pair pair;
		std::thread server(ServeStrictWith, pair.peer, std::cref(server_identity), StrictFault::None,
						   std::string("tds/8.0"), setup, std::ref(result.seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		result.enabled = pair.socket.EnableTls(packet_id, 5000, "another.name.invalid", options, TlsFraming::Direct);
		result.error = pair.socket.GetLastError();
		pair.socket.Close();
		server.join();
		return result;
	};
	auto load = [&](X509 *certificate, const std::string &name) {
		std::string loaded, loaded_sha, load_error;
		const bool ok = write(dir + name, certificate, true) &&
						duckdb::tds::LoadCertificateFile(dir + name, loaded, loaded_sha, load_error);
		::unlink((dir + name).c_str());
		Check(ok, "the certificate " + name + " is written and read (" + load_error + ")");
		return loaded;
	};
	{
		// A server sending its certificate and its issuer's: the pin is the server's own, never the issuer's.
		const ServerIdentity ca;
		const ServerIdentity leaf(false, -60, 3600, &ca);
		StrictSetup with_chain;
		with_chain.chain = ca.cert;
		TlsOptions options = pinned;
		options.pinned_certificate_der = load(ca.cert, "/ca.pem");
		const Run by_issuer = run_as(leaf, with_chain, options);
		Check(!by_issuer.enabled && by_issuer.error.find("is not the one in ServerCertificate") != std::string::npos,
			  "the issuer's certificate pinned, the server sending leaf + issuer: refused (" + by_issuer.error + ")");
		Check(by_issuer.error.find("ATTACH again") != std::string::npos,
			  "the mismatch says a replaced file takes effect at the next ATTACH");
		options.pinned_certificate_der = load(leaf.cert, "/leaf.pem");
		const Run by_leaf = run_as(leaf, with_chain, options);
		Check(by_leaf.enabled, "the same server with its own certificate pinned: accepted (" + by_leaf.error + ")");
	}
	{
		// The pin is the bytes and nothing else: validity dates are not checked (as SqlClient's ServerCertificate).
		const ServerIdentity expired(false, -7200, -3600);
		const ServerIdentity future(false, 3600, 7200);
		TlsOptions options = pinned;
		options.pinned_certificate_der = load(expired.cert, "/expired.pem");
		const Run old = run_as(expired, StrictSetup(), options);
		Check(old.enabled, "an expired certificate that is the pinned one is accepted (" + old.error + ")");
		options.pinned_certificate_der = load(future.cert, "/future.pem");
		const Run young = run_as(future, StrictSetup(), options);
		Check(young.enabled, "and one not valid yet (" + young.error + ")");
	}
	{
		// The file holds ONE certificate. Several PEM blocks -- a bundle, a chain, a key beside it -- are refused,
		// not read for their first block.
		auto text = [](const std::string &path) {
			std::ifstream in(path, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		};
		const std::string one = text(dir + "/server.pem");
		{
			std::ofstream bundle(dir + "/bundle.pem", std::ios::binary);
			bundle << text(dir + "/other.pem") << one;
			std::ofstream keyed(dir + "/keyed.pem", std::ios::binary);
			keyed << one << "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n";
			std::ofstream trailing(dir + "/trailing.cer", std::ios::binary);
			trailing << text(dir + "/server.cer") << "more";
		}
		std::string refused, refused_sha;
		Check(!duckdb::tds::LoadCertificateFile(dir + "/bundle.pem", refused, refused_sha, error) &&
				  error.find("holds 2 PEM blocks") != std::string::npos && refused.empty(),
			  "a file of two certificates is refused, not read for its first (" + error + ")");
		Check(!duckdb::tds::LoadCertificateFile(dir + "/keyed.pem", refused, refused_sha, error) &&
				  error.find("holds 2 PEM blocks") != std::string::npos,
			  "a certificate with a private key beside it is refused (" + error + ")");
		Check(!duckdb::tds::LoadCertificateFile(dir + "/trailing.cer", refused, refused_sha, error) &&
				  error.find("holds no certificate") != std::string::npos,
			  "DER followed by other bytes is refused (" + error + ")");
		Check(!duckdb::tds::LoadCertificateFile(dir, refused, refused_sha, error) &&
				  error.find("holds no certificate") == std::string::npos &&
				  error.find("cannot be") != std::string::npos,
			  "a directory is not 'a file with no certificate': the system's reason is given (" + error + ")");
		// A FIFO with no writer: refused at once, not opened (the open would wait for a writer forever).
		const std::string fifo = dir + "/no_writer.fifo";
		Check(::mkfifo(fifo.c_str(), 0600) == 0, "a FIFO for the certificate path");
		const auto start = std::chrono::steady_clock::now();
		const bool loaded = duckdb::tds::LoadCertificateFile(fifo, refused, refused_sha, error);
		const auto took =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		::unlink(fifo.c_str());
		Check(!loaded && took < 1000 && error.find("not a regular file") != std::string::npos,
			  "a FIFO is refused without being opened (" + std::to_string(took) + " ms: " + error + ")");
		Check(!duckdb::tds::LoadCertificateFile(dir + "/absent.pem", refused, refused_sha, error) &&
				  error.find("No such file") != std::string::npos,
			  "a missing file says so (" + error + ")");
	}
	for (const char *name :
		 {"/server.pem", "/server.cer", "/other.pem", "/garbage.pem", "/bundle.pem", "/keyed.pem", "/trailing.cer"}) {
		::unlink((dir + name).c_str());
	}
	::rmdir(directory);
}

void TestTheRest(const ServerIdentity &identity) {
	std::cout << "Moves, SendPacket, failures after the dial" << std::endl;
	{
		// A moved socket is the connection; the one moved from is closed and owns nothing.
		Pair pair;
		TdsSocket moved(std::move(pair.socket));
		Check(moved.IsConnected() && moved.GetPort() == pair.listener.port && !pair.socket.IsConnected() &&
				  pair.socket.GetSocketFd() == -1,
			  "a move-constructed socket has the connection, the source none");
		const Bytes out = Pattern(10, 2);
		Check(moved.Send(out) && ReadUpTo(pair.peer, 10) == out, "and sends on it");

		// Move-assigned over a connected socket: that one's connection is closed first.
		Pair other;
		other.socket = std::move(moved);
		Check(ReadUpTo(other.peer, 1).empty(), "move assignment closes the connection the target had");
		Check(other.socket.IsConnected() && !moved.IsConnected() && other.socket.Send(out) &&
				  ReadUpTo(pair.peer, 10) == out,
			  "and the target is the moved connection");
		TdsSocket &same = other.socket;
		other.socket = std::move(same);
		Check(other.socket.IsConnected(), "a socket moved onto itself keeps its connection");
	}
	{
		Pair pair;
		Check(pair.socket.GetTlsVersion().empty() && pair.socket.GetTlsCipherSuite().empty() &&
				  pair.socket.GetTlsKeyExchangeGroup().empty() && !pair.socket.IsTlsEnabled(),
			  "a plain connection reports no TLS version, cipher or key exchange group");

		// SendPacket writes the packet's header and payload.
		TdsPacket packet(duckdb::tds::PacketType::SQL_BATCH);
		const Bytes payload = Pattern(33, 4);
		packet.AppendPayload(payload);
		packet.SetPacketId(9);
		const bool sent = pair.socket.SendPacket(packet);
		const Bytes wire = ReadUpTo(pair.peer, 8 + payload.size());
		Check(sent && wire.size() == 41 && wire[0] == 0x01 && wire[1] == 0x01 && wire[2] == 0 && wire[3] == 41 &&
				  wire[6] == 9 && Bytes(wire.begin() + 8, wire.end()) == payload,
			  "SendPacket sends the header (type, end of message, length, id) and the payload");

		// A framing below the smallest packet, or of no frames, falls back to the default packet and one frame.
		pair.socket.SetReceiveFraming(100, 0);
		const Bytes big = Pattern(6000, 5);
		WriteAll(pair.peer, Packet(0x04, 0x01, big));
		TdsPacket got;
		Check(pair.socket.ReceivePacket(got, 2000) && got.GetPayload() == big,
			  "a framing of 100 bytes x 0 frames still reads a packet larger than its read");

		// A message cut off after its first packet, then a payload view on the closed connection.
		WriteAll(pair.peer, Packet(0x04, 0x00, Pattern(10, 1)));
		pair.ClosePeer();
		Bytes message;
		Check(!pair.socket.ReceiveMessage(message, 2000, TDS_CONTROL_MESSAGE_MAX) && !pair.socket.IsConnected(),
			  "a message whose last packet never comes is no message, the peer having closed");
		const uint8_t *view = nullptr;
		size_t view_length = 0;
		Check(!pair.socket.ReceivePayloadView(view, view_length, 100), "and no payload view follows");
	}
	{
		// Sending to a peer that is gone: the first bytes may still be taken; then the send fails.
		Pair pair;
		pair.ClosePeer();
		const Bytes out = Pattern(65536, 1);
		bool failed = false;
		for (int i = 0; i < 100 && !failed; i++) {
			failed = !pair.socket.Send(out);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		Check(failed && !pair.socket.IsConnected() && pair.socket.GetLastError().find("Send failed: ") == 0,
			  "a send to a peer that is gone fails and ends the connection (" + pair.socket.GetLastError() + ")");
	}
	TlsOptions trust;
	trust.verify_certificate = false;
	struct After {
		ServerFault fault;
		const char *what;
	};
	const After after[] = {{ServerFault::ShutdownAfterHandshake, "the server closing TLS after the handshake"},
						   {ServerFault::DropAfterHandshake, "the server dropping the socket after the handshake"}};
	for (const auto &a : after) {
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), a.fault, size_t(1), TLS1_2_VERSION,
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 3000, "", trust);
		uint8_t buffer[64];
		const ssize_t n = enabled ? pair.socket.Receive(buffer, sizeof(buffer), 3000) : 0;
		const std::string error = pair.socket.GetLastError();
		Check(enabled && n == -1 && !pair.socket.IsConnected() &&
				  (error.find("Connection closed by server: ") == 0 || error.find("TLS receive failed: ") == 0),
			  std::string(a.what) + " is -1 on the next read, the connection done (" + error + ")");
		Note(a.what, error);
		pair.socket.Close();
		server.join();
	}
}

//------------------------------------------------------------------------------
// TlsHandshakeTransport on its own
//------------------------------------------------------------------------------
#ifndef TDS_SOCKET_TEST_NO_TRANSPORT
struct SocketPair {
	int a = -1, b = -1;
	SocketPair() {
		int fds[2];
		if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
			std::cerr << "socketpair failed" << std::endl;
			std::exit(2);
		}
		a = fds[0];
		b = fds[1];
	}
	~SocketPair() {
		::close(a);
		if (b >= 0) {
			::close(b);
		}
	}
	void CloseB() {
		::close(b);
		b = -1;
	}
};

void TestTransport() {
	using duckdb::tds::TlsHandshakeTransport;
	std::cout << "TlsHandshakeTransport" << std::endl;
	{
		SocketPair pair;
		uint8_t packet_id = 254;
		TlsHandshakeTransport transport(pair.a, packet_id);
		Check(transport.Flush() && packet_id == 254, "nothing kept: Flush sends nothing");
		const Bytes one = Pattern(5, 1), two = Pattern(300, 2);
		Check(transport.Buffer(one.data(), one.size()) == 5 && transport.Buffer(two.data(), two.size()) == 300 &&
				  transport.PendingSendBytes() == 305,
			  "Buffer keeps what it is given and answers its length");
		Check(transport.Flush() && transport.PendingSendBytes() == 0 && packet_id == 255,
			  "Flush sends it and advances the packet id");
		Bytes expected = {0x12, 0x01, 0x01, 0x39, 0x00, 0x00, 254, 0x00};  // 8 + 305 = 0x139
		expected.insert(expected.end(), one.begin(), one.end());
		expected.insert(expected.end(), two.begin(), two.end());
		Check(ReadUpTo(pair.b, expected.size()) == expected,
			  "as one PRELOGIN packet: type 0x12, end of message, the length, the id, the bytes in order");
		transport.Buffer(one.data(), one.size());
		transport.Flush();
		transport.Buffer(one.data(), one.size());
		transport.Flush();
		const Bytes next = ReadUpTo(pair.b, 26);  // two packets of 8 + 5
		Check(packet_id == 1 && next.size() == 26 && next[6] == 255 && next[13 + 6] == 0,
			  "the id wraps from 255 to 0 like the connection's: the packets carry 255, then 0");
	}
	{
		SocketPair pair;
		uint8_t packet_id = 1;
		TlsHandshakeTransport transport(pair.a, packet_id);
		uint8_t buffer[512];
		Check(transport.Receive(buffer, sizeof(buffer), 30) == 0, "nothing within the timeout: 0");

		const Bytes payload = Pattern(100, 5);
		WriteAll(pair.b, Packet(0x12, 0x01, payload));
		Check(transport.Receive(buffer, 5, 1000) == 5 &&
				  Bytes(buffer, buffer + 5) == Bytes(payload.begin(), payload.begin() + 5) &&
				  transport.PendingReceiveBytes() == 95,
			  "a record header's five bytes of a packet, the rest kept");
		Check(transport.Receive(buffer, 60, 1000) == 60 &&
				  Bytes(buffer, buffer + 60) == Bytes(payload.begin() + 5, payload.begin() + 65),
			  "the next bytes from what was kept, without reading the socket");
		Check(transport.Receive(buffer, 500, 1000) == 35 && transport.PendingReceiveBytes() == 0,
			  "no more than the packet holds");
		Check(transport.Receive(buffer, 500, 30) == 0, "and then the next packet is waited for");

		WriteAll(pair.b, Packet(0x04, 0x01, Pattern(10, 1)));
		Check(transport.Receive(buffer, 500, 1000) == 10, "a reply packet (0x04) is taken as a PRELOGIN is");
		WriteAll(pair.b, Packet(0x04, 0x01, Bytes()));
		Check(transport.Receive(buffer, 500, 1000) == 0, "a packet of a header alone gives no bytes");

		// What Buffer kept goes out before anything is read.
		const Bytes hello = Pattern(40, 7);
		transport.Buffer(hello.data(), hello.size());
		WriteAll(pair.b, Packet(0x04, 0x01, Pattern(3, 1)));
		Check(transport.Receive(buffer, 500, 1000) == 3 && transport.PendingSendBytes() == 0 && packet_id == 2,
			  "Receive sends what was kept first");
		const Bytes sent = ReadUpTo(pair.b, 48);
		Check(sent.size() == 48 && sent[0] == 0x12 && sent[6] == 1 && Bytes(sent.begin() + 8, sent.end()) == hello,
			  "as one PRELOGIN packet");
	}
	{
		// Regression: a packet that arrives in pieces slower than the timeout. Each call gives up at its
		// timeout (it used to block in the read until the rest came), and the packet is not lost for it.
		SocketPair pair;
		uint8_t packet_id = 1;
		TlsHandshakeTransport transport(pair.a, packet_id);
		const Bytes payload = Pattern(40, 3);
		const Bytes whole = Packet(0x12, 0x01, payload);
		uint8_t buffer[64];
		const auto start = std::chrono::steady_clock::now();
		WriteAll(pair.b, whole.data(), 3);
		const int in_header = transport.Receive(buffer, sizeof(buffer), 100);
		WriteAll(pair.b, whole.data() + 3, 5 + 10);
		const int in_payload = transport.Receive(buffer, sizeof(buffer), 100);
		const auto took =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		Check(in_header == 0 && in_payload == 0 && took >= 180 && took < 2000,
			  "a packet that stops inside its header, then inside its payload: 0 at each timeout");
		Check(transport.PendingReceiveBytes() == 0, "and nothing of the unfinished packet is handed out");
		WriteAll(pair.b, whole.data() + 18, whole.size() - 18);
		Check(transport.Receive(buffer, sizeof(buffer), 1000) == 40 && Bytes(buffer, buffer + 40) == payload,
			  "the rest arriving, the packet is whole: every byte, in order");
		WriteAll(pair.b, Packet(0x04, 0x01, Pattern(7, 9)));
		Check(transport.Receive(buffer, sizeof(buffer), 1000) == 7 && Bytes(buffer, buffer + 7) == Pattern(7, 9),
			  "and the packet after it is read from its own header");
	}
	struct Bad {
		Bytes bytes;
		bool close;
		const char *what;
	};
	const Bad bad[] = {{Packet(0x01, 0x01, Pattern(10, 1)), false, "a packet that is neither a reply nor a PRELOGIN"},
					   {{0x12, 0x01, 0x00, 0x07, 0, 0, 1, 0}, false, "a length of 7, shorter than the header"},
					   {{0x12, 0x01, 0x00, 0x00, 0, 0, 1, 0}, false, "a length of 0"},
					   {{}, true, "the peer closing before a packet"},
					   {{0x12, 0x01, 0x00}, true, "the peer closing inside a header"},
					   {{0x12, 0x01, 0x00, 0x20, 0, 0, 1, 0, 1, 2, 3}, true, "the peer closing inside a payload"}};
	for (const auto &b : bad) {
		SocketPair pair;
		uint8_t packet_id = 1;
		TlsHandshakeTransport transport(pair.a, packet_id);
		WriteAll(pair.b, b.bytes);
		if (b.close) {
			pair.CloseB();
		}
		uint8_t buffer[64];
		Check(transport.Receive(buffer, sizeof(buffer), 1000) == -1, std::string(b.what) + " is an error");
	}
	{
		// Sending to a peer that is gone.
		SocketPair pair;
		uint8_t packet_id = 1;
		TlsHandshakeTransport transport(pair.a, packet_id);
		pair.CloseB();
		const Bytes data = Pattern(100, 1);
		transport.Buffer(data.data(), data.size());
		uint8_t buffer[8];
		Check(!transport.Flush() || transport.Receive(buffer, sizeof(buffer), 100) == -1,
			  "a peer that is gone: the send or the read after it fails");
	}
}
#endif

//------------------------------------------------------------------------------
// A signal during a wait
//------------------------------------------------------------------------------
volatile std::sig_atomic_t signals_delivered = 0;

void OnSignal(int) {
	signals_delivered = signals_delivered + 1;
}

//! Runs `wait` on this thread while another sends it SIGUSR1 after 100 ms and, when `bytes` is not empty,
//! writes them to `peer` 200 ms after that. The handler is installed without SA_RESTART -- poll() is not
//! restarted either way -- so the wait under way is cut short with EINTR.
template <class WAIT>
void WithSignal(int peer, const Bytes &bytes, WAIT wait) {
	struct sigaction action;
	std::memset(&action, 0, sizeof(action));
	action.sa_handler = OnSignal;
	sigemptyset(&action.sa_mask);
	struct sigaction before;
	sigaction(SIGUSR1, &action, &before);
	const pthread_t waiter = pthread_self();
	std::thread other([&]() {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		pthread_kill(waiter, SIGUSR1);
		if (!bytes.empty()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			WriteAll(peer, bytes);
		}
	});
	wait();
	other.join();
	sigaction(SIGUSR1, &before, nullptr);
}

long long MillisSince(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

//! Regressions: a signal ends poll() with EINTR, and the wait reported that as its own answer -- a timeout
//! before the time was up (Receive, and through it a query that "timed out" or "lost its connection"), an
//! error (the handshake's transport).
void TestSignals(const ServerIdentity &identity) {
	std::cout << "A signal during a wait" << std::endl;
	signals_delivered = 0;
	{
		Pair pair;
		const Bytes in = Pattern(24, 5);
		uint8_t buffer[64];
		ssize_t n = -2;
		WithSignal(pair.peer, in, [&]() { n = pair.socket.Receive(buffer, sizeof(buffer), 3000); });
		Check(n == 24 && Bytes(buffer, buffer + 24) == in && pair.socket.IsConnected(),
			  "Receive waits on through a signal and returns what arrives after it (" + std::to_string(n) + ")");
	}
	{
		Pair pair;
		uint8_t buffer[64];
		ssize_t n = -2;
		const auto start = std::chrono::steady_clock::now();
		WithSignal(pair.peer, Bytes(), [&]() { n = pair.socket.Receive(buffer, sizeof(buffer), 400); });
		const auto took = MillisSince(start);
		Check(n == 0 && pair.socket.IsConnected() && took >= 350 && took < 2500,
			  "with nothing arriving the timeout is the whole of it, counted once (" + std::to_string(took) + " ms)");
	}
	{
		Pair pair;
		const Bytes payload = Pattern(30, 2);
		TdsPacket packet;
		bool got = false;
		WithSignal(pair.peer, Packet(0x04, 0x01, payload), [&]() { got = pair.socket.ReceivePacket(packet, 3000); });
		Check(got && packet.GetPayload() == payload, "ReceivePacket too: the packet that arrives after the signal");
	}
#ifndef TDS_SOCKET_TEST_NO_TRANSPORT
	{
		using duckdb::tds::TlsHandshakeTransport;
		SocketPair pair;
		uint8_t packet_id = 1;
		TlsHandshakeTransport transport(pair.a, packet_id);
		const Bytes payload = Pattern(12, 4);
		uint8_t buffer[64];
		int n = -2;
		WithSignal(pair.b, Packet(0x12, 0x01, payload), [&]() { n = transport.Receive(buffer, sizeof(buffer), 3000); });
		Check(n == 12 && Bytes(buffer, buffer + 12) == payload,
			  "the handshake's transport waits on through a signal, where it failed the handshake (" +
				  std::to_string(n) + ")");
	}
#endif
	{
		// After the handshake, over TLS (review of #617): the read is an SSL_read under a receive timeout,
		// which a signal cuts short as it does poll(); OpenSSL says "read again", and that was answered as 0,
		// a timeout.
		TlsOptions trust;
		trust.verify_certificate = false;
		Pair pair;
		ServerSeen seen;
		std::thread server(ServeTls, pair.peer, std::cref(identity), ServerFault::SlowEcho, size_t(1), TLS1_2_VERSION,
						   std::ref(seen));
		pair.peer = -1;
		uint8_t packet_id = 1;
		const bool enabled = pair.socket.EnableTls(packet_id, 5000, "", trust);
		const Bytes out = {10, 20, 30, 40};
		uint8_t buffer[64];
		ssize_t n = -2;
		const bool sent = enabled && pair.socket.Send(out);
		// The answer comes 300 ms after the request; the signal at 100.
		WithSignal(-1, Bytes(), [&]() { n = pair.socket.Receive(buffer, sizeof(buffer), 3000); });
		Check(sent && n == 4 && Bytes(buffer, buffer + 4) == Bytes({11, 21, 31, 41}) && pair.socket.IsConnected(),
			  "over TLS, Receive waits on through a signal and returns the answer (" + std::to_string(n) + ")");
		const auto start = std::chrono::steady_clock::now();
		WithSignal(-1, Bytes(), [&]() { n = pair.socket.Receive(buffer, sizeof(buffer), 400); });
		const auto took = MillisSince(start);
		Check(n == 0 && pair.socket.IsConnected() && took >= 350 && took < 2500,
			  "and with nothing arriving its timeout is the whole of it (" + std::to_string(took) + " ms)");
		pair.socket.Close();
		server.join();
	}
	Check(signals_delivered == 6,
		  "every signal of these cases was delivered (" + std::to_string(signals_delivered) + ")");
}

}  // namespace

int main() {
	std::signal(SIGPIPE, SIG_IGN);
	const ServerIdentity identity;
	TestConnect();
	TestPlainIo();
	TestFraming();
	TestEnableTls(identity);
	TestStrictTls(identity);
	TestTlsReadTimeout(identity);
	TestKeyExchangePolicy();
	TestServerCertificatePin(identity);
	TestServerNameIndication(identity);
	TestTheRest(identity);
#ifndef TDS_SOCKET_TEST_NO_TRANSPORT
	TestTransport();
#endif
	TestSignals(identity);
	std::cout << (failures ? "FAILED" : "all passed") << std::endl;
	return failures ? 1 : 0;
}

#endif
