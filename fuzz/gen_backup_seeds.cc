// Writes the seed corpora of the backup reader's fuzz harnesses (spec 085 task 10) into
// fuzz/corpus/backup_*: synthetic inputs only (the test builders' images), never a backup made on
// a SQL Server whose data is not ours to publish (spec 085 T4).
//
//   c++ -std=c++17 -I src/include -I test/cpp/backup fuzz/gen_backup_seeds.cc src/backup/backup_bytes.cpp \
//       src/backup/backup_mtf.cpp src/backup/backup_page_index.cpp src/backup/backup_pass_search.cpp \
//       src/backup/backup_allocation.cpp src/backup/backup_record.cpp src/backup/backup_page.cpp \
//       src/backup/backup_container.cpp src/backup/backup_xpress.cpp src/backup/backup_system_tables.cpp \
//       src/backup/backup_iam.cpp src/backup/backup_cd_record.cpp src/backup/backup_cd_writer.cpp \
//       src/backup/backup_versions.cpp src/backup/backup_crypto.cpp src/backup/backup_set.cpp \
//       -I<openssl>/include <openssl>/lib/libcrypto.a -o /tmp/gen_backup_seeds \
//       && /tmp/gen_backup_seeds fuzz/corpus   # from the root (OpenSSL: build/release/vcpkg_installed/<triplet>)
//
// backup_mtf: the builder's image as a full, a log, a differential, a forked and an ANSI-string backup.
// backup_container: a full backup whose pass is real pages, in an MSSQLBAK container laid out as E13
// found them (one stored 64 KB block per extent group, the media label at 0x1E0 as a ZSTD-flagged block
// the harness's copying decoder pads, the seek index and the tail). No seed ends in .bak: the
// repository ignores *.bak, so that no real backup is committed by accident. backup_xpress:
// literal runs under a 9-bit code. backup_page: compact passes (fuzz_backup_page's format) in order, striped, and out
// of order. backup_catalog (fuzz_backup_catalog's format: options, a LOB root, pages): pages of the committed
// synthetic sample test/data/backup/full.bak (made by test/backup/gen/generate.sh on a throwaway instance) -- the
// boot page and sysallocunits, the other bootstrap tables, a mix with an IAM page -- and a synthetic LOB tree.
// backup_record (fuzz_backup_record's format: a layout, then a page): the sample's two user tables' first
// pages with their layouts, and pages of the record forms E20 measured.
// backup_lob (fuzz_backup_lob's format): every off-row form over synthetic text pages -- an in-row root
// over an INTERNAL node, a last leaf holding more than claimed, row-overflow, root pointers to a LARGE_ROOT,
// a SMALL_ROOT and a NULL root -- and a map.
// Spec 087 (task 8): backup_enc_chain -- the backup_container seed in each encrypted form (flags 0x87: blocks
// 0x31 under the harness's backup key; 0xAB: a TDE database's compressed backup, blocks 0x61 under its DEK, the
// DEK's fields at 0x214, the label at 0x438; 0x2F: blocks 0x71 under both), and one whose data pages are TDE
// pages (flag 0x0800, [96:8192] under the DEK). backup_keyblob: a PLAINTEXTKEYBLOB of each algorithm.
// backup_pvk: a 1024-bit RSA key generated here as a PVK (after its magic, which the harness writes), not
// encrypted and encrypted under "password" -- a new key on every run of this program.
// Spec 090 PR 1: backup_recovery (fuzz_backup_recovery's format: options, a page's head and slot array, row log
// records) -- a heap's redo, a clustered page's (an insert, a ghost and its re-insert, modifies by key, a split's
// delete, an expunge), a page laid out from its image, a LOB page's, and a heap's physical undo.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_crypto.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_page_index.hpp"
#include "backup/backup_system_tables.hpp"
#include "mtf_builder.hpp"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>

using namespace duckdb::mssql::backup;
using namespace mtf_builder;

static std::string out_dir;

static void Write(const std::string &target, const std::string &name, const Bytes &bytes) {
	const std::string dir = out_dir + "/" + target;
	std::string mk = "mkdir -p '" + dir + "'";
	if (std::system(mk.c_str()) != 0) {
		std::exit(1);
	}
	FILE *f = std::fopen((dir + "/" + name).c_str(), "wb");
	std::fwrite(bytes.data(), 1, bytes.size(), f);
	std::fclose(f);
	std::printf("%s/%s: %zu bytes\n", target.c_str(), name.c_str(), bytes.size());
}

static void Header(Bytes &file, size_t at, uint8_t kind, size_t output, size_t payload) {
	file[at] = kind;
	file[at + 1] = static_cast<uint8_t>(output / 512);
	Put16(file, at + 2, static_cast<uint16_t>(payload == 65536 ? 0 : payload));
}

//! One 8 KB page of file 1: the file header (its slot 0 record names file 1 and its Size), a PFS
//! page (every page allocated), a GAM page (every extent allocated), or a data page.
static Bytes RealPage(uint32_t page, uint32_t size) {
	Bytes p(8192, 0);
	p[0] = 1;
	p[1] = page == 0 ? 15 : page == 1 ? 11 : page == 2 ? 8 : 1;
	Put32(p, 32, page);
	Put16(p, 36, 1);
	if (page == 0) {
		Put16(p, 8190, 96);
		const Bytes record = FileHeaderRecordBytes(1, size);
		std::memcpy(&p[96], record.data(), record.size());
	} else if (page == 1) {
		std::memset(&p[100], 0x40, size);
	}
	return p;
}

//! A full backup whose pass is real pages (extents `extents` of file 1, 0xFFFFFFFF a zero group), in
//! an MSSQLBAK container laid out as E13 found them: the pass's units on a block boundary, one
//! 64 KB block per extent group, seek index entries at the pass's end and at MSLS, the media label
//! at 0x1E0 and the tail.
static void EncryptCbc(const Bytes &key, const uint8_t *iv, uint8_t *data, size_t size);
static Bytes Aes256Key(uint8_t byte);

