// Standard Security Handler decryption (`RC4`, `AES-128`, `AES-256` `R=2..6`)
// via Windows Next Generation Cryptography (`bcrypt.dll`) for ISO 32000-1:2008
// section 7.6 and ISO 32000-2:2020 section 7.6.4 (D01 T01 section 9).

#include "crypto.h"

#include "filters.h"
#include "lexer.h"
#include "parser.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <limits>
#include <mutex>
#include <new>
#include <utility>

namespace recto::pdf {

namespace detail {

namespace {
thread_local int g_crypto_alloc_fail_countdown = -1;
} // namespace

void set_crypto_alloc_fail_countdown(int countdown) noexcept
{
	g_crypto_alloc_fail_countdown = countdown;
}

void check_crypto_alloc()
{
	if (g_crypto_alloc_fail_countdown < 0) {
		return;
	}
	if (g_crypto_alloc_fail_countdown == 0) {
		g_crypto_alloc_fail_countdown = -1;
		throw std::bad_alloc{};
	}
	--g_crypto_alloc_fail_countdown;
}

} // namespace detail

namespace {

using detail::check_crypto_alloc;

// ISO 32000-1 section 7.6.3.3 Algorithm 2: 32-byte standard password padding string.
inline constexpr std::array<uint8_t, 32> kPdfPasswordPadding = {
	0x28u, 0xBFu, 0x4Eu, 0x5Eu, 0x4Eu, 0x75u, 0x8Au, 0x41u,
	0x64u, 0x00u, 0x4Eu, 0x56u, 0xFFu, 0xFAu, 0x01u, 0x08u,
	0x2Eu, 0x2Eu, 0x00u, 0xB6u, 0xD0u, 0x68u, 0x3Eu, 0x80u,
	0x2Fu, 0x0Cu, 0xA9u, 0xFEu, 0x64u, 0x53u, 0x69u, 0x7Au,
};

struct BcryptAlgCloser {
	BCRYPT_ALG_HANDLE h{nullptr};
	~BcryptAlgCloser() noexcept
	{
		if (h != nullptr) {
			(void)BCryptCloseAlgorithmProvider(h, 0);
		}
	}
};

struct BcryptHashCloser {
	BCRYPT_HASH_HANDLE h{nullptr};
	~BcryptHashCloser() noexcept
	{
		if (h != nullptr) {
			(void)BCryptDestroyHash(h);
		}
	}
};

struct BcryptKeyCloser {
	BCRYPT_KEY_HANDLE h{nullptr};
	~BcryptKeyCloser() noexcept
	{
		if (h != nullptr) {
			(void)BCryptDestroyKey(h);
		}
	}
};

[[nodiscard]] PdfError make_crypto_error(
	ErrorCode code,
	DiagnosticId diag_id,
	std::string_view message,
	std::optional<uint32_t> obj_num = std::nullopt,
	uint16_t gen_num = 0) noexcept
{
	record_diagnostic(code, diag_id, std::nullopt, obj_num, gen_num);
	return PdfError(code, message, std::nullopt, obj_num, gen_num);
}

[[nodiscard]] constexpr uint64_t pack_obj_key(IndirectRef ref) noexcept
{
	return (static_cast<uint64_t>(ref.obj_num) << 16u) | static_cast<uint64_t>(ref.gen_num);
}

// Computes a cryptographic digest (`BCRYPT_MD5_ALGORITHM`, `BCRYPT_SHA256_ALGORITHM`,
// `BCRYPT_SHA384_ALGORITHM`, or `BCRYPT_SHA512_ALGORITHM`) into `out_digest`.
struct CachedCngSlot {
	LPCWSTR alg_id{nullptr};
	std::mutex mu;
	std::atomic<bool> ready{false};
	BCRYPT_ALG_HANDLE h{nullptr};
	DWORD obj_len{0};

	explicit CachedCngSlot(LPCWSTR id) noexcept : alg_id(id) {}

	~CachedCngSlot()
	{
		if (h != nullptr) {
			BCryptCloseAlgorithmProvider(h, 0);
		}
	}
};

[[nodiscard]] bool acquire_standard_cng_alg(
	LPCWSTR alg_id,
	bool& matched,
	BCRYPT_ALG_HANDLE& out_h,
	DWORD& out_obj_len)
{
	// CNG algorithm providers support concurrent BCryptCreateHash calls; caching avoids
	// reopening providers on every PDF hash/ID write while preserving shutdown cleanup.
	static std::array<CachedCngSlot, 5> slots = {
		CachedCngSlot{BCRYPT_MD5_ALGORITHM},
		CachedCngSlot{BCRYPT_SHA1_ALGORITHM},
		CachedCngSlot{BCRYPT_SHA256_ALGORITHM},
		CachedCngSlot{BCRYPT_SHA384_ALGORITHM},
		CachedCngSlot{BCRYPT_SHA512_ALGORITHM},
	};
	for (auto& slot : slots) {
		if (alg_id != slot.alg_id && std::wcscmp(alg_id, slot.alg_id) != 0) {
			continue;
		}
		matched = true;
		if (slot.ready.load(std::memory_order_acquire)) {
			out_h = slot.h;
			out_obj_len = slot.obj_len;
			return true;
		}
		std::lock_guard lock(slot.mu);
		if (slot.ready.load(std::memory_order_relaxed)) {
			out_h = slot.h;
			out_obj_len = slot.obj_len;
			return true;
		}
		BcryptAlgCloser opened{};
		if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&opened.h, slot.alg_id, nullptr, 0))) {
			return false;
		}
		DWORD obj_len = 0;
		DWORD cb_res = 0;
		if (!BCRYPT_SUCCESS(BCryptGetProperty(
				opened.h,
				BCRYPT_OBJECT_LENGTH,
				reinterpret_cast<PUCHAR>(&obj_len),
				sizeof(obj_len),
				&cb_res,
				0))) {
			return false;
		}
		slot.h = std::exchange(opened.h, nullptr);
		slot.obj_len = obj_len;
		slot.ready.store(true, std::memory_order_release);
		out_h = slot.h;
		out_obj_len = slot.obj_len;
		return true;
	}
	matched = false;
	return false;
}

[[nodiscard]] bool cng_hash(
	LPCWSTR alg_id,
	std::span<const std::span<const uint8_t>> chunks,
	std::span<uint8_t> out_digest)
{
	BcryptAlgCloser transient_alg{};
	BCRYPT_ALG_HANDLE alg_h{nullptr};
	DWORD obj_len = 0;
	bool cached_matched = false;
	if (!acquire_standard_cng_alg(alg_id, cached_matched, alg_h, obj_len)) {
		if (cached_matched) {
			return false;
		}
		if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&transient_alg.h, alg_id, nullptr, 0))) {
			return false;
		}
		DWORD cb_res = 0;
		if (!BCRYPT_SUCCESS(BCryptGetProperty(
				transient_alg.h,
				BCRYPT_OBJECT_LENGTH,
				reinterpret_cast<PUCHAR>(&obj_len),
				sizeof(obj_len),
				&cb_res,
				0))) {
			return false;
		}
		alg_h = transient_alg.h;
	}
	std::array<uint8_t, 1024> stack_obj{};
	std::vector<uint8_t> heap_obj;
	PUCHAR obj_ptr = stack_obj.data();
	if (obj_len > stack_obj.size()) {
		heap_obj.resize(obj_len);
		obj_ptr = heap_obj.data();
	}
	BcryptHashCloser hash{};
	if (!BCRYPT_SUCCESS(BCryptCreateHash(
			alg_h,
			&hash.h,
			obj_ptr,
			obj_len,
			nullptr,
			0,
			0))) {
		return false;
	}
	for (const auto& chunk : chunks) {
		if (!chunk.empty()) {
			if (!BCRYPT_SUCCESS(BCryptHashData(
					hash.h,
					const_cast<PUCHAR>(chunk.data()),
					static_cast<ULONG>(chunk.size()),
					0))) {
				return false;
			}
		}
	}
	return BCRYPT_SUCCESS(BCryptFinishHash(
		hash.h,
		out_digest.data(),
		static_cast<ULONG>(out_digest.size()),
		0));
}

[[nodiscard]] bool cng_md5(
	std::initializer_list<std::span<const uint8_t>> chunks,
	std::array<uint8_t, 16>& out)
{
	return cng_hash(
		BCRYPT_MD5_ALGORITHM,
		std::span<const std::span<const uint8_t>>(chunks.begin(), chunks.size()),
		out);
}

[[nodiscard]] bool cng_sha256(
	std::initializer_list<std::span<const uint8_t>> chunks,
	std::array<uint8_t, 32>& out)
{
	return cng_hash(
		BCRYPT_SHA256_ALGORITHM,
		std::span<const std::span<const uint8_t>>(chunks.begin(), chunks.size()),
		out);
}

[[nodiscard]] bool cng_sha384(
	std::initializer_list<std::span<const uint8_t>> chunks,
	std::array<uint8_t, 48>& out)
{
	return cng_hash(
		BCRYPT_SHA384_ALGORITHM,
		std::span<const std::span<const uint8_t>>(chunks.begin(), chunks.size()),
		out);
}

[[nodiscard]] bool cng_sha512(
	std::initializer_list<std::span<const uint8_t>> chunks,
	std::array<uint8_t, 64>& out)
{
	return cng_hash(
		BCRYPT_SHA512_ALGORITHM,
		std::span<const std::span<const uint8_t>>(chunks.begin(), chunks.size()),
		out);
}

// Encrypts/decrypts `data` in place with RC4 (`BCRYPT_RC4_ALGORITHM`) using `key`.
[[nodiscard]] bool cng_rc4(
	std::span<const uint8_t> key,
	std::span<uint8_t> data)
{
	if (key.empty()) {
		return false;
	}
	if (data.empty()) {
		return true;
	}
	BcryptAlgCloser alg{};
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_RC4_ALGORITHM, nullptr, 0))) {
		return false;
	}
	DWORD obj_len = 0;
	DWORD cb_res = 0;
	if (!BCRYPT_SUCCESS(BCryptGetProperty(
			alg.h,
			BCRYPT_OBJECT_LENGTH,
			reinterpret_cast<PUCHAR>(&obj_len),
			sizeof(obj_len),
			&cb_res,
			0))) {
		return false;
	}
	std::array<uint8_t, 1024> stack_obj{};
	std::vector<uint8_t> heap_obj;
	PUCHAR obj_ptr = stack_obj.data();
	if (obj_len > stack_obj.size()) {
		heap_obj.resize(obj_len);
		obj_ptr = heap_obj.data();
	}
	BcryptKeyCloser hkey{};
	if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
			alg.h,
			&hkey.h,
			obj_ptr,
			obj_len,
			const_cast<PUCHAR>(key.data()),
			static_cast<ULONG>(key.size()),
			0))) {
		return false;
	}
	ULONG out_len = 0;
	return BCRYPT_SUCCESS(BCryptEncrypt(
		hkey.h,
		data.data(),
		static_cast<ULONG>(data.size()),
		nullptr,
		nullptr,
		0,
		data.data(),
		static_cast<ULONG>(data.size()),
		&out_len,
		0));
}

// Performs raw AES-CBC encryption (`encrypt == true`) or decryption (`encrypt == false`)
// without padding via `BCRYPT_AES_ALGORITHM` (`BCRYPT_CHAIN_MODE_CBC`).
// `input.size()` and `output.size()` must be a positive multiple of 16.
[[nodiscard]] bool cng_aes_cbc_raw(
	bool encrypt,
	std::span<const uint8_t> key,
	std::span<const uint8_t, 16> iv_in,
	std::span<const uint8_t> input,
	std::span<uint8_t> output)
{
	if ((key.size() != 16u && key.size() != 32u) ||
		input.size() != output.size() ||
		(input.size() % 16u) != 0u) {
		return false;
	}
	if (input.empty()) {
		return true;
	}
	BcryptAlgCloser alg{};
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
		return false;
	}
	if (!BCRYPT_SUCCESS(BCryptSetProperty(
			alg.h,
			BCRYPT_CHAINING_MODE,
			reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
			sizeof(BCRYPT_CHAIN_MODE_CBC),
			0))) {
		return false;
	}
	DWORD obj_len = 0;
	DWORD cb_res = 0;
	if (!BCRYPT_SUCCESS(BCryptGetProperty(
			alg.h,
			BCRYPT_OBJECT_LENGTH,
			reinterpret_cast<PUCHAR>(&obj_len),
			sizeof(obj_len),
			&cb_res,
			0))) {
		return false;
	}
	std::array<uint8_t, 1024> stack_obj{};
	std::vector<uint8_t> heap_obj;
	PUCHAR obj_ptr = stack_obj.data();
	if (obj_len > stack_obj.size()) {
		heap_obj.resize(obj_len);
		obj_ptr = heap_obj.data();
	}
	BcryptKeyCloser hkey{};
	if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
			alg.h,
			&hkey.h,
			obj_ptr,
			obj_len,
			const_cast<PUCHAR>(key.data()),
			static_cast<ULONG>(key.size()),
			0))) {
		return false;
	}
	std::array<uint8_t, 16> iv{};
	std::memcpy(iv.data(), iv_in.data(), 16u);
	ULONG out_len = 0;
	if (encrypt) {
		return BCRYPT_SUCCESS(BCryptEncrypt(
			hkey.h,
			const_cast<PUCHAR>(input.data()),
			static_cast<ULONG>(input.size()),
			nullptr,
			iv.data(),
			static_cast<ULONG>(iv.size()),
			output.data(),
			static_cast<ULONG>(output.size()),
			&out_len,
			0));
	}
	return BCRYPT_SUCCESS(BCryptDecrypt(
		hkey.h,
		const_cast<PUCHAR>(input.data()),
		static_cast<ULONG>(input.size()),
		nullptr,
		iv.data(),
		static_cast<ULONG>(iv.size()),
		output.data(),
		static_cast<ULONG>(output.size()),
		&out_len,
		0));
}

// Performs raw AES-256-ECB decryption without padding via `BCRYPT_AES_ALGORITHM`
// (`BCRYPT_CHAIN_MODE_ECB`), used to verify `/Perms` in `R=5..6`.
[[nodiscard]] bool cng_aes256_ecb_decrypt(
	std::span<const uint8_t, 32> key,
	std::span<const uint8_t, 16> input,
	std::span<uint8_t, 16> output)
{
	BcryptAlgCloser alg{};
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
		return false;
	}
	if (!BCRYPT_SUCCESS(BCryptSetProperty(
			alg.h,
			BCRYPT_CHAINING_MODE,
			reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
			sizeof(BCRYPT_CHAIN_MODE_ECB),
			0))) {
		return false;
	}
	DWORD obj_len = 0;
	DWORD cb_res = 0;
	if (!BCRYPT_SUCCESS(BCryptGetProperty(
			alg.h,
			BCRYPT_OBJECT_LENGTH,
			reinterpret_cast<PUCHAR>(&obj_len),
			sizeof(obj_len),
			&cb_res,
			0))) {
		return false;
	}
	std::array<uint8_t, 1024> stack_obj{};
	std::vector<uint8_t> heap_obj;
	PUCHAR obj_ptr = stack_obj.data();
	if (obj_len > stack_obj.size()) {
		heap_obj.resize(obj_len);
		obj_ptr = heap_obj.data();
	}
	BcryptKeyCloser hkey{};
	if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
			alg.h,
			&hkey.h,
			obj_ptr,
			obj_len,
			const_cast<PUCHAR>(key.data()),
			static_cast<ULONG>(key.size()),
			0))) {
		return false;
	}
	ULONG out_len = 0;
	return BCRYPT_SUCCESS(BCryptDecrypt(
		hkey.h,
		const_cast<PUCHAR>(input.data()),
		16u,
		nullptr,
		nullptr,
		0,
		output.data(),
		16u,
		&out_len,
		0));
}

