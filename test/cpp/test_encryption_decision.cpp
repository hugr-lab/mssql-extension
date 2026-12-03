// test/cpp/test_encryption_decision.cpp
//
// Spec 098 D1 / D2a: what the client does with the server's answer to PRELOGIN's ENCRYPTION option, as a
// table, and the PRELOGIN packets' bytes. No socket, no SQL Server.
//
// The decision's first two blocks are the behaviour the two PRELOGIN functions had before they were merged
// (DoPrelogin, DoPreloginWithFedAuth); the bytes are what the two builders produced before they were
// (captured from the archive built at 3ef5238a), so the merge is shown to have changed nothing on the wire.
//
// Part of STANDALONE_TEST_SOURCES (`make test-cpp`), which CI runs.

#include "tds/tds_encryption.hpp"
#include "tds/tds_protocol.hpp"

#include <cstdio>
#include <iostream>
#include <string>

using namespace duckdb::tds;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::string Hex(const TdsPacket &packet) {
	std::string out;
	char buffer[3];
	for (auto byte : packet.GetPayload()) {
		std::snprintf(buffer, sizeof(buffer), "%02x", byte);
		out += buffer;
	}
	return out;
}

void TestDecision() {
	std::cout << "DecideEncryption" << std::endl;
	struct Row {
		EncryptMode mode;
		EncryptionOption answer;
		EncryptionAction action;
		const char *reason;
	};
	const char *const not_sup = "TLS requested but server does not support encryption (ENCRYPT_NOT_SUP)";
	const char *const declined = "TLS requested but server declined encryption (ENCRYPT_OFF)";
	const char *const required = "Server requires encryption (ENCRYPT_REQ) but use_encrypt=false";
	const Row rows[] = {
		{EncryptMode::Off, EncryptionOption::ENCRYPT_OFF, EncryptionAction::Plain, nullptr},
		{EncryptMode::Off, EncryptionOption::ENCRYPT_NOT_SUP, EncryptionAction::Plain, nullptr},
		{EncryptMode::Off, EncryptionOption::ENCRYPT_ON, EncryptionAction::Plain, nullptr},
		{EncryptMode::Off, EncryptionOption::ENCRYPT_REQ, EncryptionAction::Refuse, required},
		{EncryptMode::Mandatory, EncryptionOption::ENCRYPT_ON, EncryptionAction::StartTls, nullptr},
		{EncryptMode::Mandatory, EncryptionOption::ENCRYPT_REQ, EncryptionAction::StartTls, nullptr},
		{EncryptMode::Mandatory, EncryptionOption::ENCRYPT_OFF, EncryptionAction::Refuse, declined},
		{EncryptMode::Mandatory, EncryptionOption::ENCRYPT_NOT_SUP, EncryptionAction::Refuse, not_sup},
		// Strict: SQL Server 2025 answers ENCRYPT_NOT_SUP whatever was sent (measured, E2). No answer refuses.
		{EncryptMode::Strict, EncryptionOption::ENCRYPT_NOT_SUP, EncryptionAction::AlreadyEncrypted, nullptr},
		{EncryptMode::Strict, EncryptionOption::ENCRYPT_OFF, EncryptionAction::AlreadyEncrypted, nullptr},
		{EncryptMode::Strict, EncryptionOption::ENCRYPT_ON, EncryptionAction::AlreadyEncrypted, nullptr},
		{EncryptMode::Strict, EncryptionOption::ENCRYPT_REQ, EncryptionAction::AlreadyEncrypted, nullptr},
	};
	for (const auto &row : rows) {
		const EncryptionDecision decision = DecideEncryption(row.mode, row.answer);
		const bool reason_ok =
			row.reason ? (decision.reason && std::string(decision.reason) == row.reason) : decision.reason == nullptr;
		Check(decision.action == row.action && reason_ok, "mode " + std::to_string(static_cast<int>(row.mode)) +
															  ", answer " +
															  std::to_string(static_cast<int>(row.answer)));
	}
	Check(EncryptionToSend(EncryptMode::Off) == EncryptionOption::ENCRYPT_NOT_SUP &&
			  EncryptionToSend(EncryptMode::Mandatory) == EncryptionOption::ENCRYPT_ON &&
			  EncryptionToSend(EncryptMode::Strict) == EncryptionOption::ENCRYPT_ON,
		  "the ENCRYPTION byte sent: NOT_SUP when off, ON otherwise");
	Check(ConnectionSecurity().encrypt == EncryptMode::Mandatory && ConnectionSecurity().tls.verify_certificate,
		  "a connection's default: TLS under TDS 7.4, the certificate verified");
}

void TestPreloginBytes() {
	std::cout << "BuildPrelogin, byte for byte as before the merge" << std::endl;
	PreloginRequest fedauth;
	fedauth.fedauth_required = true;
	Check(Hex(TdsProtocol::BuildPrelogin(EncryptionOption::ENCRYPT_NOT_SUP)) == "00000b00060100110001ff0f000000000002",
		  "SQL / integrated login, Encrypt off");
	Check(Hex(TdsProtocol::BuildPrelogin(EncryptionOption::ENCRYPT_ON)) == "00000b00060100110001ff0f000000000001",
		  "SQL / integrated login, Encrypt on");
	Check(Hex(TdsProtocol::BuildPrelogin(EncryptionOption::ENCRYPT_ON, fedauth)) ==
			  "000024000601002a000102002b000103002c0004040030000105003100240600550001ff060009010000010000000000004d1108"
			  "698305404c8d4c408d680532cde456daab27ff423da6b9887b29506b810000000001",
		  "Azure AD login, Encrypt on");
	Check(Hex(TdsProtocol::BuildPrelogin(EncryptionOption::ENCRYPT_NOT_SUP, fedauth)) ==
			  "000024000601002a000102002b000103002c0004040030000105003100240600550001ff060009010000020000000000004d1108"
			  "698305404c8d4c408d680532cde456daab27ff423da6b9887b29506b810000000001",
		  "Azure AD login, Encrypt off");
}

}  // namespace

int main() {
	TestDecision();
	TestPreloginBytes();
	if (failures) {
		std::cout << failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "all passed" << std::endl;
	return 0;
}