//! `tde_pages` (spec 087): its data pages as a TDE database's (fuzz_backup_enc_chain's page key): m_flagBits
//! 0x0800 and [96:8192] under the DEK, IV = the page id, its file id, zeros.
static Bytes Container(const std::vector<uint32_t> &extents, bool tde_pages = false) {
	Options o;
	o.align_blocks = true;
	o.mqda_bytes = 2 + extents.size() * 65536;
	// Where MSDA starts in the data set (from SSET) does not depend on its header's size: pad the
	// header so the MQDA units (after its 22-byte stream header and 2-byte lead-in) start at 512.
	{
		auto probe = BuildImage(o);
		MemoryAccess m("probe", probe.data(), probe.size());
		auto l = WalkMtf(m);
		const size_t rel = static_cast<size_t>(l.Find("MSDA")->offset - l.Find("SSET")->offset);
		o.msda_header = 60 + (512 - (rel + 60 + 24) % 512) % 512;
	}
	uint32_t size = 0;
	for (uint32_t e : extents) {
		size = e == 0xFFFFFFFFu ? size : std::max(size, (e + 1) * 8);
	}
	o.mqda_content.assign(2, 0);
	for (uint32_t e : extents) {
		for (uint32_t k = 0; k < 8; k++) {
			Bytes page = e == 0xFFFFFFFFu ? Bytes(8192, 0) : RealPage(e * 8 + k, size);
			if (tde_pages && page[0] == 1 && page[1] == 1) {
				uint8_t iv[16] = {};
				std::memcpy(iv, &page[32], 4);
				std::memcpy(iv + 4, &page[36], 2);
				page[5] |= 0x08;
				EncryptCbc(Aes256Key(0x22), iv, &page[96], 8192 - 96);
			}
			o.mqda_content.insert(o.mqda_content.end(), page.begin(), page.end());
		}
	}
	const Bytes image = BuildImage(o);
	MemoryAccess plain("image", image.data(), image.size());
	auto layout = WalkMtf(plain);
	const auto *sset = layout.Find("SSET");
	const auto *msda = layout.Find("MSDA");
	const auto *msls = layout.Find("MSLS");
	Bytes data(image.begin() + sset->offset, image.begin() + msls->end);
	const uint64_t units = msda->Stream("MQDA")->data_offset + 2 - sset->offset;
	const uint64_t units_end = units + extents.size() * 65536;
	const uint64_t msls_at = msls->offset - sset->offset;
	// Block boundaries: up to 64 KB pieces, cut at the pass's units, its end and MSLS.
	std::vector<uint64_t> cuts = {0, units, units_end, msls_at, data.size()};
	Bytes file(8192, 0);
	std::memcpy(&file[0], "MSSQLBAK", 8);
	Put32(file, 8, 2);
	// ZSTD (flags 0x83): fuzz_backup_container hands ZSTD blocks to a decoder that copies and pads.
	Put32(file, 0x0C, 0x83);
	// The media label: the TAPE block's bytes to its SPAD header, a "compressed" block of 4 KB output at
	// 0x1E0, as every container has it (a stored 4 KB block would not fit in the header).
	const auto &tape = layout.blocks.front();
	const size_t tape_bytes = static_cast<size_t>(tape.streams.back().header_offset + 22);
	Header(file, 0x1E0, 0x21, 4096, tape_bytes);
	std::memcpy(&file[0x1E0 + 28], image.data(), tape_bytes);
	PutTag(file, 4096, "SFMB");
	Put16(file, 4096 + 50, Xor16(file, 4096, 50));
	std::vector<std::pair<uint64_t, uint64_t>> entries;	 // logical, physical
	for (size_t c = 0; c + 1 < cuts.size(); c++) {
		for (uint64_t at = cuts[c]; at < cuts[c + 1]; at += 65536) {
			const size_t n = static_cast<size_t>(std::min<uint64_t>(65536, cuts[c + 1] - at));
			if (at == units_end || at == msls_at) {
				entries.push_back({at, file.size()});
			}
			Bytes h(28, 0);
			Header(h, 0, 0x23, n, n);
			file.insert(file.end(), h.begin(), h.end());
			file.insert(file.end(), data.begin() + at, data.begin() + at + n);
		}
	}
	const uint64_t index_at = file.size();
	Bytes index(40 + 16 * entries.size(), 0);
	Put32(index, 0, 44);
	Put32(index, 24, 0x00010001);
	Put32(index, 28, static_cast<uint32_t>(entries.size()));
	for (size_t e = 0; e < entries.size(); e++) {
		Put64(index, 40 + 16 * e, entries[e].first);
		Put64(index, 48 + 16 * e, entries[e].second);
	}
	file.insert(file.end(), index.begin(), index.end());
	while ((file.size() + 16) % 4096 != 0) {
		file.push_back(0);
	}
	Bytes record(16, 0);
	Put16(record, 0, 1);
	Put16(record, 2, 1);
	Put32(record, 4, static_cast<uint32_t>(entries.size()));
	Put32(record, 8, static_cast<uint32_t>(file.size() - index_at - 8));
	file.insert(file.end(), record.begin(), record.end());
	const uint64_t tail_at = file.size();
	Bytes sfmb(4096, 0);
	PutTag(sfmb, 0, "SFMB");
	Put16(sfmb, 50, Xor16(sfmb, 0, 50));
	file.insert(file.end(), sfmb.begin(), sfmb.end());
	Bytes eset(4096, 0);
	Header(eset, 0, 0x23, 512, 512);
	file.insert(file.end(), eset.begin(), eset.end());
	// The last SFMB names the tail's and the head's (u32 room at +52, used at +56, the entries' offset at +60, u64
	// each, the latest first), as every container's does.
	Bytes last = sfmb;
	Put32(last, 52, 503);
	Put32(last, 56, 2);
	Put32(last, 60, 72);
	for (int i = 0; i < 8; i++) {
		last[72 + i] = static_cast<uint8_t>(tail_at >> (8 * i));
		last[80 + i] = static_cast<uint8_t>(uint64_t(4096) >> (8 * i));
	}
	file.insert(file.end(), last.begin(), last.end());
	return file;
}

//! Spec 101 E14: `container` as SQL Server 2017 writes a TDE database's -- flags 0x1B, its data's end in a piece after a
//! filemark of the data's kind (attribute bit 0x40000), then the data's end and the closing one, without it.
static Bytes PiecedContainer(const Bytes &container) {
	Bytes file(container.begin(), container.end() - 4096);	// the tail's filemark and a block after it, the last ones
	const size_t mark = file.size() - 2 * 4096;
	Bytes sfmb(file.begin() + mark, file.begin() + mark + 4096);
	const Bytes eset(file.begin() + mark + 4096, file.end());
	file[mark + 6] |= 0x04;
	Put16(file, mark + 50, 0);
	Put16(file, mark + 50, Xor16(file, mark, 50));
	const size_t tail = file.size();
	file.insert(file.end(), sfmb.begin(), sfmb.end());
	file.insert(file.end(), eset.begin(), eset.end());
	Put32(sfmb, 52, 503);
	Put32(sfmb, 56, 3);
	Put32(sfmb, 60, 72);
	Put32(sfmb, 72, static_cast<uint32_t>(tail));
	Put32(sfmb, 80, static_cast<uint32_t>(mark));
	Put32(sfmb, 88, 4096);
	file.insert(file.end(), sfmb.begin(), sfmb.end());
	Put32(file, 0x0C, 0x1B);
	Put32(file, 0x214, 20);
	Put32(file, 0x214 + 24, 256);
	return file;
}

// Spec 087: the keys fuzz_backup_enc_chain decrypts with (AES-256: 32 bytes of 0x11 for the backup's, of 0x22
// for the DEK).
static Bytes Aes256Key(uint8_t byte) {
	return Bytes(32, byte);
}

//! `size` bytes at `data` encrypted in place, AES-256-CBC, no padding (the inverse of DecryptCbc).
static void EncryptCbc(const Bytes &key, const uint8_t *iv, uint8_t *data, size_t size) {
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	int n = 0;
	if (!ctx || EVP_EncryptInit_ex(ctx, EVP_aes_256_cbc(), nullptr, key.data(), iv) != 1 ||
		EVP_CIPHER_CTX_set_padding(ctx, 0) != 1 ||
		EVP_EncryptUpdate(ctx, data, &n, data, static_cast<int>(size)) != 1 || static_cast<size_t>(n) != size) {
		std::fprintf(stderr, "EncryptCbc failed\n");
		std::exit(1);
	}
	EVP_CIPHER_CTX_free(ctx);
}

//! A block's payload (`at`, after its header) encrypted as a container's encrypted kinds are: its IV at the
//! header's [4:20], its length on disk at [20:24] (the plaintext rounded up to 16, the caller's padding),
//! under the DEK first and the backup's key outside it.
static void EncryptBlock(Bytes &file, size_t header, size_t disk, bool backup_layer, bool dek_layer, uint32_t n) {
	for (size_t i = 0; i < 16; i++) {
		file[header + 4 + i] = static_cast<uint8_t>(0x40 + i + n * 7);
	}
	Put32(file, header + 20, static_cast<uint32_t>(disk));
	if (dek_layer) {
		EncryptCbc(Aes256Key(0x22), &file[header + 4], &file[header + 28], disk);
	}
	if (backup_layer) {
		EncryptCbc(Aes256Key(0x11), &file[header + 4], &file[header + 28], disk);
	}
}

//! Container()'s file in an encrypted form (spec 087): `flags` 0x87 (BACKUP … WITH ENCRYPTION, ZSTD: the
//! harness's copying decoder), 0xAB (a TDE database's compressed backup, ZSTD) or 0x2F (both; MS_XPRESS by its
//! flags, the harness copies whatever the algorithm). Its stored blocks become "compressed" ones of the same
//! bytes (every cut of Container() is on a 512-byte boundary, so each block's output is its payload), each
//! encrypted; the encryptor's fields at 0x14 and the DEK's at 0x214 hold fixed bytes (the harness does not
//! unwrap: its keys are fixed).
static Bytes EncryptedContainer(Bytes file, uint32_t flags) {
	const bool backup_layer = (flags & 0x4) != 0;
	const bool tde = (flags & 0x28) == 0x28;
	const uint8_t kind = backup_layer && tde ? 0x71 : tde ? 0x61 : 0x31;
	Put32(file, 0x0C, flags);
	// The media label: its block at 0x1E0, moved to 0x438 for TDE (the DEK's fields take 0x214 .. 0x3B0).
	const size_t tape_bytes = file[0x1E0 + 2] | (file[0x1E0 + 3] << 8);
	Bytes label(file.begin() + 0x1E0 + 28, file.begin() + 0x1E0 + 28 + tape_bytes);
	std::fill(file.begin() + 0x1E0, file.begin() + 0x1E0 + 28 + tape_bytes, 0);
	const size_t label_at = tde ? 0x438 : 0x1E0;
	const size_t label_disk = (tape_bytes + 15) / 16 * 16;
	if (label_at + 28 + label_disk > 4096) {
		std::fprintf(stderr, "EncryptedContainer: the label does not fit the header\n");
		std::exit(1);
	}
	Header(file, label_at, kind, 4096, tape_bytes);
	std::copy(label.begin(), label.end(), file.begin() + label_at + 28);
	EncryptBlock(file, label_at, label_disk, backup_layer, tde, 0);
	if (backup_layer) {
		Put32(file, 0x14, 20);
		std::fill(file.begin() + 0x18, file.begin() + 0x2C, 0xAB);
		Put32(file, 0x2C, 384);
		std::fill(file.begin() + 0x30, file.begin() + 0x30 + 384, 0xCD);
	}
	if (tde) {
		Put32(file, 0x214, 20);
		std::fill(file.begin() + 0x218, file.begin() + 0x22C, 0xEF);
		Put32(file, 0x22C, 384);
		std::fill(file.begin() + 0x230, file.begin() + 0x230 + 384, 0x5A);
	}
	// The chain: every stored block from 0x2000 to the seek index (whose first byte, 44, is no kind).
	size_t at = 0x2000;
	for (uint32_t n = 1; file[at] == 0x23; n++) {
		const size_t payload = file[at + 2] | (file[at + 3] << 8) ? (file[at + 2] | (file[at + 3] << 8)) : 65536;
		if (payload % 512 != 0) {
			std::fprintf(stderr, "EncryptedContainer: a block of %zu bytes, not whole 512-byte units\n", payload);
			std::exit(1);
		}
		Header(file, at, kind, payload, payload);
		EncryptBlock(file, at, payload, backup_layer, tde, n);
		at += 28 + payload;
	}
	return file;
}