// Pads or truncates `password` to 32 bytes using `kPdfPasswordPadding`
// (ISO 32000-1 section 7.6.3.3 step a).
[[nodiscard]] std::array<uint8_t, 32> pad_password_r2_r4(std::string_view password) noexcept
{
	std::array<uint8_t, 32> out{};
	const size_t n = std::min<size_t>(password.size(), 32u);
	if (n > 0u) {
		std::memcpy(out.data(), password.data(), n);
	}
	if (n < 32u) {
		std::memcpy(out.data() + n, kPdfPasswordPadding.data(), 32u - n);
	}
	return out;
}

// RFC 3454 Table B.1: Commonly mapped to nothing.
[[nodiscard]] constexpr bool is_saslprep_mapped_to_nothing(uint32_t cp) noexcept
{
	return cp == 0x00ADu || cp == 0x034Fu || cp == 0x1806u ||
		(cp >= 0x180Bu && cp <= 0x180Du) ||
		(cp >= 0x200Bu && cp <= 0x200Du) ||
		cp == 0x2060u ||
		(cp >= 0xFE00u && cp <= 0xFE0Fu) ||
		cp == 0xFEFFu;
}

// RFC 3454 Table C.1.2: Non-ASCII space characters.
[[nodiscard]] constexpr bool is_saslprep_non_ascii_space(uint32_t cp) noexcept
{
	return cp == 0x00A0u || cp == 0x1680u ||
		(cp >= 0x2000u && cp <= 0x200Bu) ||
		cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u;
}

// RFC 4013 Section 2.3 Prohibited Output (RFC 3454 Tables C.1.2, C.2.1, C.2.2,
// C.3, C.4, C.5, C.6, C.7, C.8, and C.9).
[[nodiscard]] constexpr bool is_saslprep_prohibited(uint32_t cp) noexcept
{
	// Table C.1.2: Non-ASCII space characters
	if (is_saslprep_non_ascii_space(cp)) {
		return true;
	}
	// Table C.2.1: ASCII control characters
	if (cp <= 0x001Fu || cp == 0x007Fu) {
		return true;
	}
	// Table C.2.2: Non-ASCII control characters
	if ((cp >= 0x0080u && cp <= 0x009Fu) ||
		cp == 0x06DDu || cp == 0x070Fu || cp == 0x180Eu ||
		(cp >= 0x200Cu && cp <= 0x200Du) ||
		(cp >= 0x2028u && cp <= 0x2029u) ||
		(cp >= 0x2060u && cp <= 0x2063u) ||
		(cp >= 0x206Au && cp <= 0x206Fu) ||
		cp == 0xFEFFu ||
		(cp >= 0xFFF9u && cp <= 0xFFFCu) ||
		(cp >= 0x1D173u && cp <= 0x1D17Au)) {
		return true;
	}
	// Table C.3: Private Use characters
	if ((cp >= 0xE000u && cp <= 0xF8FFu) ||
		(cp >= 0xF0000u && cp <= 0xFFFFDu) ||
		(cp >= 0x100000u && cp <= 0x10FFFDu)) {
		return true;
	}
	// Table C.4: Non-character code points
	if ((cp >= 0xFDD0u && cp <= 0xFDEFu) ||
		((cp & 0xFFFFu) >= 0xFFFEu && cp <= 0x10FFFFu)) {
		return true;
	}
	// Table C.5: Surrogate code points
	if (cp >= 0xD800u && cp <= 0xDFFFu) {
		return true;
	}
	// Table C.6: Inappropriate for plain text
	if (cp >= 0xFFF9u && cp <= 0xFFFDu) {
		return true;
	}
	// Table C.7: Inappropriate for canonical representation
	if (cp >= 0x2FF0u && cp <= 0x2FFBu) {
		return true;
	}
	// Table C.8: Change display properties or are deprecated
	if (cp == 0x0340u || cp == 0x0341u ||
		cp == 0x200Eu || cp == 0x200Fu ||
		(cp >= 0x202Au && cp <= 0x202Eu) ||
		(cp >= 0x206Au && cp <= 0x206Fu)) {
		return true;
	}
	// Table C.9: Tagging characters
	if (cp == 0xE0001u || (cp >= 0xE0020u && cp <= 0xE007Fu)) {
		return true;
	}
	return cp > 0x10FFFFu;
}

struct CodepointRange {
	uint32_t first;
	uint32_t last;
};

[[nodiscard]] constexpr bool in_codepoint_table(
	std::span<const CodepointRange> table,
	uint32_t cp) noexcept
{
	size_t lo = 0;
	size_t hi = table.size();
	while (lo < hi) {
		const size_t mid = lo + (hi - lo) / 2u;
		if (cp < table[mid].first) {
			hi = mid;
		} else if (cp > table[mid].last) {
			lo = mid + 1u;
		} else {
			return true;
		}
	}
	return false;
}

// RFC 3454 Table D.1: Characters with bidirectional property "R" or "AL" (RandALCat, 34 ranges).
inline constexpr std::array<CodepointRange, 34> kRfc3454TableD1 = {{
	{0x05BEu, 0x05BEu}, {0x05C0u, 0x05C0u}, {0x05C3u, 0x05C3u}, {0x05D0u, 0x05EAu},
	{0x05F0u, 0x05F4u}, {0x061Bu, 0x061Bu}, {0x061Fu, 0x061Fu}, {0x0621u, 0x063Au},
	{0x0640u, 0x064Au}, {0x066Du, 0x066Fu}, {0x0671u, 0x06D5u}, {0x06DDu, 0x06DDu},
	{0x06E5u, 0x06E6u}, {0x06FAu, 0x06FEu}, {0x0700u, 0x070Du}, {0x0710u, 0x0710u},
	{0x0712u, 0x072Cu}, {0x0780u, 0x07A5u}, {0x07B1u, 0x07B1u}, {0x200Fu, 0x200Fu},
	{0xFB1Du, 0xFB1Du}, {0xFB1Fu, 0xFB28u}, {0xFB2Au, 0xFB36u}, {0xFB38u, 0xFB3Cu},
	{0xFB3Eu, 0xFB3Eu}, {0xFB40u, 0xFB41u}, {0xFB43u, 0xFB44u}, {0xFB46u, 0xFBB1u},
	{0xFBD3u, 0xFD3Du}, {0xFD50u, 0xFD8Fu}, {0xFD92u, 0xFDC7u}, {0xFDF0u, 0xFDFCu},
	{0xFE70u, 0xFE74u}, {0xFE76u, 0xFEFCu},
}};

// RFC 3454 Table D.2: Characters with bidirectional property "L" (LCat, 360 ranges).
inline constexpr std::array<CodepointRange, 360> kRfc3454TableD2 = {{
	{0x0041u, 0x005Au}, {0x0061u, 0x007Au}, {0x00AAu, 0x00AAu}, {0x00B5u, 0x00B5u},
	{0x00BAu, 0x00BAu}, {0x00C0u, 0x00D6u}, {0x00D8u, 0x00F6u}, {0x00F8u, 0x0220u},
	{0x0222u, 0x0233u}, {0x0250u, 0x02ADu}, {0x02B0u, 0x02B8u}, {0x02BBu, 0x02C1u},
	{0x02D0u, 0x02D1u}, {0x02E0u, 0x02E4u}, {0x02EEu, 0x02EEu}, {0x037Au, 0x037Au},
	{0x0386u, 0x0386u}, {0x0388u, 0x038Au}, {0x038Cu, 0x038Cu}, {0x038Eu, 0x03A1u},
	{0x03A3u, 0x03CEu}, {0x03D0u, 0x03F5u}, {0x0400u, 0x0482u}, {0x048Au, 0x04CEu},
	{0x04D0u, 0x04F5u}, {0x04F8u, 0x04F9u}, {0x0500u, 0x050Fu}, {0x0531u, 0x0556u},
	{0x0559u, 0x055Fu}, {0x0561u, 0x0587u}, {0x0589u, 0x0589u}, {0x0903u, 0x0903u},
	{0x0905u, 0x0939u}, {0x093Du, 0x0940u}, {0x0949u, 0x094Cu}, {0x0950u, 0x0950u},
	{0x0958u, 0x0961u}, {0x0964u, 0x0970u}, {0x0982u, 0x0983u}, {0x0985u, 0x098Cu},
	{0x098Fu, 0x0990u}, {0x0993u, 0x09A8u}, {0x09AAu, 0x09B0u}, {0x09B2u, 0x09B2u},
	{0x09B6u, 0x09B9u}, {0x09BEu, 0x09C0u}, {0x09C7u, 0x09C8u}, {0x09CBu, 0x09CCu},
	{0x09D7u, 0x09D7u}, {0x09DCu, 0x09DDu}, {0x09DFu, 0x09E1u}, {0x09E6u, 0x09F1u},
	{0x09F4u, 0x09FAu}, {0x0A05u, 0x0A0Au}, {0x0A0Fu, 0x0A10u}, {0x0A13u, 0x0A28u},
	{0x0A2Au, 0x0A30u}, {0x0A32u, 0x0A33u}, {0x0A35u, 0x0A36u}, {0x0A38u, 0x0A39u},
	{0x0A3Eu, 0x0A40u}, {0x0A59u, 0x0A5Cu}, {0x0A5Eu, 0x0A5Eu}, {0x0A66u, 0x0A6Fu},
	{0x0A72u, 0x0A74u}, {0x0A83u, 0x0A83u}, {0x0A85u, 0x0A8Bu}, {0x0A8Du, 0x0A8Du},
	{0x0A8Fu, 0x0A91u}, {0x0A93u, 0x0AA8u}, {0x0AAAu, 0x0AB0u}, {0x0AB2u, 0x0AB3u},
	{0x0AB5u, 0x0AB9u}, {0x0ABDu, 0x0AC0u}, {0x0AC9u, 0x0AC9u}, {0x0ACBu, 0x0ACCu},
	{0x0AD0u, 0x0AD0u}, {0x0AE0u, 0x0AE0u}, {0x0AE6u, 0x0AEFu}, {0x0B02u, 0x0B03u},
	{0x0B05u, 0x0B0Cu}, {0x0B0Fu, 0x0B10u}, {0x0B13u, 0x0B28u}, {0x0B2Au, 0x0B30u},
	{0x0B32u, 0x0B33u}, {0x0B36u, 0x0B39u}, {0x0B3Du, 0x0B3Eu}, {0x0B40u, 0x0B40u},
	{0x0B47u, 0x0B48u}, {0x0B4Bu, 0x0B4Cu}, {0x0B57u, 0x0B57u}, {0x0B5Cu, 0x0B5Du},
	{0x0B5Fu, 0x0B61u}, {0x0B66u, 0x0B70u}, {0x0B83u, 0x0B83u}, {0x0B85u, 0x0B8Au},
	{0x0B8Eu, 0x0B90u}, {0x0B92u, 0x0B95u}, {0x0B99u, 0x0B9Au}, {0x0B9Cu, 0x0B9Cu},
	{0x0B9Eu, 0x0B9Fu}, {0x0BA3u, 0x0BA4u}, {0x0BA8u, 0x0BAAu}, {0x0BAEu, 0x0BB5u},
	{0x0BB7u, 0x0BB9u}, {0x0BBEu, 0x0BBFu}, {0x0BC1u, 0x0BC2u}, {0x0BC6u, 0x0BC8u},
	{0x0BCAu, 0x0BCCu}, {0x0BD7u, 0x0BD7u}, {0x0BE7u, 0x0BF2u}, {0x0C01u, 0x0C03u},
	{0x0C05u, 0x0C0Cu}, {0x0C0Eu, 0x0C10u}, {0x0C12u, 0x0C28u}, {0x0C2Au, 0x0C33u},
	{0x0C35u, 0x0C39u}, {0x0C41u, 0x0C44u}, {0x0C60u, 0x0C61u}, {0x0C66u, 0x0C6Fu},
	{0x0C82u, 0x0C83u}, {0x0C85u, 0x0C8Cu}, {0x0C8Eu, 0x0C90u}, {0x0C92u, 0x0CA8u},
	{0x0CAAu, 0x0CB3u}, {0x0CB5u, 0x0CB9u}, {0x0CBEu, 0x0CBEu}, {0x0CC0u, 0x0CC4u},
	{0x0CC7u, 0x0CC8u}, {0x0CCAu, 0x0CCBu}, {0x0CD5u, 0x0CD6u}, {0x0CDEu, 0x0CDEu},
	{0x0CE0u, 0x0CE1u}, {0x0CE6u, 0x0CEFu}, {0x0D02u, 0x0D03u}, {0x0D05u, 0x0D0Cu},
	{0x0D0Eu, 0x0D10u}, {0x0D12u, 0x0D28u}, {0x0D2Au, 0x0D39u}, {0x0D3Eu, 0x0D40u},
	{0x0D46u, 0x0D48u}, {0x0D4Au, 0x0D4Cu}, {0x0D57u, 0x0D57u}, {0x0D60u, 0x0D61u},
	{0x0D66u, 0x0D6Fu}, {0x0D82u, 0x0D83u}, {0x0D85u, 0x0D96u}, {0x0D9Au, 0x0DB1u},
	{0x0DB3u, 0x0DBBu}, {0x0DBDu, 0x0DBDu}, {0x0DC0u, 0x0DC6u}, {0x0DCFu, 0x0DD1u},
	{0x0DD8u, 0x0DDFu}, {0x0DF2u, 0x0DF4u}, {0x0E01u, 0x0E30u}, {0x0E32u, 0x0E33u},
	{0x0E40u, 0x0E46u}, {0x0E4Fu, 0x0E5Bu}, {0x0E81u, 0x0E82u}, {0x0E84u, 0x0E84u},
	{0x0E87u, 0x0E88u}, {0x0E8Au, 0x0E8Au}, {0x0E8Du, 0x0E8Du}, {0x0E94u, 0x0E97u},
	{0x0E99u, 0x0E9Fu}, {0x0EA1u, 0x0EA3u}, {0x0EA5u, 0x0EA5u}, {0x0EA7u, 0x0EA7u},
	{0x0EAAu, 0x0EABu}, {0x0EADu, 0x0EB0u}, {0x0EB2u, 0x0EB3u}, {0x0EBDu, 0x0EBDu},
	{0x0EC0u, 0x0EC4u}, {0x0EC6u, 0x0EC6u}, {0x0ED0u, 0x0ED9u}, {0x0EDCu, 0x0EDDu},
	{0x0F00u, 0x0F17u}, {0x0F1Au, 0x0F34u}, {0x0F36u, 0x0F36u}, {0x0F38u, 0x0F38u},
	{0x0F3Eu, 0x0F47u}, {0x0F49u, 0x0F6Au}, {0x0F7Fu, 0x0F7Fu}, {0x0F85u, 0x0F85u},
	{0x0F88u, 0x0F8Bu}, {0x0FBEu, 0x0FC5u}, {0x0FC7u, 0x0FCCu}, {0x0FCFu, 0x0FCFu},
	{0x1000u, 0x1021u}, {0x1023u, 0x1027u}, {0x1029u, 0x102Au}, {0x102Cu, 0x102Cu},
	{0x1031u, 0x1031u}, {0x1038u, 0x1038u}, {0x1040u, 0x1057u}, {0x10A0u, 0x10C5u},
	{0x10D0u, 0x10F8u}, {0x10FBu, 0x10FBu}, {0x1100u, 0x1159u}, {0x115Fu, 0x11A2u},
	{0x11A8u, 0x11F9u}, {0x1200u, 0x1206u}, {0x1208u, 0x1246u}, {0x1248u, 0x1248u},
	{0x124Au, 0x124Du}, {0x1250u, 0x1256u}, {0x1258u, 0x1258u}, {0x125Au, 0x125Du},
	{0x1260u, 0x1286u}, {0x1288u, 0x1288u}, {0x128Au, 0x128Du}, {0x1290u, 0x12AEu},
	{0x12B0u, 0x12B0u}, {0x12B2u, 0x12B5u}, {0x12B8u, 0x12BEu}, {0x12C0u, 0x12C0u},
	{0x12C2u, 0x12C5u}, {0x12C8u, 0x12CEu}, {0x12D0u, 0x12D6u}, {0x12D8u, 0x12EEu},
	{0x12F0u, 0x130Eu}, {0x1310u, 0x1310u}, {0x1312u, 0x1315u}, {0x1318u, 0x131Eu},
	{0x1320u, 0x1346u}, {0x1348u, 0x135Au}, {0x1361u, 0x137Cu}, {0x13A0u, 0x13F4u},
	{0x1401u, 0x1676u}, {0x1681u, 0x169Au}, {0x16A0u, 0x16F0u}, {0x1700u, 0x170Cu},
	{0x170Eu, 0x1711u}, {0x1720u, 0x1731u}, {0x1735u, 0x1736u}, {0x1740u, 0x1751u},
	{0x1760u, 0x176Cu}, {0x176Eu, 0x1770u}, {0x1780u, 0x17B6u}, {0x17BEu, 0x17C5u},
	{0x17C7u, 0x17C8u}, {0x17D4u, 0x17DAu}, {0x17DCu, 0x17DCu}, {0x17E0u, 0x17E9u},
	{0x1810u, 0x1819u}, {0x1820u, 0x1877u}, {0x1880u, 0x18A8u}, {0x1E00u, 0x1E9Bu},
	{0x1EA0u, 0x1EF9u}, {0x1F00u, 0x1F15u}, {0x1F18u, 0x1F1Du}, {0x1F20u, 0x1F45u},
	{0x1F48u, 0x1F4Du}, {0x1F50u, 0x1F57u}, {0x1F59u, 0x1F59u}, {0x1F5Bu, 0x1F5Bu},
	{0x1F5Du, 0x1F5Du}, {0x1F5Fu, 0x1F7Du}, {0x1F80u, 0x1FB4u}, {0x1FB6u, 0x1FBCu},
	{0x1FBEu, 0x1FBEu}, {0x1FC2u, 0x1FC4u}, {0x1FC6u, 0x1FCCu}, {0x1FD0u, 0x1FD3u},
	{0x1FD6u, 0x1FDBu}, {0x1FE0u, 0x1FECu}, {0x1FF2u, 0x1FF4u}, {0x1FF6u, 0x1FFCu},
	{0x200Eu, 0x200Eu}, {0x2071u, 0x2071u}, {0x207Fu, 0x207Fu}, {0x2102u, 0x2102u},
	{0x2107u, 0x2107u}, {0x210Au, 0x2113u}, {0x2115u, 0x2115u}, {0x2119u, 0x211Du},
	{0x2124u, 0x2124u}, {0x2126u, 0x2126u}, {0x2128u, 0x2128u}, {0x212Au, 0x212Du},
	{0x212Fu, 0x2131u}, {0x2133u, 0x2139u}, {0x213Du, 0x213Fu}, {0x2145u, 0x2149u},
	{0x2160u, 0x2183u}, {0x2336u, 0x237Au}, {0x2395u, 0x2395u}, {0x249Cu, 0x24E9u},
	{0x3005u, 0x3007u}, {0x3021u, 0x3029u}, {0x3031u, 0x3035u}, {0x3038u, 0x303Cu},
	{0x3041u, 0x3096u}, {0x309Du, 0x309Fu}, {0x30A1u, 0x30FAu}, {0x30FCu, 0x30FFu},
	{0x3105u, 0x312Cu}, {0x3131u, 0x318Eu}, {0x3190u, 0x31B7u}, {0x31F0u, 0x321Cu},
	{0x3220u, 0x3243u}, {0x3260u, 0x327Bu}, {0x327Fu, 0x32B0u}, {0x32C0u, 0x32CBu},
	{0x32D0u, 0x32FEu}, {0x3300u, 0x3376u}, {0x337Bu, 0x33DDu}, {0x33E0u, 0x33FEu},
	{0x3400u, 0x4DB5u}, {0x4E00u, 0x9FA5u}, {0xA000u, 0xA48Cu}, {0xAC00u, 0xD7A3u},
	{0xD800u, 0xFA2Du}, {0xFA30u, 0xFA6Au}, {0xFB00u, 0xFB06u}, {0xFB13u, 0xFB17u},
	{0xFF21u, 0xFF3Au}, {0xFF41u, 0xFF5Au}, {0xFF66u, 0xFFBEu}, {0xFFC2u, 0xFFC7u},
	{0xFFCAu, 0xFFCFu}, {0xFFD2u, 0xFFD7u}, {0xFFDAu, 0xFFDCu}, {0x10300u, 0x1031Eu},
	{0x10320u, 0x10323u}, {0x10330u, 0x1034Au}, {0x10400u, 0x10425u}, {0x10428u, 0x1044Du},
	{0x1D000u, 0x1D0F5u}, {0x1D100u, 0x1D126u}, {0x1D12Au, 0x1D166u}, {0x1D16Au, 0x1D172u},
	{0x1D183u, 0x1D184u}, {0x1D18Cu, 0x1D1A9u}, {0x1D1AEu, 0x1D1DDu}, {0x1D400u, 0x1D454u},
	{0x1D456u, 0x1D49Cu}, {0x1D49Eu, 0x1D49Fu}, {0x1D4A2u, 0x1D4A2u}, {0x1D4A5u, 0x1D4A6u},
	{0x1D4A9u, 0x1D4ACu}, {0x1D4AEu, 0x1D4B9u}, {0x1D4BBu, 0x1D4BBu}, {0x1D4BDu, 0x1D4C0u},
	{0x1D4C2u, 0x1D4C3u}, {0x1D4C5u, 0x1D505u}, {0x1D507u, 0x1D50Au}, {0x1D50Du, 0x1D514u},
	{0x1D516u, 0x1D51Cu}, {0x1D51Eu, 0x1D539u}, {0x1D53Bu, 0x1D53Eu}, {0x1D540u, 0x1D544u},
	{0x1D546u, 0x1D546u}, {0x1D54Au, 0x1D550u}, {0x1D552u, 0x1D6A3u}, {0x1D6A8u, 0x1D7C9u},
	{0x20000u, 0x2A6D6u}, {0x2F800u, 0x2FA1Du}, {0xF0000u, 0xFFFFDu}, {0x100000u, 0x10FFFDu},
}};

