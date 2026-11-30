//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_key_secret.hpp
//
// Spec 087 D1 - D4: the `mssql_backup_key` secret -- the only way key material reaches the reader -- and
// the selection of one for a backup file: the longest matching scope first, the thumbprint second, the
// chosen one's thumbprint required to be the backup's. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_crypto.hpp"
#include "duckdb/common/exception.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {
class ClientContext;
class ExtensionLoader;

namespace mssql {
namespace backup {

//! D10's refusal: a backup whose key no secret the path selects holds. Its own type so mssql_backup_info, which
//! opens a backup as any call does, can fall back to what the file says in clear on exactly this (review of
//! 087: it used to read every file's clear headers first, on every call).
class MissingBackupKey : public InvalidInputException {
public:
	explicit MissingBackupKey(const std::string &message) : InvalidInputException(message) {}
};

//! D13: a key kept by an opened backup whose secret D3 no longer selects (a secret renamed or moved, a longer scope's
//! added). A backup opened over files treats it as a miss and opens again through the secret selected now (review of
//! #692); an attached one refuses with it.
class HeldKeyMovedError : public MissingBackupKey {
public:
	explicit HeldKeyMovedError(const std::string &message) : MissingBackupKey(message) {}
};

//! The secret type `mssql_backup_key` (provider `config`): `certificate` / `certificate_data`, `private_key`
//! / `private_key_data`, `password` (redacted), and the secret's scope. D2: the files are read and checked
//! at CREATE SECRET -- the certificate parsed, its thumbprint computed, the private key opened with the
//! password and its modulus matched to the certificate's -- so a wrong password fails there, before any
//! backup is touched. The secret keeps the certificate, the key container as it was given -- password-protected
//! for an encrypted PVK, a PFX or an encrypted PEM, the plain key for an unencrypted PVK or PEM (review of #670)
//! -- and the password (both redacted in display, in clear in a PERSISTENT secret's file), and shows the
//! thumbprint.
//! D11: or, created IN an external storage (a secrets service), `private_key` the storage's reference to the key,
//! `mint+unwrap://…` (secret_compute::IsComputed; the owner, 2026-11-28) -- and the certificates of the key's versions
//! (`certificate` / `certificate_data` / `certificates`, their `thumbprints` computed) or, for an EKM asymmetric key,
//! its `thumbprints` alone: no private key or password. The storage unwraps a backup's key itself (D12). Refused in
//! DuckDB's own storages.
void RegisterBackupKeySecret(ExtensionLoader &loader);

//! D3 / D4, on every call: the content key of the encrypted backup file `path` -- or of a TDE database, its
//! DEK (`what` names which in errors) -- whose wrapped key `wrapped` the certificate `thumbprint` names: the
//! `mssql_backup_key` secrets whose scope matches the path and whose certificate is that thumbprint's, the
//! longest scope's (per certificate: a file needing two takes each from its own scope; owner, 2026-11-30); its
//! private key unwraps the key. A file no such secret holds the key of is refused by name (the path, the
//! thumbprint, the secrets that matched the path), never a secret outside the matching scopes.
//! D10: whether D3 selects a secret for `path` and `thumbprint` (a probe: never unwraps, never throws for none).
bool HasBackupKeySecret(ClientContext &context, const std::string &path, const Thumbprint &thumbprint);
//! D4: the secret D3 selects for `path` still holds the certificate `thumbprint` names, else D10's refusal (the
//! thumbprint, the secrets that match, CREATE SECRET's form). Selection only: nothing is decrypted, so a key
//! already unwrapped (a cached entry's, an attached backup's) is used only while a secret still holds it.
//! D13: `held`, a key already unwrapped, is reused only under the secret that unwrapped it, or under one that holds
//! the key itself (checked at CREATE SECRET), never under a secret that merely lists the public thumbprint.
void RequireBackupKeySecret(ClientContext &context, const std::string &path, const Thumbprint &thumbprint,
							const std::string &what, const ContentKey *held = nullptr);

//! The keys one open (or one history read) has unwrapped, by the secret that unwrapped them, the certificate and the
//! wrapped blob: every family of a striped set carries the same wrapped key, and without it each would ask its secret
//! (a service's mint) again. Keyed by the chosen secret too, so D3's per-path selection still decides (two stripes
//! under two scopes are two secrets, two unwraps). Thread-safe.
class UnwrapCache {
public:
	std::shared_ptr<const ContentKey> Find(const std::string &key) const {
		std::lock_guard<std::mutex> guard(lock_);
		auto it = keys_.find(key);
		return it == keys_.end() ? nullptr : it->second;
	}
	void Put(const std::string &key, std::shared_ptr<const ContentKey> value) {
		std::lock_guard<std::mutex> guard(lock_);
		keys_[key] = std::move(value);
	}
	//! The unwraps done through it: tests count the mints an open makes.
	size_t Size() const {
		std::lock_guard<std::mutex> guard(lock_);
		return keys_.size();
	}

private:
	mutable std::mutex lock_;
	std::map<std::string, std::shared_ptr<const ContentKey>> keys_;
};

//! D3 on every call: the secret for `path` and `thumbprint` unwraps `wrapped` (locally, or its storage computes it,
//! D12). `cache`, when given, answers a (secret, certificate, blob) it unwrapped before in the same open.
std::shared_ptr<const ContentKey> SelectContentKey(ClientContext &context, const std::string &path,
												   const Thumbprint &thumbprint, const std::vector<uint8_t> &wrapped,
												   const std::string &what, UnwrapCache *cache = nullptr);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