//! A PLAINTEXTKEYBLOB (E4b: 44 bytes): bType 8, version 2, aiKeyAlg, u32 the key's length, the key, zeros.
static Bytes KeyBlob(uint32_t algorithm, uint32_t length) {
	Bytes b(44, 0);
	b[0] = 8;
	b[1] = 2;
	Put32(b, 4, algorithm);
	Put32(b, 8, length);
	for (uint32_t i = 0; i < length; i++) {
		b[12 + i] = static_cast<uint8_t>(0x30 + i);
	}
	return b;
}

static void PutBn(Bytes &out, const BIGNUM *bn, size_t size) {
	const size_t at = out.size();
	out.resize(at + size);
	BN_bn2lebinpad(bn, &out[at], static_cast<int>(size));
}

//! A generated 1024-bit RSA key as a PVK, its bytes after the magic (fuzz_backup_pvk writes it): reserved,
//! key type 1 (KEYEXCHANGE), encrypted, the salt's and the key's lengths, the salt, then the BLOBHEADER
//! (PRIVATEKEYBLOB, version 2, CALG_RSA_KEYX) and, RC4-encrypted under SHA1(salt || password)[:16] when
//! `password` is not empty, "RSA2", the bit length, the exponent, and the components little-endian.
static Bytes PvkSeed(const std::string &password) {
	EVP_PKEY *pkey = EVP_RSA_gen(1024);
	BIGNUM *n = nullptr, *e = nullptr, *d = nullptr, *p = nullptr, *q = nullptr, *dp = nullptr, *dq = nullptr,
		   *qi = nullptr;
	if (!pkey || !EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_N, &n) ||
		!EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_E, &e) ||
		!EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_D, &d) ||
		!EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_FACTOR1, &p) ||
		!EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_FACTOR2, &q) ||
		!EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_EXPONENT1, &dp) ||
		!EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_EXPONENT2, &dq) ||
		!EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_COEFFICIENT1, &qi)) {
		std::fprintf(stderr, "PvkSeed: no RSA key\n");
		std::exit(1);
	}
	Bytes blob = {7, 2, 0, 0, 0, 0xA4, 0, 0};  // BLOBHEADER: PRIVATEKEYBLOB, 2, reserved, CALG_RSA_KEYX
	Bytes body = {'R', 'S', 'A', '2'};
	Bytes word(4, 0);
	Put32(word, 0, 1024);
	body.insert(body.end(), word.begin(), word.end());
	Put32(word, 0, static_cast<uint32_t>(BN_get_word(e)));
	body.insert(body.end(), word.begin(), word.end());
	PutBn(body, n, 128);
	PutBn(body, p, 64);
	PutBn(body, q, 64);
	PutBn(body, dp, 64);
	PutBn(body, dq, 64);
	PutBn(body, qi, 64);
	PutBn(body, d, 128);
	Bytes salt(password.empty() ? 0 : 16);
	if (!salt.empty()) {
		RAND_bytes(salt.data(), static_cast<int>(salt.size()));
		Bytes material(salt);
		material.insert(material.end(), password.begin(), password.end());
		uint8_t digest[20];
		unsigned int size = 0;
		EVP_Digest(material.data(), material.size(), digest, &size, EVP_sha1(), nullptr);
		Rc4(digest, 16, body.data(), body.size());
	}
	blob.insert(blob.end(), body.begin(), body.end());
	Bytes pvk(20, 0);  // after the magic: reserved, key type, encrypted, salt length, key length
	Put32(pvk, 4, 1);
	Put32(pvk, 8, password.empty() ? 0 : 1);
	Put32(pvk, 12, static_cast<uint32_t>(salt.size()));
	Put32(pvk, 16, static_cast<uint32_t>(blob.size()));
	pvk.insert(pvk.end(), salt.begin(), salt.end());
	pvk.insert(pvk.end(), blob.begin(), blob.end());
	for (BIGNUM *b : {n, e, d, p, q, dp, dq, qi}) {
		BN_clear_free(b);
	}
	EVP_PKEY_free(pkey);
	return pvk;
}

static Bytes Xpress(size_t literals) {
	Bytes in;
	const size_t output = literals;
	in.push_back(static_cast<uint8_t>((output - 1) & 0xFF));
	in.push_back(static_cast<uint8_t>((output - 1) >> 8));
	in.insert(in.end(), 256, 0x99);	 // every one of the 512 symbols 9 bits: a complete canonical code
	// Literals 'a'..'z' repeated: symbol s has code s; 9-bit codes packed MSB first into u16 words.
	std::vector<bool> bits;
	for (size_t i = 0; i < literals; i++) {
		const unsigned symbol = 'a' + i % 26;
		for (int b = 8; b >= 0; b--) {
			bits.push_back((symbol >> b) & 1);
		}
	}
	while (bits.size() % 16 != 0 || bits.size() < 64) {
		bits.push_back(false);
	}
	for (size_t w = 0; w < bits.size(); w += 16) {
		uint16_t word = 0;
		for (int b = 0; b < 16; b++) {
			word = static_cast<uint16_t>((word << 1) | (bits[w + b] ? 1 : 0));
		}
		in.push_back(static_cast<uint8_t>(word & 0xFF));
		in.push_back(static_cast<uint8_t>(word >> 8));
	}
	return in;
}

//! fuzz_backup_page's format: flags, then a 64-byte chunk per unit, tiled across the unit (byte j at
//! every offset j mod 64). Page 0's chunk puts the file header's slot (u16 at 8190, offsets 62..63) at
//! 131 and its record (FileHeaderRecordBytes with an empty first column: 27 bytes) at offsets 3..29,
//! clear of the page header's bytes in the chunk (0, 1, 32..37); page 1's (PFS) fills with 0x40, so its
//! pages are allocated; page 2's (GAM) is zeros
//! beside its header, so its extents are allocated. `extents` in pass order; 0xFFFFFFFF a zero group.
static Bytes PassSeed(uint8_t flags, const std::vector<uint32_t> &extents) {
	uint32_t size = 0;
	for (uint32_t e : extents) {
		size = e == 0xFFFFFFFFu ? size : std::max(size, (e + 1) * 8);
	}
	Bytes in(1, flags);
	for (uint32_t e : extents) {
		for (uint32_t k = 0; k < 8; k++) {
			Bytes chunk(64, 0);
			if (e != 0xFFFFFFFFu) {
				const uint32_t page = e * 8 + k;
				if (page == 1) {
					std::memset(chunk.data(), 0x40, chunk.size());
				}
				chunk[0] = 1;
				chunk[1] = page == 0 ? 15 : page == 1 ? 11 : page == 2 ? 8 : 1;
				Put32(chunk, 32, page);
				Put16(chunk, 36, 1);
				if (page == 0) {
					Put16(chunk, 62, 131);
					const Bytes record = FileHeaderRecordBytes(1, size, 0);
					std::memcpy(&chunk[3], record.data(), record.size());
				}
			}
			in.insert(in.end(), chunk.begin(), chunk.end());
		}
	}
	return in;
}

//! fuzz_backup_catalog's input: no option, `root`, then `pages`.
static Bytes CatalogInput(const std::vector<Bytes> &pages, const Bytes &root = Bytes()) {
	Bytes out = {0, static_cast<uint8_t>(root.size())};
	out.insert(out.end(), root.begin(), root.end());
	for (const auto &p : pages) {
		out.insert(out.end(), p.begin(), p.end());
	}
	return out;
}

//! One column of fuzz_backup_record's layout: its xtype, the ti bytes above it, offset, null bit, bit
//! position and flags (fuzz/fuzz_backup_record.cc).
struct RecordColumn {
	uint8_t xtype;
	uint32_t ti_high;  // ti >> 8
	int16_t offset;
	uint16_t null_bit;
	uint8_t bit = 0;
	uint8_t flags = 0;
};