[[nodiscard]] constexpr bool is_saslprep_randalcat(uint32_t cp) noexcept
{
	return in_codepoint_table(kRfc3454TableD1, cp);
}

[[nodiscard]] constexpr bool is_saslprep_lcat(uint32_t cp) noexcept
{
	return in_codepoint_table(kRfc3454TableD2, cp);
}

// Strict UTF-8 decoder into Unicode scalar values (`U+0000..U+10FFFF` excluding surrogates).
[[nodiscard]] bool decode_utf8_codepoints(
	std::string_view utf8,
	std::vector<uint32_t>& out_cps)
{
	out_cps.clear();
	out_cps.reserve(utf8.size());
	size_t i = 0;
	while (i < utf8.size()) {
		const uint8_t b0 = static_cast<uint8_t>(utf8[i]);
		if (b0 < 0x80u) {
			out_cps.push_back(b0);
			++i;
			continue;
		}
		uint32_t cp = 0;
		size_t extra = 0;
		uint32_t min_cp = 0;
		if ((b0 & 0xE0u) == 0xC0u) {
			cp = b0 & 0x1Fu;
			extra = 1u;
			min_cp = 0x80u;
		} else if ((b0 & 0xF0u) == 0xE0u) {
			cp = b0 & 0x0Fu;
			extra = 2u;
			min_cp = 0x800u;
		} else if ((b0 & 0xF8u) == 0xF0u) {
			cp = b0 & 0x07u;
			extra = 3u;
			min_cp = 0x10000u;
		} else {
			return false;
		}
		if (i + extra >= utf8.size()) {
			return false;
		}
		for (size_t k = 1u; k <= extra; ++k) {
			const uint8_t bx = static_cast<uint8_t>(utf8[i + k]);
			if ((bx & 0xC0u) != 0x80u) {
				return false;
			}
			cp = (cp << 6u) | (bx & 0x3Fu);
		}
		if (cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
			return false;
		}
		out_cps.push_back(cp);
		i += 1u + extra;
	}
	return true;
}

[[nodiscard]] bool decode_utf16_codepoints(
	std::wstring_view utf16,
	std::vector<uint32_t>& out_cps)
{
	out_cps.clear();
	out_cps.reserve(utf16.size());
	size_t i = 0;
	while (i < utf16.size()) {
		const uint32_t w0 = static_cast<uint16_t>(utf16[i]);
		if (w0 >= 0xD800u && w0 <= 0xDBFFu) {
			if (i + 1u >= utf16.size()) {
				return false;
			}
			const uint32_t w1 = static_cast<uint16_t>(utf16[i + 1u]);
			if (w1 < 0xDC00u || w1 > 0xDFFFu) {
				return false;
			}
			const uint32_t cp = 0x10000u + (((w0 - 0xD800u) << 10u) | (w1 - 0xDC00u));
			out_cps.push_back(cp);
			i += 2u;
		} else if (w0 >= 0xDC00u && w0 <= 0xDFFFu) {
			return false;
		} else {
			out_cps.push_back(w0);
			++i;
		}
	}
	return true;
}

// Prepares a UTF-8 password for `R=5..6` according to RFC 4013 (SASLprep) and
// ISO 32000-2 section 7.6.4.3.4:
// 1. Maps RFC 3454 Table B.1 characters to nothing and Table C.1.2 non-ASCII
//    spaces to `U+0020` SPACE (preserving empty results when all characters map
//    to nothing, e.g. `U+00AD`).
// 2. Normalizes via Unicode Normalization Form KC (`NormalizationKC`).
// 3. Rejects RFC 4013 Section 2.3 prohibited output characters (Tables C.1.2,
//    C.2.1, C.2.2, C.3, C.4, C.5, C.6, C.7, C.8, C.9).
// 4. Enforces RFC 4013 Section 2.4 / RFC 3454 Section 6 bidirectional rules
//    (Tables D.1 RandALCat and D.2 LCat).
// 5. Encodes to UTF-8 and truncates to at most 127 bytes.
[[nodiscard]] std::optional<std::vector<uint8_t>> prepare_password_r5_r6(std::string_view password)
{
	if (password.empty()) {
		return std::vector<uint8_t>{};
	}

	std::vector<uint32_t> input_cps;
	if (!decode_utf8_codepoints(password, input_cps)) {
		return std::nullopt;
	}

	std::wstring mapped_utf16;
	mapped_utf16.reserve(input_cps.size());
	for (uint32_t cp : input_cps) {
		if (is_saslprep_mapped_to_nothing(cp)) {
			continue;
		}
		if (is_saslprep_non_ascii_space(cp)) {
			cp = 0x0020u;
		}
		if (cp <= 0xFFFFu) {
			mapped_utf16.push_back(static_cast<wchar_t>(cp));
		} else {
			const uint32_t v = cp - 0x10000u;
			mapped_utf16.push_back(static_cast<wchar_t>(0xD800u + (v >> 10u)));
			mapped_utf16.push_back(static_cast<wchar_t>(0xDC00u + (v & 0x3FFu)));
		}
	}

	// Preserve valid empty normalization results (e.g. password consisting only of U+00AD).
	if (mapped_utf16.empty()) {
		return std::vector<uint8_t>{};
	}

	const int est = NormalizeString(
		NormalizationKC,
		mapped_utf16.data(),
		static_cast<int>(mapped_utf16.size()),
		nullptr,
		0);
	if (est <= 0) {
		return std::nullopt;
	}
	std::wstring nfkc_utf16(static_cast<size_t>(est), L'\0');
	const int actual = NormalizeString(
		NormalizationKC,
		mapped_utf16.data(),
		static_cast<int>(mapped_utf16.size()),
		nfkc_utf16.data(),
		est);
	if (actual < 0) {
		return std::nullopt;
	}
	nfkc_utf16.resize(static_cast<size_t>(actual));
	if (nfkc_utf16.empty()) {
		return std::vector<uint8_t>{};
	}

	std::vector<uint32_t> norm_cps;
	if (!decode_utf16_codepoints(nfkc_utf16, norm_cps)) {
		return std::nullopt;
	}

	bool has_randal = false;
	bool has_l = false;
	for (uint32_t cp : norm_cps) {
		if (is_saslprep_prohibited(cp)) {
			return std::nullopt;
		}
		if (is_saslprep_randalcat(cp)) {
			has_randal = true;
		} else if (is_saslprep_lcat(cp)) {
			has_l = true;
		}
	}

	// RFC 3454 Section 6 Bidirectional rules:
	// Rule 2: If a string contains any RandALCat character, it MUST NOT contain any LCat character.
	// Rule 3: If a string contains any RandALCat character, a RandALCat character MUST be the
	//         first character of the string, and a RandALCat character MUST be the last character.
	if (has_randal) {
		if (has_l ||
			!is_saslprep_randalcat(norm_cps.front()) ||
			!is_saslprep_randalcat(norm_cps.back())) {
			return std::nullopt;
		}
	}

	std::vector<uint8_t> utf8_out;
	utf8_out.reserve(norm_cps.size() * 4u);
	for (uint32_t cp : norm_cps) {
		if (cp <= 0x7Fu) {
			utf8_out.push_back(static_cast<uint8_t>(cp));
		} else if (cp <= 0x7FFu) {
			utf8_out.push_back(static_cast<uint8_t>(0xC0u | (cp >> 6u)));
			utf8_out.push_back(static_cast<uint8_t>(0x80u | (cp & 0x3Fu)));
		} else if (cp <= 0xFFFFu) {
			utf8_out.push_back(static_cast<uint8_t>(0xE0u | (cp >> 12u)));
			utf8_out.push_back(static_cast<uint8_t>(0x80u | ((cp >> 6u) & 0x3Fu)));
			utf8_out.push_back(static_cast<uint8_t>(0x80u | (cp & 0x3Fu)));
		} else {
			utf8_out.push_back(static_cast<uint8_t>(0xF0u | (cp >> 18u)));
			utf8_out.push_back(static_cast<uint8_t>(0x80u | ((cp >> 12u) & 0x3Fu)));
			utf8_out.push_back(static_cast<uint8_t>(0x80u | ((cp >> 6u) & 0x3Fu)));
			utf8_out.push_back(static_cast<uint8_t>(0x80u | (cp & 0x3Fu)));
		}
	}
	if (utf8_out.size() > 127u) {
		utf8_out.resize(127u);
	}
	return utf8_out;
}

