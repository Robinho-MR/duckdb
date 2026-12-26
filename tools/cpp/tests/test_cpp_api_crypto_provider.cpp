#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: CryptoProvider. A toy XOR cipher, so that the plumbing
// can be checked without a real AES implementation.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct CryptoStats {
	std::atomic<idx_t> ciphers {0};
	std::atomic<idx_t> random_calls {0};
	std::atomic<bool> destroyed {false};
};

class XorCipher final : public CryptoProvider::Cipher {
public:
	XorCipher(CryptoMode mode, uint8_t key) : mode(mode), key(key) {
	}

	void Init(const uint8_t *iv, idx_t iv_length, const uint8_t *, idx_t) override {
		this->iv = iv_length > 0 ? iv[0] : 0;
	}
	auto Update(const uint8_t *in, idx_t in_length, uint8_t *out, idx_t out_capacity) -> idx_t override {
		if (out_capacity < in_length) {
			throw InvalidInputException("output buffer too small");
		}
		for (idx_t i = 0; i < in_length; i++) {
			out[i] = in[i] ^ key ^ iv;
		}
		return in_length;
	}
	void Finalize(uint8_t *tag, idx_t tag_length) override {
		for (idx_t i = 0; i < tag_length; i++) {
			if (mode == CryptoMode::ENCRYPT) {
				tag[i] = 0xAB;
			} else if (tag[i] != 0xAB) {
				throw InvalidInputException("authentication tag mismatch");
			}
		}
	}

private:
	CryptoMode mode;
	uint8_t key;
	uint8_t iv = 0;
};

class XorProvider final : public CryptoProvider {
public:
	explicit XorProvider(std::shared_ptr<CryptoStats> stats) : stats(std::move(stats)) {
	}
	~XorProvider() override {
		stats->destroyed = true;
	}

	auto CreateCipher(CryptoCipher, CryptoMode mode, const uint8_t *key, idx_t) -> std::unique_ptr<Cipher> override {
		stats->ciphers++;
		return std::unique_ptr<Cipher>(new XorCipher(mode, key[0]));
	}
	void RandomBytes(uint8_t *out, idx_t length) override {
		stats->random_calls++;
		for (idx_t i = 0; i < length; i++) {
			out[i] = static_cast<uint8_t>(i * 7 + 3);
		}
	}

private:
	std::shared_ptr<CryptoStats> stats;
};

} // namespace

TEST_CASE("Stable C++API: an encrypted database runs on a registered crypto provider", "[cpp_api]") {
	auto stats = std::make_shared<CryptoStats>();
	{
		auto db = Instance(":memory:");
		auto conn = db.Connect();

		// A statically linked httpfs registers its own provider when the database opens
		bool httpfs_loaded;
		{
			auto result =
			    conn.Execute("SELECT count(*) FROM duckdb_extensions() WHERE extension_name = 'httpfs' AND loaded");
			httpfs_loaded = result.FetchChunk().GetVector(0).GetValue(0).Get<int64_t>() > 0;
		}
		if (httpfs_loaded) {
			auto rejected = std::make_shared<CryptoStats>();
			REQUIRE_THROWS_WITH(db.RegisterCryptoProvider(std::unique_ptr<CryptoProvider>(new XorProvider(rejected))),
			                    Catch::Contains("A crypto provider is already registered"));
			REQUIRE(rejected->destroyed);
			WARN("httpfs is linked statically and registered its crypto provider when the database opened, so the "
			     "provider round trip is skipped");
			return;
		}

		db.RegisterCryptoProvider(std::unique_ptr<CryptoProvider>(new XorProvider(stats)));

		auto path = duckdb::TestCreatePath("cpp_api_crypto_provider.db");
		auto attach = "ATTACH '" + path + "' AS enc (ENCRYPTION_KEY 'k', ENCRYPTION_CIPHER 'GCM')";
		conn.Execute(attach).Drain();
		conn.Execute("CREATE TABLE enc.t AS SELECT range i FROM range(1000)").Drain();
		conn.Execute("CHECKPOINT enc").Drain();
		conn.Execute("DETACH enc").Drain();
		REQUIRE(stats->ciphers > 0);
		REQUIRE(stats->random_calls > 0);

		// The database reads back through the provider
		auto ciphers = stats->ciphers.load();
		conn.Execute(attach).Drain();
		auto rows = Collect2<int64_t, int64_t>(conn.Execute("SELECT count(*), sum(i)::BIGINT FROM enc.t"), 0, 1);
		REQUIRE(rows == std::vector<std::pair<int64_t, int64_t>> {{1000, 499500}});
		REQUIRE(stats->ciphers > ciphers);
		conn.Execute("DETACH enc").Drain();

		// Only one provider can be registered, and the rejected one is freed
		auto rejected = std::make_shared<CryptoStats>();
		REQUIRE_THROWS_AS(db.RegisterCryptoProvider(std::unique_ptr<CryptoProvider>(new XorProvider(rejected))),
		                  Exception);
		REQUIRE(rejected->destroyed);
		REQUIRE_THROWS_AS(db.RegisterCryptoProvider(nullptr), InvalidInputException);
		REQUIRE_FALSE(stats->destroyed);
	}
	// The registered provider lives as long as the database
	REQUIRE(stats->destroyed);
}