//! fuzz_backup_record's input: the column count, 10 bytes a column, then the page.
static Bytes RecordInput(const std::vector<RecordColumn> &columns, const Bytes &page) {
	Bytes out = {static_cast<uint8_t>(columns.size())};
	for (const auto &c : columns) {
		out.push_back(c.xtype);
		out.push_back(static_cast<uint8_t>(c.ti_high));
		out.push_back(static_cast<uint8_t>(c.ti_high >> 8));
		out.push_back(static_cast<uint8_t>(c.ti_high >> 16));
		out.push_back(static_cast<uint8_t>(c.offset));
		out.push_back(static_cast<uint8_t>(static_cast<uint16_t>(c.offset) >> 8));
		out.push_back(static_cast<uint8_t>(c.null_bit));
		out.push_back(static_cast<uint8_t>(c.null_bit >> 8));
		out.push_back(c.bit);
		out.push_back(c.flags);
	}
	out.insert(out.end(), page.begin(), page.end());
	return out;
}

static Bytes Hex(const std::string &hex) {
	Bytes out;
	for (size_t i = 0; i + 1 < hex.size(); i += 2) {
		out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
	}
	return out;
}

//! An 8 KB data page holding `records` from offset 96, slot i at record i (its header's type and slot
//! count set, the rest zero).
static Bytes RecordPage(const std::vector<Bytes> &records) {
	Bytes page(8192, 0);
	page[0] = 1;
	page[1] = 1;
	size_t at = 96;
	for (size_t i = 0; i < records.size(); i++) {
		std::copy(records[i].begin(), records[i].end(), page.begin() + at);
		page[8190 - 2 * i] = static_cast<uint8_t>(at);
		page[8191 - 2 * i] = static_cast<uint8_t>(at >> 8);
		at += records[i].size();
	}
	page[22] = static_cast<uint8_t>(records.size());
	page[23] = static_cast<uint8_t>(records.size() >> 8);
	return page;
}

//! The pages of file 1 of the sample `path`, by the allocation unit their headers name; data pages of
//! level 0 only, and the boot page and IAM pages beside them.
struct SamplePages {
	std::map<uint64_t, std::vector<Bytes>> data;  // by allocation unit
	Bytes boot;
	Bytes iam;
};

static SamplePages ReadSample(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	const std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	if (file.empty()) {
		std::fprintf(stderr, "cannot read %s\n", path.c_str());
		std::exit(1);
	}
	MemoryAccess access(path, file.data(), file.size());
	const MtfLayout layout = WalkMtf(access);
	std::vector<FamilyStream> streams(1);
	streams[0].stream = &access;
	streams[0].layout = &layout;
	PageIndexOptions options;
	options.full_backup = true;
	const PageIndex index = BuildPageIndex(streams, options);
	SamplePages out;
	std::vector<uint8_t> bytes;
	for (uint32_t p = 0; p < 2048; p++) {
		if (!index.ReadPage(1, p, bytes) || bytes.size() != 8192 || bytes[0] != 1) {
			continue;
		}
		const PageHeader h = ReadPageHeader(bytes.data());
		if (p == 9 && h.type == 13) {
			out.boot = bytes;
		} else if (h.type == 10 && out.iam.empty()) {
			out.iam = bytes;
		} else if (h.type == 1 && h.level == 0) {
			out.data[h.AllocationUnit()].push_back(bytes);
		}
	}
	return out;
}

//! The pages of `pages` (bootstrap table `table`'s) holding a row that describes one of the five
//! bootstrap tables themselves: an object id among `objects` (sysschobjs, syscolpars), or a rowset
//! among `rowsets` (sysallocunits' ownerid, sysrscols' rsid); sysrowsets' rows of those objects add
//! their rowsets to `rowsets`. These are the rows the reader's self-description check needs.
static std::vector<Bytes> Describing(const std::vector<Bytes> &pages, const std::string &table,
									 const std::set<int64_t> &objects, std::set<int64_t> &rowsets) {
	const RowsetLayout &layout = BootstrapLayout(table);
	const char *key = table == "sysrowsets"		 ? "idmajor"
					  : table == "sysallocunits" ? "ownerid"
					  : table == "sysrscols"	 ? "rsid"
												 : "id";
	const size_t k = layout.IndexOf(key);
	std::vector<Bytes> out;
	for (const Bytes &bytes : pages) {
		Page page;
		page.bytes = bytes;
		page.header = ReadPageHeader(bytes.data());
		bool keep = false;
		ForEachPageRow(page, layout, [&](const SystemRow &row) {
			const int64_t v = ValueInt(layout, k, row.values[k]);
			if (table == "sysrowsets" && objects.count(v)) {
				rowsets.insert(ValueInt(layout, layout.IndexOf("rowsetid"), row.values[layout.IndexOf("rowsetid")]));
				keep = true;
			} else if ((table == "sysallocunits" || table == "sysrscols") ? rowsets.count(v) > 0
																		  : objects.count(v) > 0) {
				keep = keep || table != "sysrowsets";
			}
		});
		if (keep) {
			out.push_back(bytes);
		}
	}
	return out;
}

static std::vector<Bytes> First(const std::vector<Bytes> &pages, size_t n) {
	return std::vector<Bytes>(pages.begin(), pages.begin() + static_cast<long>(std::min(n, pages.size())));
}

//! A text page of `records` (fragment records), file 1, allocation unit 255 << 16 (no bootstrap table's).
static Bytes TextPage(uint32_t number, const std::vector<Bytes> &records) {
	Bytes p(8192, 0);
	p[0] = 1;
	p[1] = 3;
	Put16(p, 22, static_cast<uint16_t>(records.size()));
	Put32(p, 24, 255);
	Put32(p, 32, number);
	Put16(p, 36, 1);
	size_t at = 96;
	for (size_t i = 0; i < records.size(); i++) {
		std::memcpy(&p[at], records[i].data(), records[i].size());
		Put16(p, 8190 - 2 * i, static_cast<uint16_t>(at));
		at += records[i].size();
	}
	return p;
}

//! A LOB fragment record of `type` (0 SMALL_ROOT, 2 INTERNAL, 3 DATA, 5 LARGE_ROOT, 8 NULL), `body` after
//! its 14-byte header.
static Bytes Fragment(uint16_t type, const Bytes &body) {
	Bytes r(14, 0);
	r[0] = 0x08;
	Put16(r, 2, static_cast<uint16_t>(14 + body.size()));
	Put16(r, 12, type);
	r.insert(r.end(), body.begin(), body.end());
	return r;
}

static const Bytes HELLO = {'h', 'e', 'l', 'l', 'o'}, ABC = {'a', 'b', 'c'};

//! Page 100: DATA "hello" in slot 0, DATA "abc" in slot 1.
static Bytes LeafPage() {
	return TextPage(100, {Fragment(3, HELLO), Fragment(3, ABC)});
}

//! An in-row root (kind 4) of `level` whose links (cumulative, page, slot) name file 1.
static Bytes InRowRoot(uint8_t level, const std::vector<std::array<uint32_t, 3>> &links) {
	Bytes root(12 + 12 * links.size(), 0);
	root[0] = 4;
	root[2] = level;
	for (size_t i = 0; i < links.size(); i++) {
		Put32(root, 12 + 12 * i, links[i][0]);
		Put32(root, 16 + 12 * i, links[i][1]);
		Put16(root, 20 + 12 * i, 1);
		Put16(root, 22 + 12 * i, static_cast<uint16_t>(links[i][2]));
	}
	return root;
}

//! A root pointer (16 bytes) to page `page` of file 1, slot 0.
static Bytes RootPointer(uint32_t page) {
	Bytes pointer(16, 0);
	Put32(pointer, 8, page);
	Put16(pointer, 12, 1);
	return pointer;
}

//! A synthetic LOB tree: DATA fragments on page 100 and an INTERNAL node over them on page 101, and an
//! in-row root of level 1 over the node (E21).
static Bytes LobInput() {
	Bytes internal(6 + 32, 0);
	Put16(internal, 0, 2);
	Put16(internal, 2, 2);
	Put32(internal, 6, 5);	// cumulative 5 (u64), page 100, file 1, slot 0
	Put32(internal, 14, 100);
	Put16(internal, 18, 1);
	Put32(internal, 22, 8);	 // cumulative 8, page 100, file 1, slot 1
	Put32(internal, 30, 100);
	Put16(internal, 34, 1);
	Put16(internal, 36, 1);
	return CatalogInput({LeafPage(), TextPage(101, {Fragment(2, internal)})}, InRowRoot(1, {{8, 101, 0}}));
}