// ISO 32000-1 section 7.6.3.3 Algorithm 2: Computing an encryption key (`R=2..4`).
[[nodiscard]] bool derive_file_key_r2_r4(
	std::span<const uint8_t, 32> padded_pwd,
	const EncryptDictParams& params,
	std::span<const uint8_t> file_id_0,
	std::vector<uint8_t>& out_key)
{
	if (params.o_bytes.size() < 32u) {
		return false;
	}
	const uint32_t u_p = static_cast<uint32_t>(params.p);
	const std::array<uint8_t, 4> p_le = {
		static_cast<uint8_t>(u_p & 0xFFu),
		static_cast<uint8_t>((u_p >> 8u) & 0xFFu),
		static_cast<uint8_t>((u_p >> 16u) & 0xFFu),
		static_cast<uint8_t>((u_p >> 24u) & 0xFFu),
	};
	const std::array<uint8_t, 4> no_meta_ff = {0xFFu, 0xFFu, 0xFFu, 0xFFu};
	const std::span<const uint8_t> o_span(params.o_bytes.data(), 32u);
	const std::span<const uint8_t> meta_span =
		(params.r >= 4 && !params.encrypt_metadata)
			? std::span<const uint8_t>(no_meta_ff)
			: std::span<const uint8_t>{};

	std::array<uint8_t, 16> digest{};
	if (!cng_md5({padded_pwd, o_span, p_le, file_id_0, meta_span}, digest)) {
		return false;
	}

	const size_t key_bytes = (params.r == 2)
		? 5u
		: static_cast<size_t>(params.key_length_bits / 8);
	if (key_bytes == 0u || key_bytes > 16u) {
		return false;
	}

	if (params.r >= 3) {
		for (int i = 0; i < 50; ++i) {
			std::array<uint8_t, 16> next{};
			if (!cng_md5({std::span<const uint8_t>(digest.data(), key_bytes)}, next)) {
				return false;
			}
			digest = next;
		}
	}

	out_key.assign(digest.begin(), digest.begin() + key_bytes);
	return true;
}

// ISO 32000-1 section 7.6.3.4 Algorithm 4 (`R=2`) and Algorithm 5 (`R=3, 4`):
// Computes the expected `/U` value from `file_key` and `file_id_0`.
[[nodiscard]] bool compute_u_value_r2_r4(
	int32_t revision,
	std::span<const uint8_t> file_key,
	std::span<const uint8_t> file_id_0,
	std::array<uint8_t, 32>& out_u)
{
	if (file_key.empty() || file_key.size() > 16u) {
		return false;
	}
	if (revision == 2) {
		std::memcpy(out_u.data(), kPdfPasswordPadding.data(), 32u);
		return cng_rc4(file_key, out_u);
	}
	std::array<uint8_t, 16> digest{};
	if (!cng_md5({kPdfPasswordPadding, file_id_0}, digest)) {
		return false;
	}
	if (!cng_rc4(file_key, digest)) {
		return false;
	}
	std::array<uint8_t, 16> iter_key_buf{};
	const std::span<uint8_t> iter_key(iter_key_buf.data(), file_key.size());
	for (uint8_t i = 1u; i <= 19u; ++i) {
		for (size_t k = 0; k < file_key.size(); ++k) {
			iter_key[k] = static_cast<uint8_t>(file_key[k] ^ i);
		}
		if (!cng_rc4(iter_key, digest)) {
			return false;
		}
	}
	out_u.fill(uint8_t{0});
	std::memcpy(out_u.data(), digest.data(), 16u);
	return true;
}

// ISO 32000-1 section 7.6.3.4 Algorithm 7: Unwraps the padded user password
// from `/O` using the owner password (`R=2..4`).
[[nodiscard]] bool unwrap_owner_password_r2_r4(
	std::string_view owner_password,
	const EncryptDictParams& params,
	std::array<uint8_t, 32>& out_user_padded)
{
	if (params.o_bytes.size() < 32u) {
		return false;
	}
	const auto padded_owner = pad_password_r2_r4(owner_password);
	std::array<uint8_t, 16> digest{};
	if (!cng_md5({padded_owner}, digest)) {
		return false;
	}
	if (params.r >= 3) {
		for (int i = 0; i < 50; ++i) {
			std::array<uint8_t, 16> next{};
			if (!cng_md5({digest}, next)) {
				return false;
			}
			digest = next;
		}
	}
	const size_t key_bytes = (params.r == 2)
		? 5u
		: static_cast<size_t>(params.key_length_bits / 8);
	if (key_bytes == 0u || key_bytes > 16u) {
		return false;
	}
	const std::span<const uint8_t> rc4_key(digest.data(), key_bytes);
	std::memcpy(out_user_padded.data(), params.o_bytes.data(), 32u);
	if (params.r == 2) {
		return cng_rc4(rc4_key, out_user_padded);
	}
	std::array<uint8_t, 16> iter_key_buf{};
	const std::span<uint8_t> iter_key(iter_key_buf.data(), key_bytes);
	for (int i = 19; i >= 0; --i) {
		for (size_t k = 0; k < key_bytes; ++k) {
			iter_key[k] = static_cast<uint8_t>(rc4_key[k] ^ static_cast<uint8_t>(i));
		}
		if (!cng_rc4(iter_key, out_user_padded)) {
			return false;
		}
	}
	return true;
}

// Compute `sum(E) mod 3` for a big-endian unsigned integer `E` in `R=6`
// Algorithm 2.B (`(a * 10 + b) mod 3 == (a + b) mod 3` because `256 == 1 mod 3`).
[[nodiscard]] constexpr uint32_t mod3_big_endian(std::span<const uint8_t> bytes) noexcept
{
	uint32_t acc = 0u;
	for (uint8_t b : bytes) {
		acc += b;
	}
	return acc % 3u;
}

// ISO 32000-2:2020 section 7.6.4.3.4 Algorithm 2.B (`R=6` iterative hash) and
// `R=5` SHA-256 hash.
[[nodiscard]] bool compute_hash_r5_r6(
	int32_t revision,
	std::span<const uint8_t> password_utf8,
	std::span<const uint8_t, 8> salt,
	std::span<const uint8_t> u_bytes_48,
	std::array<uint8_t, 32>& out_hash)
{
	if (revision == 5) {
		return cng_sha256({password_utf8, salt, u_bytes_48}, out_hash);
	}

	// Revision 6 Algorithm 2.B:
	// Initial K = SHA-256(password || salt || u_bytes_48).
	std::array<uint8_t, 64> k_buf{};
	size_t k_len = 32u;
	{
		std::array<uint8_t, 32> k0{};
		if (!cng_sha256({password_utf8, salt, u_bytes_48}, k0)) {
			return false;
		}
		std::memcpy(k_buf.data(), k0.data(), 32u);
	}

	std::vector<uint8_t> k1;
	std::vector<uint8_t> e_buf;
	int round = 0;
	while (true) {
		const size_t single_len = password_utf8.size() + k_len + u_bytes_48.size();
		const size_t total_len = single_len * 64u;
		k1.resize(total_len);
		for (size_t r = 0; r < 64u; ++r) {
			uint8_t* dst = k1.data() + r * single_len;
			if (!password_utf8.empty()) {
				std::memcpy(dst, password_utf8.data(), password_utf8.size());
				dst += password_utf8.size();
			}
			std::memcpy(dst, k_buf.data(), k_len);
			dst += k_len;
			if (!u_bytes_48.empty()) {
				std::memcpy(dst, u_bytes_48.data(), u_bytes_48.size());
			}
		}

		e_buf.resize(total_len);
		const std::span<const uint8_t, 16> aes_key(k_buf.data(), 16u);
		const std::span<const uint8_t, 16> aes_iv(k_buf.data() + 16u, 16u);
		if (!cng_aes_cbc_raw(/*encrypt=*/true, aes_key, aes_iv, k1, e_buf)) {
			return false;
		}

		const uint32_t m = mod3_big_endian(std::span<const uint8_t>(e_buf.data(), 16u));
		if (m == 0u) {
			std::array<uint8_t, 32> h256{};
			if (!cng_sha256({e_buf}, h256)) {
				return false;
			}
			std::memcpy(k_buf.data(), h256.data(), 32u);
			k_len = 32u;
		} else if (m == 1u) {
			std::array<uint8_t, 48> h384{};
			if (!cng_sha384({e_buf}, h384)) {
				return false;
			}
			std::memcpy(k_buf.data(), h384.data(), 48u);
			k_len = 48u;
		} else {
			std::array<uint8_t, 64> h512{};
			if (!cng_sha512({e_buf}, h512)) {
				return false;
			}
			std::memcpy(k_buf.data(), h512.data(), 64u);
			k_len = 64u;
		}

		++round;
		const uint8_t last_e = e_buf.back();
		if (round >= 64 && static_cast<int>(last_e) <= (round - 32)) {
			break;
		}
	}

	std::memcpy(out_hash.data(), k_buf.data(), 32u);
	return true;
}

[[nodiscard]] PdfResult<CryptFilterMethod> parse_cfm_name(std::string_view cfm)
{
	if (cfm == "None") {
		return CryptFilterMethod::None;
	}
	if (cfm == "V2") {
		return CryptFilterMethod::V2;
	}
	if (cfm == "AESV2") {
		return CryptFilterMethod::AESV2;
	}
	if (cfm == "AESV3") {
		return CryptFilterMethod::AESV3;
	}
	return make_crypto_error(
		ErrorCode::UnsupportedEncryption,
		DiagnosticId::UnsupportedEncryption,
		"Unsupported /CFM crypt filter method in /Encrypt dictionary");
}

} // namespace

PdfResult<std::array<uint8_t, 16>> md5_digest(std::span<const std::span<const uint8_t>> chunks) noexcept
{
	try {
		std::array<uint8_t, 16> digest{};
		for (const auto& chunk : chunks) {
			if (chunk.size() > std::numeric_limits<ULONG>::max()) {
				return make_pdf_error(ErrorCode::InternalError, "MD5 input chunk is larger than CNG takes at once");
			}
		}
		if (!cng_hash(BCRYPT_MD5_ALGORITHM, chunks, digest)) {
			return make_pdf_error(ErrorCode::InternalError, "CNG MD5 failed");
		}
		return digest;
	} catch (const std::bad_alloc&) {
		return make_pdf_error(ErrorCode::OutOfMemory, "Out of memory computing MD5");
	} catch (...) {
		return make_pdf_error(ErrorCode::InternalError, "Unexpected exception computing MD5");
	}
}

PdfResult<std::vector<uint8_t>> SecurityHandler::prepare_saslprep_password(
	std::string_view password) noexcept
{
	try {
		check_crypto_alloc();
		const auto prepared_opt = prepare_password_r5_r6(password);
		if (!prepared_opt.has_value()) {
			return make_crypto_error(
				ErrorCode::WrongPassword,
				DiagnosticId::WrongPassword,
				"Supplied password failed RFC 4013 SASLprep validation");
		}
		return *prepared_opt;
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while preparing SASLprep password");
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while preparing SASLprep password");
	}
}