namespace {

// cpp_decrypt(): one VARCHAR row, the plaintext of `ciphertext`, decrypted in bind through the context's provider
struct DecryptCase {
	std::vector<uint8_t> key;
	std::vector<uint8_t> iv;
	std::vector<uint8_t> aad;
	std::vector<uint8_t> ciphertext;
	std::vector<uint8_t> tag;
	std::vector<uint8_t> random;
	// Digests the bind computes through the context: SHA-256 of "abc", MD5 of nothing
	std::vector<uint8_t> sha256;
	std::vector<uint8_t> md5;
	std::vector<uint8_t> hmac;
};

DecryptCase decrypt_case;

struct DecryptBind {
	std::string plaintext;
};
struct DecryptGlobal {
	bool done = false;
};

void DecryptBindFunction(TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto &test = decrypt_case;
	auto cipher = context.CreateCipher(CryptoCipher::AES_GCM, CryptoMode::DECRYPT, test.key.data(), test.key.size());
	cipher.Init(test.iv.data(), test.iv.size(), test.aad.data(), test.aad.size());
	std::string plaintext(test.ciphertext.size(), '\0');
	auto written = cipher.Update(test.ciphertext.data(), test.ciphertext.size(),
	                             reinterpret_cast<uint8_t *>(&plaintext[0]), plaintext.size());
	plaintext.resize(written);
	cipher.Finalize(test.tag.data(), test.tag.size());
	if (!test.random.empty()) {
		context.RandomBytes(test.random.data(), test.random.size());
	}
	const uint8_t abc[] = {'a', 'b', 'c'};
	test.sha256 = context.Hash(CryptoHashFunction::SHA256, abc, sizeof(abc));
	test.md5 = context.Hash(CryptoHashFunction::MD5, nullptr, 0);
	const std::string hmac_key = "key";
	const std::string hmac_data = "The quick brown fox jumps over the lazy dog";
	test.hmac = context.Hmac(CryptoHashFunction::SHA256, reinterpret_cast<const uint8_t *>(hmac_key.data()),
	                         hmac_key.size(), reinterpret_cast<const uint8_t *>(hmac_data.data()), hmac_data.size());
	input.AddResultColumn("plaintext", context.GetFactory().ParseType("VARCHAR"));
	input.SetBindData<DecryptBind>(DecryptBind {plaintext});
}

void DecryptInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<DecryptGlobal>();
}

void DecryptExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<DecryptGlobal>();
	auto vector = input.GetOutputChunk().GetVector(0);
	if (global.done) {
		vector.SetSize(0);
		return;
	}
	vector.SetSize(1);
	vector.AssignString(0, input.GetBindData<DecryptBind>().plaintext);
	global.done = true;
}

void RegisterDecrypt(Connection &conn) {
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName("cpp_decrypt")
	    .SetBindCallback(DecryptBindFunction)
	    .SetInitGlobalCallback(DecryptInitGlobal)
	    .SetExecCallback(DecryptExec);
	conn.Register(function);
}

std::string QueryDecrypt(Connection &conn) {
	auto result = conn.Execute("SELECT plaintext FROM cpp_decrypt()");
	auto chunk = result.FetchChunk();
	REQUIRE(chunk.GetRowCount() == 1);
	return std::string(chunk.GetVector(0).GetValue(0).Get<varchar_t>().view());
}

//! Encrypts `plaintext` with AES-GCM through the instance's provider, into the decrypt case
void EncryptCase(Instance &db, const std::string &plaintext) {
	auto &test = decrypt_case;
	auto cipher = db.CreateCipher(CryptoCipher::AES_GCM, CryptoMode::ENCRYPT, test.key.data(), test.key.size());
	cipher.Init(test.iv.data(), test.iv.size(), test.aad.data(), test.aad.size());
	test.ciphertext.assign(plaintext.size(), 0);
	auto written = cipher.Update(reinterpret_cast<const uint8_t *>(plaintext.data()), plaintext.size(),
	                             test.ciphertext.data(), test.ciphertext.size());
	test.ciphertext.resize(written);
	test.tag.assign(16, 0);
	cipher.Finalize(test.tag.data(), test.tag.size());
}

} // namespace