//! fuzz_backup_lob's seeds (its format is fuzz_backup_catalog's, options bit 7 a map): every off-row form
//! over the leaf page.
static void LobSeeds() {
	Write("backup_lob", "inrow_internal", LobInput());
	// A truncating .WRITE: the last leaf holds 3 bytes where its link claims 2.
	Write("backup_lob", "last_leaf_over", CatalogInput({LeafPage()}, InRowRoot(0, {{5, 100, 0}, {7, 100, 1}})));
	Bytes overflow(24, 0);
	overflow[0] = 2;
	Put32(overflow, 12, 5);	 // length, then page 100, file 1, slot 0
	Put32(overflow, 16, 100);
	Put16(overflow, 20, 1);
	Write("backup_lob", "row_overflow", CatalogInput({LeafPage()}, overflow));
	Bytes large(10 + 24, 0);  // LARGE_ROOT: maxlinks, count, level 0, then narrow links from record byte 24
	Put16(large, 0, 2);
	Put16(large, 2, 2);
	Put32(large, 10, 5);
	Put32(large, 14, 100);
	Put16(large, 18, 1);
	Put32(large, 22, 8);
	Put32(large, 26, 100);
	Put16(large, 30, 1);
	Put16(large, 32, 1);
	Write("backup_lob", "root_pointer_large",
		  CatalogInput({LeafPage(), TextPage(102, {Fragment(5, large)})}, RootPointer(102)));
	Bytes small(6, 0);	// SMALL_ROOT: its size, four bytes, then the value
	Put16(small, 0, 5);
	small.insert(small.end(), HELLO.begin(), HELLO.end());
	Write("backup_lob", "root_pointer_small", CatalogInput({TextPage(102, {Fragment(0, small)})}, RootPointer(102)));
	Write("backup_lob", "null_root", CatalogInput({TextPage(102, {Fragment(8, Bytes())})}, RootPointer(102)));
	// A map (backup_lob_map.hpp) behind options bit 7, as AppendLobMap writes the last_leaf_over row: one
	// in-row root (its 36 bytes), 7 bytes, two DATA nodes on page 100.
	const Bytes root = InRowRoot(0, {{5, 100, 0}, {7, 100, 1}});
	Bytes map = {0x80, 0x01, 1, 0, 1, 0, 0, 0, 2, 0, static_cast<uint8_t>(root.size()), 0};
	map.insert(map.end(), root.begin(), root.end());
	const Bytes tail = {7,	 0, 0, 0, 2, 0, 0, 0,								  // length, node count
						100, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 5, 0, 0, 0, 1, 3,	  // page 100 slot 0, bytes 0-4
						100, 0, 0, 0, 1, 0, 1, 0, 5, 0, 0, 0, 2, 0, 0, 0, 1, 3};  // slot 1, bytes 5-6
	map.insert(map.end(), tail.begin(), tail.end());
	Write("backup_lob", "map", map);
}

// ---------------------------------------------------------------- backup_recovery (spec 090 PR 1)
//! A FixedVar record of one int column: status A 0x10 (a null bitmap), its fixed part's end, the int, its column
//! count and null bitmap.
static Bytes IntRow(uint32_t v) {
	Bytes r = {0x10, 0x00, 0x08, 0x00, 0, 0, 0, 0, 0x01, 0x00, 0x00};
	Put32(r, 4, v);
	return r;
}

//! A row log record as fuzz_backup_recovery takes it: a u16 length, then op, context, u16 slot, u16 fixed-part
//! length, the fixed part (MODIFY_ROW's offset @56 and size @58, DELETE_SPLIT's row count @54) and its elements
//! (a u16 count, the u16 lengths, each element 4-aligned).
static Bytes RowLog(uint8_t op, uint8_t context, uint16_t slot, const std::vector<Bytes> &elements, uint16_t offset = 0,
					uint16_t size = 0, uint16_t split_rows = 0) {
	const uint16_t fixed = 62;
	Bytes rec(fixed, 0);
	Put16(rec, 54, split_rows);
	Put16(rec, 56, offset);
	Put16(rec, 58, size);
	Bytes counts(2 + 2 * elements.size(), 0);
	Put16(counts, 0, static_cast<uint16_t>(elements.size()));
	for (size_t i = 0; i < elements.size(); i++) {
		Put16(counts, 2 + 2 * i, static_cast<uint16_t>(elements[i].size()));
	}
	rec.insert(rec.end(), counts.begin(), counts.end());
	while (rec.size() % 4) {
		rec.push_back(0);
	}
	for (const auto &e : elements) {
		rec.insert(rec.end(), e.begin(), e.end());
		while (rec.size() % 4) {
			rec.push_back(0);
		}
	}
	Bytes out(8, 0);
	Put16(out, 0, static_cast<uint16_t>(6 + rec.size()));
	out[2] = op;
	out[3] = context;
	Put16(out, 4, slot);
	Put16(out, 6, fixed);
	out.insert(out.end(), rec.begin(), rec.end());
	return out;
}

//! fuzz_backup_recovery's input: options, the page as its head (header and records) and its slot array, records.
// fuzz_backup_recovery's tail mode (options bit 3): a record led by its transaction and flags.
static Bytes TailLog(uint8_t op, uint8_t context, uint16_t slot, uint8_t transaction, uint8_t flags,
					 const std::vector<Bytes> &elements, uint16_t offset = 0, uint16_t size = 0) {
	Bytes row = RowLog(op, context, slot, elements, offset, size);	// u16 n, op, context, slot, fixed, bytes
	Bytes out(row.begin(), row.begin() + 8);
	Put16(out, 0, static_cast<uint16_t>(row.size()));  // n: the 8 bytes after it and the record
	out.push_back(transaction);
	out.push_back(flags);
	out.insert(out.end(), row.begin() + 8, row.end());
	return out;
}

// A tail record of `record`'s bytes as they are, all of them its fixed part (an IAM page's FORMAT_PAGE, a SET_BITS).
static Bytes TailFixed(uint8_t op, uint8_t context, uint16_t slot, uint8_t transaction, uint8_t flags,
					   const Bytes &record) {
	Bytes out(8, 0);
	Put16(out, 0, static_cast<uint16_t>(8 + record.size()));
	out[2] = op;
	out[3] = context;
	Put16(out, 4, slot);
	Put16(out, 6, static_cast<uint16_t>(record.size()));
	out.push_back(transaction);
	out.push_back(flags);
	out.insert(out.end(), record.begin(), record.end());
	return out;
}

// Its property mode (bit 4): a descriptor -- kind (0 insert, 1 delete, 2 modify), slot, offset, then its bytes.
static Bytes Descriptor(uint8_t kind, uint8_t slot, uint8_t offset, const Bytes &bytes) {
	Bytes out = {kind, slot, offset, static_cast<uint8_t>(bytes.size())};
	out.insert(out.end(), bytes.begin(), bytes.end());
	return out;
}

static Bytes RecoveryInput(uint8_t options, Bytes page, const std::vector<Bytes> &records) {
	if (options & 0x08) {
		// A whole tail: the page its unit's (the harness's UNIT), or every record of it is refused as another unit's.
		Put16(page, 6, 0x0100);
		Put32(page, 24, 0x64);
	}
	const uint16_t slots = static_cast<uint16_t>(page[22] | (page[23] << 8));
	size_t head = 96;
	for (uint16_t s = 0; s < slots; s++) {
		const size_t at = static_cast<size_t>(page[8190 - 2 * s] | (page[8191 - 2 * s] << 8));
		head = std::max<size_t>(head, at + 64);	 // past each record (the seeds' records are short)
	}
	head = std::min<size_t>(head, 8192 - 2 * slots);
	Bytes out = {options};
	Bytes h(2, 0);
	Put16(h, 0, static_cast<uint16_t>(head));
	out.insert(out.end(), h.begin(), h.end());
	out.insert(out.end(), page.begin(), page.begin() + static_cast<std::ptrdiff_t>(head));
	Put16(h, 0, static_cast<uint16_t>(2 * slots));
	out.insert(out.end(), h.begin(), h.end());
	out.insert(out.end(), page.end() - 2 * slots, page.end());
	for (const auto &r : records) {
		out.insert(out.end(), r.begin(), r.end());
	}
	return out;
}