PdfResult<EncryptDictParams> SecurityHandler::parse_encrypt_dict(
	const PdfDict& encrypt_dict) noexcept
{
	try {
		check_crypto_alloc();
		const auto filter_opt = encrypt_dict.get_name("Filter");
		if (!filter_opt.has_value() || *filter_opt != "Standard") {
			return make_crypto_error(
				ErrorCode::UnsupportedEncryption,
				DiagnosticId::UnsupportedEncryption,
				"Unsupported security handler /Filter (expected /Standard)");
		}

		if (const auto subfilter_opt = encrypt_dict.get_name("SubFilter")) {
			// Standard Security Handler does not define /SubFilter; reject non-standard handlers.
			(void)subfilter_opt;
			return make_crypto_error(
				ErrorCode::UnsupportedEncryption,
				DiagnosticId::UnsupportedEncryption,
				"Unsupported /SubFilter in /Standard /Encrypt dictionary");
		}

		const auto v_opt = encrypt_dict.get_int("V");
		const auto r_opt = encrypt_dict.get_int("R");
		if (!v_opt.has_value() || !r_opt.has_value()) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedDictionary,
				"Missing required /V or /R integer in /Encrypt dictionary");
		}

		const int64_t v64 = *v_opt;
		const int64_t r64 = *r_opt;
		if ((v64 != 1 && v64 != 2 && v64 != 4 && v64 != 5) ||
			(r64 < 2 || r64 > 6)) {
			return make_crypto_error(
				ErrorCode::UnsupportedEncryption,
				DiagnosticId::UnsupportedEncryption,
				"Unsupported /V or /R value in /Standard /Encrypt dictionary");
		}

		// Validate /V and /R pairing per ISO 32000-1 Table 20 and ISO 32000-2 Table 20:
		// - V=1 requires R=2 (or R=3 with 40-bit key)
		// - V=2 requires R=3
		// - V=4 requires R=4
		// - V=5 requires R=5 or R=6
		if ((v64 == 1 && (r64 != 2 && r64 != 3)) ||
			(v64 == 2 && r64 != 3) ||
			(v64 == 4 && r64 != 4) ||
			(v64 == 5 && (r64 != 5 && r64 != 6))) {
			return make_crypto_error(
				ErrorCode::UnsupportedEncryption,
				DiagnosticId::UnsupportedEncryption,
				"Incompatible /V and /R combination in /Standard /Encrypt dictionary");
		}

		EncryptDictParams params{};
		params.v = static_cast<int32_t>(v64);
		params.r = static_cast<int32_t>(r64);

		if (params.v == 1) {
			params.key_length_bits = 40;
			if (const auto len_opt = encrypt_dict.get_int("Length")) {
				if (*len_opt != 40) {
					return make_crypto_error(
						ErrorCode::UnsupportedEncryption,
						DiagnosticId::UnsupportedEncryption,
						"Invalid /Length for /V 1 in /Encrypt dictionary (expected 40)");
				}
			}
		} else if (params.v == 2 || params.v == 4) {
			const int64_t default_bits = (params.v == 4) ? 128 : 40;
			const int64_t len_val = encrypt_dict.get_int("Length").value_or(default_bits);
			// Some producers write /Length in bytes (5..16) instead of bits (40..128).
			int64_t bits = len_val;
			if (bits >= 5 && bits <= 16) {
				bits *= 8;
			}
			if (bits < 40 || bits > 128 || (bits % 8) != 0) {
				return make_crypto_error(
					ErrorCode::UnsupportedEncryption,
					DiagnosticId::UnsupportedEncryption,
					"Invalid /Length in /Encrypt dictionary (expected 40..128 multiple of 8)");
			}
			params.key_length_bits = static_cast<int32_t>(bits);
		} else { // V == 5
			const int64_t len_val = encrypt_dict.get_int("Length").value_or(256);
			if (len_val != 256 && len_val != 32) {
				return make_crypto_error(
					ErrorCode::UnsupportedEncryption,
					DiagnosticId::UnsupportedEncryption,
					"Invalid /Length for /V 5 in /Encrypt dictionary (expected 256)");
			}
			params.key_length_bits = 256;
		}

		const auto p_opt = encrypt_dict.get_int("P");
		if (!p_opt.has_value()) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedDictionary,
				"Missing required /P permissions integer in /Encrypt dictionary");
		}
		params.p = static_cast<int32_t>(static_cast<uint32_t>(*p_opt));

		if (params.r >= 4) {
			params.encrypt_metadata = encrypt_dict.get_bool("EncryptMetadata").value_or(true);
		} else {
			params.encrypt_metadata = true;
		}

		const PdfString* o_str = encrypt_dict.get_string("O");
		const PdfString* u_str = encrypt_dict.get_string("U");
		if (o_str == nullptr || u_str == nullptr) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedDictionary,
				"Missing required /O or /U byte string in /Encrypt dictionary");
		}
		params.o_bytes = o_str->bytes;
		params.u_bytes = u_str->bytes;

		if (params.r <= 4) {
			if (params.o_bytes.size() < 32u || params.u_bytes.size() < 32u) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedDictionary,
					"/O and /U strings must be at least 32 bytes for revisions R=2..4");
			}
		} else {
			if (params.o_bytes.size() < 48u || params.u_bytes.size() < 48u) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedDictionary,
					"/O and /U strings must be at least 48 bytes for revisions R=5..6");
			}
			const PdfString* oe_str = encrypt_dict.get_string("OE");
			const PdfString* ue_str = encrypt_dict.get_string("UE");
			const PdfString* perms_str = encrypt_dict.get_string("Perms");
			if (oe_str == nullptr || ue_str == nullptr || perms_str == nullptr ||
				oe_str->bytes.size() != 32u || ue_str->bytes.size() != 32u ||
				perms_str->bytes.size() < 16u) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedDictionary,
					"Missing or invalid /OE, /UE (32 bytes), or /Perms (16 bytes) in R=5..6 /Encrypt dictionary");
			}
			params.oe_bytes = oe_str->bytes;
			params.ue_bytes = ue_str->bytes;
			params.perms.assign(perms_str->bytes.begin(), perms_str->bytes.begin() + 16u);
		}

		params.crypt_filters.emplace("Identity", CryptFilterMethod::None);
		if (params.v == 1 || params.v == 2) {
			params.stream_method = CryptFilterMethod::V2;
			params.string_method = CryptFilterMethod::V2;
			params.embedded_file_method = CryptFilterMethod::V2;
		} else {
			if (const PdfDict* cf_dict = encrypt_dict.get_dict("CF")) {
				for (const auto& [cf_name, cf_val] : *cf_dict) {
					if (cf_name.view() == "Identity") {
						continue;
					}
					const PdfDict* sub_cf = cf_val.as_dict();
					if (sub_cf == nullptr) {
						return make_crypto_error(
							ErrorCode::DamagedFormat,
							DiagnosticId::DamagedDictionary,
							"Entry in /Encrypt /CF dictionary is not a dictionary");
					}
					const auto cfm_name = sub_cf->get_name("CFM").value_or("None");
					RECTO_PDF_TRY(const CryptFilterMethod method, parse_cfm_name(cfm_name));
					// A /V 4 file key is as long as its crypt filter says when the /Encrypt dictionary gives no /Length
					// (ISO 32000-1 Table 25: in bytes for the Standard handler; some producers write bits, as for /Length).
					if (params.v == 4 && !encrypt_dict.contains("Length") && method == CryptFilterMethod::V2) {
						if (const auto cf_len = sub_cf->get_int("Length")) {
							const int64_t bits = (*cf_len >= 5 && *cf_len <= 16) ? *cf_len * 8 : *cf_len;
							if (bits < 40 || bits > 128 || (bits % 8) != 0) {
								return make_crypto_error(
									ErrorCode::UnsupportedEncryption,
									DiagnosticId::UnsupportedEncryption,
									"Invalid crypt filter /Length in /Encrypt /CF dictionary");
							}
							params.key_length_bits = static_cast<int32_t>(bits);
						}
					}
					if (params.v == 4 && method == CryptFilterMethod::AESV3) {
						return make_crypto_error(
							ErrorCode::UnsupportedEncryption,
							DiagnosticId::UnsupportedEncryption,
							"/CFM /AESV3 is not valid in a /V 4 /Encrypt dictionary");
					}
					if (params.v == 5 && (method == CryptFilterMethod::V2 || method == CryptFilterMethod::AESV2)) {
						return make_crypto_error(
							ErrorCode::UnsupportedEncryption,
							DiagnosticId::UnsupportedEncryption,
							"/CFM /V2 or /AESV2 is not valid in a /V 5 /Encrypt dictionary");
					}
					params.crypt_filters[std::string(cf_name.view())] = method;
				}
			}

			params.stm_f = std::string(encrypt_dict.get_name("StmF").value_or("Identity"));
			params.str_f = std::string(encrypt_dict.get_name("StrF").value_or("Identity"));
			if (const auto eff_opt = encrypt_dict.get_name("EFF")) {
				params.eff_f = std::string(*eff_opt);
			}

			auto resolve_cf = [&](const std::string& name, CryptFilterMethod& out_m) -> PdfResult<void> {
				const auto it = params.crypt_filters.find(name);
				if (it == params.crypt_filters.end()) {
					return make_crypto_error(
						ErrorCode::UnsupportedEncryption,
						DiagnosticId::UnsupportedEncryption,
						"Referenced crypt filter in /StmF, /StrF, or /EFF is not defined in /CF");
				}
				out_m = it->second;
				return {};
			};

			RECTO_PDF_RETURN_IF_ERROR(resolve_cf(params.stm_f, params.stream_method));
			RECTO_PDF_RETURN_IF_ERROR(resolve_cf(params.str_f, params.string_method));
			if (!params.eff_f.empty()) {
				RECTO_PDF_RETURN_IF_ERROR(resolve_cf(params.eff_f, params.embedded_file_method));
			} else {
				params.embedded_file_method = params.stream_method;
			}
		}

		return params;
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while parsing /Encrypt dictionary");
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while parsing /Encrypt dictionary");
	}
}

PdfResult<SecurityHandler> SecurityHandler::create(
	const PdfDict& encrypt_dict,
	std::span<const uint8_t> file_id_0,
	std::optional<IndirectRef> encrypt_ref) noexcept
{
	try {
		check_crypto_alloc();
		RECTO_PDF_TRY_REF(parsed, parse_encrypt_dict(encrypt_dict));
		SecurityHandler handler;
		handler.params_ = std::move(parsed);
		handler.permissions_ = PdfPermissions::from_bitmask(handler.params_.p, handler.params_.r);
		handler.file_id_0_.assign(file_id_0.begin(), file_id_0.end());
		handler.encrypt_ref_ = encrypt_ref;

		// Automatically try empty user password ("") on creation so owner-only
		// restricted documents open without requiring a password prompt.
		// Suppress only WrongPassword; propagate DamagedFormat (/Perms mismatch),
		// OutOfMemory, or InternalError.
		const auto auth_res = handler.authenticate("");
		if (!auth_res.has_value() && auth_res.error().code != ErrorCode::WrongPassword) {
			return auth_res.error();
		}
		return handler;
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while creating SecurityHandler");
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while creating SecurityHandler");
	}
}

PdfResult<std::optional<SecurityHandler>> SecurityHandler::from_xref(
	const XrefTable& xref,
	std::span<const uint8_t> file_bytes) noexcept
{
	try {
		check_crypto_alloc();
		const PdfValue* enc_val = xref.trailer().get("Encrypt");
		if (enc_val == nullptr || enc_val->is_null()) {
			return std::optional<SecurityHandler>{std::nullopt};
		}

		std::optional<IndirectRef> enc_ref = enc_val->as_ref();
		PdfValue resolved_enc;
		const PdfDict* enc_dict = enc_val->as_dict();
		if (enc_dict == nullptr) {
			if (!enc_ref.has_value()) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedTrailer,
					"Trailer /Encrypt entry is neither a dictionary nor an indirect reference");
			}
			RECTO_PDF_TRY(resolved_enc, xref.resolve_object(file_bytes, *enc_ref));
			enc_dict = resolved_enc.as_dict();
			if (enc_dict == nullptr) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedObject,
					"Resolved /Encrypt indirect object is not a dictionary",
					enc_ref->obj_num,
					enc_ref->gen_num);
			}
		}

		std::vector<uint8_t> id0;
		if (const PdfValue* id_val = xref.trailer().get("ID")) {
			PdfValue resolved_id;
			const PdfArray* id_arr = id_val->as_array();
			if (id_arr == nullptr && id_val->is_ref()) {
				RECTO_PDF_TRY(resolved_id, xref.resolve_value(file_bytes, *id_val));
				id_arr = resolved_id.as_array();
			}
			if (id_arr != nullptr && !id_arr->empty()) {
				if (const PdfString* first_id = (*id_arr)[0].as_string()) {
					id0 = first_id->bytes;
				}
			}
		}

		RECTO_PDF_TRY_REF(handler, create(*enc_dict, id0, enc_ref));
		return std::optional<SecurityHandler>{std::move(handler)};
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while initializing SecurityHandler from XRefTable");
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while initializing SecurityHandler from XRefTable");
	}
}

PdfResult<void> SecurityHandler::authenticate(std::string_view password) noexcept
{
	try {
		check_crypto_alloc();
		if (params_.r <= 4) {
			// Legacy revisions hash the password's PDFDocEncoding bytes (ISO 32000-1 section 7.6.3.3, Algorithm 2 step
			// a). A UTF-8 password is tried in PDFDocEncoding first, then exactly as given, so a caller that already
			// passes PDFDocEncoding bytes still matches.
			std::vector<std::string> candidates;
			if (const auto encoded = utf8_to_pdf_doc_encoding(password); encoded.has_value()) {
				std::string pdf_doc(encoded->begin(), encoded->end());
				if (pdf_doc != password) {
					candidates.push_back(std::move(pdf_doc));
				}
			}
			candidates.emplace_back(password);
			const size_t cmp_len = (params_.r == 2) ? 32u : 16u;
			std::array<uint8_t, 32> computed_u{};
			std::vector<uint8_t> cand_key;
			const auto unlock = [&](bool as_owner) {
				file_key_ = std::move(cand_key);
				authenticated_ = true;
				unlocked_as_owner_ = as_owner;
				perms_verified_ = true;
				permissions_ = PdfPermissions::from_bitmask(params_.p, params_.r);
				decrypted_cache_.clear();
				decrypted_obj_stm_cache_.clear();
			};
			for (const std::string& candidate : candidates) {
				// 1. The owner password first (Algorithm 7), so a password that is both unlocks as the owner, as ISO
				// 32000-2 Algorithm 2.A orders it for every revision.
				std::array<uint8_t, 32> unwrapped_user{};
				if (!unwrap_owner_password_r2_r4(candidate, params_, unwrapped_user)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG RC4/MD5 unwrap failed during R=2..4 owner authentication");
				}
				if (!derive_file_key_r2_r4(unwrapped_user, params_, file_id_0_, cand_key)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG MD5 key derivation failed during R=2..4 owner verification");
				}
				if (!compute_u_value_r2_r4(params_.r, cand_key, file_id_0_, computed_u)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG RC4/MD5 computation failed during R=2..4 owner verification");
				}
				if (std::memcmp(computed_u.data(), params_.u_bytes.data(), cmp_len) == 0) {
					unlock(/*as_owner=*/true);
					return {};
				}

				// 2. Then the user password (Algorithm 6).
				const auto padded_user = pad_password_r2_r4(candidate);
				if (!derive_file_key_r2_r4(padded_user, params_, file_id_0_, cand_key)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG MD5 key derivation failed during R=2..4 user authentication");
				}
				if (!compute_u_value_r2_r4(params_.r, cand_key, file_id_0_, computed_u)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG RC4/MD5 computation failed during R=2..4 user authentication");
				}
				if (std::memcmp(computed_u.data(), params_.u_bytes.data(), cmp_len) == 0) {
					unlock(/*as_owner=*/false);
					return {};
				}
			}

			return make_crypto_error(
				ErrorCode::WrongPassword,
				DiagnosticId::WrongPassword,
				"Supplied password did not authenticate against R=2..4 /U or /O");
		}

		// Revisions 5 and 6 (`AES-256`, ISO 32000-2 section 7.6.4.4.7 Algorithm 11 & 12):
		RECTO_PDF_TRY(std::vector<uint8_t> pwd_bytes, prepare_saslprep_password(password));
		const std::array<uint8_t, 16> zero_iv{};
		std::array<uint8_t, 32> unwrapped_key{};
		bool matched_user = false;
		bool matched_owner = false;

		// 1. The owner password first (ISO 32000-2 Algorithm 2.A): `/O` (`O[32..39]`, `O[40..47]`, `U[0..47]`), so a
		// password that is both unlocks as the owner.
		{
			const std::span<const uint8_t, 8> o_val_salt(params_.o_bytes.data() + 32u, 8u);
			const std::span<const uint8_t, 8> o_key_salt(params_.o_bytes.data() + 40u, 8u);
			const std::span<const uint8_t> u_first_48(params_.u_bytes.data(), 48u);
			std::array<uint8_t, 32> o_hash{};
			if (!compute_hash_r5_r6(params_.r, pwd_bytes, o_val_salt, u_first_48, o_hash)) {
				return make_crypto_error(
					ErrorCode::InternalError,
					DiagnosticId::InternalError,
					"CNG hash failed during R=5..6 owner password validation");
			}
			if (std::memcmp(o_hash.data(), params_.o_bytes.data(), 32u) == 0) {
				std::array<uint8_t, 32> oe_key{};
				if (!compute_hash_r5_r6(params_.r, pwd_bytes, o_key_salt, u_first_48, oe_key)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG hash failed during R=5..6 /OE key derivation");
				}
				if (!cng_aes_cbc_raw(
						/*encrypt=*/false,
						oe_key,
						zero_iv,
						std::span<const uint8_t>(params_.oe_bytes.data(), 32u),
						unwrapped_key)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG AES-256-CBC unwrap failed for /OE");
				}
				matched_owner = true;
			}
		}

		// 2. If the owner password did not match, `/U` (validation salt `U[32..39]`, key salt `U[40..47]`):
		if (!matched_owner) {
			const std::span<const uint8_t, 8> u_val_salt(params_.u_bytes.data() + 32u, 8u);
			const std::span<const uint8_t, 8> u_key_salt(params_.u_bytes.data() + 40u, 8u);
			std::array<uint8_t, 32> u_hash{};
			if (!compute_hash_r5_r6(params_.r, pwd_bytes, u_val_salt, {}, u_hash)) {
				return make_crypto_error(
					ErrorCode::InternalError,
					DiagnosticId::InternalError,
					"CNG hash failed during R=5..6 user password validation");
			}
			if (std::memcmp(u_hash.data(), params_.u_bytes.data(), 32u) == 0) {
				std::array<uint8_t, 32> ue_key{};
				if (!compute_hash_r5_r6(params_.r, pwd_bytes, u_key_salt, {}, ue_key)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG hash failed during R=5..6 /UE key derivation");
				}
				if (!cng_aes_cbc_raw(
						/*encrypt=*/false,
						ue_key,
						zero_iv,
						std::span<const uint8_t>(params_.ue_bytes.data(), 32u),
						unwrapped_key)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG AES-256-CBC unwrap failed for /UE");
				}
				matched_user = true;
			}
		}

		if (!matched_user && !matched_owner) {
			return make_crypto_error(
				ErrorCode::WrongPassword,
				DiagnosticId::WrongPassword,
				"Supplied password did not authenticate against R=5..6 /U or /O");
		}

		// 3. Verify `/Perms` via AES-256-ECB (ISO 32000-2 section 7.6.4.4.9 Algorithm 13):
		std::array<uint8_t, 16> dec_perms{};
		if (!cng_aes256_ecb_decrypt(
				unwrapped_key,
				std::span<const uint8_t, 16>(params_.perms.data(), 16u),
				dec_perms)) {
			return make_crypto_error(
				ErrorCode::InternalError,
				DiagnosticId::InternalError,
				"CNG AES-256-ECB decryption failed while verifying /Perms");
		}

		if (dec_perms[9] != 'a' || dec_perms[10] != 'd' || dec_perms[11] != 'b') {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedDictionary,
				"/Encrypt /Perms verification failed: missing 'adb' magic bytes");
		}

		const uint32_t perms_p_u32 =
			static_cast<uint32_t>(dec_perms[0]) |
			(static_cast<uint32_t>(dec_perms[1]) << 8u) |
			(static_cast<uint32_t>(dec_perms[2]) << 16u) |
			(static_cast<uint32_t>(dec_perms[3]) << 24u);
		const int32_t perms_p = static_cast<int32_t>(perms_p_u32);
		if (perms_p != params_.p) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedDictionary,
				"/Encrypt /Perms permission bitmask does not match /P");
		}

		const bool perms_meta = (dec_perms[8] == 'T');
		if ((dec_perms[8] != 'T' && dec_perms[8] != 'F') ||
			perms_meta != params_.encrypt_metadata) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedDictionary,
				"/Encrypt /Perms EncryptMetadata flag does not match /EncryptMetadata");
		}

		file_key_.assign(unwrapped_key.begin(), unwrapped_key.end());
		authenticated_ = true;
		unlocked_as_owner_ = matched_owner;
		perms_verified_ = true;
		permissions_ = PdfPermissions::from_bitmask(params_.p, params_.r);
		decrypted_cache_.clear();
		decrypted_obj_stm_cache_.clear();
		return {};
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while authenticating PDF password");
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while authenticating PDF password");
	}
}

