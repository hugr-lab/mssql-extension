//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// tds_tls_context.cpp
//
// TLS wrapper implementation using the TLS library (mssql_tls).
// This file wraps TlsImpl which uses OpenSSL for TLS functionality.
//===----------------------------------------------------------------------===//

#include "tds/tls/tds_tls_context.hpp"
#include "tds/tls/tds_tls_impl.hpp"

#include <cstdio>
#include <cstdlib>

// Debug logging
static int GetMssqlDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_TLS_DEBUG_LOG(lvl, fmt, ...)                                  \
	do {                                                                    \
		if (GetMssqlDebugLevel() >= lvl)                                    \
			fprintf(stderr, "[MSSQL TLS STATIC] " fmt "\n", ##__VA_ARGS__); \
	} while (0)

namespace duckdb {
namespace tds {
const char *TlsErrorCodeToString(TlsErrorCode code) {
	// In the enum's order (tds_tls_context.hpp): the codes are consecutive from NONE = 0.
	static const char *const TEXT[] = {
		"No error",													// NONE
		"TLS initialization failed",								// INIT_FAILED
		"TLS handshake failed",										// HANDSHAKE_FAILED
		"TLS handshake timed out",									// HANDSHAKE_TIMEOUT
		"TLS send failed",											// SEND_FAILED
		"TLS receive failed",										// RECV_FAILED
		"TLS not initialized",										// NOT_INITIALIZED
		"Server closed TLS connection",								// PEER_CLOSED
		"Server does not support encryption",						// SERVER_NO_ENCRYPT
		"TLS not available",										// TLS_NOT_AVAILABLE
		"Server certificate verification failed",					// CERT_VERIFY_FAILED
		"No answer to the TLS handshake",							// NO_ANSWER
		"Connection closed before the TLS handshake was answered",	// CLOSED_BEFORE_ANSWER
		"Server selected another ALPN protocol",					// ALPN_MISMATCH
		"Key exchange not allowed by the connection's policy",		// KEY_EXCHANGE_REFUSED
		"Server certificate is not the pinned one",					// CERT_PIN_MISMATCH
	};
	static_assert(sizeof(TEXT) / sizeof(TEXT[0]) == static_cast<size_t>(TlsErrorCode::CERT_PIN_MISMATCH) + 1,
				  "one text per TlsErrorCode, in its order");
	const auto index = static_cast<size_t>(code);
	return index < sizeof(TEXT) / sizeof(TEXT[0]) ? TEXT[index] : "Unknown TLS error";
}

// Implementation wraps TlsImpl from the static library
struct TlsTdsContextImpl {
	std::unique_ptr<TlsImpl> tls;
	std::string last_error;
	TlsErrorCode last_error_code = TlsErrorCode::NONE;

	TlsTdsContextImpl() : tls(new TlsImpl()) {}
};

TlsTdsContext::TlsTdsContext() : impl_(new TlsTdsContextImpl()) {}

TlsTdsContext::~TlsTdsContext() noexcept {
	try {
		if (impl_ && impl_->tls) {
			impl_->tls->Close();
		}
	} catch (const std::exception &e) {
		// PR #118 review M1: debug-gated stderr surfaces the swallow.
		MSSQL_TLS_DEBUG_LOG(1, "~TlsTdsContext: swallowed exception during Close: %s", e.what());
	} catch (...) {
		MSSQL_TLS_DEBUG_LOG(1, "~TlsTdsContext: swallowed unknown exception during Close");
	}
}

TlsTdsContext::TlsTdsContext(TlsTdsContext &&other) noexcept : impl_(std::move(other.impl_)) {}

TlsTdsContext &TlsTdsContext::operator=(TlsTdsContext &&other) noexcept {
	if (this != &other) {
		if (impl_ && impl_->tls) {
			impl_->tls->Close();
		}
		impl_ = std::move(other.impl_);
	}
	return *this;
}

bool TlsTdsContext::Initialize(const TlsOptions &options) {
	MSSQL_TLS_DEBUG_LOG(1, "Initialize: starting");
	if (!impl_->tls) {
		impl_->last_error_code = TlsErrorCode::TLS_NOT_AVAILABLE;
		impl_->last_error = "TLS implementation not available";
		MSSQL_TLS_DEBUG_LOG(1, "Initialize: FAILED - TLS impl not available");
		return false;
	}

	if (impl_->tls->Initialize(options)) {
		MSSQL_TLS_DEBUG_LOG(1, "Initialize: SUCCESS");
		return true;
	}

	impl_->last_error_code = static_cast<TlsErrorCode>(impl_->tls->GetLastErrorCode());
	impl_->last_error = impl_->tls->GetLastError();
	MSSQL_TLS_DEBUG_LOG(1, "Initialize: FAILED - %s", impl_->last_error.c_str());
	return false;
}

bool TlsTdsContext::WrapSocket(int socket_fd, const std::string &hostname) {
	MSSQL_TLS_DEBUG_LOG(1, "WrapSocket: fd=%d, hostname=%s", socket_fd, hostname.empty() ? "(none)" : hostname.c_str());
	if (!impl_->tls) {
		MSSQL_TLS_DEBUG_LOG(1, "WrapSocket: FAILED - TLS impl not available");
		return false;
	}

	if (impl_->tls->WrapSocket(socket_fd, hostname)) {
		MSSQL_TLS_DEBUG_LOG(1, "WrapSocket: SUCCESS");
		return true;
	}

	impl_->last_error_code = static_cast<TlsErrorCode>(impl_->tls->GetLastErrorCode());
	impl_->last_error = impl_->tls->GetLastError();
	MSSQL_TLS_DEBUG_LOG(1, "WrapSocket: FAILED - %s", impl_->last_error.c_str());
	return false;
}

void TlsTdsContext::SetBioCallbacks(TlsSendCallback send_cb, TlsRecvCallback recv_cb) {
	if (impl_->tls) {
		impl_->tls->SetBioCallbacks(std::move(send_cb), std::move(recv_cb));
	}
}

void TlsTdsContext::ClearBioCallbacks() {
	if (impl_->tls) {
		impl_->tls->ClearBioCallbacks();
	}
}

bool TlsTdsContext::Handshake(int timeout_ms) {
	MSSQL_TLS_DEBUG_LOG(1, "Handshake: starting (timeout=%dms)", timeout_ms);
	if (!impl_->tls) {
		MSSQL_TLS_DEBUG_LOG(1, "Handshake: FAILED - TLS impl not available");
		return false;
	}

	if (impl_->tls->Handshake(timeout_ms)) {
		MSSQL_TLS_DEBUG_LOG(1, "Handshake: SUCCESS");
		return true;
	}

	impl_->last_error_code = static_cast<TlsErrorCode>(impl_->tls->GetLastErrorCode());
	impl_->last_error = impl_->tls->GetLastError();
	MSSQL_TLS_DEBUG_LOG(1, "Handshake: FAILED - %s", impl_->last_error.c_str());
	return false;
}

ssize_t TlsTdsContext::Send(const uint8_t *data, size_t length) {
	if (!impl_->tls) {
		return -1;
	}

	ssize_t result = impl_->tls->Send(data, length);
	if (result < 0) {
		impl_->last_error_code = static_cast<TlsErrorCode>(impl_->tls->GetLastErrorCode());
		impl_->last_error = impl_->tls->GetLastError();
	}
	return result;
}

ssize_t TlsTdsContext::Receive(uint8_t *buffer, size_t max_length, int timeout_ms) {
	if (!impl_->tls) {
		return -1;
	}

	ssize_t result = impl_->tls->Receive(buffer, max_length, timeout_ms);
	if (result <= 0) {
		// Copy error info for both errors (< 0) and peer closed (== 0)
		impl_->last_error_code = static_cast<TlsErrorCode>(impl_->tls->GetLastErrorCode());
		impl_->last_error = impl_->tls->GetLastError();
	}
	return result;
}

void TlsTdsContext::Close() {
	if (impl_->tls) {
		impl_->tls->Close();
	}
}

bool TlsTdsContext::IsInitialized() const {
	return impl_->tls && impl_->tls->IsInitialized();
}

const std::string &TlsTdsContext::GetLastError() const {
	return impl_->last_error;
}

TlsErrorCode TlsTdsContext::GetLastErrorCode() const {
	return impl_->last_error_code;
}

std::string TlsTdsContext::GetCipherSuite() const {
	return impl_->tls ? impl_->tls->GetCipherSuite() : "";
}

std::string TlsTdsContext::GetTlsVersion() const {
	return impl_->tls ? impl_->tls->GetTlsVersion() : "";
}

std::string TlsTdsContext::GetKeyExchangeGroup() const {
	return impl_->tls ? impl_->tls->GetKeyExchangeGroup() : "";
}

std::string TlsTdsContext::GetAlpnSelected() const {
	return impl_->tls ? impl_->tls->GetAlpnSelected() : "";
}

}  // namespace tds
}  // namespace duckdb