static void RecoverySeeds() {
	const uint8_t FORMAT = 0x01, INSERT = 0x02, DELETE = 0x03, MODIFY = 0x04, COLUMNS = 0x06, SPLIT = 0x0b,
				  EXPUNGE = 0x0d;
	const uint8_t HEAP = 0x01, CLUSTERED = 0x02, TEXT_MIX = 0x05, GHOST = 0x13;
	const Bytes lock = {0, 0, 0, 0};
	auto four = [](uint32_t v) {
		Bytes b(4, 0);
		Put32(b, 0, v);
		return b;
	};
	auto key = [&](uint32_t v) {
		Bytes k = {0x16};
		const Bytes f = four(v);
		k.insert(k.end(), f.begin(), f.end());
		k.push_back(0x01);
		k.push_back(0x00);
		k.push_back(0x00);
		return k;
	};
	// Redo on a heap: rows inserted into an empty page, one modified, one deleted.
	Write("backup_recovery", "heap_redo",
		  RecoveryInput(0, RecordPage({}),
						{RowLog(INSERT, HEAP, 0, {IntRow(1)}), RowLog(INSERT, HEAP, 1, {IntRow(2)}),
						 RowLog(MODIFY, HEAP, 0, {four(1), four(7)}, 4, 4), RowLog(DELETE, HEAP, 1, {IntRow(2)})}));
	// Redo on a clustered page keyed by the int: an insert between two rows, a delete ghosting a row, the row
	// re-inserted over its own ghost, a modify by key, a MODIFY_COLUMNS, a split's delete and an expunge.
	Bytes offsets(4, 0);
	Put16(offsets, 0, 4);
	Put16(offsets, 2, 4);
	Bytes lengths(2, 0);
	Put16(lengths, 0, 4);
	Write(
		"backup_recovery", "clustered_redo",
		RecoveryInput(1, RecordPage({IntRow(1), IntRow(3)}),
					  {RowLog(INSERT, CLUSTERED, 1, {IntRow(2), Bytes(), lock}), RowLog(DELETE, GHOST, 0, {IntRow(1)}),
					   RowLog(INSERT, CLUSTERED, 0, {IntRow(1), Bytes(), lock}),
					   RowLog(MODIFY, CLUSTERED, 2, {four(3), four(3), key(3)}, 4, 4),
					   RowLog(COLUMNS, CLUSTERED, 1, {offsets, lengths, key(2), Bytes(), four(2), four(2)}),
					   RowLog(SPLIT, CLUSTERED, 2, {}, 0, 0, 1), RowLog(EXPUNGE, CLUSTERED, 0, {})}));
	// A page laid out by FORMAT_PAGE from its image: its head and its slot array (the last page of a bulk load).
	Bytes image = RecordPage({IntRow(5)});
	Bytes image_head(image.begin(), image.begin() + 96 + 11);
	Bytes image_slots(image.end() - 2, image.end());
	Write(
		"backup_recovery", "format_image",
		RecoveryInput(0, RecordPage({}),
					  {RowLog(FORMAT, HEAP, 0xFFFF, {image_head, image_slots}), RowLog(INSERT, HEAP, 1, {IntRow(6)})}));
	// A LOB page laid out empty, a fragment inserted and rewritten in place.
	Write("backup_recovery", "lob_redo",
		  RecoveryInput(2, TextPage(100, {}),
						{RowLog(FORMAT, TEXT_MIX, 0xFFFF, {}), RowLog(INSERT, TEXT_MIX, 0, {Fragment(3, HELLO)}),
						 RowLog(MODIFY, TEXT_MIX, 0, {Bytes(HELLO.begin(), HELLO.begin() + 3), ABC}, 14, 3)}));
	// Physical undo on a heap: an insert taken back, a delete put back, a modify reverted.
	Write("backup_recovery", "heap_undo",
		  RecoveryInput(4, RecordPage({IntRow(1), IntRow(9)}),
						{RowLog(INSERT, HEAP, 1, {IntRow(9)}), RowLog(DELETE, HEAP, 2, {IntRow(4)}),
						 RowLog(MODIFY, HEAP, 0, {four(0), four(1)}, 4, 4)}));
	// Review of #724: whole tails through RecoverRecords. A heap: a committed insert, an open one, a PFS byte each.
	const uint8_t BEGIN = 0x80, COMMIT = 0x81, PFS = 0x0b;
	Write("backup_recovery", "tail_heap",
		  RecoveryInput(
			  0x08, RecordPage({IntRow(1)}),
			  {TailLog(BEGIN, 0, 0, 1, 0, {}), TailLog(INSERT, HEAP, 1, 1, 0, {IntRow(2)}),
			   TailLog(MODIFY, PFS, 1, 1, 2, {Bytes(1, 0), Bytes(1, 0x40)}, 104, 1), TailLog(COMMIT, 0, 0, 1, 0, {}),
			   TailLog(BEGIN, 0, 0, 2, 0, {}), TailLog(INSERT, HEAP, 2, 2, 0, {IntRow(3)}),
			   TailLog(MODIFY, PFS, 1, 2, 2, {Bytes(1, 0), Bytes(1, 0x40)}, 105, 1)}));
	// A clustered index: an open delete ghosting a row, a rollback under way (an insert and its compensation), a
	// split under way, and a catalog row naming the unit changed.
	Bytes au_key = {0x16, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x01};
	Write("backup_recovery", "tail_clustered",
		  RecoveryInput(0x09, RecordPage({IntRow(1), IntRow(3)}),
						{TailLog(BEGIN, 0, 0, 1, 0, {}), TailLog(DELETE, GHOST, 1, 1, 0, {IntRow(3)}),
						 TailLog(INSERT, CLUSTERED, 2, 1, 0, {IntRow(5), Bytes(), lock}),
						 TailLog(DELETE, CLUSTERED, 2, 1, 0x11, {IntRow(5)}), TailLog(BEGIN, 0, 0, 2, 0, {}),
						 TailLog(SPLIT, CLUSTERED, 1, 2, 0, {}), TailLog(BEGIN, 0, 0, 3, 0, {}),
						 TailLog(MODIFY, CLUSTERED, 0, 3, 4, {four(0), four(1), au_key}, 20, 4),
						 TailLog(COMMIT, 0, 0, 3, 0, {})}));
	// The redo-then-undo property on a heap: an insert, a modify of a row, a delete of another.
	Write("backup_recovery", "property_heap",
		  RecoveryInput(0x10, RecordPage({IntRow(1), IntRow(2)}),
						{Descriptor(0, 2, 0, IntRow(3)), Descriptor(2, 0, 4, four(7)), Descriptor(1, 1, 0, {})}));
	// Spec 090 PR 4a: a key of variable columns (kind 3 with bit 7: a nullable varbinary, the record's second variable
	// column; a bit at 4, bit 1; a uniquifier, its first), an open transaction's modify, ghosting delete and insert
	// undone by it. A record: the bits at 4, an int at 5, four columns' null bitmap, two variable columns.
	auto var_row = [](uint8_t bits, uint32_t v, uint32_t uniquifier, const Bytes &key) {
		Bytes r = {0x30, 0x00, 0x09, 0x00, bits, 0, 0, 0, 0, 0x04, 0x00, 0x00, 0x02, 0x00, 0, 0, 0, 0};
		Put32(r, 5, v);
		const uint16_t uniq_end = static_cast<uint16_t>(r.size() + (uniquifier ? 4 : 0));
		Put16(r, 14, uniq_end);
		Put16(r, 16, static_cast<uint16_t>(uniq_end + key.size()));
		if (uniquifier) {
			Bytes u(4, 0);
			Put32(u, 0, uniquifier);
			r.insert(r.end(), u.begin(), u.end());
		}
		r.insert(r.end(), key.begin(), key.end());
		return r;
	};
	// Its key element: the bit byte, the three key columns' null bitmap, the varbinary and the uniquifier (E27).
	auto var_key = [](uint8_t bit, uint32_t uniquifier, const Bytes &key) {
		Bytes e = {0x36, static_cast<uint8_t>(bit << 0), 0x03, 0x00, 0x00, 0x02, 0x00, 0, 0, 0, 0};
		Put16(e, 7, static_cast<uint16_t>(e.size() + key.size()));
		Put16(e, 9, static_cast<uint16_t>(e.size() + key.size() + 4));
		e.insert(e.end(), key.begin(), key.end());
		Bytes u(4, 0);
		Put32(u, 0, uniquifier);
		e.insert(e.end(), u.begin(), u.end());
		return e;
	};
	const Bytes k1 = {0x09}, k2 = {0x05, 0x00}, k3 = {0x01};
	// Spec 090 PR 4b (bit 5): ROW-compressed. A CD record of an int k and an int v of 1000 (E22: header 0x01, two
	// columns, codes 2 and 3, k's sign-flipped byte, v's two), padded to 9 bytes; a ghost's header 0x0d; a modify's key
	// element a CD record of k alone (E26: 19 01 12 ..).
	auto cd_row = [](uint8_t k, uint8_t header) {
		return Bytes{header, 0x02, 0x32, static_cast<uint8_t>(0x80 | k), 0x83, 0xe8, 0, 0, 0};
	};
	auto cd_key = [](uint8_t k) { return Bytes{0x19, 0x01, 0x12, static_cast<uint8_t>(0x80 | k)}; };
	const Bytes v1000 = {0x83, 0xe8}, v1001 = {0x83, 0xe9};
	Write("backup_recovery", "cd_redo",
		  RecoveryInput(0x21, RecordPage({cd_row(1, 0x01), cd_row(3, 0x01)}),
						{RowLog(INSERT, CLUSTERED, 1, {cd_row(2, 0x01), Bytes(), lock}),
						 RowLog(DELETE, GHOST, 0, {cd_row(1, 0x01)}),
						 RowLog(INSERT, CLUSTERED, 0, {cd_row(1, 0x01), Bytes(), lock}),
						 RowLog(MODIFY, CLUSTERED, 2, {v1000, v1001, cd_key(3)}, 4, 2)}));
	Write("backup_recovery", "tail_cd_row",
		  RecoveryInput(
			  0x29, RecordPage({cd_row(1, 0x01), cd_row(3, 0x01)}),
			  {TailLog(BEGIN, 0, 0, 1, 0, {}), TailLog(MODIFY, CLUSTERED, 0, 1, 0, {v1000, v1001, cd_key(1)}, 4, 2),
			   TailLog(DELETE, GHOST, 1, 1, 0, {cd_row(3, 0x01)}),
			   TailLog(INSERT, CLUSTERED, 2, 1, 0, {cd_row(4, 0x01), Bytes(), lock})}));
	Write("backup_recovery", "tail_variable_key",
		  RecoveryInput(0x8b, RecordPage({var_row(0x02, 1, 0, k1), var_row(0x00, 2, 1, k1), var_row(0x02, 3, 0, k2)}),
						{TailLog(BEGIN, 0, 0, 1, 0, {}),
						 TailLog(MODIFY, CLUSTERED, 1, 1, 0, {four(2), four(7), var_key(0, 1, k1)}, 5, 4),
						 TailLog(DELETE, GHOST, 2, 1, 0, {var_row(0x02, 3, 0, k2)}),
						 TailLog(INSERT, CLUSTERED, 3, 1, 0, {var_row(0x00, 4, 0, k3), Bytes(), lock})}));
	// Review of #894. Pass 1's IAM pages (bit 6): page 101 laid out by its FORMAT_PAGE (its chain's page before it @52,
	// the first page it maps @68, its number @76), linked, given a single page and an extent; then by an open
	// transaction a link and an extent more, undone.
	const uint8_t SET_BITS = 0x07, HEADER = 0x05, IAM = 0x0a, ON_101 = 0x08;
	Bytes format_iam(80, 0);
	Put32(format_iam, 52, 100);
	Put16(format_iam, 56, 1);
	Put32(format_iam, 68, 511232);
	Put16(format_iam, 72, 3);
	Put32(format_iam, 76, 1);
	auto bits = [](uint16_t first, uint16_t count, uint16_t value) {
		Bytes b(54, 0);
		Put16(b, 48, first);
		Put16(b, 50, count);
		Put16(b, 52, value);
		return b;
	};
	auto pointer = [](uint32_t page, uint16_t file) {
		Bytes b(6, 0);
		Put32(b, 0, page);
		Put16(b, 4, file);
		return b;
	};
	Bytes singles(48, 0);
	Put32(singles, 0, 77);
	Put16(singles, 4, 1);
	Write("backup_recovery", "tail_iam_page",
		  RecoveryInput(
			  0x48, RecordPage({IntRow(1)}),
			  {TailLog(BEGIN, 0, 0, 1, 0, {}), TailFixed(FORMAT, IAM, 0, 1, ON_101, format_iam),
			   TailLog(HEADER, IAM, 0, 1, ON_101, {pointer(100, 1), pointer(0, 0)}, 8),
			   TailLog(MODIFY, IAM, 0, 1, ON_101, {Bytes(48, 0), singles}, 46, 48),
			   TailFixed(SET_BITS, IAM, 1, 1, ON_101, bits(32, 2, 1)), TailLog(COMMIT, 0, 0, 1, 0, {}),
			   TailLog(BEGIN, 0, 0, 2, 0, {}), TailLog(HEADER, IAM, 0, 2, ON_101, {pointer(0, 0), pointer(102, 1)}, 16),
			   TailFixed(SET_BITS, IAM, 1, 2, ON_101, bits(34, 1, 1))}));
	// A heap's delete under row versions: two elements, bit 0x04 of byte 59 -- the row left a version ghost, which the
	// ghost cleanup's delete then finds; an open transaction's, undone.
	Write("backup_recovery", "tail_version_ghost",
		  RecoveryInput(
			  0x08, RecordPage({IntRow(1), IntRow(2), IntRow(3)}),
			  {TailLog(BEGIN, 0, 0, 1, 0, {}), TailLog(DELETE, HEAP, 0, 1, 0, {IntRow(1), Bytes(14, 0)}, 0, 0x0400),
			   TailLog(COMMIT, 0, 0, 1, 0, {}), TailLog(BEGIN, 0, 0, 2, 0, {}),
			   TailLog(DELETE, HEAP, 0, 2, 0, {Bytes(15, 0)}), TailLog(COMMIT, 0, 0, 2, 0, {}),
			   TailLog(BEGIN, 0, 0, 3, 0, {}), TailLog(DELETE, HEAP, 1, 3, 0, {IntRow(2), Bytes(14, 0)}, 0, 0x0400)}));
}