PdfResult<std::vector<uint8_t>> SecurityHandler::decrypt_bytes(
	std::span<const uint8_t> ciphertext,
	IndirectRef ref,
	CryptFilterMethod method) const noexcept
{
	try {
		check_crypto_alloc();
		if (!authenticated_) {
			return make_crypto_error(
				ErrorCode::NeedsPassword,
				DiagnosticId::NeedsPassword,
				"Cannot decrypt PDF object before SecurityHandler is authenticated",
				ref.obj_num,
				ref.gen_num);
		}
		if (method == CryptFilterMethod::None || ciphertext.empty()) {
			return std::vector<uint8_t>(ciphertext.begin(), ciphertext.end());
		}

		if (method == CryptFilterMethod::V2 || method == CryptFilterMethod::AESV2) {
			std::array<uint8_t, 16> obj_digest{};
			RECTO_PDF_TRY(const std::span<const uint8_t> obj_key, object_key(ref, method, obj_digest));

			if (method == CryptFilterMethod::V2) {
				std::vector<uint8_t> out(ciphertext.begin(), ciphertext.end());
				if (!cng_rc4(obj_key, out)) {
					return make_crypto_error(
						ErrorCode::InternalError,
						DiagnosticId::InternalError,
						"CNG RC4 per-object decryption failed",
						ref.obj_num,
						ref.gen_num);
				}
				return out;
			}

			// AES-128-CBC (`/AESV2`): requires 16-byte IV prefix + >=1 block of PKCS#7 padded ciphertext.
			if (ciphertext.size() < 32u || (ciphertext.size() % 16u) != 0u) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedObject,
					"AES-128 ciphertext length must be >= 32 and a multiple of 16 bytes",
					ref.obj_num,
					ref.gen_num);
			}
			const std::span<const uint8_t, 16> iv(ciphertext.data(), 16u);
			const std::span<const uint8_t> body = ciphertext.subspan(16u);
			std::vector<uint8_t> out(body.size());
			if (!cng_aes_cbc_raw(/*encrypt=*/false, obj_key, iv, body, out)) {
				return make_crypto_error(
					ErrorCode::InternalError,
					DiagnosticId::InternalError,
					"CNG AES-128-CBC per-object decryption failed",
					ref.obj_num,
					ref.gen_num);
			}
			const uint8_t pad = out.back();
			if (pad == 0u || pad > 16u || pad > out.size()) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedObject,
					"Invalid PKCS#7 padding byte in AES-128 decrypted PDF object",
					ref.obj_num,
					ref.gen_num);
			}
			for (size_t i = out.size() - pad; i < out.size(); ++i) {
				if (out[i] != pad) {
					return make_crypto_error(
						ErrorCode::DamagedFormat,
						DiagnosticId::DamagedObject,
						"Corrupt PKCS#7 padding bytes in AES-128 decrypted PDF object",
						ref.obj_num,
						ref.gen_num);
				}
			}
			out.resize(out.size() - pad);
			return out;
		}

		// AES-256-CBC (`/AESV3`, `R=5..6`): uses the 32-byte `file_key_` directly.
		// Requires 16-byte IV prefix + >=1 block of PKCS#7 padded ciphertext (>= 32 bytes).
		if (file_key_.size() != 32u) {
			return make_crypto_error(
				ErrorCode::InternalError,
				DiagnosticId::InternalError,
				"AES-256 file encryption key is not 32 bytes",
				ref.obj_num,
				ref.gen_num);
		}
		if (ciphertext.size() < 32u || (ciphertext.size() % 16u) != 0u) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedObject,
				"AES-256 ciphertext length must be >= 32 and a multiple of 16 bytes",
				ref.obj_num,
				ref.gen_num);
		}
		const std::span<const uint8_t, 16> iv(ciphertext.data(), 16u);
		const std::span<const uint8_t> body = ciphertext.subspan(16u);
		std::vector<uint8_t> out(body.size());
		if (!cng_aes_cbc_raw(/*encrypt=*/false, file_key_, iv, body, out)) {
			return make_crypto_error(
				ErrorCode::InternalError,
				DiagnosticId::InternalError,
				"CNG AES-256-CBC per-object decryption failed",
				ref.obj_num,
				ref.gen_num);
		}
		const uint8_t pad = out.back();
		if (pad == 0u || pad > 16u || pad > out.size()) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedObject,
				"Invalid PKCS#7 padding byte in AES-256 decrypted PDF object",
				ref.obj_num,
				ref.gen_num);
		}
		for (size_t i = out.size() - pad; i < out.size(); ++i) {
			if (out[i] != pad) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedObject,
					"Corrupt PKCS#7 padding bytes in AES-256 decrypted PDF object",
					ref.obj_num,
					ref.gen_num);
			}
		}
		out.resize(out.size() - pad);
		return out;
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while decrypting PDF object bytes",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while decrypting PDF object bytes",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	}
}

namespace {

thread_local std::optional<std::array<uint8_t, 16>> t_test_iv{};
thread_local int t_fail_after = 0; // 0: no failure injected
thread_local int t_encrypt_calls = 0;
thread_local detail::ScopedEncryptionFailure::Kind t_fail_kind = detail::ScopedEncryptionFailure::Kind::Allocation;

// ISO 32000-1 7.6.2: a signature dictionary's `/Contents` is never encrypted (`/Type /Sig` or `/DocTimeStamp`, or
// the `/ByteRange` and `/Contents` of a signature value with its `/Filter` or `/SubFilter`).
// A dictionary whose /Type names something else (an annotation with a /Contents, say) is not one, whatever other
// keys it holds (ISO 32000-1 Table 252: /Type, when present, is /Sig). Without a /Type it is one only in a
// signature's own shape: a name /Filter, a string /Contents and a non-empty /ByteRange array, and neither /Subtype
// nor /Rect, which every annotation has (Table 164 requires /Subtype) and no signature dictionary does, so an untyped
// annotation cannot borrow the exemption by holding the other keys.
[[nodiscard]] bool is_signature_dict(const PdfDict& dict) noexcept
{
	if (const PdfValue* type = dict.get("Type"); type != nullptr && !type->is_null()) {
		const auto type_name = type->as_name();
		return type_name.has_value() && (*type_name == "Sig" || *type_name == "DocTimeStamp");
	}
	const PdfValue* filter = dict.get("Filter");
	const PdfValue* contents = dict.get("Contents");
	const PdfArray* byte_range = dict.get_array("ByteRange");
	return filter != nullptr && filter->is_name() && contents != nullptr && contents->is_string() &&
		byte_range != nullptr && !byte_range->empty() && !dict.contains("Subtype") && !dict.contains("Rect");
}

} // namespace

namespace detail {

ScopedEncryptionIv::ScopedEncryptionIv(std::array<uint8_t, 16> iv) noexcept
{
	t_test_iv = iv;
}

ScopedEncryptionIv::~ScopedEncryptionIv() noexcept
{
	t_test_iv.reset();
}

ScopedEncryptionFailure::ScopedEncryptionFailure(Kind kind, int after) noexcept
{
	t_fail_kind = kind;
	t_fail_after = after;
	t_encrypt_calls = 0;
}

ScopedEncryptionFailure::~ScopedEncryptionFailure() noexcept
{
	t_fail_after = 0;
	t_encrypt_calls = 0;
}

} // namespace detail

PdfResult<std::span<const uint8_t>> SecurityHandler::object_key(
	IndirectRef ref,
	CryptFilterMethod method,
	std::array<uint8_t, 16>& digest) const noexcept
{
	// ISO 32000-1 section 7.6.2 Algorithm 1: Derive per-object key from
	// `file_key_ || obj_num(3 LE) || gen_num(2 LE) [|| "sAlT" for AESV2]`.
	const std::array<uint8_t, 5> obj_gen_le = {
		static_cast<uint8_t>(ref.obj_num & 0xFFu),
		static_cast<uint8_t>((ref.obj_num >> 8u) & 0xFFu),
		static_cast<uint8_t>((ref.obj_num >> 16u) & 0xFFu),
		static_cast<uint8_t>(ref.gen_num & 0xFFu),
		static_cast<uint8_t>((ref.gen_num >> 8u) & 0xFFu),
	};
	const std::array<uint8_t, 4> aes_salt = {'s', 'A', 'l', 'T'};
	const std::span<const uint8_t> salt_span =
		(method == CryptFilterMethod::AESV2) ? std::span<const uint8_t>(aes_salt) : std::span<const uint8_t>{};
	bool hashed = false;
	try {
		hashed = cng_md5({file_key_, obj_gen_le, salt_span}, digest);
	} catch (const std::bad_alloc&) {
		return make_pdf_error(ErrorCode::OutOfMemory, "Out of memory deriving a per-object key", std::nullopt, ref.obj_num,
			ref.gen_num);
	}
	if (!hashed) {
		return make_crypto_error(
			ErrorCode::InternalError,
			DiagnosticId::InternalError,
			"CNG MD5 per-object key derivation failed",
			ref.obj_num,
			ref.gen_num);
	}
	return std::span<const uint8_t>(digest.data(), std::min<size_t>(file_key_.size() + 5u, 16u));
}

PdfResult<SecurityHandler::StreamCrypt> SecurityHandler::stream_crypt(
	const PdfDict& dict,
	std::optional<std::string_view> type,
	IndirectRef ref,
	const IndirectObjectResolver* resolver,
	bool strict) const
{
	CryptFilterMethod method = params_.stream_method;
	if (type.has_value() && *type == "EmbeddedFile" && !params_.eff_f.empty()) {
		method = params_.embedded_file_method;
	}
	// A value as it reads, an indirect one resolved one level through the resolver and never written back. When
	// encrypting (`strict`) every parameter must be readable: a reference that does not resolve, a reference with no
	// resolver to read it, and a value of the wrong kind are refused, never read as absent, because absent means
	// Identity or the default filter and would choose a weaker filter than the file names (fail closed). Decryption
	// passes no resolver; its references are already written in, and a value it cannot read stays absent as before.
	const auto read = [&](const PdfValue* v, auto usable) -> PdfResult<std::optional<PdfValue>> {
		const auto unreadable = [&]() -> PdfResult<std::optional<PdfValue>> {
			if (!strict) {
				return std::optional<PdfValue>{};
			}
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedObject,
				"A stream's crypt filter parameters cannot be read, so its filter cannot be chosen",
				ref.obj_num,
				ref.gen_num);
		};
		if (v == nullptr || v->is_null()) {
			return std::optional<PdfValue>{};
		}
		if (v->is_ref()) {
			if (resolver == nullptr || !*resolver) {
				return unreadable();
			}
			RECTO_PDF_TRY(PdfValue target, (*resolver)(*v->as_ref()));
			if (target.is_null()) {
				return std::optional<PdfValue>{};
			}
			if (!usable(target)) {
				return unreadable();
			}
			return std::optional<PdfValue>(std::move(target));
		}
		if (!usable(*v)) {
			return unreadable();
		}
		return std::optional<PdfValue>(*v);
	};
	const auto name_or_names = [](const PdfValue& v) { return v.is_name() || v.is_array(); };
	const auto a_name = [](const PdfValue& v) { return v.is_name(); };
	const auto parms_or_list = [](const PdfValue& v) { return v.is_dict() || v.is_array(); };
	const auto parms = [](const PdfValue& v) { return v.is_dict(); };
	RECTO_PDF_TRY(const std::optional<PdfValue> filter, read(dict.get("Filter"), name_or_names));
	const bool single = filter.has_value() && filter->is_name();
	std::optional<PdfValue> first;
	if (single) {
		first = filter;
	} else if (filter.has_value() && filter->as_array() != nullptr && !filter->as_array()->empty()) {
		RECTO_PDF_TRY(std::optional<PdfValue> head, read(&(*filter->as_array())[0], a_name));
		first = std::move(head);
		// ISO 32000-1 7.4.10: a /Crypt filter comes first in a chain; one later on is a chain encryption cannot follow.
		if (strict) {
			const PdfArray& chain = *filter->as_array();
			for (size_t k = 1; k < chain.size(); ++k) {
				RECTO_PDF_TRY(const std::optional<PdfValue> later, read(&chain[k], a_name));
				if (later.has_value() && later->as_name() == std::optional<std::string_view>("Crypt")) {
					return make_crypto_error(
						ErrorCode::DamagedFormat,
						DiagnosticId::DamagedObject,
						"A /Crypt filter that is not first in its chain cannot be encrypted for",
						ref.obj_num,
						ref.gen_num);
				}
			}
		}
	}
	// ISO 32000-1 7.4.10: a chain that starts with `/Crypt` names its filter in `/DecodeParms` `/Name` (a dictionary
	// for a single filter, the first element of an array for a chain), `Identity` when absent.
	if (!first.has_value() || first->as_name() != std::optional<std::string_view>("Crypt")) {
		return StreamCrypt{method, false};
	}
	std::string cf_name = "Identity";
	RECTO_PDF_TRY(const std::optional<PdfValue> parms_value, read(dict.get("DecodeParms"), parms_or_list));
	// A single filter takes a dictionary (ISO 32000-1 Table 5); an array beside it is a shape encryption cannot read,
	// and reading it as absent would choose Identity.
	if (strict && single && parms_value.has_value() && !parms_value->is_dict()) {
		return make_crypto_error(
			ErrorCode::DamagedFormat,
			DiagnosticId::DamagedObject,
			"A single /Crypt filter's /DecodeParms is not a dictionary, so its filter cannot be chosen",
			ref.obj_num,
			ref.gen_num);
	}
	std::optional<PdfValue> parms0;
	if (parms_value.has_value() && parms_value->is_dict()) {
		parms0 = parms_value;
	} else if (!single && parms_value.has_value() && parms_value->as_array() != nullptr && !parms_value->as_array()->empty()) {
		RECTO_PDF_TRY(std::optional<PdfValue> head, read(&(*parms_value->as_array())[0], parms));
		parms0 = std::move(head);
	}
	if (parms0.has_value() && parms0->is_dict()) {
		RECTO_PDF_TRY(const std::optional<PdfValue> name, read(parms0->as_dict()->get("Name"), a_name));
		if (name.has_value() && name->as_name().has_value()) {
			cf_name = std::string(*name->as_name());
		}
	}
	const auto it = params_.crypt_filters.find(cf_name);
	if (it == params_.crypt_filters.end()) {
		return make_crypto_error(
			ErrorCode::UnsupportedEncryption,
			DiagnosticId::UnsupportedEncryption,
			single ? "Unknown /Crypt filter /Name in stream /DecodeParms" : "Unknown /Crypt filter /Name in stream /DecodeParms array",
			ref.obj_num,
			ref.gen_num);
	}
	return StreamCrypt{it->second, true};
}