TEST_CASE("Stable C++API: a callback decrypts through its context with the built-in provider", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterDecrypt(conn);
	decrypt_case = DecryptCase();
	decrypt_case.key.assign(32, 0x24);
	decrypt_case.iv.assign(12, 5);
	decrypt_case.aad.assign({'a', 'a', 'd'});

	// the built-in provider only encrypts when told to
	REQUIRE_THROWS(EncryptCase(db, "a page of a file"));
	conn.Execute("SET force_mbedtls_unsafe = true").Drain();
	EncryptCase(db, "a page of a file");
	REQUIRE(decrypt_case.ciphertext.size() == 16);
	conn.Execute("SET force_mbedtls_unsafe = false").Drain();

	// decrypting needs no secure provider
	REQUIRE(QueryDecrypt(conn) == "a page of a file");
	// hashing too
	const std::vector<uint8_t> abc_sha256 {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
	                                       0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
	                                       0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
	REQUIRE(decrypt_case.sha256 == abc_sha256);
	const std::vector<uint8_t> empty_md5 {0xd4, 0x1d, 0x8c, 0xd9, 0x8f, 0x00, 0xb2, 0x04,
	                                      0xe9, 0x80, 0x09, 0x98, 0xec, 0xf8, 0x42, 0x7e};
	REQUIRE(decrypt_case.md5 == empty_md5);
	// and HMACs
	const std::vector<uint8_t> fox_hmac_sha256 {0xf7, 0xbc, 0x83, 0xf4, 0x30, 0x53, 0x84, 0x24, 0xb1, 0x32, 0x98,
	                                            0xe6, 0xaa, 0x6f, 0xb1, 0x43, 0xef, 0x4d, 0x59, 0xa1, 0x49, 0x46,
	                                            0x17, 0x59, 0x97, 0x47, 0x9d, 0xbc, 0x2d, 0x1a, 0x3c, 0xd8};
	REQUIRE(decrypt_case.hmac == fox_hmac_sha256);

	// a wrong key fails the tag check, with the message of the provider
	decrypt_case.key.assign(32, 0x25);
	REQUIRE_THROWS_WITH(QueryDecrypt(conn),
	                    Catch::Contains("Computed AES tag differs from read AES tag, are you using the right key?"));
	// so does a wrong AAD
	decrypt_case.key.assign(32, 0x24);
	decrypt_case.aad.assign({'o', 't', 'h'});
	REQUIRE_THROWS_WITH(QueryDecrypt(conn), Catch::Contains("Computed AES tag differs"));
	decrypt_case.aad.assign({'a', 'a', 'd'});

	// an unsupported key length, and a second Init, are refused
	decrypt_case.key.assign(15, 1);
	REQUIRE_THROWS_WITH(QueryDecrypt(conn), Catch::Contains("AES keys must be 16, 24 or 32 bytes"));
	decrypt_case.key.assign(32, 0x24);
	auto cipher = db.CreateCipher(CryptoCipher::AES_GCM, CryptoMode::DECRYPT, decrypt_case.key.data(), 32);
	cipher.Init(decrypt_case.iv.data(), decrypt_case.iv.size());
	REQUIRE_THROWS_WITH(cipher.Init(decrypt_case.iv.data(), decrypt_case.iv.size()),
	                    Catch::Contains("already been initialized"));

	// random bytes need a provider that may write
	decrypt_case.random.assign(16, 0);
	REQUIRE_THROWS(QueryDecrypt(conn));
	std::vector<uint8_t> random(16, 0);
	REQUIRE_THROWS(db.RandomBytes(random.data(), random.size()));
}

TEST_CASE("Stable C++API: a callback's ciphers run on the registered crypto provider", "[cpp_api]") {
	auto stats = std::make_shared<CryptoStats>();
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	db.RegisterCryptoProvider(std::unique_ptr<CryptoProvider>(new XorProvider(stats)));
	RegisterDecrypt(conn);
	decrypt_case = DecryptCase();
	decrypt_case.key.assign(16, 0x11);
	decrypt_case.iv.assign(12, 3);

	EncryptCase(db, "xor is not encryption");
	REQUIRE(stats->ciphers == 1);
	REQUIRE(QueryDecrypt(conn) == "xor is not encryption");
	REQUIRE(stats->ciphers == 2);

	// the provider's tag check fails the query with its own message
	decrypt_case.tag[3] = 0;
	REQUIRE_THROWS_WITH(QueryDecrypt(conn), Catch::Contains("authentication tag mismatch"));
	decrypt_case.tag[3] = 0xAB;

	// random bytes come from the provider, through the context and the instance alike
	decrypt_case.random.assign(4, 0);
	REQUIRE(QueryDecrypt(conn) == "xor is not encryption");
	REQUIRE(decrypt_case.random == std::vector<uint8_t> {3, 10, 17, 24});
	std::vector<uint8_t> random(4, 0);
	db.RandomBytes(random.data(), random.size());
	REQUIRE(random == decrypt_case.random);
	REQUIRE(stats->random_calls == 2);
}