//! A QAT_DEFLATE block's payload after its output size - 1 (fuzz_backup_deflate): one gzip member of each size, a stored
//! deflate block framed as QATzip frames it (spec 101 E9).
static Bytes Gzip(const std::vector<size_t> &sizes) {
	std::string members;
	size_t total = 0;
	const auto put = [&](uint32_t v, int bytes) {
		for (int i = 0; i < bytes; i++) {
			members.push_back(static_cast<char>(v >> (8 * i)));
		}
	};
	for (size_t n : sizes) {
		std::string data;
		uint32_t crc = 0xFFFFFFFFu;
		for (size_t i = 0; i < n; i++) {
			data.push_back(static_cast<char>('a' + i % 23));
			crc ^= static_cast<uint8_t>(data.back());
			for (int bit = 0; bit < 8; bit++) {
				crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
			}
		}
		members.append("\x1f\x8b\x08\x04\0\0\0\0\0\xff\x0c\0QZ\x08\0", 16);
		put(static_cast<uint32_t>(n), 4);
		put(static_cast<uint32_t>(n + 5), 4);
		put(1, 1);
		put(static_cast<uint32_t>(n), 2);
		put(~static_cast<uint32_t>(n) & 0xFFFF, 2);
		members += data;
		put(~crc, 4);
		put(static_cast<uint32_t>(n), 4);
		total += n;
	}
	std::string seed;
	seed.push_back(static_cast<char>((total - 1) & 0xFF));
	seed.push_back(static_cast<char>((total - 1) >> 8));
	seed += members;
	return Bytes(seed.begin(), seed.end());
}