PdfResult<std::vector<uint8_t>> SecurityHandler::encrypt_bytes(
	std::span<const uint8_t> plaintext,
	IndirectRef ref,
	CryptFilterMethod method) const noexcept
{
	try {
		check_crypto_alloc();
		if (!authenticated_) {
			return make_crypto_error(
				ErrorCode::NeedsPassword,
				DiagnosticId::NeedsPassword,
				"Cannot encrypt PDF object before SecurityHandler is authenticated",
				ref.obj_num,
				ref.gen_num);
		}
		const bool injected = t_fail_after > 0 && ++t_encrypt_calls >= t_fail_after;
		if (injected && t_fail_kind == detail::ScopedEncryptionFailure::Kind::Allocation) {
			throw std::bad_alloc();
		}
		if (method == CryptFilterMethod::None) {
			return std::vector<uint8_t>(plaintext.begin(), plaintext.end());
		}
		std::array<uint8_t, 16> obj_digest{};
		std::span<const uint8_t> key;
		if (method == CryptFilterMethod::V2 || method == CryptFilterMethod::AESV2) {
			RECTO_PDF_TRY(const std::span<const uint8_t> obj_key, object_key(ref, method, obj_digest));
			key = obj_key;
		} else if (file_key_.size() == 32u) {
			key = file_key_; // AESV3 (ISO 32000-2 7.6.3.3): the file key itself
		} else {
			return make_crypto_error(
				ErrorCode::InternalError,
				DiagnosticId::InternalError,
				"AES-256 file encryption key is not 32 bytes",
				ref.obj_num,
				ref.gen_num);
		}
		if (method == CryptFilterMethod::V2) {
			std::vector<uint8_t> out(plaintext.begin(), plaintext.end());
			if (!cng_rc4(key, out)) {
				return make_crypto_error(
					ErrorCode::InternalError,
					DiagnosticId::InternalError,
					"CNG RC4 per-object encryption failed",
					ref.obj_num,
					ref.gen_num);
			}
			return out;
		}
		// AES-CBC behind a fresh IV, PKCS#7 padded: 1 to 16 bytes of padding, so an empty plaintext is one block.
		std::array<uint8_t, 16> iv{};
		const bool have_iv = !(injected && t_fail_kind == detail::ScopedEncryptionFailure::Kind::Randomness) &&
			(t_test_iv.has_value() ? (iv = *t_test_iv, true)
								   : BCRYPT_SUCCESS(BCryptGenRandom(nullptr, iv.data(), static_cast<ULONG>(iv.size()),
										 BCRYPT_USE_SYSTEM_PREFERRED_RNG)));
		if (!have_iv) {
			return make_crypto_error(
				ErrorCode::InternalError,
				DiagnosticId::InternalError,
				"CNG random IV generation failed",
				ref.obj_num,
				ref.gen_num);
		}
		// One buffer: the IV, then the plaintext and its padding, encrypted in place (BCryptEncrypt allows the input and
		// output to be the same buffer), so a payload costs its ciphertext and no padded copy.
		const size_t pad = 16u - (plaintext.size() % 16u);
		std::vector<uint8_t> out(16u + plaintext.size() + pad);
		std::memcpy(out.data(), iv.data(), iv.size());
		if (!plaintext.empty()) {
			std::memcpy(out.data() + 16u, plaintext.data(), plaintext.size());
		}
		std::memset(out.data() + 16u + plaintext.size(), static_cast<int>(pad), pad);
		const std::span<uint8_t> body = std::span<uint8_t>(out).subspan(16u);
		if (!cng_aes_cbc_raw(/*encrypt=*/true, key, iv, body, body)) {
			return make_crypto_error(
				ErrorCode::InternalError,
				DiagnosticId::InternalError,
				"CNG AES-CBC per-object encryption failed",
				ref.obj_num,
				ref.gen_num);
		}
		return out;
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while encrypting PDF object bytes",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while encrypting PDF object bytes",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	}
}

PdfResult<void> SecurityHandler::encrypt_value_recursive(
	PdfValue& value,
	IndirectRef ref,
	size_t depth,
	const IndirectObjectResolver* resolver) const
{
	if (depth > kMaxObjectCloneDepth) {
		return make_crypto_error(
			ErrorCode::RecursionLimitExceeded,
			DiagnosticId::RecursionLimitExceeded,
			"Object nesting depth exceeded while encrypting PDF object",
			ref.obj_num,
			ref.gen_num);
	}
	if (PdfString* str = value.as_string_mut()) {
		if (params_.string_method != CryptFilterMethod::None) {
			RECTO_PDF_TRY(std::vector<uint8_t> cipher, encrypt_bytes(str->bytes, ref, params_.string_method));
			str->bytes = std::move(cipher);
		}
		return {};
	}
	if (PdfArray* arr = value.as_array_mut()) {
		for (PdfValue& elem : *arr) {
			RECTO_PDF_RETURN_IF_ERROR(encrypt_value_recursive(elem, ref, depth + 1u, resolver));
		}
		return {};
	}
	if (PdfDict* dict = value.as_dict_mut()) {
		const bool is_sig_dict = is_signature_dict(*dict);
		for (size_t i = 0; i < dict->size(); ++i) {
			const PdfName& key = dict->entries()[i].first; // exact lookup, as decryption does
			if (is_sig_dict && key.view() == "Contents") {
				continue;
			}
			if (PdfValue* entry_val = dict->get_mut(key)) {
				RECTO_PDF_RETURN_IF_ERROR(encrypt_value_recursive(*entry_val, ref, depth + 1u, resolver));
			}
		}
		return {};
	}
	if (PdfStream* stm = value.as_stream_mut()) {
		// /Type as decryption reads it: direct, or one level through the resolver, never written back; one that does
		// not resolve is refused (it decides between /EFF and /StmF, and whether the stream is encrypted at all).
		std::optional<std::string_view> stm_type = stm->dict.get_name("Type");
		std::string resolved_type;
		if (const PdfValue* type_val = stm->dict.get("Type"); !stm_type.has_value() && type_val != nullptr && type_val->is_ref()) {
			if (resolver == nullptr || !*resolver) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedObject,
					"A stream's indirect /Type cannot be read without a resolver, so its filter cannot be chosen",
					ref.obj_num,
					ref.gen_num);
			}
			RECTO_PDF_TRY(const PdfValue target, (*resolver)(*type_val->as_ref()));
			if (const auto name = target.as_name()) {
				resolved_type.assign(name->begin(), name->end());
				stm_type = resolved_type;
			} else if (!target.is_null()) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedObject,
					"A stream's /Type is not a name, so its filter cannot be chosen",
					ref.obj_num,
					ref.gen_num);
			}
		} else if (type_val != nullptr && !stm_type.has_value() && !type_val->is_null()) {
			// A direct /Type that is not a name decides between /EFF and /StmF as well (fail closed).
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedObject,
				"A stream's /Type is not a name, so its filter cannot be chosen",
				ref.obj_num,
				ref.gen_num);
		}
		// ISO 32000-1 7.5.8.1: a cross-reference stream is never encrypted.
		if (stm_type.has_value() && *stm_type == "XRef") {
			return {};
		}
		for (size_t i = 0; i < stm->dict.size(); ++i) {
			const PdfName& key = stm->dict.entries()[i].first;
			if (PdfValue* entry_val = stm->dict.get_mut(key)) {
				RECTO_PDF_RETURN_IF_ERROR(encrypt_value_recursive(*entry_val, ref, depth + 1u, resolver));
			}
		}
		// ISO 32000-1 7.6.3.2: metadata streams stay readable when /EncryptMetadata is false.
		if (!params_.encrypt_metadata && stm_type.has_value() && *stm_type == "Metadata") {
			return {};
		}
		RECTO_PDF_TRY(const StreamCrypt choice, stream_crypt(stm->dict, stm_type, ref, resolver, /*strict=*/true));
		if (choice.method != CryptFilterMethod::None) {
			RECTO_PDF_TRY(std::vector<uint8_t> cipher, encrypt_bytes(stm->raw_bytes, ref, choice.method));
			stm->raw_bytes = std::move(cipher);
			stm->raw_length = stm->raw_bytes.size();
		}
		return {};
	}
	return {};
}

PdfResult<void> SecurityHandler::encrypt_object_values(
	PdfValue& value,
	IndirectRef ref,
	const IndirectObjectResolver* resolver) const noexcept
{
	try {
		check_crypto_alloc();
		if (!authenticated_) {
			return make_crypto_error(
				ErrorCode::NeedsPassword,
				DiagnosticId::NeedsPassword,
				"Cannot encrypt PDF object before SecurityHandler is authenticated",
				ref.obj_num,
				ref.gen_num);
		}
		// ISO 32000-1 7.6.2: the /Encrypt dictionary itself is never encrypted.
		if (encrypt_ref_.has_value() && *encrypt_ref_ == ref) {
			return {};
		}
		// All or nothing: the copy is encrypted, and replaces the value only when every part succeeded.
		RECTO_PDF_TRY(PdfValue copy, value.deep_clone());
		RECTO_PDF_RETURN_IF_ERROR(encrypt_value_recursive(copy, ref, 0u, resolver));
		value = std::move(copy);
		return {};
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while encrypting PDF object",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while encrypting PDF object",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	}
}

