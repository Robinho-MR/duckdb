#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <memory>
#include <string>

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