int main(int argc, char **argv) {
	out_dir = argc > 1 ? argv[1] : "fuzz/corpus";
	RecoverySeeds();
	Options full;
	Write("backup_mtf", "full.mtf", BuildImage(full));
	Options log;
	log.with_msda = false;
	Write("backup_mtf", "log.mtf", BuildImage(log));
	// Spec 101 E14: a log stream longer than its MSTL's range says, a stream header where the range ends.
	auto by_range = BuildImage(log);
	MemoryAccess by_range_file("log", by_range.data(), by_range.size());
	const auto by_range_layout = WalkMtf(by_range_file);
	const MtfBlock &mstl = *by_range_layout.Find("MSTL");
	const MtfStream &mqtl = mstl.streams.front();
	Put32(by_range, mstl.offset + 68, static_cast<uint32_t>(mqtl.length - 2));
	Put32(by_range, mstl.offset + 92, 35);
	Put32(by_range, mqtl.header_offset + 8, 131074);
	Put16(by_range, mqtl.header_offset + 20, Xor16(by_range, mqtl.header_offset, 20));
	Write("backup_mtf", "log_by_range.mtf", by_range);
	Options diff;
	diff.sset_attributes = 0x8;
	Write("backup_mtf", "differential.mtf", BuildImage(diff));
	Options forked;
	forked.forked = true;
	Write("backup_mtf", "forked.mtf", BuildImage(forked));
	Options ansi;
	ansi.string_type = 1;
	Write("backup_mtf", "ansi.mtf", BuildImage(ansi));

	const Bytes container = Container({0, 1, 2, 3, 0xFFFFFFFFu, 5});
	Write("backup_container", "pages.container", container);
	Write("backup_container", "pieces.container", PiecedContainer(container));
	// Spec 087 (task 8).
	Write("backup_enc_chain", "encrypted_zstd.container", EncryptedContainer(container, 0x87));
	Write("backup_enc_chain", "tde_zstd.container", EncryptedContainer(container, 0xAB));
	Write("backup_enc_chain", "tde_encrypted.container", EncryptedContainer(container, 0x2F));
	Write("backup_enc_chain", "tde_pages.container",
		  EncryptedContainer(Container({0, 1, 2, 3, 0xFFFFFFFFu, 5}, true), 0xAB));
	Write("backup_keyblob", "aes_128", KeyBlob(0x660E, 16));
	Write("backup_keyblob", "aes_192", KeyBlob(0x660F, 24));
	Write("backup_keyblob", "aes_256", KeyBlob(0x6610, 32));
	Write("backup_keyblob", "triple_des_3key", KeyBlob(0x6603, 24));
	Write("backup_pvk", "rsa1024_plain", PvkSeed(""));
	Write("backup_pvk", "rsa1024_password", PvkSeed("password"));

	Write("backup_xpress", "literals_300", Xpress(300));
	Write("backup_xpress", "literals_4096", Xpress(4096));
	Write("backup_deflate", "member", Gzip({300}));
	Write("backup_deflate", "two_members", Gzip({4096, 100}));

	Write("backup_page", "ordered", PassSeed(1, {0, 1, 2, 4, 5}));
	Write("backup_page", "striped", PassSeed(3, {0, 1, 2, 3, 6, 7}));
	Write("backup_page", "out_of_order", PassSeed(5, {0, 3, 1, 0xFFFFFFFFu, 2}));
	Write("backup_page", "header_scan", PassSeed(0, {0, 0xFFFFFFFFu, 1, 2}));

	const SamplePages sample = ReadSample("test/data/backup/full.bak");
	const uint64_t SAU = 7ull << 16, ROWSETS = 5ull << 16, OBJECTS = (1ull << 48) | (34ull << 16),
				   COLUMNS = (1ull << 48) | (41ull << 16), RSCOLS = 3ull << 16;
	auto pages_of = [&](uint64_t au) {
		auto it = sample.data.find(au);
		return it == sample.data.end() ? std::vector<Bytes>() : it->second;
	};
	std::vector<Bytes> boot_sau = {sample.boot};
	for (const auto &p : First(pages_of(SAU), 3)) {
		boot_sau.push_back(p);
	}
	Write("backup_catalog", "boot_sysallocunits", CatalogInput(boot_sau));
	std::vector<Bytes> objects = First(pages_of(ROWSETS), 2);
	for (const auto &p : First(pages_of(OBJECTS), 4)) {
		objects.push_back(p);
	}
	Write("backup_catalog", "rowsets_objects", CatalogInput(objects));
	std::vector<Bytes> columns = First(pages_of(COLUMNS), 4);
	for (const auto &p : First(pages_of(RSCOLS), 4)) {
		columns.push_back(p);
	}
	Write("backup_catalog", "columns_rscols", CatalogInput(columns));
	// The pages that describe the five themselves: CheckBootstrapLayouts passes over them and their
	// described layouts decode (measured 9 pages beside the boot page; the harness takes 16).
	std::set<int64_t> five = {3, 5, 7, 34, 41}, rowsets;
	std::vector<Bytes> describing = {sample.boot};
	for (const char *table : {"sysrowsets", "sysschobjs", "syscolpars", "sysallocunits", "sysrscols"}) {
		const uint64_t au = std::string(table) == "sysrowsets"		? ROWSETS
							: std::string(table) == "sysschobjs"	? OBJECTS
							: std::string(table) == "syscolpars"	? COLUMNS
							: std::string(table) == "sysallocunits" ? SAU
																	: RSCOLS;
		for (const auto &p : Describing(pages_of(au), table, five, rowsets)) {
			describing.push_back(p);
		}
	}
	if (describing.size() < 6 || describing.size() > 16 || sample.boot.empty() || sample.iam.empty()) {
		std::fprintf(stderr, "the sample gives %zu describing pages (boot %zu, IAM %zu bytes)\n", describing.size(),
					 sample.boot.size(), sample.iam.size());
		std::exit(1);
	}
	Write("backup_catalog", "self_described", CatalogInput(describing));
	std::vector<Bytes> mix = {sample.boot, sample.iam};
	for (uint64_t au : {SAU, ROWSETS, OBJECTS, COLUMNS, RSCOLS}) {
		for (const auto &p : First(pages_of(au), 1)) {
			mix.push_back(p);
		}
	}
	Write("backup_catalog", "mix", CatalogInput(mix));
	Write("backup_catalog", "lob_tree", LobInput());
	LobSeeds();

	// backup_record: the sample's two user tables' first pages with their layouts (as the catalog
	// describes them: test/data/backup/full.bak), and pages of the record forms E20 measured on 2022
	// (test/cpp/backup/test_backup_rows.cpp's records): a version tag, a version ghost and a stub beside
	// a row, the uniquifier, bits sharing a byte, a forwarded record's back pointer.
	const uint64_t ITEMS = 72057594053984256ull, EVENTS = 72057594054049792ull;
	if (pages_of(ITEMS).empty() || pages_of(EVENTS).empty()) {
		std::fprintf(stderr, "the sample has no page of items or events\n");
		std::exit(1);
	}
	Write("backup_record", "items",
		  RecordInput({{56, 0, 4, 1},
					   {231, 80, -1, 2},
					   {167, 12, -2, 3},
					   {106, 12 | (2 << 8), 8, 4},
					   {42, 3, 17, 5},
					   {104, 0, 24, 6},
					   {165, 64, -3, 7}},
					  pages_of(ITEMS)[0]));
	Write("backup_record", "events",
		  RecordInput({{127, 0, 4, 1}, {56, 0, 12, 2}, {167, 100, -1, 3}, {61, 0, 16, 4}}, pages_of(EVENTS)[0]));
	const std::vector<RecordColumn> ver = {{56, 0, 4, 1}, {56, 0, 8, 2}, {167, 20, -1, 3}};
	Write("backup_record", "versioned",
		  RecordInput(ver, RecordPage({Hex("70000c0001000000010000000300000100150076310000000000000000a60300000000"),
									   Hex("4e0b00000009002400b9030000000067330000000000000000b60300000000"),
									   Hex("04510100000100a600"),
									   Hex("320008000700000002000002001300"
										   "1d806162000451010000"
										   "0100a600")})));
	RecordColumn uniquifier = {56, 0, -1, 1};
	uniquifier.flags = 2;
	Write(
		"backup_record", "uniquifier",
		RecordInput({uniquifier, {56, 0, 4, 2}, {167, 20, -2, 3}, {56, 0, 8, 4}},
					RecordPage({Hex("70000c00000000000a0000000400000200150018007531300000000000000000a00300000000")})));
	std::vector<RecordColumn> bits = {{104, 0, 4, 1}, {104, 0, 4, 2, 1}, {56, 0, 5, 3}};
	for (uint8_t b = 3; b <= 8; b++) {
		bits.push_back({104, 0, 4, static_cast<uint16_t>(b + 1), static_cast<uint8_t>(b - 1)});
	}
	bits.push_back({104, 0, 9, 10});
	RecordColumn added = {56, 0, 10, 11};
	added.flags = 4 | 8 | (4 << 4);	 // added after the records, with a 4-byte default
	bits.push_back(added);
	// Spec 086 PR 3, E24's records (2025): sparse columns of hbcolid 3 - 28 (bit 7 of the bit byte) between r1
	// (variable column 0) and r2 (1); a vector of one entry, one of empty values and padded ones, one holding an
	// in-row LOB root.
	std::vector<RecordColumn> sparse = {{56, 0, 4, 1}, {167, 10, -1, 2}};
	for (int32_t id = 3; id <= 28; id++) {
		RecordColumn c = {56, 0, 0, 0, 0x80};
		if (id == 3) {
			c.xtype = 104;
		} else if (id == 22) {
			c = {175, 6, 0, 0, 0x80};
		} else if (id == 23 || id == 28) {
			c = {167, id == 23 ? 20u : 0u, 0, 0, 0x80};
		} else if (id == 25) {
			c = {231, 40, 0, 0, 0x80};
		} else if (id == 26) {
			c = {173, 5, 0, 0, 0x80};
		} else if (id == 27) {
			c = {165, 20, 0, 0, 0x80};
		}
		sparse.push_back(c);
	}
	sparse.push_back({231, 20, -2, 3});
	Write("backup_record", "sparse",
		  RecordInput(sparse, RecordPage({Hex("300008000300000003003601001b800500010006000c0007000000"),
										  Hex("300008000400000003000601003280050005001600170019001a001b001e001e001e"
											  "00230023002020202020200000000000"),
										  Hex("300008000600000003007e01003b80050001001c002c80040000a001000000e14a"
											  "0000681f00007901000001000000102700007801000001000000")})));
	Write("backup_record", "bits_added",
		  RecordInput(bits, RecordPage({Hex("50000a005505000000010a0000000000000000000000e20300000000"),
										Hex("50000a00aa05000000000a0005000000000000000000e20300000000")})));
	return 0;
}