PdfResult<void> SecurityHandler::decrypt_value_recursive(
	PdfValue& value,
	IndirectRef ref,
	size_t depth,
	const IndirectObjectResolver* resolver) const
{
	if (depth > kMaxObjectCloneDepth) {
		return make_crypto_error(
			ErrorCode::RecursionLimitExceeded,
			DiagnosticId::RecursionLimitExceeded,
			"Object nesting depth exceeded while decrypting PDF object",
			ref.obj_num,
			ref.gen_num);
	}

	if (PdfString* str = value.as_string_mut()) {
		if (params_.string_method != CryptFilterMethod::None && !str->bytes.empty()) {
			RECTO_PDF_TRY(
				std::vector<uint8_t> plain,
				decrypt_bytes(str->bytes, ref, params_.string_method));
			str->bytes = std::move(plain);
		}
		return {};
	}

	if (PdfArray* arr = value.as_array_mut()) {
		for (PdfValue& elem : *arr) {
			RECTO_PDF_RETURN_IF_ERROR(decrypt_value_recursive(elem, ref, depth + 1u, resolver));
		}
		return {};
	}

	if (PdfDict* dict = value.as_dict_mut()) {
		// Check whether this dictionary is a Digital Signature dictionary (`/Type /Sig`,
		// `/Type /DocTimeStamp`, or contains `/FT /Sig` or `/ByteRange` + `/Filter` + `/Contents`).
		// Per ISO 32000-1 section 7.6.2, the `/Contents` hex string of a signature
		// dictionary is never encrypted.
		const bool is_sig_dict = is_signature_dict(*dict);

		for (size_t i = 0; i < dict->size(); ++i) {
			// The entry's own PdfName, looked up exactly: the string_view overload strips a leading '/', so a key
			// whose decoded name starts with one (`/#2FA`) would select a different entry (`/A`).
			const PdfName& key = dict->entries()[i].first;
			if (is_sig_dict && key.view() == "Contents") {
				continue;
			}
			PdfValue* entry_val = dict->get_mut(key);
			if (entry_val != nullptr) {
				RECTO_PDF_RETURN_IF_ERROR(decrypt_value_recursive(*entry_val, ref, depth + 1u, resolver));
			}
		}
		return {};
	}

	if (PdfStream* stm = value.as_stream_mut()) {
		// /Type resolves one level when it is a reference (ISO 32000-1 7.3.10), so an indirect /XRef, /Metadata or
		// /EmbeddedFile type gets the same treatment as a direct one; a reference that does not resolve to a name
		// is no type.
		std::optional<std::string_view> stm_type = stm->dict.get_name("Type");
		std::string resolved_type;
		if (!stm_type.has_value() && resolver != nullptr && *resolver) {
			if (const PdfValue* type_val = stm->dict.get("Type"); type_val != nullptr && type_val->is_ref()) {
				if (auto target = (*resolver)(*type_val->as_ref()); target.has_value()) {
					if (const auto name = target->as_name()) {
						resolved_type.assign(name->begin(), name->end());
						stm_type = resolved_type;
					}
				} else if (target.error().code == ErrorCode::OutOfMemory) {
					return target.error();
				}
			}
		}
		// ISO 32000-1 section 7.5.8.1: Cross-reference streams (`/Type /XRef`) are never encrypted.
		if (stm_type.has_value() && *stm_type == "XRef") {
			return {};
		}

		// Decrypt strings inside the stream dictionary first.
		for (size_t i = 0; i < stm->dict.size(); ++i) {
			const PdfName& key = stm->dict.entries()[i].first; // exact lookup, as for dictionaries above
			PdfValue* entry_val = stm->dict.get_mut(key);
			if (entry_val != nullptr) {
				RECTO_PDF_RETURN_IF_ERROR(decrypt_value_recursive(*entry_val, ref, depth + 1u, resolver));
			}
		}

		// ISO 32000-1 section 7.6.3.2 / 7.6.5: `/Type /Metadata` streams are not encrypted
		// when `/EncryptMetadata` is false.
		if (!params_.encrypt_metadata && stm_type.has_value() && *stm_type == "Metadata") {
			return {};
		}

		// An indirect /Filter, or its elements, is written into the dictionary resolved (one level), and so is
		// /DecodeParms with its first element and /Name when the chain starts with /Crypt, so the crypt filter is
		// chosen from what the references name exactly as for direct values (ISO 32000-1 section 7.3.10).
		if (resolver != nullptr && *resolver) {
			++inline_depth_;
			struct InliningScope {
				const SecurityHandler& handler;
				~InliningScope()
				{
					if (--handler.inline_depth_ == 0u) {
						handler.inline_memo_.clear();
					}
				}
			} inlining_scope{*this};
			// One resolution per reference: a reference being resolved (a cycle) or naming a kind no slot uses reads
			// as nothing, and a usable value is copied out of the memo, so the memo is never changed through a slot.
			const auto resolve_once = [&](IndirectRef target_ref) -> PdfResult<std::optional<PdfValue>> {
				const uint64_t key = (static_cast<uint64_t>(target_ref.obj_num) << 16u) | target_ref.gen_num;
				if (const auto known = inline_memo_.find(key); known != inline_memo_.end()) {
					if (!known->second.has_value()) {
						return std::optional<PdfValue>{};
					}
					RECTO_PDF_TRY_REF(copy, known->second->deep_clone());
					return std::optional<PdfValue>(std::move(copy));
				}
				inline_memo_.emplace(key, std::nullopt);
				RECTO_PDF_TRY_REF(target, (*resolver)(target_ref));
				if (!target.is_name() && !target.is_dict() && !target.is_array()) {
					return std::optional<PdfValue>{};
				}
				RECTO_PDF_TRY_REF(copy, target.deep_clone());
				inline_memo_[key] = std::move(copy);
				return std::optional<PdfValue>(std::move(target));
			};
			// A resolved value is written in only when it has the kind the slot can use (a name for /Filter and /Name,
			// a dictionary or array for /DecodeParms); anything else, a stream say, stays the reference it was, so a
			// chain of references to streams is never copied into the dictionary (each copy carrying its own).
			enum class SlotKind { Name, Parameters };
			const auto inline_ref = [&](PdfValue& slot, SlotKind kind) -> PdfResult<void> {
				if (const auto target_ref = slot.as_ref()) {
					RECTO_PDF_TRY_REF(target, resolve_once(*target_ref));
					const bool usable = target.has_value() &&
						(kind == SlotKind::Name ? target->is_name() : (target->is_dict() || target->is_array()));
					if (usable) {
						slot = std::move(*target);
					}
				}
				return {};
			};
			const auto inline_entry = [&](PdfDict& dict, std::string_view key, SlotKind kind) -> PdfResult<void> {
				if (PdfValue* slot = dict.get_mut(PdfName::from_decoded(key))) {
					// The whole entry may be an array of names or of dictionaries; its elements take the entry's kind.
					if (slot->is_ref()) {
						RECTO_PDF_TRY_REF(target, resolve_once(*slot->as_ref()));
						const bool usable = target.has_value() &&
							(target->is_array() || (kind == SlotKind::Name ? target->is_name() : target->is_dict()));
						if (usable) {
							*slot = std::move(*target);
						}
					}
					if (PdfArray* arr = slot->as_array_mut(); arr != nullptr && arr->size() <= kMaxFilterChainDepth) {
						for (PdfValue& elem : *arr) {
							RECTO_PDF_RETURN_IF_ERROR(inline_ref(elem, kind));
						}
					}
				}
				return {};
			};
			RECTO_PDF_RETURN_IF_ERROR(inline_entry(stm->dict, "Filter", SlotKind::Name));
			const PdfValue* filter_now = stm->dict.get("Filter");
			const bool starts_with_crypt = filter_now != nullptr &&
				((filter_now->as_name() == std::optional<std::string_view>("Crypt")) ||
				 (filter_now->as_array() != nullptr && !filter_now->as_array()->empty() &&
				  (*filter_now->as_array())[0].as_name() == std::optional<std::string_view>("Crypt")));
			if (starts_with_crypt) {
				RECTO_PDF_RETURN_IF_ERROR(inline_entry(stm->dict, "DecodeParms", SlotKind::Parameters));
				PdfValue* dp = stm->dict.get_mut(PdfName::from_decoded("DecodeParms"));
				if (dp != nullptr && dp->as_array_mut() != nullptr && !dp->as_array_mut()->empty()) {
					dp = &(*dp->as_array_mut())[0];
				}
				if (dp != nullptr && dp->as_dict_mut() != nullptr) {
					RECTO_PDF_RETURN_IF_ERROR(inline_entry(*dp->as_dict_mut(), "Name", SlotKind::Name));
				}
			}
		}

		// The method as encryption chooses it (`stream_crypt`); the references above are already written in.
		RECTO_PDF_TRY(const StreamCrypt choice, stream_crypt(stm->dict, stm_type, ref, nullptr, /*strict=*/false));
		const CryptFilterMethod eff_method = choice.method;
		const bool strip_leading_crypt_filter = choice.leading_crypt;

		if (eff_method != CryptFilterMethod::None && !stm->raw_bytes.empty()) {
			RECTO_PDF_TRY(
				std::vector<uint8_t> plain,
				decrypt_bytes(stm->raw_bytes, ref, eff_method));
			stm->raw_bytes = std::move(plain);
			stm->raw_length = stm->raw_bytes.size();
		}

		if (strip_leading_crypt_filter) {
			if (stm->dict.get_name("Filter").has_value()) {
				stm->dict.erase("Filter");
				stm->dict.erase("DecodeParms");
			} else if (PdfArray* f_arr = stm->dict.get_array_mut("Filter")) {
				f_arr->erase(f_arr->begin());
				if (PdfArray* dp_arr = stm->dict.get_array_mut("DecodeParms")) {
					if (!dp_arr->empty()) {
						dp_arr->erase(dp_arr->begin());
					}
				}
			}
		}

		return {};
	}

	return {};
}

PdfResult<void> SecurityHandler::decrypt_object_values(
	PdfValue& value,
	IndirectRef ref,
	bool is_inside_obj_stm,
	const IndirectObjectResolver* resolver) const noexcept
{
	try {
		check_crypto_alloc();
		if (!authenticated_) {
			return make_crypto_error(
				ErrorCode::NeedsPassword,
				DiagnosticId::NeedsPassword,
				"Cannot decrypt PDF object before SecurityHandler is authenticated",
				ref.obj_num,
				ref.gen_num);
		}
		// Exemptions (ISO 32000-1 section 7.6.2):
		// 1. The `/Encrypt` dictionary itself is never decrypted.
		// 2. Objects stored inside an `/ObjStm` are never individually decrypted
		//    (the enclosing `/ObjStm` stream was already decrypted as a whole).
		if (is_inside_obj_stm ||
			(encrypt_ref_.has_value() && *encrypt_ref_ == ref)) {
			return {};
		}
		return decrypt_value_recursive(value, ref, 0u, resolver);
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while decrypting PDF object values",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while decrypting PDF object values",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	}
}

PdfResult<PdfValue> SecurityHandler::resolve_and_decrypt_object(
	const XrefTable& xref,
	std::span<const uint8_t> file_bytes,
	IndirectRef ref) noexcept
{
	try {
		check_crypto_alloc();
		if (!authenticated_) {
			return make_crypto_error(
				ErrorCode::NeedsPassword,
				DiagnosticId::NeedsPassword,
				"Cannot resolve and decrypt PDF object before SecurityHandler is authenticated",
				ref.obj_num,
				ref.gen_num);
		}
		std::vector<IndirectRef> visited_refs;
		visited_refs.reserve(kMaxIndirectRefDepth);
		return resolve_and_decrypt_with_visited(xref, file_bytes, ref, visited_refs);
	} catch (const std::bad_alloc&) {
		return make_pdf_error(
			ErrorCode::OutOfMemory,
			"Out of memory while resolving and decrypting indirect object",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	} catch (...) {
		return make_pdf_error(
			ErrorCode::InternalError,
			"Unexpected exception while resolving and decrypting indirect object",
			std::nullopt,
			ref.obj_num,
			ref.gen_num);
	}
}

PdfResult<PdfValue> SecurityHandler::resolve_and_decrypt_with_visited(
	const XrefTable& xref,
	std::span<const uint8_t> file_bytes,
	IndirectRef ref,
	std::vector<IndirectRef>& visited_refs)
{
	struct VisitedScopeGuard {
		std::vector<IndirectRef>& vec;
		size_t saved_size;
		~VisitedScopeGuard() noexcept
		{
			vec.resize(saved_size);
		}
	} guard{visited_refs, visited_refs.size()};

	IndirectRef current = ref;
	while (true) {
		if (std::find(visited_refs.begin(), visited_refs.end(), current) != visited_refs.end()) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedObject,
				"Cyclic indirect object reference chain detected",
				current.obj_num,
				current.gen_num);
		}
		if (visited_refs.size() >= kMaxIndirectRefDepth) {
			return make_crypto_error(
				ErrorCode::DamagedFormat,
				DiagnosticId::DamagedObject,
				"Indirect object reference chain exceeds maximum depth of 32",
				current.obj_num,
				current.gen_num);
		}
		visited_refs.push_back(current);

		const uint64_t cache_key = pack_obj_key(current);
		if (const auto c_it = decrypted_cache_.find(cache_key); c_it != decrypted_cache_.end()) {
			return c_it->second.deep_clone();
		}

		const XrefEntry* entry = xref.find(current.obj_num);
		if (entry == nullptr || entry->is_free()) {
			return PdfValue(PdfNull{});
		}

		if (entry->is_compressed()) {
			if (current.gen_num != 0u) {
				return PdfValue(PdfNull{});
			}
			const uint32_t stm_obj_num = entry->obj_stm_num;
			const uint32_t stm_index = entry->obj_stm_index;
			const IndirectRef stm_ref{stm_obj_num, 0u};
			if (std::find(visited_refs.begin(), visited_refs.end(), stm_ref) != visited_refs.end()) {
				return make_crypto_error(
					ErrorCode::DamagedFormat,
					DiagnosticId::DamagedObject,
					"Cyclic /Type /ObjStm reference detected",
					current.obj_num,
					current.gen_num);
			}

			const CachedObjStream* cached_stm = decrypted_obj_stm_cache_.find(stm_obj_num);
			CachedObjStream uncached; // holds a container too large for the cache, for this one read
			if (cached_stm == nullptr) {
				const XrefEntry* stm_entry = xref.find(stm_obj_num);
				if (stm_entry == nullptr || !stm_entry->is_uncompressed() || stm_entry->generation != 0u) {
					return make_crypto_error(
						ErrorCode::DamagedFormat,
						DiagnosticId::DamagedObject,
						"Target /Type /ObjStm object is missing, free, or nested",
						stm_obj_num,
						0u);
				}
				const uint64_t stm_cache_key = pack_obj_key(stm_ref);
				auto stm_obj_cache_it = decrypted_cache_.find(stm_cache_key);
				if (stm_obj_cache_it == decrypted_cache_.end()) {
					RECTO_PDF_TRY(
						IndirectObject raw_stm_obj,
						xref.read_indirect_object(file_bytes, stm_ref));
					const IndirectObjectResolver stm_filter_resolver = [&](IndirectRef r) -> PdfResult<PdfValue> {
						std::vector<IndirectRef> hop_visited = visited_refs;
						hop_visited.push_back(stm_ref);
						return resolve_and_decrypt_with_visited(xref, file_bytes, r, hop_visited);
					};
					RECTO_PDF_RETURN_IF_ERROR(decrypt_object_values(
						raw_stm_obj.value, stm_ref, /*is_inside_obj_stm=*/false, &stm_filter_resolver));
					stm_obj_cache_it = decrypted_cache_.emplace(stm_cache_key, std::move(raw_stm_obj.value)).first;
				}
				const PdfStream* obj_stm = stm_obj_cache_it->second.as_stream();
				// Indirect /Type, /Filter, /DecodeParms, /N and /First resolve (decrypted) with this container already
				// visited, so a parameter pointing back into it fails as a cycle. obj_stm points into a node of
				// decrypted_cache_, which a nested resolution may grow without moving it.
				const IndirectObjectResolver parms_resolver = [&](IndirectRef parm_ref) -> PdfResult<PdfValue> {
					std::vector<IndirectRef> hop_visited = visited_refs;
					hop_visited.push_back(stm_ref);
					return resolve_and_decrypt_with_visited(xref, file_bytes, parm_ref, hop_visited);
				};
				bool is_objstm = false;
				if (obj_stm != nullptr) {
					RECTO_PDF_TRY(const bool type_ok, is_object_stream(obj_stm->dict, &parms_resolver));
					is_objstm = type_ok;
				}
				if (!is_objstm) {
					return make_crypto_error(
						ErrorCode::DamagedFormat,
						DiagnosticId::DamagedObject,
						"Compressed object target is not a /Type /ObjStm stream",
						stm_obj_num,
						0u);
				}
				RECTO_PDF_TRY(
					std::vector<uint8_t> decoded_stm,
					decode_stream(*obj_stm, kMaxDecodedStreamBytes, &parms_resolver));
				RECTO_PDF_TRY_REF(
					cached,
					parse_object_stream(obj_stm->dict, std::move(decoded_stm), stm_obj_num, &parms_resolver));
				cached_stm = &decrypted_obj_stm_cache_.insert(stm_obj_num, std::move(cached), uncached);
			}

			RECTO_PDF_TRY_REF(
				inner_val,
				extract_object_stream_member(*cached_stm, stm_index, current));
			// Inner objects of an `/ObjStm` are NOT decrypted again (`is_inside_obj_stm = true`).
			RECTO_PDF_RETURN_IF_ERROR(
				decrypt_object_values(inner_val, current, /*is_inside_obj_stm=*/true));
			// Not kept in decrypted_cache_: a member can expand far past its share of the file, and it is re-read
			// from the bounded decoded container (decrypted_obj_stm_cache_) instead.
			return std::move(inner_val);
		}

		// Uncompressed indirect object:
		RECTO_PDF_TRY(
			IndirectObject raw_obj,
			xref.read_indirect_object(file_bytes, current));
		if (const auto next_ref = raw_obj.value.as_ref()) {
			current = *next_ref;
			continue;
		}
		const IndirectObjectResolver filter_resolver = [&](IndirectRef r) -> PdfResult<PdfValue> {
			std::vector<IndirectRef> hop_visited = visited_refs;
			hop_visited.push_back(current);
			return resolve_and_decrypt_with_visited(xref, file_bytes, r, hop_visited);
		};
		RECTO_PDF_RETURN_IF_ERROR(
			decrypt_object_values(raw_obj.value, current, /*is_inside_obj_stm=*/false, &filter_resolver));
		RECTO_PDF_TRY(PdfValue cloned, raw_obj.value.deep_clone());
		decrypted_cache_.emplace(cache_key, std::move(cloned));
		return std::move(raw_obj.value);
	}
}

} // namespace recto::pdf
