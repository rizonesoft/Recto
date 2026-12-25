// Unit tests for PDF stream filters: FlateDecode, LZWDecode, TIFF Predictor 2
// and PNG Predictors 10..15, ASCIIHexDecode, ASCII85Decode, RunLengthDecode,
// CCITTFaxDecode (Group 3 1D/2D and Group 4 2D), JBIG2Decode, WIC DCTDecode and
// JPXDecode, chained filter execution, and the 256 MB decompression cap
// (D01 T01 sections 7 and 8).
#include "recto_pdf.h"
#include "document.h"
#include "interpreter.h"
#include "cancel_test_support.h"
#include "test_support.h"

#ifndef NOMINMAX
#define NOMINMAX // std::min and std::max, not the Windows macros
#endif
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <atomic>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <latch>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace recto::pdf {
namespace {

constexpr std::string_view kKnownFilterPlaintext =
	"Recto fuzz_filters deterministic plaintext vector 0123456789ABCD";

[[nodiscard]] std::span<const uint8_t> as_bytes(std::string_view sv) noexcept
{
	return {
		reinterpret_cast<const uint8_t*>(sv.data()),
		sv.size()};
}

[[nodiscard]] std::string_view as_string_view(std::span<const uint8_t> bytes) noexcept
{
	return {
		reinterpret_cast<const char*>(bytes.data()),
		bytes.size()};
}

// Helper to pack variable-width MSB-first LZW codes into a byte vector.
[[nodiscard]] std::vector<uint8_t> pack_lzw_codes(
	std::span<const std::pair<uint32_t, uint32_t>> code_and_bits)
{
	std::vector<uint8_t> out;
	uint64_t bit_buf = 0;
	uint32_t bit_cnt = 0;
	for (const auto& [code, bits] : code_and_bits) {
		bit_buf = (bit_buf << bits) | (code & ((1ULL << bits) - 1ULL));
		bit_cnt += bits;
		while (bit_cnt >= 8u) {
			bit_cnt -= 8u;
			out.push_back(static_cast<uint8_t>((bit_buf >> bit_cnt) & 0xFFu));
		}
	}
	if (bit_cnt > 0u) {
		out.push_back(static_cast<uint8_t>((bit_buf << (8u - bit_cnt)) & 0xFFu));
	}
	return out;
}

// A zlib stream whose Adler-32 trailer is missing or cut short keeps its data but records DamagedStream; a present
// trailer must match (RFC 1950 section 2.3).
TEST(PdfFilters, FlateTrailerDamageIsRecorded)
{
	const std::vector<uint8_t> body = {0x78u, 0x9Cu, 0x73u, 0x04u, 0x00u}; // "A", fixed Huffman
	for (size_t trailer_bytes = 0; trailer_bytes <= 4; ++trailer_bytes) {
		std::vector<uint8_t> input = body;
		const std::array<uint8_t, 4> adler = {0x00u, 0x42u, 0x00u, 0x42u}; // Adler-32 of "A"
		input.insert(input.end(), adler.begin(), adler.begin() + static_cast<std::ptrdiff_t>(trailer_bytes));
		const uint64_t before = diagnostics_total_recorded();
		auto res = decode_flate(input);
		RECTO_ASSERT_OK(res);
		EXPECT_EQ(*res, std::vector<uint8_t>{'A'});
		if (trailer_bytes < 4) {
			ASSERT_EQ(diagnostics_total_recorded(), before + 1) << trailer_bytes;
			EXPECT_EQ(diagnostics_tail(1).back().diagnostic_id, DiagnosticId::DamagedStream);
		} else {
			EXPECT_EQ(diagnostics_total_recorded(), before);
		}
	}
	std::vector<uint8_t> wrong = body;
	wrong.insert(wrong.end(), {0x00u, 0x42u, 0x00u, 0x43u});
	RECTO_EXPECT_ERR(decode_flate(wrong), ErrorCode::DamagedFormat);

	// A damaged header (in either byte) is recovered by skipping it, and the body's trailer is still checked.
	for (const uint8_t bad_header_byte : {uint8_t{0}, uint8_t{1}}) {
		std::vector<uint8_t> damaged = {0x78u, 0x9Cu, 0x73u, 0x04u, 0x00u, 0x00u, 0x42u, 0x00u, 0x42u};
		damaged[bad_header_byte] = bad_header_byte == 0 ? 0x79u : 0x00u;
		const uint64_t before = diagnostics_total_recorded();
		auto recovered = decode_flate(damaged);
		RECTO_ASSERT_OK(recovered);
		EXPECT_EQ(*recovered, std::vector<uint8_t>{'A'});
		EXPECT_GE(diagnostics_total_recorded(), before + 1); // the recovered header is recorded damage
	}
	// Bytes that also read as raw deflate from byte 0 ("7B 9C" happens to parse): the body behind the header has a
	// matching Adler-32, which outranks the raw reading, so "A" is recovered.
	std::vector<uint8_t> ambiguous = {0x7Bu, 0x9Cu, 0x73u, 0x04u, 0x00u, 0x00u, 0x42u, 0x00u, 0x42u};
	auto ambiguous_res = decode_flate(ambiguous);
	RECTO_ASSERT_OK(ambiguous_res);
	EXPECT_EQ(*ambiguous_res, std::vector<uint8_t>{'A'});
	// With that trailer wrong the zlib reading is unverified, so the valid raw reading from byte 0 stands.
	ambiguous.back() = 0x43u;
	auto raw_reading = decode_flate(ambiguous);
	RECTO_ASSERT_OK(raw_reading);
	EXPECT_EQ(*raw_reading, (std::vector<uint8_t>{0xE3u, 0x6Cu, 0xC4u}));
	// A valid raw stored block whose bytes from offset 2 also inflate (to nothing, with "FC 41 41 41" behind):
	// those four bytes are no Adler-32 of that body, so the raw reading stands.
	std::vector<uint8_t> stored = {0x01u, 0xFFu, 0x03u, 0x00u, 0xFCu};
	stored.insert(stored.end(), 1023, 0x41u);
	auto stored_res = decode_flate(stored);
	RECTO_ASSERT_OK(stored_res);
	EXPECT_EQ(*stored_res, std::vector<uint8_t>(1023, 0x41u));
	// The attempt after the header hitting the caller's ceiling (a 65,530-byte stored block from offset 2) does not
	// stop the valid five-byte raw reading from byte 0.
	const std::vector<uint8_t> small_raw = {0x01u, 0x05u, 0x00u, 0xFAu, 0xFFu, 0x05u, 0x00u, 0x41u, 0x41u, 0x41u};
	auto small_res = decode_flate(small_raw, nullptr, 1024);
	RECTO_ASSERT_OK(small_res);
	EXPECT_EQ(*small_res, (std::vector<uint8_t>{0x05u, 0x00u, 0x41u, 0x41u, 0x41u}));
	// "B" (Adler-32 00430043) behind a damaged header and a trailer that names "A": refused, not recovered.
	const std::vector<uint8_t> mismatched = {0x78u, 0x00u, 0x73u, 0x02u, 0x00u, 0x00u, 0x42u, 0x00u, 0x42u};
	RECTO_EXPECT_ERR(decode_flate(mismatched), ErrorCode::DamagedFormat);
}

// /Filter, /DecodeParms and their array elements may be indirect references, resolved through the caller's resolver.
TEST(PdfFilters, IndirectFilterAndDecodeParmsResolve)
{
	const std::vector<uint8_t> raw = {0x78u, 0x9Cu, 0x73u, 0x04u, 0x00u, 0x00u, 0x42u, 0x00u, 0x42u};
	PdfDict parms;
	parms.set(PdfName::from_decoded("Predictor"), PdfValue(int64_t{1}));
	const IndirectObjectResolver resolver = [&](IndirectRef ref) -> PdfResult<PdfValue> {
		switch (ref.obj_num) {
		case 10u:
			return PdfValue(parms);
		case 11u:
			return PdfValue(PdfName::from_decoded("FlateDecode"));
		default:
			return PdfError{ErrorCode::DamagedFormat, "missing object"};
		}
	};
	const auto make = [](PdfValue filter, PdfValue decode_parms) {
		PdfDict d;
		d.set(PdfName::from_decoded("Filter"), std::move(filter));
		d.set(PdfName::from_decoded("DecodeParms"), std::move(decode_parms));
		return d;
	};
	const PdfDict cases[] = {
		make(PdfValue(PdfName::from_decoded("FlateDecode")), PdfValue(IndirectRef{10u, 0u})),
		make(PdfValue(IndirectRef{11u, 0u}), PdfValue(IndirectRef{10u, 0u})),
		make(PdfValue(PdfArray{PdfValue(IndirectRef{11u, 0u})}), PdfValue(PdfArray{PdfValue(IndirectRef{10u, 0u})})),
	};
	for (const PdfDict& dict : cases) {
		auto dec = decode_stream(raw, dict, kMaxDecodedStreamBytes, &resolver);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(*dec, std::vector<uint8_t>{'A'});
		RECTO_EXPECT_ERR(decode_stream(raw, dict), ErrorCode::DamagedFormat); // no resolver: refused as before
	}
	const PdfDict missing = make(PdfValue(PdfName::from_decoded("FlateDecode")), PdfValue(IndirectRef{99u, 0u}));
	RECTO_EXPECT_ERR(decode_stream(raw, missing, kMaxDecodedStreamBytes, &resolver), ErrorCode::DamagedFormat);
}

// Filter parameters read through the shared resolver (D01 T02 section 48): the same bytes and the same refusals as
// through the copying resolver, and no copy.
TEST(PdfFilters, SharedResolverParms)
{
	auto packed = flate_compress(std::vector<uint8_t>{'A', 'B', 'C'});
	ASSERT_TRUE(packed.has_value());
	const std::span<const uint8_t> raw(*packed);
	const auto object = [](uint32_t number) -> PdfResult<PdfValue> {
		PdfDict predictor;
		predictor.set(PdfName::from_decoded("Predictor"), PdfValue(IndirectRef{12u, 0u}));
		switch (number) {
		case 10u:
			return PdfValue(std::move(predictor));
		case 11u:
			return PdfValue(PdfName::from_decoded("FlateDecode"));
		case 12u:
			return PdfValue(int64_t{1});
		case 13u:
			return PdfValue(int64_t{7}); // not a dictionary, so bad /DecodeParms
		case 14u:
			return PdfValue{};
		default:
			return PdfError{ErrorCode::DamagedFormat, "missing object"};
		}
	};
	size_t copies = 0;
	const IndirectObjectResolver copying = [&](IndirectRef r) {
		++copies;
		return object(r.obj_num);
	};
	const SharedObjectResolver shared = [&](IndirectRef r) -> PdfResult<std::shared_ptr<const PdfValue>> {
		if (r.obj_num == 15u) {
			return std::shared_ptr<const PdfValue>{}; // a resolver may hand back nothing: read as null
		}
		RECTO_PDF_TRY(PdfValue value, object(r.obj_num));
		return std::make_shared<const PdfValue>(std::move(value));
	};
	const auto make = [](std::vector<std::pair<std::string_view, PdfValue>> entries) {
		PdfDict d;
		for (auto& [key, value] : entries) {
			d.set(PdfName::from_decoded(key), std::move(value));
		}
		return d;
	};
	const PdfValue flate(PdfName::from_decoded("FlateDecode"));
	const std::vector<PdfDict> good = {
		make({{"Filter", flate}, {"DecodeParms", PdfValue(IndirectRef{10u, 0u})}}),
		make({{"Filter", PdfValue(IndirectRef{11u, 0u})}, {"DecodeParms", PdfValue(IndirectRef{10u, 0u})}}),
		make({{"Filter", PdfValue(PdfArray{PdfValue(IndirectRef{11u, 0u})})}, {"DecodeParms", PdfValue(PdfArray{PdfValue(IndirectRef{10u, 0u})})}}),
		make({{"Filter", flate}, {"DecodeParms", PdfValue(IndirectRef{14u, 0u})}}),
		make({{"Filter", flate}, {"F", PdfValue(IndirectRef{14u, 0u})}, {"FFilter", PdfValue(IndirectRef{14u, 0u})}}),
	};
	for (const PdfDict& d : good) {
		copies = 0;
		auto by_share = decode_stream(raw, d, kMaxDecodedStreamBytes, nullptr, &shared);
		RECTO_ASSERT_OK(by_share);
		EXPECT_EQ(copies, 0u);
		auto by_both = decode_stream(raw, d, kMaxDecodedStreamBytes, &copying, &shared);
		RECTO_ASSERT_OK(by_both);
		EXPECT_EQ(copies, 0u) << "the copying resolver was called although a shared one was given";
		auto by_copy = decode_stream(raw, d, kMaxDecodedStreamBytes, &copying);
		RECTO_ASSERT_OK(by_copy);
		EXPECT_EQ(*by_share, *by_copy);
		EXPECT_EQ(*by_share, (std::vector<uint8_t>{'A', 'B', 'C'}));
	}
	const std::vector<PdfDict> refused = {
		make({{"Filter", flate}, {"DecodeParms", PdfValue(IndirectRef{99u, 0u})}}),
		make({{"Filter", PdfValue(IndirectRef{99u, 0u})}}),
		make({{"Filter", flate}, {"DecodeParms", PdfValue(PdfArray{PdfValue(IndirectRef{13u, 0u})})}}),
		make({{"Filter", flate}, {"FFilter", PdfValue(IndirectRef{11u, 0u})}}),
		make({{"Filter", flate}, {"FDecodeParms", PdfValue(IndirectRef{10u, 0u})}}),
	};
	// Nothing from the shared resolver reads as a null object, in each place it is read.
	for (const PdfDict& d : {
			 make({{"Filter", flate}, {"DecodeParms", PdfValue(IndirectRef{15u, 0u})}}),
			 make({{"Filter", flate}, {"DecodeParms", PdfValue(PdfArray{PdfValue(IndirectRef{15u, 0u})})}}),
			 make({{"Filter", flate}, {"FFilter", PdfValue(IndirectRef{15u, 0u})}}),
		 }) {
		auto nothing = decode_stream(raw, d, kMaxDecodedStreamBytes, nullptr, &shared);
		RECTO_ASSERT_OK(nothing);
		EXPECT_EQ(*nothing, (std::vector<uint8_t>{'A', 'B', 'C'}));
	}
	for (const PdfDict& d : refused) {
		const auto by_share = decode_stream(raw, d, kMaxDecodedStreamBytes, nullptr, &shared);
		const auto by_copy = decode_stream(raw, d, kMaxDecodedStreamBytes, &copying);
		ASSERT_FALSE(by_share.has_value());
		ASSERT_FALSE(by_copy.has_value());
		EXPECT_EQ(by_share.error().code, by_copy.error().code);
	}
}

// An incomplete Huffman code is valid only as a single one-bit code (RFC 1951 section 3.2.7, zlib inftrees.c):
// a lone two-bit literal/length or distance code is refused, as zlib refuses both vectors.
TEST(PdfFilters, LoneHuffmanCodeLongerThanOneBitIsRefused)
{
	std::vector<uint8_t> literal = {0x05u, 0x80u, 0x01u, 0x04u, 0x00u, 0x00u, 0x00u, 0x40u};
	literal.insert(literal.end(), 32, 0x00u);
	literal.push_back(0x02u);
	RECTO_EXPECT_ERR(decode_flate(literal), ErrorCode::DamagedFormat);
	const std::vector<uint8_t> distance = {0x05u, 0xC0u, 0x81u, 0x00u, 0x00u, 0x00u, 0x00u, 0x80u, 0x20u, 0x7Fu, 0xEBu, 0x06u};
	RECTO_EXPECT_ERR(decode_flate(distance), ErrorCode::DamagedFormat);
}

// An indirect /F, /FFilter or /FDecodeParms that resolves to null is an absent entry, as a direct null is.
TEST(PdfFilters, IndirectNullExternalEntriesAreAbsent)
{
	const std::vector<uint8_t> raw = {'4', '1', '>'};
	const IndirectObjectResolver to_null = [](IndirectRef) -> PdfResult<PdfValue> { return PdfValue(PdfNull{}); };
	for (const char* key : {"F", "FFilter", "FDecodeParms"}) {
		PdfDict dict;
		dict.set(PdfName::from_decoded("Filter"), PdfValue(PdfName::from_decoded("ASCIIHexDecode")));
		dict.set(PdfName::from_decoded(key), PdfValue(IndirectRef{10u, 0u}));
		auto dec = decode_stream(raw, dict, kMaxDecodedStreamBytes, &to_null);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(*dec, std::vector<uint8_t>{'A'}) << key;
		EXPECT_FALSE(decode_stream(raw, dict).has_value()) << key; // no resolver: a reference still counts
	}
}

// The values inside /DecodeParms may be indirect too, and a full eight-stage chain of references resolves.
TEST(PdfFilters, IndirectValuesAndFullChainsResolve)
{
	const std::vector<uint8_t> raw = {0x78u, 0x9Cu, 0x73u, 0x04u, 0x00u, 0x00u, 0x42u, 0x00u, 0x42u};
	const IndirectObjectResolver one = [](IndirectRef ref) -> PdfResult<PdfValue> {
		if (ref.obj_num == 10u) {
			return PdfValue(int64_t{1});
		}
		return PdfError{ErrorCode::DamagedFormat, "missing object"};
	};
	PdfDict parms;
	parms.set(PdfName::from_decoded("Predictor"), PdfValue(IndirectRef{10u, 0u}));
	PdfDict dict;
	dict.set(PdfName::from_decoded("Filter"), PdfValue(PdfName::from_decoded("FlateDecode")));
	dict.set(PdfName::from_decoded("DecodeParms"), PdfValue(parms));
	auto dec = decode_stream(raw, dict, kMaxDecodedStreamBytes, &one);
	RECTO_ASSERT_OK(dec);
	EXPECT_EQ(*dec, std::vector<uint8_t>{'A'});

	// Eight nested ASCIIHex encodings of "A", with /Filter and /DecodeParms each an indirect array of references.
	std::string encoded = "A";
	for (int i = 0; i < 8; ++i) {
		std::string next;
		static constexpr char kHex[] = "0123456789ABCDEF";
		for (const unsigned char c : encoded) {
			next += kHex[c >> 4u];
			next += kHex[c & 0x0Fu];
		}
		encoded = next + ">";
	}
	const std::vector<uint8_t> hex_raw(encoded.begin(), encoded.end());
	const IndirectObjectResolver chain = [](IndirectRef ref) -> PdfResult<PdfValue> {
		if (ref.obj_num == 10u || ref.obj_num == 11u) {
			PdfArray refs;
			for (uint32_t i = 0; i < 8u; ++i) {
				refs.push_back(PdfValue(IndirectRef{(ref.obj_num == 10u ? 20u : 30u) + i, 0u}));
			}
			return PdfValue(std::move(refs));
		}
		if (ref.obj_num >= 20u && ref.obj_num < 28u) {
			return PdfValue(PdfName::from_decoded("ASCIIHexDecode"));
		}
		if (ref.obj_num >= 30u && ref.obj_num < 38u) {
			return PdfValue(PdfDict{});
		}
		return PdfError{ErrorCode::DamagedFormat, "missing object"};
	};
	PdfDict chained;
	chained.set(PdfName::from_decoded("Filter"), PdfValue(IndirectRef{10u, 0u}));
	chained.set(PdfName::from_decoded("DecodeParms"), PdfValue(IndirectRef{11u, 0u}));
	auto chained_dec = decode_stream(hex_raw, chained, kMaxDecodedStreamBytes, &chain);
	RECTO_ASSERT_OK(chained_dec);
	EXPECT_EQ(*chained_dec, std::vector<uint8_t>{'A'});
}

// Resolving /Filter and /DecodeParms copies nothing a filter does not read: an 8 MiB string beside an indirect
// /Predictor, as a dictionary or as the element of a /DecodeParms array, is never copied under a 1 MiB ceiling, and a
// defined key of the wrong type is still refused.
TEST(PdfFilters, ParameterResolutionCopiesOnlyWhatFiltersRead)
{
	const std::vector<uint8_t> raw = {0x78u, 0x9Cu, 0x73u, 0x04u, 0x00u, 0x00u, 0x42u, 0x00u, 0x42u};
	const IndirectObjectResolver resolver = [](IndirectRef ref) -> PdfResult<PdfValue> {
		switch (ref.obj_num) {
		case 10u:
			return PdfValue(int64_t{1});
		case 11u:
			return PdfValue(PdfName::from_decoded("FlateDecode"));
		case 12u:
			return PdfValue(PdfArray{PdfValue(int64_t{12})});
		default:
			return PdfError{ErrorCode::DamagedFormat, "missing object"};
		}
	};
	PdfDict parms;
	parms.set(PdfName::from_decoded("Predictor"), PdfValue(IndirectRef{10u, 0u}));
	parms.set(PdfName::from_decoded("Unused"), PdfValue(PdfString(std::string(8u << 20u, 'x'))));
	PdfDict direct;
	direct.set(PdfName::from_decoded("Filter"), PdfValue(PdfName::from_decoded("FlateDecode")));
	direct.set(PdfName::from_decoded("DecodeParms"), PdfValue(parms));
	PdfDict in_array;
	in_array.set(PdfName::from_decoded("Filter"), PdfValue(PdfArray{PdfValue(IndirectRef{11u, 0u})}));
	in_array.set(PdfName::from_decoded("DecodeParms"), PdfValue(PdfArray{PdfValue(parms)}));
	for (const PdfDict* dict : {&direct, &in_array}) {
		const test::ScopedHeapMeter meter;
		auto dec = decode_stream(raw, *dict, 1u << 20u, &resolver);
		const size_t peak = meter.peak_bytes();
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(*dec, std::vector<uint8_t>{'A'});
		if (test::ScopedHeapMeter::available()) {
			EXPECT_LT(peak, size_t{1} << 20u);
		}
	}

	// An indirect array element is used where the resolver put it: an element resolving to a dictionary that holds 8
	// MiB costs that dictionary once, not again as a copied array.
	const IndirectObjectResolver big_element = [](IndirectRef ref) -> PdfResult<PdfValue> {
		if (ref.obj_num != 13u) {
			return PdfError{ErrorCode::DamagedFormat, "missing object"};
		}
		PdfDict element;
		element.set(PdfName::from_decoded("Unused"), PdfValue(PdfString(std::vector<uint8_t>(8u << 20u, 'x'))));
		return PdfValue(std::move(element));
	};
	PdfDict element_dict;
	element_dict.set(PdfName::from_decoded("Filter"), PdfValue(PdfArray{PdfValue(PdfName::from_decoded("FlateDecode"))}));
	element_dict.set(PdfName::from_decoded("DecodeParms"), PdfValue(PdfArray{PdfValue(IndirectRef{13u, 0u})}));
	{
		const test::ScopedHeapMeter meter;
		auto dec = decode_stream(raw, element_dict, 1u << 20u, &big_element);
		const size_t peak = meter.peak_bytes();
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(*dec, std::vector<uint8_t>{'A'});
		if (test::ScopedHeapMeter::available()) {
			EXPECT_LT(peak, size_t{12} << 20u); // one 8 MiB resolver result, not two
		}
	}

	// Eight ASCIIHex stages whose /DecodeParms elements all name that dictionary: each resolver result is dropped once
	// its stage has what it reads, so the eight cost one at a time, not 64 MiB together.
	std::string encoded = "A";
	for (int i = 0; i < 8; ++i) {
		std::string next;
		static constexpr char kHex[] = "0123456789ABCDEF";
		for (const unsigned char c : encoded) {
			next += kHex[c >> 4u];
			next += kHex[c & 0x0Fu];
		}
		encoded = next + ">";
	}
	const std::vector<uint8_t> hex_raw(encoded.begin(), encoded.end());
	PdfArray hex_filters;
	PdfArray shared_parms;
	for (int i = 0; i < 8; ++i) {
		hex_filters.push_back(PdfValue(PdfName::from_decoded("ASCIIHexDecode")));
		shared_parms.push_back(PdfValue(IndirectRef{13u, 0u}));
	}
	PdfDict eight_stages;
	eight_stages.set(PdfName::from_decoded("Filter"), PdfValue(std::move(hex_filters)));
	eight_stages.set(PdfName::from_decoded("DecodeParms"), PdfValue(std::move(shared_parms)));
	{
		const test::ScopedHeapMeter meter;
		auto dec = decode_stream(hex_raw, eight_stages, 1u << 20u, &big_element);
		const size_t peak = meter.peak_bytes();
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(*dec, std::vector<uint8_t>{'A'});
		if (test::ScopedHeapMeter::available()) {
			EXPECT_LT(peak, size_t{12} << 20u);
		}
	}

	// Eight /Filter elements naming one 8 MiB name: a name longer than any filter's is kept as a marker, not copied
	// eight times, and the chain is refused.
	const IndirectObjectResolver big_name = [](IndirectRef ref) -> PdfResult<PdfValue> {
		if (ref.obj_num != 14u) {
			return PdfError{ErrorCode::DamagedFormat, "missing object"};
		}
		return PdfValue(PdfName::from_decoded(std::string(8u << 20u, 'F')));
	};
	PdfArray named_filters;
	for (int i = 0; i < 8; ++i) {
		named_filters.push_back(PdfValue(IndirectRef{14u, 0u}));
	}
	PdfDict big_names;
	big_names.set(PdfName::from_decoded("Filter"), PdfValue(std::move(named_filters)));
	{
		const test::ScopedHeapMeter meter;
		auto dec = decode_stream(raw, big_names, 1u << 20u, &big_name);
		const size_t peak = meter.peak_bytes();
		EXPECT_FALSE(dec.has_value());
		if (test::ScopedHeapMeter::available()) {
			EXPECT_LT(peak, size_t{20} << 20u); // one or two 8 MiB resolver results in flight, not eight kept
		}
	}

	// A referenced /Crypt parameter dictionary whose /Name is over-long is still refused as a non-Identity crypt filter,
	// as the same dictionary given directly is, not turned into an Identity pass-through.
	const std::string long_name(128u, 'X');
	const IndirectObjectResolver crypt_parms = [&long_name](IndirectRef ref) -> PdfResult<PdfValue> {
		if (ref.obj_num != 10u) {
			return PdfError{ErrorCode::DamagedFormat, "missing object"};
		}
		PdfDict d;
		d.set(PdfName::from_decoded("Name"), PdfValue(PdfName::from_decoded(long_name)));
		return PdfValue(std::move(d));
	};
	const std::vector<uint8_t> plain = {'A', 'B'};
	PdfDict crypt_indirect;
	crypt_indirect.set(PdfName::from_decoded("Filter"), PdfValue(PdfArray{PdfValue(PdfName::from_decoded("Crypt"))}));
	crypt_indirect.set(PdfName::from_decoded("DecodeParms"), PdfValue(PdfArray{PdfValue(IndirectRef{10u, 0u})}));
	RECTO_EXPECT_ERR(
		decode_stream(plain, crypt_indirect, kMaxDecodedStreamBytes, &crypt_parms), ErrorCode::UnsupportedFeature);
	PdfDict long_name_parms;
	long_name_parms.set(PdfName::from_decoded("Name"), PdfValue(PdfName::from_decoded(long_name)));
	PdfDict crypt_direct;
	crypt_direct.set(PdfName::from_decoded("Filter"), PdfValue(PdfArray{PdfValue(PdfName::from_decoded("Crypt"))}));
	crypt_direct.set(PdfName::from_decoded("DecodeParms"), PdfValue(PdfArray{PdfValue(std::move(long_name_parms))}));
	RECTO_EXPECT_ERR(
		decode_stream(plain, crypt_direct, kMaxDecodedStreamBytes, &crypt_parms), ErrorCode::UnsupportedFeature);

	PdfDict wrong_type;
	wrong_type.set(PdfName::from_decoded("Predictor"), PdfValue(IndirectRef{12u, 0u}));
	PdfDict wrong;
	wrong.set(PdfName::from_decoded("Filter"), PdfValue(PdfName::from_decoded("FlateDecode")));
	wrong.set(PdfName::from_decoded("DecodeParms"), PdfValue(std::move(wrong_type)));
	RECTO_EXPECT_ERR(decode_stream(raw, wrong, kMaxDecodedStreamBytes, &resolver), ErrorCode::DamagedFormat);
}

TEST(PdfFilters, FlateDecode)
{
	// 1. Seed fixture seeds/seed-filter-00-flate.bin (selector 0x00 + zlib payload).
	{
		const auto seed_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-00-flate.bin"));
		ASSERT_GT(seed_bin.size(), 2u);
		ASSERT_EQ(seed_bin[0], 0x00u);
		const std::span<const uint8_t> zlib_payload(seed_bin.data() + 1, seed_bin.size() - 1);

		auto dec_zlib = decode_flate(zlib_payload);
		RECTO_ASSERT_OK(dec_zlib);
		EXPECT_EQ(as_string_view(*dec_zlib), kKnownFilterPlaintext);

		// 2. Raw-deflate fallback: strip the 2-byte RFC 1950 zlib header and 4-byte Adler-32 trailer.
		ASSERT_GT(zlib_payload.size(), 6u);
		const std::span<const uint8_t> raw_deflate =
			zlib_payload.subspan(2, zlib_payload.size() - 6);
		auto dec_raw = decode_flate(raw_deflate);
		RECTO_ASSERT_OK(dec_raw);
		EXPECT_EQ(as_string_view(*dec_raw), kKnownFilterPlaintext);

		// 3. Corrupted 2-byte zlib header that fails modulo-31 checksum triggers automatic fallback.
		std::vector<uint8_t> bad_hdr(zlib_payload.begin(), zlib_payload.end());
		bad_hdr[0] = 0x78u;
		bad_hdr[1] = 0x00u; // (0x78 * 256 + 0) % 31 != 0
		auto dec_bad_hdr = decode_flate(bad_hdr);
		RECTO_ASSERT_OK(dec_bad_hdr);
		EXPECT_EQ(as_string_view(*dec_bad_hdr), kKnownFilterPlaintext);

		// 4. Valid 2-byte zlib header with corrupted Adler-32 trailer fails with DamagedFormat.
		std::vector<uint8_t> bad_adler(zlib_payload.begin(), zlib_payload.end());
		bad_adler.back() ^= 0xFFu;
		RECTO_EXPECT_ERR(decode_flate(bad_adler), ErrorCode::DamagedFormat);
	}

	// 5. Stored uncompressed deflate block (BFINAL=1, BTYPE=00): header byte 0x01, LEN=5, NLEN=0xFFFA, "Hello".
	{
		const std::array<uint8_t, 10> stored_raw = {
			0x01u, 0x05u, 0x00u, 0xFAu, 0xFFu, 'H', 'e', 'l', 'l', 'o'};
		auto dec_stored = decode_flate(stored_raw);
		RECTO_ASSERT_OK(dec_stored);
		EXPECT_EQ(as_string_view(*dec_stored), "Hello");

		// Mismatched LEN/NLEN complement fails with DamagedFormat.
		std::array<uint8_t, 10> bad_stored = stored_raw;
		bad_stored[3] = 0x00u;
		RECTO_EXPECT_ERR(decode_flate(bad_stored), ErrorCode::DamagedFormat);
	}

	// 6. Decode render/simple-1p.pdf page content stream 4 0 R.
	{
		const auto pdf_bytes = test::read_file_bytes(
			test::corpus_path("render/simple-1p.pdf"));
		auto xref_res = XrefTable::parse(pdf_bytes);
		RECTO_ASSERT_OK(xref_res);
		auto stm_obj = xref_res->resolve_object(pdf_bytes, IndirectRef{4u, 0u});
		RECTO_ASSERT_OK(stm_obj);
		ASSERT_TRUE(stm_obj->is_stream());

		auto decoded = decode_stream(*stm_obj->as_stream());
		RECTO_ASSERT_OK(decoded);
		EXPECT_NE(
			as_string_view(*decoded).find("Recto Native PDF Engine - Simple 1P"),
			std::string_view::npos);
	}

	// 7. Empty dynamic DEFLATE block (single 1-bit EOB symbol 256 in literal/length tree).
	{
		const std::array<uint8_t, 42> empty_dyn_block = {
			0x05u, 0xC0u, 0x01u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u,
			0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
			0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
			0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
			0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
			0x80u, 0x00u};
		auto dec_empty_dyn = decode_flate(empty_dyn_block);
		RECTO_ASSERT_OK(dec_empty_dyn);
		EXPECT_TRUE(dec_empty_dyn->empty());
	}

	// 8. Small configurable max_decoded_bytes ceiling and corpus decompression bomb
	// tests/corpus/broken/deflate-bomb-10kb.pdf rejected with ErrorCode::DecompressionLimitExceeded
	// while keeping filter functions pure and free of global diagnostic ring side effects.
	{
		const auto seed_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-00-flate.bin"));
		const std::span<const uint8_t> zlib_payload(seed_bin.data() + 1, seed_bin.size() - 1);

		// Exact ceiling == kKnownFilterPlaintext.size() (63 bytes) succeeds; 62 bytes fails.
		auto exact_ok = decode_flate(zlib_payload, nullptr, kKnownFilterPlaintext.size());
		RECTO_ASSERT_OK(exact_ok);
		EXPECT_LE(exact_ok->capacity(), kKnownFilterPlaintext.size());
		RECTO_EXPECT_ERR(
			decode_flate(zlib_payload, nullptr, kKnownFilterPlaintext.size() - 1u),
			ErrorCode::DecompressionLimitExceeded);

		// Corrupt 2-byte header (0x78, 0x00) followed by stored 5-byte block "Hello"
		// with a 4-byte ceiling must preserve ErrorCode::DecompressionLimitExceeded.
		const std::array<uint8_t, 12> bad_hdr_stored = {
			0x78u, 0x00u, 0x01u, 0x05u, 0x00u, 0xFAu, 0xFFu, 'H', 'e', 'l', 'l', 'o'};
		RECTO_EXPECT_ERR(
			decode_flate(bad_hdr_stored, nullptr, 4u),
			ErrorCode::DecompressionLimitExceeded);

		clear_diagnostics();
		const auto bomb_pdf = test::read_file_bytes(
			test::corpus_path("broken/deflate-bomb-10kb.pdf"));
		ASSERT_FALSE(bomb_pdf.empty());

		auto xref_res = XrefTable::parse(bomb_pdf);
		RECTO_ASSERT_OK(xref_res);
		auto stm_obj = xref_res->resolve_object(bomb_pdf, IndirectRef{4u, 0u});
		RECTO_ASSERT_OK(stm_obj);
		ASSERT_TRUE(stm_obj->is_stream());

		clear_diagnostics();
		auto bomb_res = decode_stream(*stm_obj->as_stream());
		RECTO_EXPECT_ERR(bomb_res, ErrorCode::DecompressionLimitExceeded);
		// Freeze contract: stream filters are pure stateless functions that do not
		// mutate shared process-wide state.
		EXPECT_TRUE(diagnostics_tail().empty());
	}
}

TEST(PdfFilters, LzwDecode)
{
	// 1. Seed fixture seeds/seed-filter-01-lzw.bin.
	{
		const auto seed_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-01-lzw.bin"));
		ASSERT_GT(seed_bin.size(), 2u);
		ASSERT_EQ(seed_bin[0], 0x01u);
		const std::span<const uint8_t> lzw_payload(seed_bin.data() + 1, seed_bin.size() - 1);

		auto dec = decode_lzw(lzw_payload);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(as_string_view(*dec), kKnownFilterPlaintext);
	}

	// 2. Multi-character LZW dictionary construction, KwKwK special case (code == next_code),
	// and Clear code 256 table reset.
	{
		// Sequence:
		// 256 (Clear)
		// 'A' (65) -> emits "A", prev='A'
		// 'B' (66) -> emits "B", table[258] = "AB", prev='B'
		// 258      -> emits "AB", table[259] = "BA", prev=258 ("AB")
		// 260 (== next_code! KwKwK case) -> emits prev ("AB") + prev[0] ('A') = "ABA"
		//             and sets table[260] = "ABA"
		// 256 (Clear) -> resets table
		// 'Z' (90) -> emits "Z"
		// 257 (EOD) -> total output: "A" + "B" + "AB" + "ABA" + "Z" = "ABABABAZ"
		const std::pair<uint32_t, uint32_t> codes[] = {
			{256u, 9u},
			{'A', 9u},
			{'B', 9u},
			{258u, 9u},
			{260u, 9u},
			{256u, 9u},
			{'Z', 9u},
			{257u, 9u},
		};
		const auto encoded = pack_lzw_codes(codes);
		auto dec = decode_lzw(encoded);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(as_string_view(*dec), "ABABABAZ");
	}

	// 3. Bit-width transition boundary: /EarlyChange 1 (switches 9->10 bits after adding table[510],
	// when next_code reaches 511) vs /EarlyChange 0 (switches 9->10 bits after adding table[511],
	// when next_code reaches 512).
	auto build_transition_stream = [](bool early_change_one) -> std::vector<uint8_t> {
		std::vector<std::pair<uint32_t, uint32_t>> codes;
		codes.emplace_back(256u, 9u);
		// First literal 'A': no table entry added yet (next_code = 258).
		codes.emplace_back('A', 9u);
		// Next 253 literals add entries 258..510 (after 253rd, next_code == 511).
		for (int i = 0; i < 253; ++i) {
			codes.emplace_back('B', 9u);
		}
		// Under EarlyChange=1, next_code==511 triggers 10-bit codes now;
		// under EarlyChange=0, this code is still 9-bit and triggers 10-bit codes after it.
		if (early_change_one) {
			codes.emplace_back(258u, 10u); // "AB"
			codes.emplace_back(257u, 10u); // EOD
		} else {
			codes.emplace_back('C', 9u);   // adds entry 511 -> next_code == 512 -> 10 bits
			codes.emplace_back(258u, 10u); // "AB"
			codes.emplace_back(257u, 10u); // EOD
		}
		return pack_lzw_codes(codes);
	};

	{
		PdfDict parms_ec1;
		parms_ec1.set("EarlyChange", PdfValue(int64_t{1}));
		const auto stm_ec1 = build_transition_stream(true);
		auto dec_ec1 = decode_lzw(stm_ec1, &parms_ec1);
		RECTO_ASSERT_OK(dec_ec1);
		EXPECT_EQ(dec_ec1->size(), 1u + 253u + 2u);
		EXPECT_EQ((*dec_ec1)[0], 'A');
		EXPECT_EQ((*dec_ec1)[dec_ec1->size() - 2], 'A');
		EXPECT_EQ((*dec_ec1)[dec_ec1->size() - 1], 'B');

		PdfDict parms_ec0;
		parms_ec0.set("EarlyChange", PdfValue(int64_t{0}));
		const auto stm_ec0 = build_transition_stream(false);
		auto dec_ec0 = decode_lzw(stm_ec0, &parms_ec0);
		RECTO_ASSERT_OK(dec_ec0);
		EXPECT_EQ(dec_ec0->size(), 1u + 253u + 1u + 2u);
		EXPECT_EQ((*dec_ec0)[dec_ec0->size() - 3], 'C');
		EXPECT_EQ((*dec_ec0)[dec_ec0->size() - 2], 'A');
		EXPECT_EQ((*dec_ec0)[dec_ec0->size() - 1], 'B');
	}

	// 4. Reject corrupt out-of-range LZW code (300 when next_code is 258) and missing EOD,
	// and verify dictionary pool growth across >200chained KwKwK entries (>20 KB dict_pool reallocation).
	{
		const std::pair<uint32_t, uint32_t> bad_codes[] = {
			{256u, 9u},
			{300u, 9u},
			{257u, 9u},
		};
		RECTO_EXPECT_ERR(decode_lzw(pack_lzw_codes(bad_codes)), ErrorCode::DamagedFormat);

		const std::pair<uint32_t, uint32_t> no_eod[] = {
			{256u, 9u},
			{'A', 9u},
		};
		RECTO_EXPECT_ERR(decode_lzw(pack_lzw_codes(no_eod)), ErrorCode::DamagedFormat);

		// Chain 200 KwKwK codes (258..457) where entry 258+k has length k+2:
		// total dictionary pool size = sum_{k=0..199} (k+2) = 20,300 bytes (> 16,384 initial reserve).
		std::vector<std::pair<uint32_t, uint32_t>> deep_codes;
		deep_codes.emplace_back(256u, 9u);
		deep_codes.emplace_back('X', 9u);
		for (uint32_t c = 258u; c < 458u; ++c) {
			deep_codes.emplace_back(c, 9u);
		}
		deep_codes.emplace_back(257u, 9u);
		auto deep_res = decode_lzw(pack_lzw_codes(deep_codes));
		RECTO_ASSERT_OK(deep_res);
		// Total output length: 1 + sum_{k=0..199} (k+2) = 20,301 'X' bytes.
		ASSERT_EQ(deep_res->size(), 20301u);
		EXPECT_EQ(*deep_res, std::vector<uint8_t>(20301u, 'X'));
	}
}

TEST(PdfFilters, Predictors)
{
	// 1. Seed fixture seeds/seed-filter-02-predictor.bin (Flate + PNG Up Predictor 12, Columns 8).
	{
		const auto seed_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-02-predictor.bin"));
		ASSERT_GT(seed_bin.size(), 2u);
		ASSERT_EQ(seed_bin[0], 0x02u);
		const std::span<const uint8_t> payload(seed_bin.data() + 1, seed_bin.size() - 1);

		PdfDict parms;
		parms.set("Predictor", PdfValue(int64_t{12}));
		parms.set("Columns", PdfValue(int64_t{8}));
		auto dec = decode_flate(payload, &parms);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(as_string_view(*dec), kKnownFilterPlaintext);
	}

	// 2. All 5 PNG row filters (0=None, 1=Sub, 2=Up, 3=Average, 4=Paeth) in a 5-row image
	// (/Predictor 15 Optimum, /Colors 3, /BitsPerComponent 8, /Columns 2 -> 6 bytes per row).
	{
		const std::array<std::array<uint8_t, 6>, 5> orig = {{
			{10, 20, 30, 40, 50, 60},
			{15, 25, 35, 50, 65, 80},
			{20, 30, 40, 60, 70, 90},
			{25, 40, 55, 70, 85, 100},
			{33, 44, 55, 66, 77, 88},
		}};
		constexpr size_t kBpp = 3;
		constexpr size_t kRowBytes = 6;

		auto paeth = [](uint8_t a, uint8_t b, uint8_t c) -> uint8_t {
			const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
			const int pa = std::abs(p - static_cast<int>(a));
			const int pb = std::abs(p - static_cast<int>(b));
			const int pc = std::abs(p - static_cast<int>(c));
			if (pa <= pb && pa <= pc) return a;
			if (pb <= pc) return b;
			return c;
		};

		std::vector<uint8_t> encoded;
		for (size_t r = 0; r < 5; ++r) {
			const uint8_t tag = static_cast<uint8_t>(r); // row r uses PNG filter r (0..4)
			encoded.push_back(tag);
			for (size_t x = 0; x < kRowBytes; ++x) {
				const uint8_t cur = orig[r][x];
				const uint8_t left = (x >= kBpp) ? orig[r][x - kBpp] : 0u;
				const uint8_t up = (r > 0) ? orig[r - 1][x] : 0u;
				const uint8_t up_left = (r > 0 && x >= kBpp) ? orig[r - 1][x - kBpp] : 0u;
				uint8_t filt = 0;
				switch (tag) {
				case 0: filt = cur; break;
				case 1: filt = static_cast<uint8_t>(cur - left); break;
				case 2: filt = static_cast<uint8_t>(cur - up); break;
				case 3: filt = static_cast<uint8_t>(cur - ((uint32_t(left) + uint32_t(up)) >> 1u)); break;
				case 4: filt = static_cast<uint8_t>(cur - paeth(left, up, up_left)); break;
				}
				encoded.push_back(filt);
			}
		}

		PredictorParams p{15, 3, 8, 2};
		auto dec = apply_predictor(encoded, p);
		RECTO_ASSERT_OK(dec);
		ASSERT_EQ(dec->size(), 30u);
		for (size_t r = 0; r < 5; ++r) {
			for (size_t x = 0; x < kRowBytes; ++x) {
				EXPECT_EQ((*dec)[r * kRowBytes + x], orig[r][x])
					<< "mismatch at row " << r << " col " << x;
			}
		}
	}

	// 3. TIFF Predictor 2 across /BitsPerComponent 8, 16, and 4 (/Colors 2, /Columns 4).
	{
		// 8-bit, Colors=2, Columns=3 -> samples: (10, 20), (15, 25), (30, 5)
		// Differenced row: (10, 20), (5, 5), (15, 236)
		const std::array<uint8_t, 6> tiff8_in = {10, 20, 5, 5, 15, 236};
		const std::array<uint8_t, 6> tiff8_exp = {10, 20, 15, 25, 30, 5};
		auto dec8 = apply_predictor(tiff8_in, PredictorParams{2, 2, 8, 3});
		RECTO_ASSERT_OK(dec8);
		EXPECT_EQ(*dec8, std::vector<uint8_t>(tiff8_exp.begin(), tiff8_exp.end()));

		// 16-bit big-endian, Colors=1, Columns=3 -> samples: 0x0100, 0x0250, 0x0350
		// Differenced: 0x0100, 0x0150, 0x0100
		const std::array<uint8_t, 6> tiff16_in = {0x01, 0x00, 0x01, 0x50, 0x01, 0x00};
		const std::array<uint8_t, 6> tiff16_exp = {0x01, 0x00, 0x02, 0x50, 0x03, 0x50};
		auto dec16 = apply_predictor(tiff16_in, PredictorParams{2, 1, 16, 3});
		RECTO_ASSERT_OK(dec16);
		EXPECT_EQ(*dec16, std::vector<uint8_t>(tiff16_exp.begin(), tiff16_exp.end()));

		// 4-bit MSB-first, Colors=1, Columns=4 -> nibbles: 2, 5, 7, 15
		// Differenced nibbles: 2, 3, 2, 8 -> bytes: 0x23, 0x28 -> decoded: 0x25, 0x7F
		const std::array<uint8_t, 2> tiff4_in = {0x23u, 0x28u};
		const std::array<uint8_t, 2> tiff4_exp = {0x25u, 0x7Fu};
		auto dec4 = apply_predictor(tiff4_in, PredictorParams{2, 1, 4, 4});
		RECTO_ASSERT_OK(dec4);
		EXPECT_EQ(*dec4, std::vector<uint8_t>(tiff4_exp.begin(), tiff4_exp.end()));
	}
}

TEST(PdfFilters, AsciiFilters)
{
	// 1. Seed fixtures seeds/seed-filter-03-ascii85.bin and seeds/seed-filter-04-asciihex.bin.
	{
		const auto a85_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-03-ascii85.bin"));
		ASSERT_GT(a85_bin.size(), 2u);
		ASSERT_EQ(a85_bin[0], 0x03u);
		auto dec_a85 = decode_ascii85(std::span<const uint8_t>(a85_bin.data() + 1, a85_bin.size() - 1));
		RECTO_ASSERT_OK(dec_a85);
		EXPECT_EQ(as_string_view(*dec_a85), kKnownFilterPlaintext);

		const auto hex_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-04-asciihex.bin"));
		ASSERT_GT(hex_bin.size(), 2u);
		ASSERT_EQ(hex_bin[0], 0x04u);
		auto dec_hex = decode_ascii_hex(std::span<const uint8_t>(hex_bin.data() + 1, hex_bin.size() - 1));
		RECTO_ASSERT_OK(dec_hex);
		EXPECT_EQ(as_string_view(*dec_hex), kKnownFilterPlaintext);
	}

	// 2. ASCIIHexDecode whitespace, odd final nibble padding, and invalid character / missing '>' rejection.
	{
		auto odd_hex = decode_ascii_hex(as_bytes("48 65 6c 6C 6F 5 >"));
		RECTO_ASSERT_OK(odd_hex);
		const std::vector<uint8_t> expected = {'H', 'e', 'l', 'l', 'o', 0x50u};
		EXPECT_EQ(*odd_hex, expected);

		RECTO_EXPECT_ERR(decode_ascii_hex(as_bytes("4865")), ErrorCode::DamagedFormat);
		RECTO_EXPECT_ERR(decode_ascii_hex(as_bytes("48G5>")), ErrorCode::DamagedFormat);
	}

	// 3. ASCII85Decode RFC/ISO vectors: "9jqo^~>" -> "Man ", 'z' -> 4 zero bytes,
	// partial 2, 3, and 4-char final tuples, and rejection of 'v'..'y', single-char tuple, and overflow.
	{
		auto man = decode_ascii85(as_bytes("9jqo^~>"));
		RECTO_ASSERT_OK(man);
		EXPECT_EQ(as_string_view(*man), "Man ");

		auto zeros = decode_ascii85(as_bytes("  z \n z ~>"));
		RECTO_ASSERT_OK(zeros);
		EXPECT_EQ(*zeros, std::vector<uint8_t>(8, 0u));

		// Partial final tuples: "A" (1 byte) -> "5l~>", "AB" (2 bytes) -> "5sb~>", "ABC" (3 bytes) -> "5sdp~>"
		auto p1 = decode_ascii85(as_bytes("5l~>"));
		RECTO_ASSERT_OK(p1);
		EXPECT_EQ(as_string_view(*p1), "A");

		auto p2 = decode_ascii85(as_bytes("5sb~>"));
		RECTO_ASSERT_OK(p2);
		EXPECT_EQ(as_string_view(*p2), "AB");

		auto p3 = decode_ascii85(as_bytes("5sdp~>"));
		RECTO_ASSERT_OK(p3);
		EXPECT_EQ(as_string_view(*p3), "ABC");

		// Invalid character 'v', 'z' inside tuple, 1-char final tuple, and 32-bit tuple overflow ("s8W-\"~>").
		RECTO_EXPECT_ERR(decode_ascii85(as_bytes("9jqov~>")), ErrorCode::DamagedFormat);
		for (const char* bad : {"9jqow~>", "9jqox~>", "9jqoy~>"}) {
			RECTO_EXPECT_ERR(decode_ascii85(as_bytes(bad)), ErrorCode::DamagedFormat);
		}
		// 'u' is the highest base-85 digit (84), so it is valid: "!!!!u" is the value 84.
		auto with_u = decode_ascii85(as_bytes("!!!!u~>"));
		RECTO_ASSERT_OK(with_u);
		EXPECT_EQ(*with_u, (std::vector<uint8_t>{0x00u, 0x00u, 0x00u, 0x54u}));
		RECTO_EXPECT_ERR(decode_ascii85(as_bytes("9zqo^~>")), ErrorCode::DamagedFormat);
		RECTO_EXPECT_ERR(decode_ascii85(as_bytes("5~>")), ErrorCode::DamagedFormat);
		RECTO_EXPECT_ERR(decode_ascii85(as_bytes("s8W-\"~>")), ErrorCode::DamagedFormat);
		RECTO_EXPECT_ERR(decode_ascii85(as_bytes("9jqo^")), ErrorCode::DamagedFormat);
	}
}

// The image filter seeds the corpus validator reads by their own structure (scripts/build-corpus.py, D06 T05 §26) must
// also decode in the engine: the two checks agree on what a well-formed seed is.
TEST(PdfFilters, CorpusImageSeedsDecode)
{
	const auto jpx_seed = recto::test::read_file_bytes(recto::test::corpus_path("seeds/seed-filter-09-jpx.bin"));
	ASSERT_GE(jpx_seed.size(), 2u);
	ASSERT_EQ(jpx_seed[0], 0x09u);
	auto jpx = decode_jpx_image(std::span<const uint8_t>(jpx_seed).subspan(1));
	{
		// ISO 32000-2 Table 87: a JPXDecode image that is not an ImageMask ignores /Decode, so [0 0] leaves 128.
		const std::vector<uint8_t> codestream(jpx_seed.begin() + 1, jpx_seed.end());
		PdfDict jpx_dict;
		jpx_dict.set("Filter", PdfValue(PdfName("JPXDecode")));
		jpx_dict.set("Decode", PdfValue(PdfArray{PdfValue(int64_t{0}), PdfValue(int64_t{0})}));
		auto via_stream = decode_stream(codestream, jpx_dict);
		RECTO_ASSERT_OK(via_stream);
		ASSERT_FALSE(via_stream->empty());
		EXPECT_EQ((*via_stream)[0], 128u);
	}
	RECTO_ASSERT_OK(jpx);
	EXPECT_EQ(jpx->width, 8u);
	EXPECT_EQ(jpx->height, 8u);
	EXPECT_EQ(jpx->components, 1u);
	// One empty packet: no coded data, so every sample is the 8-bit level shift.
	EXPECT_EQ(jpx->pixels, std::vector<uint8_t>(64, 128));

	const auto dct_seed = recto::test::read_file_bytes(recto::test::corpus_path("seeds/seed-filter-08-dct.bin"));
	ASSERT_GE(dct_seed.size(), 2u);
	ASSERT_EQ(dct_seed[0], 0x08u);
	auto dct = decode_dct_image(std::span<const uint8_t>(dct_seed).subspan(1));
	RECTO_ASSERT_OK(dct);
	EXPECT_EQ(dct->width, 8u);
	EXPECT_EQ(dct->height, 8u);
	EXPECT_EQ(dct->components, 3u);
}

TEST(PdfFilters, RunLengthDecode)
{
	// 1. Seed fixture seeds/seed-filter-05-runlength.bin.
	{
		const auto rle_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-05-runlength.bin"));
		ASSERT_GT(rle_bin.size(), 2u);
		ASSERT_EQ(rle_bin[0], 0x05u);
		auto dec_rle = decode_run_length(std::span<const uint8_t>(rle_bin.data() + 1, rle_bin.size() - 1));
		RECTO_ASSERT_OK(dec_rle);
		EXPECT_EQ(as_string_view(*dec_rle), kKnownFilterPlaintext);
	}

	// 2. Literal copy (0..127 -> 1..128 bytes), repeat run (129..255 -> 257 - n copies), and 128 EOD.
	{
		// 2 literal bytes "Hi" (len_byte = 1), 4 repeats of '!' (len_byte = 257 - 4 = 253), 128 EOD.
		const std::array<uint8_t, 6> rle_in = {1u, 'H', 'i', 253u, '!', 128u};
		auto dec = decode_run_length(rle_in);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(as_string_view(*dec), "Hi!!!!");
	}

	// 3. Truncated literal run, truncated repeat run, and missing EOD fail safely without out-of-bounds read.
	{
		const std::array<uint8_t, 3> trunc_lit = {4u, 'A', 'B'};
		RECTO_EXPECT_ERR(decode_run_length(trunc_lit), ErrorCode::DamagedFormat);

		const std::array<uint8_t, 1> trunc_rep = {250u};
		RECTO_EXPECT_ERR(decode_run_length(trunc_rep), ErrorCode::DamagedFormat);

		const std::array<uint8_t, 2> no_eod = {0u, 'A'};
		RECTO_EXPECT_ERR(decode_run_length(no_eod), ErrorCode::DamagedFormat);
	}
}

TEST(PdfFilters, ChainedPipeline)
{
	// 1. Seed fixture seeds/seed-filter-0a-chain-a85-flate.bin and seeds/seed-filters-ascii-rle.pdf.
	{
		const auto chain_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-0a-chain-a85-flate.bin"));
		ASSERT_GT(chain_bin.size(), 2u);
		ASSERT_EQ(chain_bin[0], 0x0Au);
		const std::span<const uint8_t> payload(chain_bin.data() + 1, chain_bin.size() - 1);

		PdfArray filters;
		filters.push_back(PdfValue(PdfName("ASCII85Decode")));
		filters.push_back(PdfValue(PdfName("FlateDecode")));
		PdfDict dict;
		dict.set("Filter", PdfValue(std::move(filters)));

		auto dec = decode_stream(payload, dict);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(as_string_view(*dec), kKnownFilterPlaintext);
	}

	// 2. Decode all 4 streams (4=ASCIIHex, 5=ASCII85, 6=RunLength, 7=[ASCII85 Flate]) in seeds/seed-filters-ascii-rle.pdf.
	{
		const auto pdf_bytes = test::read_file_bytes(
			test::corpus_path("seeds/seed-filters-ascii-rle.pdf"));
		auto xref_res = XrefTable::parse(pdf_bytes);
		RECTO_ASSERT_OK(xref_res);

		for (uint32_t obj_id = 4; obj_id <= 7; ++obj_id) {
			auto stm_obj = xref_res->resolve_object(pdf_bytes, IndirectRef{obj_id, 0u});
			RECTO_ASSERT_OK(stm_obj);
			ASSERT_TRUE(stm_obj->is_stream());
			auto dec = decode_stream(*stm_obj->as_stream());
			RECTO_ASSERT_OK(dec);
			EXPECT_NE(as_string_view(*dec).find("Seed 3"), std::string_view::npos);
		}
	}

	// 3. Multi-stage pipeline with matching /DecodeParms array and up to 8 filters succeeds;
	// 9-stage filter pipeline is rejected with ErrorCode::DamagedFormat.
	{
		const auto pred_bin = test::read_file_bytes(
			test::corpus_path("seeds/seed-filter-02-predictor.bin"));
		ASSERT_GT(pred_bin.size(), 2u);
		const std::span<const uint8_t> flate_pred_payload(pred_bin.data() + 1, pred_bin.size() - 1);

		// Encode flate_pred_payload as ASCIIHex so stage 0 is AHx and stage 1 is Fl with Predictor 12.
		std::string hex_encoded;
		static constexpr char kHexChars[] = "0123456789ABCDEF";
		for (uint8_t b : flate_pred_payload) {
			hex_encoded.push_back(kHexChars[(b >> 4u) & 0x0Fu]);
			hex_encoded.push_back(kHexChars[b & 0x0Fu]);
		}
		hex_encoded.push_back('>');

		PdfArray filters_2;
		filters_2.push_back(PdfValue(PdfName("AHx")));
		filters_2.push_back(PdfValue(PdfName("Fl")));

		PdfDict flate_parms;
		flate_parms.set("Predictor", PdfValue(int64_t{12}));
		flate_parms.set("Columns", PdfValue(int64_t{8}));

		PdfArray parms_2;
		parms_2.push_back(PdfValue(PdfNull{}));
		parms_2.push_back(PdfValue(std::move(flate_parms)));

		PdfDict stm_dict;
		stm_dict.set("Filter", PdfValue(std::move(filters_2)));
		stm_dict.set("DecodeParms", PdfValue(std::move(parms_2)));

		auto dec_2 = decode_stream(as_bytes(hex_encoded), stm_dict);
		RECTO_ASSERT_OK(dec_2);
		EXPECT_EQ(as_string_view(*dec_2), kKnownFilterPlaintext);

		// 8-stage Crypt Identity pipeline succeeds.
		PdfArray filters_8;
		for (size_t i = 0; i < 8; ++i) {
			filters_8.push_back(PdfValue(PdfName("Crypt")));
		}
		PdfDict dict_8;
		dict_8.set("Filter", PdfValue(std::move(filters_8)));
		auto dec_8 = decode_stream(as_bytes("8-stage-ok"), dict_8);
		RECTO_ASSERT_OK(dec_8);
		EXPECT_EQ(as_string_view(*dec_8), "8-stage-ok");

		// 9-stage pipeline fails with ErrorCode::DamagedFormat.
		PdfArray filters_9;
		for (size_t i = 0; i < 9; ++i) {
			filters_9.push_back(PdfValue(PdfName("Crypt")));
		}
		PdfDict dict_9;
		dict_9.set("Filter", PdfValue(std::move(filters_9)));
		RECTO_EXPECT_ERR(decode_stream(as_bytes("9-stage-fail"), dict_9), ErrorCode::DamagedFormat);

		// /F + /FFilter + /FDecodeParms handling:
		// - Inline decode_stream on a dictionary or PdfStream with /F always returns
		//   ErrorCode::UnsupportedFeature (even if inline raw_bytes are present).
		// - decode_external_stream uses /FFilter and /FDecodeParms on caller-supplied bytes.
		// - Orphan /FFilter or /FDecodeParms without /F fails with ErrorCode::DamagedFormat,
		//   even when an ordinary inline /Filter is also present.
		PdfDict ext_dict;
		ext_dict.set("F", PdfValue(PdfString("external.bin")));
		ext_dict.set("FFilter", PdfValue(PdfName("FlateDecode")));
		PdfDict ext_parms;
		ext_parms.set("Predictor", PdfValue(int64_t{12}));
		ext_parms.set("Columns", PdfValue(int64_t{8}));
		ext_dict.set("FDecodeParms", PdfValue(std::move(ext_parms)));

		RECTO_EXPECT_ERR(decode_stream(std::span<const uint8_t>{}, ext_dict), ErrorCode::UnsupportedFeature);
		RECTO_EXPECT_ERR(decode_stream(as_bytes("4865>"), ext_dict), ErrorCode::UnsupportedFeature);

		PdfStream parsed_ext_stm;
		parsed_ext_stm.dict.set("F", PdfValue(PdfString("external.bin")));
		parsed_ext_stm.dict.set("FFilter", PdfValue(PdfName("ASCIIHexDecode")));
		parsed_ext_stm.raw_bytes = {'4', '8', '6', '5', '>'};
		RECTO_EXPECT_ERR(decode_stream(parsed_ext_stm), ErrorCode::UnsupportedFeature);

		auto dec_ext = decode_external_stream(flate_pred_payload, ext_dict);
		RECTO_ASSERT_OK(dec_ext);
		EXPECT_EQ(as_string_view(*dec_ext), kKnownFilterPlaintext);

		PdfDict orphan_ffilter;
		orphan_ffilter.set("FFilter", PdfValue(PdfName("ASCIIHexDecode")));
		RECTO_EXPECT_ERR(decode_stream(as_bytes("4865>"), orphan_ffilter), ErrorCode::DamagedFormat);

		PdfDict orphan_ffilter_with_filter;
		orphan_ffilter_with_filter.set("Filter", PdfValue(PdfName("ASCIIHexDecode")));
		orphan_ffilter_with_filter.set("FFilter", PdfValue(PdfName("FlateDecode")));
		RECTO_EXPECT_ERR(decode_stream(as_bytes("4865>"), orphan_ffilter_with_filter), ErrorCode::DamagedFormat);

		PdfDict orphan_fparms_with_filter;
		orphan_fparms_with_filter.set("Filter", PdfValue(PdfName("ASCIIHexDecode")));
		orphan_fparms_with_filter.set("FDecodeParms", PdfValue(PdfDict{}));
		RECTO_EXPECT_ERR(decode_stream(as_bytes("4865>"), orphan_fparms_with_filter), ErrorCode::DamagedFormat);
	}
}

[[nodiscard]] std::vector<uint8_t> pack_bitstring(std::string_view bits)
{
	std::vector<uint8_t> out;
	uint8_t cur = 0u;
	uint32_t bit_count = 0u;
	for (char ch : bits) {
		if (ch != '0' && ch != '1') {
			continue;
		}
		cur = static_cast<uint8_t>((cur << 1u) | (ch == '1' ? 1u : 0u));
		if (++bit_count == 8u) {
			out.push_back(cur);
			cur = 0u;
			bit_count = 0u;
		}
	}
	if (bit_count > 0u) {
		out.push_back(static_cast<uint8_t>(cur << (8u - bit_count)));
	}
	return out;
}

TEST(PdfFilters, CcittGroup4)
{
	// 1. Decode the 16x16 Group 4 monochrome image (object 10 0 R) in render/images-and-vectors.pdf.
	const auto pdf_bytes = test::read_file_bytes(
		test::corpus_path("render/images-and-vectors.pdf"));
	auto xref_res = XrefTable::parse(pdf_bytes);
	RECTO_ASSERT_OK(xref_res);
	auto stm_obj = xref_res->resolve_object(pdf_bytes, IndirectRef{10u, 0u});
	RECTO_ASSERT_OK(stm_obj);
	ASSERT_TRUE(stm_obj->is_stream());

	auto decoded = decode_stream(*stm_obj->as_stream());
	RECTO_ASSERT_OK(decoded);
	ASSERT_EQ(decoded->size(), 32u); // 16 rows * 2 bytes per row

	// Expected rows (BlackIs1 = false -> 1 = White, 0 = Black):
	// Row 0 (4W, 8B, 4W): 11110000 00001111 = 0xF0, 0x0F
	// Row 1 (4W, 8B, 4W): 0xF0, 0x0F
	// Row 2 (5W, 8B, 3W): 11111000 00000111 = 0xF8, 0x07
	// Row 3 (4W, 8B, 4W): 0xF0, 0x0F
	// Rows 4..15 (16W):   0xFF, 0xFF
	EXPECT_EQ((*decoded)[0], 0xF0u);
	EXPECT_EQ((*decoded)[1], 0x0Fu);
	EXPECT_EQ((*decoded)[2], 0xF0u);
	EXPECT_EQ((*decoded)[3], 0x0Fu);
	EXPECT_EQ((*decoded)[4], 0xF8u);
	EXPECT_EQ((*decoded)[5], 0x07u);
	EXPECT_EQ((*decoded)[6], 0xF0u);
	EXPECT_EQ((*decoded)[7], 0x0Fu);
	for (size_t row = 4; row < 16; ++row) {
		EXPECT_EQ((*decoded)[row * 2u + 0u], 0xFFu) << "row " << row;
		EXPECT_EQ((*decoded)[row * 2u + 1u], 0xFFu) << "row " << row;
	}

	// 2. Exercise VR(2), VR(3), VL(2), VL(3), Pass, and Horizontal make-up codes (>= 64) on a 96-column image.
	// Row 0 (72W, 16B, 8W):
	//   H(001) + [W64(11011) + W8(10011)] + [B16(0000010111)] + V0(1)
	// Row 1 (74W, 13B, 9W):
	//   VR2(000011) -> a1 = 72 + 2 = 74; VL1(010) -> a1 = 88 - 1 = 87; V0(1)
	// Row 2 (77W, 7B, 12W):
	//   VR3(0000011) -> a1 = 74 + 3 = 77; VL3(0000010) -> a1 = 87 - 3 = 84; V0(1)
	// Row 3 (75W, 9B, 12W):
	//   VL2(000010) -> a1 = 77 - 2 = 75; V0(1) -> a1 = 84; V0(1)
	// EOFB: 000000000001000000000001
	{
		const std::string g4_bits =
			std::string("001") + "11011" + "10011" + "0000010111" + "1" +
			"000011" + "010" + "1" +
			"0000011" + "0000010" + "1" +
			"000010" + "1" + "1" +
			"000000000001000000000001";
		const auto g4_bytes = pack_bitstring(g4_bits);
		PdfDict parms;
		parms.set("K", PdfValue(int64_t{-1}));
		parms.set("Columns", PdfValue(int64_t{96}));
		parms.set("Rows", PdfValue(int64_t{4}));
		parms.set("BlackIs1", PdfValue(true));

		auto res = decode_ccitt_fax(g4_bytes, &parms);
		RECTO_ASSERT_OK(res);
		ASSERT_EQ(res->size(), 48u); // 4 rows * 12 bytes per row

		auto count_black_bits = [&](size_t row, int32_t& first_black, int32_t& last_black_exclusive) {
			first_black = -1;
			last_black_exclusive = -1;
			for (int32_t x = 0; x < 96; ++x) {
				const uint8_t b = (*res)[row * 12u + (static_cast<size_t>(x) >> 3u)];
				const bool is_black = ((b >> (7u - (static_cast<uint32_t>(x) & 7u))) & 1u) != 0u;
				if (is_black) {
					if (first_black < 0) {
						first_black = x;
					}
					last_black_exclusive = x + 1;
				}
			}
		};

		int32_t x0 = 0;
		int32_t x1 = 0;
		count_black_bits(0, x0, x1);
		EXPECT_EQ(x0, 72);
		EXPECT_EQ(x1, 88);

		count_black_bits(1, x0, x1);
		EXPECT_EQ(x0, 74);
		EXPECT_EQ(x1, 87);

		count_black_bits(2, x0, x1);
		EXPECT_EQ(x0, 77);
		EXPECT_EQ(x1, 84);

		count_black_bits(3, x0, x1);
		EXPECT_EQ(x0, 75);
		EXPECT_EQ(x1, 84);
	}

	// 3. Reject incomplete single-EOL EOFB and zero-progress H(0, 0) in Group 4.
	{
		PdfDict parms;
		parms.set("K", PdfValue(int64_t{-1}));
		parms.set("Columns", PdfValue(int64_t{16}));
		// Row 0 = 16W (V0 = "1"), followed by a single EOL "000000000001" + non-EOL "11111111".
		const auto bad_eofb = pack_bitstring("100000000000111111111");
		RECTO_EXPECT_ERR(decode_ccitt_fax(bad_eofb, &parms), ErrorCode::DamagedFormat);

		// H(001) + W0(00110101) + B0(0000110111) at start of row -> zero progress -> DamagedFormat.
		const auto h00 = pack_bitstring("001001101010000110111");
		RECTO_EXPECT_ERR(decode_ccitt_fax(h00, &parms), ErrorCode::DamagedFormat);
	}
}

TEST(PdfFilters, CcittGroup3AndBlackIs1)
{
	// 1. Group 3 1D (K == 0) with /Columns 12 (non-multiple of 8) across /BlackIs1 false and true,
	// and /EncodedByteAlign false and true.
	// Row 0: 4W (1011) + 4B (011) + 4W (1011) -> 11 bits
	// Row 1: 8W (10011) + 4B (011) + W0 (00110101) -> 16 bits
	{
		const std::string row0_bits = "1011" "011" "1011";
		const std::string row1_bits = "10011" "011" "00110101";

		// Unaligned bitstream
		const auto unaligned_bytes = pack_bitstring(row0_bits + row1_bits);

		PdfDict parms_bi0;
		parms_bi0.set("K", PdfValue(int64_t{0}));
		parms_bi0.set("Columns", PdfValue(int64_t{12}));
		parms_bi0.set("Rows", PdfValue(int64_t{2}));
		parms_bi0.set("BlackIs1", PdfValue(false));
		parms_bi0.set("EncodedByteAlign", PdfValue(false));

		auto dec_bi0 = decode_ccitt_fax(unaligned_bytes, &parms_bi0);
		RECTO_ASSERT_OK(dec_bi0);
		ASSERT_EQ(dec_bi0->size(), 4u); // 2 rows * 2 bytes/row
		// Row 0 (4W, 4B, 4W), BlackIs1=false (1=W, 0=B, low 4 bits of byte 1 masked to 0):
		// byte 0: 11110000 = 0xF0, byte 1: 11110000 = 0xF0
		// Row 1 (8W, 4B), BlackIs1=false:
		// byte 2: 11111111 = 0xFF, byte 3: 00000000 = 0x00
		EXPECT_EQ((*dec_bi0)[0], 0xF0u);
		EXPECT_EQ((*dec_bi0)[1], 0xF0u);
		EXPECT_EQ((*dec_bi0)[2], 0xFFu);
		EXPECT_EQ((*dec_bi0)[3], 0x00u);

		// Same stream with /BlackIs1 true (1=B, 0=W):
		// Row 0: byte 0 = 00001111 = 0x0F, byte 1 = 00000000 = 0x00
		// Row 1: byte 2 = 00000000 = 0x00, byte 3 = 11110000 = 0xF0
		PdfDict parms_bi1 = parms_bi0;
		parms_bi1.set("BlackIs1", PdfValue(true));
		auto dec_bi1 = decode_ccitt_fax(unaligned_bytes, &parms_bi1);
		RECTO_ASSERT_OK(dec_bi1);
		ASSERT_EQ(dec_bi1->size(), 4u);
		EXPECT_EQ((*dec_bi1)[0], 0x0Fu);
		EXPECT_EQ((*dec_bi1)[1], 0x00u);
		EXPECT_EQ((*dec_bi1)[2], 0x00u);
		EXPECT_EQ((*dec_bi1)[3], 0xF0u);

		// Byte-aligned bitstream (/EncodedByteAlign true): pad row0_bits (11 bits) with 5 zero bits to 16 bits.
		const auto aligned_bytes = pack_bitstring(row0_bits + "00000" + row1_bits);
		PdfDict parms_aligned = parms_bi1;
		parms_aligned.set("EncodedByteAlign", PdfValue(true));
		auto dec_aligned = decode_ccitt_fax(aligned_bytes, &parms_aligned);
		RECTO_ASSERT_OK(dec_aligned);
		EXPECT_EQ(*dec_aligned, *dec_bi1);
	}

	// 2. Group 3 2D (K = 2) with /EndOfLine true and mixed 1D (tag=1) and 2D (tag=0) rows,
	// plus /DamagedRowsBeforeError recovery on Group 3 1D.
	{
		// 16 columns, 2 rows:
		// Row 0 (1D): EOL(000000000001) + tag(1) + 4W(1011) + 8B(000101) + 4W(1011)
		// Row 1 (2D): EOL(000000000001) + tag(0) + VR1(011) + VR1(011) + V0(1) -> 5W, 8B, 3W
		// RTC:        EOL(000000000001) + tag(1) + EOL(000000000001) + tag(1)
		const std::string g3_2d_bits =
			std::string("000000000001") + "1" + "1011" + "000101" + "1011" +
			"000000000001" + "0" + "011" + "011" + "1" +
			"000000000001" + "1" + "000000000001" + "1";
		const auto g3_2d_bytes = pack_bitstring(g3_2d_bits);

		PdfDict parms_g3_2d;
		parms_g3_2d.set("K", PdfValue(int64_t{2}));
		parms_g3_2d.set("Columns", PdfValue(int64_t{16}));
		parms_g3_2d.set("Rows", PdfValue(int64_t{2}));
		parms_g3_2d.set("EndOfLine", PdfValue(true));
		parms_g3_2d.set("BlackIs1", PdfValue(false));

		auto dec_2d = decode_ccitt_fax(g3_2d_bytes, &parms_g3_2d);
		RECTO_ASSERT_OK(dec_2d);
		ASSERT_EQ(dec_2d->size(), 4u);
		EXPECT_EQ((*dec_2d)[0], 0xF0u);
		EXPECT_EQ((*dec_2d)[1], 0x0Fu);
		EXPECT_EQ((*dec_2d)[2], 0xF8u);
		EXPECT_EQ((*dec_2d)[3], 0x07u);

		// Group 3 1D damaged row tolerance (/DamagedRowsBeforeError 1 vs 0):
		// Row 0: EOL + 4W(1011) + 8B(000101) + 4W(1011)
		// Row 1 (damaged: invalid prefix "00000001" before next EOL)
		// Row 2: EOL + 16W(101010)
		const std::string damaged_bits =
			std::string("000000000001") + "1011" + "000101" + "1011" +
			"000000000001" + "00000001" +
			"000000000001" + "101010";
		const auto damaged_bytes = pack_bitstring(damaged_bits);

		PdfDict parms_strict;
		parms_strict.set("K", PdfValue(int64_t{0}));
		parms_strict.set("Columns", PdfValue(int64_t{16}));
		parms_strict.set("Rows", PdfValue(int64_t{3}));
		parms_strict.set("EndOfLine", PdfValue(true));
		parms_strict.set("DamagedRowsBeforeError", PdfValue(int64_t{0}));
		RECTO_EXPECT_ERR(decode_ccitt_fax(damaged_bytes, &parms_strict), ErrorCode::DamagedFormat);

		PdfDict parms_tolerant = parms_strict;
		parms_tolerant.set("DamagedRowsBeforeError", PdfValue(int64_t{1}));
		auto dec_tol = decode_ccitt_fax(damaged_bytes, &parms_tolerant);
		RECTO_ASSERT_OK(dec_tol);
		ASSERT_EQ(dec_tol->size(), 6u);
		// Row 0 and substituted Row 1 are 0xF0, 0x0F; Row 2 is 0xFF, 0xFF.
		EXPECT_EQ((*dec_tol)[0], 0xF0u);
		EXPECT_EQ((*dec_tol)[1], 0x0Fu);
		EXPECT_EQ((*dec_tol)[2], 0xF0u);
		EXPECT_EQ((*dec_tol)[3], 0x0Fu);
		EXPECT_EQ((*dec_tol)[4], 0xFFu);
		EXPECT_EQ((*dec_tol)[5], 0xFFu);

		// 3. ISO 32000-1 Table 11: When /EndOfBlock is true (default), EOFB overrides /Rows
		// even when the stream encodes more rows than /Rows before the EOFB marker.
		const std::string g4_3rows_bits =
			std::string("001") + "1011" + "000101" + "1" + // Row 0: 4W, 8B, 4W
			"111" +                                        // Row 1: V0, V0, V0
			"0001" + "1" +                                 // Row 2: Pass + V0 -> 16W
			"000000000001000000000001";                    // EOFB
		const auto g4_3rows_bytes = pack_bitstring(g4_3rows_bits);

		PdfDict parms_eob_true;
		parms_eob_true.set("K", PdfValue(int64_t{-1}));
		parms_eob_true.set("Columns", PdfValue(int64_t{16}));
		parms_eob_true.set("Rows", PdfValue(int64_t{1})); // /Rows = 1, but 3 rows precede EOFB
		parms_eob_true.set("EndOfBlock", PdfValue(true));
		auto dec_eob_true = decode_ccitt_fax(g4_3rows_bytes, &parms_eob_true);
		RECTO_ASSERT_OK(dec_eob_true);
		ASSERT_EQ(dec_eob_true->size(), 6u); // All 3 rows decoded up to EOFB

		PdfDict parms_eob_false = parms_eob_true;
		parms_eob_false.set("EndOfBlock", PdfValue(false));
		auto dec_eob_false = decode_ccitt_fax(g4_3rows_bytes, &parms_eob_false);
		RECTO_ASSERT_OK(dec_eob_false);
		ASSERT_EQ(dec_eob_false->size(), 2u); // Stops strictly at /Rows = 1 when /EndOfBlock is false
	}
}

namespace {

void append_u16_be(std::vector<uint8_t>& buf, uint16_t v)
{
	buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
	buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void append_u32_be(std::vector<uint8_t>& buf, uint32_t v)
{
	buf.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
	buf.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
	buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
	buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

// Deterministic QM/MQ arithmetic encoder matching ISO/IEC 14492 Annex E / ITU-T T.800 Annex C.
struct TestMqQeEntry {
	uint16_t qe;
	uint8_t nmps;
	uint8_t nlps;
	uint8_t sw;
};

constexpr TestMqQeEntry kTestMqQeTable[47] = {
	{0x5601,  1,  1, 1}, {0x3401,  2,  6, 0}, {0x1801,  3,  9, 0}, {0x0AC1,  4, 12, 0},
	{0x0521,  5, 29, 0}, {0x0221, 38, 33, 0}, {0x5601,  7,  6, 1}, {0x5401,  8, 14, 0},
	{0x4801,  9, 14, 0}, {0x3801, 10, 14, 0}, {0x3001, 11, 17, 0}, {0x2401, 12, 18, 0},
	{0x1C01, 13, 20, 0}, {0x1601, 29, 21, 0}, {0x5601, 15, 14, 1}, {0x5401, 16, 14, 0},
	{0x5101, 17, 15, 0}, {0x4801, 18, 16, 0}, {0x3801, 19, 17, 0}, {0x3401, 20, 18, 0},
	{0x3001, 21, 19, 0}, {0x2801, 22, 19, 0}, {0x2401, 23, 20, 0}, {0x2201, 24, 21, 0},
	{0x1C01, 25, 22, 0}, {0x1801, 26, 23, 0}, {0x1601, 27, 24, 0}, {0x1401, 28, 25, 0},
	{0x1201, 29, 26, 0}, {0x1101, 30, 27, 0}, {0x0AC1, 31, 28, 0}, {0x09C1, 32, 29, 0},
	{0x08A1, 33, 30, 0}, {0x0521, 34, 31, 0}, {0x0441, 35, 32, 0}, {0x02A1, 36, 33, 0},
	{0x0221, 37, 34, 0}, {0x0141, 38, 35, 0}, {0x0111, 39, 36, 0}, {0x0085, 40, 37, 0},
	{0x0049, 41, 38, 0}, {0x0025, 42, 39, 0}, {0x0015, 43, 40, 0}, {0x0009, 44, 41, 0},
	{0x0005, 45, 42, 0}, {0x0001, 45, 43, 0}, {0x5601, 46, 46, 0},
};

struct TestMqContext {
	uint8_t index = 0u;
	uint8_t mps = 0u;
};

class TestMqEncoder {
public:
	void encode(TestMqContext& cx, uint8_t bit)
	{
		const TestMqQeEntry& entry = kTestMqQeTable[cx.index];
		a_ -= entry.qe;
		const bool lower_is_mps = (a_ >= entry.qe);
		const uint8_t lower_bit = lower_is_mps ? cx.mps : static_cast<uint8_t>(1u - cx.mps);

		if (bit == lower_bit) {
			if ((a_ & 0x8000u) == 0u) {
				if (a_ < entry.qe) {
					if (entry.sw != 0u) {
						cx.mps = static_cast<uint8_t>(1u - cx.mps);
					}
					cx.index = entry.nlps;
				} else {
					cx.index = entry.nmps;
				}
				renorme();
			}
		} else {
			add_to_bitstream(a_, total_shifts_);
			if (a_ < entry.qe) {
				cx.index = entry.nmps;
			} else {
				if (entry.sw != 0u) {
					cx.mps = static_cast<uint8_t>(1u - cx.mps);
				}
				cx.index = entry.nlps;
			}
			a_ = entry.qe;
			renorme();
		}
	}

	// ISO/IEC 14492 Annex A: Arithmetic Integer Encoding (small integers -3..3 or OOB).
	void encode_arith_int(std::span<TestMqContext> ctxs, int32_t val, bool is_oob = false)
	{
		uint32_t prev = 1u;
		auto put_bit = [&](uint8_t b) {
			encode(ctxs[prev & 0x1FFu], b);
			prev = (prev << 1u) | b;
			if (prev >= 0x200u) {
				prev = (prev & 0x1FFu) | 0x100u;
			}
		};
		if (is_oob) {
			put_bit(1u); // S = 1
			put_bit(0u); // class 0..3
			put_bit(0u); // v = 0
			put_bit(0u);
			return;
		}
		const uint8_t s = (val < 0) ? 1u : 0u;
		const uint32_t v = static_cast<uint32_t>(
			val < 0 ? -static_cast<int64_t>(val) : static_cast<int64_t>(val));
		put_bit(s);
		if (v < 4u) {
			put_bit(0u);
			put_bit(static_cast<uint8_t>((v >> 1u) & 1u));
			put_bit(static_cast<uint8_t>(v & 1u));
		} else if (v < 20u) {
			put_bit(1u);
			put_bit(0u);
			const uint32_t rem = v - 4u;
			for (int i = 3; i >= 0; --i) {
				put_bit(static_cast<uint8_t>((rem >> i) & 1u));
			}
		} else if (v < 84u) {
			put_bit(1u);
			put_bit(1u);
			put_bit(0u);
			const uint32_t rem = v - 20u;
			for (int i = 5; i >= 0; --i) {
				put_bit(static_cast<uint8_t>((rem >> i) & 1u));
			}
		} else if (v < 340u) {
			put_bit(1u);
			put_bit(1u);
			put_bit(1u);
			put_bit(0u);
			const uint32_t rem = v - 84u;
			for (int i = 7; i >= 0; --i) {
				put_bit(static_cast<uint8_t>((rem >> i) & 1u));
			}
		} else if (v < 4436u) {
			put_bit(1u);
			put_bit(1u);
			put_bit(1u);
			put_bit(1u);
			put_bit(0u);
			const uint32_t rem = v - 340u;
			for (int i = 11; i >= 0; --i) {
				put_bit(static_cast<uint8_t>((rem >> i) & 1u));
			}
		} else {
			for (int k = 0; k < 5; ++k) {
				put_bit(1u);
			}
			const uint32_t rem = v - 4436u;
			for (int i = 31; i >= 0; --i) {
				put_bit(static_cast<uint8_t>((rem >> i) & 1u));
			}
		}
	}

	void encode_iaid(std::vector<TestMqContext>& ctxs, uint32_t code_len, uint32_t sym_id)
	{
		uint32_t prev = 1u;
		for (uint32_t i = 0; i < code_len; ++i) {
			const uint8_t b = static_cast<uint8_t>((sym_id >> (code_len - 1u - i)) & 1u);
			encode(ctxs[prev & ((1u << code_len) - 1u)], b);
			prev = (prev << 1u) | b;
		}
	}

	[[nodiscard]] std::vector<uint8_t> finish(bool invert_bytes = true)
	{
		add_to_bitstream(a_ >> 1u, total_shifts_);
		const size_t min_bits = total_shifts_ + 32u;
		if (bits_.size() < min_bits) {
			bits_.resize(min_bits, 0u);
		}
		std::vector<uint8_t> out;
		size_t bit_idx = 0u;
		bool prev_ff = false;
		while (bit_idx < min_bits) {
			const uint32_t nbits = prev_ff ? 7u : 8u;
			uint8_t u_byte = 0u;
			for (uint32_t i = 0; i < nbits; ++i) {
				const uint8_t b = (bit_idx < bits_.size()) ? bits_[bit_idx++] : 0u;
				u_byte = static_cast<uint8_t>((u_byte << 1u) | (b & 1u));
			}
			uint8_t raw_byte = u_byte;
			if (invert_bytes) {
				raw_byte = prev_ff
					? static_cast<uint8_t>((u_byte ^ 0x7Fu) & 0x7Fu)
					: static_cast<uint8_t>(u_byte ^ 0xFFu);
			}
			out.push_back(raw_byte);
			prev_ff = (raw_byte == 0xFFu);
		}
		out.push_back(0xFFu);
		out.push_back(0xFFu);
		return out;
	}

private:
	void renorme() noexcept
	{
		do {
			a_ <<= 1u;
			++total_shifts_;
		} while ((a_ & 0x8000u) == 0u);
	}

	void add_to_bitstream(uint32_t val, size_t shift)
	{
		const size_t lsb_pos = shift + 14u;
		if (bits_.size() <= lsb_pos) {
			bits_.resize(lsb_pos + 1u, 0u);
		}
		uint32_t carry = 0u;
		const int max_k = (shift == 0u) ? 14 : 15;
		for (int k = 0; k <= max_k; ++k) {
			const size_t pos = lsb_pos - static_cast<size_t>(k);
			const uint32_t add_bit = (val >> k) & 1u;
			const uint32_t sum = static_cast<uint32_t>(bits_[pos]) + add_bit + carry;
			bits_[pos] = static_cast<uint8_t>(sum & 1u);
			carry = sum >> 1u;
		}
		size_t pos = lsb_pos - static_cast<size_t>(max_k);
		while (carry != 0u && pos > 0u) {
			--pos;
			const uint32_t sum = static_cast<uint32_t>(bits_[pos]) + carry;
			bits_[pos] = static_cast<uint8_t>(sum & 1u);
			carry = sum >> 1u;
		}
	}

	uint32_t a_ = 0x8000u;
	size_t total_shifts_ = 0u;
	std::vector<uint8_t> bits_;
};

// Encodes a template-2 arithmetic Generic Region into `enc`. With `skip`, a pixel whose skip entry is set is not
// coded (USESKIP, T.88 6.2.5.7) and must be 0 in `pixels_row_major`.
void encode_test_generic_region_t2(
	TestMqEncoder& enc,
	std::vector<TestMqContext>& gb_cx,
	uint32_t w,
	uint32_t h,
	int8_t atx0,
	int8_t aty0,
	const std::vector<uint8_t>& pixels_row_major,
	const std::vector<uint8_t>* skip = nullptr)
{
	auto get_px = [&](int32_t x, int32_t y) -> uint32_t {
		if (x < 0 || x >= static_cast<int32_t>(w) || y < 0 || y >= static_cast<int32_t>(h)) {
			return 0u;
		}
		return pixels_row_major[static_cast<size_t>(y) * w + static_cast<size_t>(x)] ? 1u : 0u;
	};
	for (uint32_t y = 0; y < h; ++y) {
		const int32_t iy = static_cast<int32_t>(y);
		for (uint32_t x = 0; x < w; ++x) {
			const int32_t ix = static_cast<int32_t>(x);
			if (skip != nullptr && (*skip)[static_cast<size_t>(y) * w + x] != 0u) {
				continue;
			}
			uint32_t ctx = 0u;
			ctx |= get_px(ix - 1, iy) << 0u;
			ctx |= get_px(ix - 2, iy) << 1u;
			ctx |= get_px(ix + atx0, iy + aty0) << 2u;
			ctx |= get_px(ix + 1, iy - 1) << 3u;
			ctx |= get_px(ix, iy - 1) << 4u;
			ctx |= get_px(ix - 1, iy - 1) << 5u;
			ctx |= get_px(ix - 2, iy - 1) << 6u;
			ctx |= get_px(ix + 1, iy - 2) << 7u;
			ctx |= get_px(ix, iy - 2) << 8u;
			ctx |= get_px(ix - 1, iy - 2) << 9u;
			enc.encode(gb_cx[ctx], static_cast<uint8_t>(get_px(ix, iy)));
		}
	}
}

void append_jbig2_segment(
	std::vector<uint8_t>& buf,
	uint32_t seg_num,
	uint8_t seg_type,
	std::span<const uint8_t> referred_to,
	uint8_t page_assoc,
	std::span<const uint8_t> payload)
{
	append_u32_be(buf, seg_num);
	buf.push_back(static_cast<uint8_t>(seg_type & 0x3Fu));
	buf.push_back(static_cast<uint8_t>((referred_to.size() & 0x07u) << 5u));
	for (uint8_t r : referred_to) {
		buf.push_back(r);
	}
	buf.push_back(page_assoc);
	append_u32_be(buf, static_cast<uint32_t>(payload.size()));
	buf.insert(buf.end(), payload.begin(), payload.end());
}

[[nodiscard]] std::vector<uint8_t> make_jbig2_page_info_payload(
	uint32_t width,
	uint32_t height,
	uint8_t flags = 0u)
{
	std::vector<uint8_t> p;
	append_u32_be(p, width);
	append_u32_be(p, height);
	append_u32_be(p, 72u);
	append_u32_be(p, 72u);
	p.push_back(flags);
	append_u16_be(p, 0u);
	return p;
}

} // namespace

TEST(PdfFilters, Jbig2Decode)
{
	// 1. Standalone JBIG2 file header + Page Information (48, 16x16) + Immediate Generic Region (38, MMR)
	// + End of Page (49) + End of File (51), matching the 16x16 Group 4 bitmap.
	{
		const std::string g4_16x16_bits =
			std::string("001") + "1011" + "000101" + "1" +
			"111" +
			"011" + "011" + "1" +
			"010" + "010" + "1" +
			"0001" + "1" +
			"11111111111" +
			"000000000001000000000001";
		const auto mmr_payload = pack_bitstring(g4_16x16_bits);

		std::vector<uint8_t> stream = {
			0x97u, 0x4Au, 0x42u, 0x32u, 0x0Du, 0x0Au, 0x1Au, 0x0Au,
			0x01u, // sequential organization, known page count
			0x00u, 0x00u, 0x00u, 0x01u, // 1 page
		};

		const auto page_info = make_jbig2_page_info_payload(16u, 16u, 0u);
		append_jbig2_segment(stream, 0u, 48u, {}, 1u, page_info);

		std::vector<uint8_t> gr_payload;
		append_u32_be(gr_payload, 16u); // width
		append_u32_be(gr_payload, 16u); // height
		append_u32_be(gr_payload, 0u);  // x
		append_u32_be(gr_payload, 0u);  // y
		gr_payload.push_back(0u);       // OR comb op
		gr_payload.push_back(0x01u);    // MMR = 1
		gr_payload.insert(gr_payload.end(), mmr_payload.begin(), mmr_payload.end());
		append_jbig2_segment(stream, 1u, 38u, {}, 1u, gr_payload);

		append_jbig2_segment(stream, 2u, 49u, {}, 1u, {}); // End of Page
		append_jbig2_segment(stream, 3u, 51u, {}, 0u, {}); // End of File

		auto dec = decode_jbig2(stream);
		RECTO_ASSERT_OK(dec);
		ASSERT_EQ(dec->size(), 32u);
		EXPECT_EQ((*dec)[0], 0xF0u);
		EXPECT_EQ((*dec)[1], 0x0Fu);

		// An indirect /JBIG2Globals that resolves to null is an absent entry, as a direct null is (ISO 32000-1
		// section 7.3.9): the image decodes the same.
		const IndirectObjectResolver to_null = [](IndirectRef) -> PdfResult<PdfValue> { return PdfValue(PdfNull{}); };
		PdfDict null_globals;
		null_globals.set("JBIG2Globals", PdfValue(IndirectRef{42u, 0u}));
		auto with_null_globals = decode_jbig2(stream, &null_globals, kMaxDecodedStreamBytes, &to_null);
		RECTO_ASSERT_OK(with_null_globals);
		EXPECT_EQ(*with_null_globals, *dec);
		EXPECT_EQ((*dec)[4], 0xF8u);
		EXPECT_EQ((*dec)[5], 0x07u);
		EXPECT_EQ((*dec)[8], 0xFFu);
		EXPECT_EQ((*dec)[9], 0xFFu);
	}

	// 2. Immediate Generic Region (38/39) using QM Arithmetic templates 0..3 and TPGDON.
	for (uint8_t tmpl = 0u; tmpl <= 3u; ++tmpl) {
		for (bool tpgdon : {false, true}) {
			std::vector<uint8_t> stream;
			const auto page_info = make_jbig2_page_info_payload(8u, 4u, 0u);
			append_jbig2_segment(stream, 0u, 48u, {}, 1u, page_info);

			std::vector<uint8_t> gr;
			append_u32_be(gr, 8u);
			append_u32_be(gr, 4u);
			append_u32_be(gr, 0u);
			append_u32_be(gr, 0u);
			gr.push_back(0u);
			const uint8_t gr_flags = static_cast<uint8_t>(
				((tmpl & 0x03u) << 1u) | (tpgdon ? 0x08u : 0x00u));
			gr.push_back(gr_flags);
			if (tmpl == 0u) {
				const int8_t at0[8] = {3, -1, -3, -1, 2, -2, -2, -2};
				gr.insert(
					gr.end(),
					reinterpret_cast<const uint8_t*>(at0),
					reinterpret_cast<const uint8_t*>(at0) + 8);
			} else {
				const int8_t at1[2] = {3, -1};
				gr.insert(
					gr.end(),
					reinterpret_cast<const uint8_t*>(at1),
					reinterpret_cast<const uint8_t*>(at1) + 2);
			}
			// With no coded data at all the region is damaged, not a decoded bitmap (T.88 Annex E reads 0xFF past
			// the end of real data, but a region needs some).
			{
				std::vector<uint8_t> empty_stream = stream;
				append_jbig2_segment(empty_stream, 1u, 39u, {}, 1u, gr);
				append_jbig2_segment(empty_stream, 2u, 49u, {}, 1u, {});
				RECTO_EXPECT_ERR(decode_jbig2(empty_stream), ErrorCode::DamagedFormat);
			}
			gr.insert(gr.end(), 16u, 0xFFu);
			append_jbig2_segment(stream, 1u, 39u, {}, 1u, gr);
			append_jbig2_segment(stream, 2u, 49u, {}, 1u, {});

			auto dec = decode_jbig2(stream);
			RECTO_ASSERT_OK(dec);
			ASSERT_EQ(dec->size(), 4u);
			if (tpgdon) {
				EXPECT_EQ((*dec)[0], 0xFFu);
				EXPECT_EQ((*dec)[2], (*dec)[1]);
			} else {
				EXPECT_EQ((*dec)[0], 0x00u);
			}
		}
	}

	// 3. Non-trivial Symbol Dictionary (segment 0) in /JBIG2Globals resolved via IndirectRef +
	// Text Region (segment 6) with 2 glyph instances and non-zero SBDSOFFSET +
	// multi-bitplane (GRAYMAX = 3, 2 bitplanes) Pattern Dictionary (segment 16) +
	// Halftone Region (segment 22) in both MMR and arithmetic modes.
	{
		// Build a globals stream containing:
		// - Segment 0: Symbol Dictionary (template 2, SDNUMEXSYMS = 2, SDNUMNEWSYMS = 2)
		//   exporting two 4x2 symbols:
		//   * Symbol 0 (4x2): row 0 = [1, 1, 0, 0], row 1 = [1, 1, 0, 0]
		//   * Symbol 1 (4x2): row 0 = [0, 0, 1, 1], row 1 = [0, 0, 1, 1]
		// - Segment 1: Pattern Dictionary (seg_type = 16, MMR = 1, 4x2 patterns, GRAYMAX = 3 -> 16x2 collective):
		//   * Pattern 0 (cols 0..3):   all 0 (white)
		//   * Pattern 1 (cols 4..7):   all 0 (white)
		//   * Pattern 2 (cols 8..11):  all 0 (white)
		//   * Pattern 3 (cols 12..15): all 1 (black)
		std::vector<uint8_t> globals_bytes;
		{
			TestMqEncoder sd_enc;
			std::vector<TestMqContext> gb_cx(1024u);
			std::vector<TestMqContext> iadh(512u);
			std::vector<TestMqContext> iadw(512u);
			std::vector<TestMqContext> iaex(512u);

			// Height class 1: delta_h = +2 -> hc_height = 2
			sd_enc.encode_arith_int(iadh, 2);
			// Symbol 0: delta_w = +4 -> sym_w = 4
			sd_enc.encode_arith_int(iadw, 4);
			const std::vector<uint8_t> sym0_px = {
				1u, 1u, 0u, 0u,
				1u, 1u, 0u, 0u,
			};
			encode_test_generic_region_t2(sd_enc, gb_cx, 4u, 2u, 2, -1, sym0_px);

			// Symbol 1: delta_w = 0 -> sym_w = 4
			sd_enc.encode_arith_int(iadw, 0);
			const std::vector<uint8_t> sym1_px = {
				0u, 0u, 1u, 1u,
				0u, 0u, 1u, 1u,
			};
			encode_test_generic_region_t2(sd_enc, gb_cx, 4u, 2u, 2, -1, sym1_px);

			// End of height class: IADW = OOB
			sd_enc.encode_arith_int(iadw, 0, /*is_oob=*/true);

			// IAEX export flags: skip 0 (ex_flag = 0), export 2 (ex_flag = 1)
			sd_enc.encode_arith_int(iaex, 0);
			sd_enc.encode_arith_int(iaex, 2);

			const auto sd_arith = sd_enc.finish();
			std::vector<uint8_t> sd_payload;
			append_u16_be(sd_payload, 0x0800u); // SDHUFF=0, SDREFAGG=0, SDTEMPLATE=2 (bits 10..11 = 2)
			sd_payload.push_back(2u);           // SDATX1 = 2
			sd_payload.push_back(static_cast<uint8_t>(-1)); // SDATY1 = -1
			append_u32_be(sd_payload, 2u); // SDNUMEXSYMS = 2
			append_u32_be(sd_payload, 2u); // SDNUMNEWSYMS = 2
			sd_payload.insert(sd_payload.end(), sd_arith.begin(), sd_arith.end());
			append_jbig2_segment(globals_bytes, 0u, 0u, {}, 0u, sd_payload);

			// Pattern dictionary: 4 patterns of 4x2 (collective 16x2, GRAYMAX = 3 -> 2 bitplanes!):
			// Patterns 0..2 (cols 0..11) are white (12W = 001000), Pattern 3 (cols 12..15) is black (4B = 011).
			// Row 0: H(001) + W12(001000) + B4(011); Row 1: V0(1) + V0(1); EOFB.
			const auto pat_mmr = pack_bitstring(
				std::string("001") + "001000" + "011" +
				"11" +
				"000000000001000000000001");
			std::vector<uint8_t> pd_payload;
			pd_payload.push_back(0x01u); // HDMMR = 1
			pd_payload.push_back(4u);    // HDPW = 4
			pd_payload.push_back(2u);    // HDPH = 2
			append_u32_be(pd_payload, 3u); // GRAYMAX = 3 (4 patterns -> gs_bpp = 2 bitplanes)
			pd_payload.insert(pd_payload.end(), pat_mmr.begin(), pat_mmr.end());
			append_jbig2_segment(globals_bytes, 1u, 16u, {}, 0u, pd_payload);
		}

		// Page stream (16x2 bitmap = 4 bytes):
		// - Segment 2: Page Information (16x2)
		// - Segment 3: Immediate Text Region (seg_type = 6, 8x2 at x=0, y=0, SBNUMINSTANCES = 2,
		//              REFCORNER = 1 (TOPLEFT), SBDSOFFSET = +2):
		//              * Instance 0: Symbol 0 (4x2, [1,1,0,0]) at x = 0 (curs becomes 0 + 4 - 1 = 3)
		//              * Instance 1: IDS = -1 -> curs = 3 + (-1) + SBDSOFFSET(2) = 4!
		//                Places Symbol 1 (4x2, [0,0,1,1]) at x = 4!
		//              Resulting 8x2 text region on cols 0..7: [1, 1, 0, 0, 0, 0, 1, 1] = 0xC3 in JBIG2 -> 0x3C in PDF!
		// - Segment 4: Immediate Halftone Region (seg_type = 22, 4x2 at x=8, y=0, MMR = 1, 2 bitplanes):
		//              Selects pattern 3 (Gray-code: bitplane 1 = 1, bitplane 0 = 0, since binary 3 = 11_2 -> Gray = 10_2!)
		//              Wait: Gray-to-binary is b_1 = g_1, b_0 = b_1 ^ g_0! So to get pattern 3 (b_1 = 1, b_0 = 1),
		//              Gray code is g_1 = 1, g_0 = 0!
		// - Segment 5: Immediate Halftone Region (seg_type = 22, 4x2 at x=12, y=0, MMR = 0 arithmetic, 2 bitplanes):
		//              Also selects pattern 3 (g_1 = 1, g_0 = 0) at x=12..15!
		std::vector<uint8_t> page_bytes;
		append_jbig2_segment(page_bytes, 2u, 48u, {}, 1u, make_jbig2_page_info_payload(16u, 2u, 0u));

		// Segment 3: Immediate Text Region
		{
			TestMqEncoder tr_enc;
			std::vector<TestMqContext> iadt(512u);
			std::vector<TestMqContext> iafs(512u);
			std::vector<TestMqContext> iads(512u);
			std::vector<TestMqContext> iaid(2u);

			tr_enc.encode_arith_int(iadt, 0); // initial stript = 0
			tr_enc.encode_arith_int(iadt, 0); // strip dt = 0 -> stript = 0
			tr_enc.encode_arith_int(iafs, 0); // dfs = 0 -> firsts = 0, curs = 0
			tr_enc.encode_iaid(iaid, 1u, 0u); // Instance 0: Symbol 0 at x = 0 (curs becomes 3)
			tr_enc.encode_arith_int(iads, -1); // IDS = -1 -> curs = 3 + (-1) + SBDSOFFSET(2) = 4
			tr_enc.encode_iaid(iaid, 1u, 1u); // Instance 1: Symbol 1 at x = 4
			const auto tr_arith = tr_enc.finish();

			std::vector<uint8_t> tr_payload;
			append_u32_be(tr_payload, 8u); // width = 8
			append_u32_be(tr_payload, 2u); // height = 2
			append_u32_be(tr_payload, 0u); // x = 0
			append_u32_be(tr_payload, 0u); // y = 0
			tr_payload.push_back(0u);      // OR comb op
			// sbr_flags: REFCORNER = 1 (bits 4..5 = 1 -> 0x0010), SBDSOFFSET = +2 (bits 10..14 = 2 -> 0x0800)
			append_u16_be(tr_payload, 0x0810u);
			append_u32_be(tr_payload, 2u); // SBNUMINSTANCES = 2
			tr_payload.insert(tr_payload.end(), tr_arith.begin(), tr_arith.end());
			const uint8_t ref0[1] = {0u};
			append_jbig2_segment(page_bytes, 3u, 6u, ref0, 1u, tr_payload);
		}

		// Segment 4: MMR Halftone Region (2 bitplanes: plane 1 = 1 [black], plane 0 = 0 [white] -> Gray 10_2 = binary 3)
		{
			// Plane 1 (1x1 = 1): H(001) + W0(00110101) + B1(010) + EOFB, padded from 38 to 40 bits: each MMR plane
			// ends on a byte boundary (T.88 6.2.6).
			// Plane 0 (1x1 = 0): V0(1) + EOFB
			const auto grid_mmr_2planes = pack_bitstring(
				std::string("001") + "00110101" + "010" + "000000000001000000000001" + "00" +
				"1" + "000000000001000000000001");
			std::vector<uint8_t> ht_payload;
			append_u32_be(ht_payload, 4u); // width = 4
			append_u32_be(ht_payload, 2u); // height = 2
			append_u32_be(ht_payload, 8u); // x = 8
			append_u32_be(ht_payload, 0u); // y = 0
			ht_payload.push_back(0u);      // OR comb op
			ht_payload.push_back(0x01u);   // HTMMR = 1
			append_u32_be(ht_payload, 1u); // HGW = 1
			append_u32_be(ht_payload, 1u); // HGH = 1
			append_u32_be(ht_payload, 0u); // HGX = 0
			append_u32_be(ht_payload, 0u); // HGY = 0
			append_u16_be(ht_payload, 0x0400u); // HRX
			append_u16_be(ht_payload, 0u);      // HRY
			ht_payload.insert(ht_payload.end(), grid_mmr_2planes.begin(), grid_mmr_2planes.end());
			const uint8_t ref1[1] = {1u};
			append_jbig2_segment(page_bytes, 4u, 22u, ref1, 1u, ht_payload);
		}

		// Segment 5: Arithmetic Halftone Region (HTMMR = 0, HTTEMPLATE = 2 -> fixed AT {2, -1} with no AT header bytes)
		{
			TestMqEncoder ht_enc;
			std::vector<TestMqContext> ht_cx(1024u);
			// Plane 1 (1x1 = 1), Plane 0 (1x1 = 0) -> Gray 10_2 = binary 3 (Pattern 3 = all black)
			encode_test_generic_region_t2(ht_enc, ht_cx, 1u, 1u, 2, -1, {1u});
			encode_test_generic_region_t2(ht_enc, ht_cx, 1u, 1u, 2, -1, {0u});
			const auto ht_arith = ht_enc.finish();

			std::vector<uint8_t> ht_payload;
			append_u32_be(ht_payload, 4u);  // width = 4
			append_u32_be(ht_payload, 2u);  // height = 2
			append_u32_be(ht_payload, 12u); // x = 12
			append_u32_be(ht_payload, 0u);  // y = 0
			ht_payload.push_back(0u);       // OR comb op
			ht_payload.push_back(0x04u);    // HTMMR = 0, HTTEMPLATE = 2 (bits 1..2 = 2)
			append_u32_be(ht_payload, 1u);  // HGW = 1
			append_u32_be(ht_payload, 1u);  // HGH = 1
			append_u32_be(ht_payload, 0u);  // HGX = 0
			append_u32_be(ht_payload, 0u);  // HGY = 0
			append_u16_be(ht_payload, 0x0400u); // HRX
			append_u16_be(ht_payload, 0u);      // HRY
			ht_payload.insert(ht_payload.end(), ht_arith.begin(), ht_arith.end());
			const uint8_t ref1[1] = {1u};
			append_jbig2_segment(page_bytes, 5u, 22u, ref1, 1u, ht_payload);
		}

		append_jbig2_segment(page_bytes, 6u, 49u, {}, 1u, {});

		// Store /JBIG2Globals as an IndirectRef (42 0 R) and resolve it via IndirectObjectResolver!
		PdfDict parms;
		parms.set("JBIG2Globals", PdfValue(IndirectRef{42u, 0u}));

		PdfDict stm_dict;
		stm_dict.set("Filter", PdfValue(PdfName("JBIG2Decode")));
		stm_dict.set("DecodeParms", PdfValue(std::move(parms)));

		// Without a resolver, an unresolved IndirectRef in /JBIG2Globals must return DamagedFormat.
		RECTO_EXPECT_ERR(decode_stream(page_bytes, stm_dict), ErrorCode::DamagedFormat);

		const IndirectObjectResolver resolver = [&](IndirectRef ref) -> PdfResult<PdfValue> {
			if (ref.obj_num == 42u && ref.gen_num == 0u) {
				PdfStream globals_stm;
				globals_stm.raw_bytes = globals_bytes;
				return PdfValue(std::move(globals_stm));
			}
			return make_pdf_error(ErrorCode::DamagedFormat, "Unexpected object reference");
		};

		auto dec = decode_stream(page_bytes, stm_dict, kMaxDecodedStreamBytes, &resolver);
		RECTO_ASSERT_OK(dec);
		ASSERT_EQ(dec->size(), 4u); // 16x2 = 2 bytes per row * 2 rows = 4 bytes
		// The decode budget charges each retained bitmap's object as well as its pixels: this page's few symbols,
		// patterns and regions fit a 256-byte ceiling by pixel bytes alone but not with their objects counted.
		RECTO_EXPECT_ERR(decode_stream(page_bytes, stm_dict, 256u, &resolver), ErrorCode::DecompressionLimitExceeded);
		RECTO_ASSERT_OK(decode_stream(page_bytes, stm_dict, 4096u, &resolver));
		// Cols 0..7 (Text Region): [1, 1, 0, 0, 0, 0, 1, 1] in JBIG2 -> ~0xC3 = 0x3C in PDF DeviceGray
		// Cols 8..11 (MMR Halftone Pattern 3) + Cols 12..15 (Arith Halftone Pattern 3): all 1s -> 0x00 in PDF DeviceGray
		EXPECT_EQ((*dec)[0], 0x3Cu);
		EXPECT_EQ((*dec)[1], 0x00u);
		EXPECT_EQ((*dec)[2], 0x3Cu);
		EXPECT_EQ((*dec)[3], 0x00u);

		// The globals stream's own /Filter may be indirect too: its pipeline keeps the caller's resolver.
		std::string globals_hex;
		static constexpr char kHex[] = "0123456789ABCDEF";
		for (const uint8_t b : globals_bytes) {
			globals_hex += kHex[b >> 4u];
			globals_hex += kHex[b & 0x0Fu];
		}
		globals_hex += '>';
		const IndirectObjectResolver hex_resolver = [&](IndirectRef ref) -> PdfResult<PdfValue> {
			if (ref.obj_num == 42u && ref.gen_num == 0u) {
				PdfStream globals_stm;
				globals_stm.raw_bytes.assign(globals_hex.begin(), globals_hex.end());
				globals_stm.dict.set("Filter", PdfValue(IndirectRef{43u, 0u}));
				return PdfValue(std::move(globals_stm));
			}
			if (ref.obj_num == 43u && ref.gen_num == 0u) {
				return PdfValue(PdfName("ASCIIHexDecode"));
			}
			return make_pdf_error(ErrorCode::DamagedFormat, "Unexpected object reference");
		};
		auto hex_dec = decode_stream(page_bytes, stm_dict, kMaxDecodedStreamBytes, &hex_resolver);
		RECTO_ASSERT_OK(hex_dec);
		EXPECT_EQ(*hex_dec, *dec);

		// A /JBIG2Globals stream with recursive /Filter /JBIG2Decode must be rejected with DamagedFormat.
		const IndirectObjectResolver recursive_resolver = [&](IndirectRef ref) -> PdfResult<PdfValue> {
			if (ref.obj_num == 42u && ref.gen_num == 0u) {
				PdfStream globals_stm;
				globals_stm.dict.set("Filter", PdfValue(PdfName("JBIG2Decode")));
				globals_stm.raw_bytes = globals_bytes;
				return PdfValue(std::move(globals_stm));
			}
			return make_pdf_error(ErrorCode::DamagedFormat, "Unexpected object reference");
		};
		RECTO_EXPECT_ERR(
			decode_stream(page_bytes, stm_dict, kMaxDecodedStreamBytes, &recursive_resolver),
			ErrorCode::DamagedFormat);
	}

	// 4. Reject malformed segment headers, truncated segment lengths, and indeterminate length on Page Info.
	{
		const std::array<uint8_t, 5> too_short = {0x00, 0x00, 0x00, 0x01, 0x30};
		RECTO_EXPECT_ERR(decode_jbig2(too_short), ErrorCode::DamagedFormat);

		// Segment claiming 1024 bytes when only 4 bytes follow.
		std::vector<uint8_t> trunc_seg;
		append_u32_be(trunc_seg, 0u);
		trunc_seg.push_back(48u);
		trunc_seg.push_back(0u);
		trunc_seg.push_back(1u);
		append_u32_be(trunc_seg, 1024u);
		trunc_seg.insert(trunc_seg.end(), 4u, 0u);
		RECTO_EXPECT_ERR(decode_jbig2(trunc_seg), ErrorCode::DamagedFormat);

		// Segment type 48 with indeterminate length 0xFFFFFFFF -> rejected.
		std::vector<uint8_t> indet_page_info;
		append_u32_be(indet_page_info, 0u);
		indet_page_info.push_back(48u);
		indet_page_info.push_back(0u);
		indet_page_info.push_back(1u);
		append_u32_be(indet_page_info, 0xFFFFFFFFu);
		RECTO_EXPECT_ERR(decode_jbig2(indet_page_info), ErrorCode::DamagedFormat);

		// Indeterminate-length Generic Region (seg_type = 38, len = 0xFFFFFFFF) shorter than 18 + AT + 6 trailer bytes -> rejected cleanly without underflow.
		std::vector<uint8_t> short_indet_gr;
		append_jbig2_segment(short_indet_gr, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 2u, 0u));
		append_u32_be(short_indet_gr, 1u);
		short_indet_gr.push_back(38u);
		short_indet_gr.push_back(0u);
		short_indet_gr.push_back(1u);
		append_u32_be(short_indet_gr, 0xFFFFFFFFu);
		short_indet_gr.insert(short_indet_gr.end(), 18u, 0u); // flags=0 (MMR=0, template=0 -> needs 18+8+6=32 bytes, ends with 00 00)
		short_indet_gr.push_back(0x00u);
		short_indet_gr.push_back(0x00u);
		append_u32_be(short_indet_gr, 2u);
		RECTO_EXPECT_ERR(decode_jbig2(short_indet_gr), ErrorCode::DamagedFormat);
	}

	// 5. Immediate Generic Refinement Region (seg_type = 42, template 1 + TPGRON) and
	// Huffman-coded Symbol Dictionary (sd_huff = 1) + Huffman-coded Text Region (sb_huff = 1).
	{
		// (a) Immediate Generic Refinement Region (seg_type = 42, template 1, TPGRON = 0)
		// refining an 8x2 page bitmap (initially row 0 = 0x0F in PDF, row 1 = 0xFF in PDF):
		// With an all-0xFF arithmetic stream (MPS = 0), every refined pixel is 0 (white -> 0xFF in PDF),
		// proving that segment 42 decodes via decode_jbig2_refinement_region and replaces the page region.
		std::vector<uint8_t> grr_stream;
		append_jbig2_segment(grr_stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 2u, 0u));

		// Segment 1: Immediate Generic Region (MMR) setting row 0 = 4 black, 4 white in JBIG2 (0x0F in PDF), row 1 = 8 white (0xFF in PDF).
		const auto mmr_8x2 = pack_bitstring(
			std::string("001") + "00110101" + "011" + "1011" + // Row 0: 0W, 4B, 4W
			"0001" + "1" +                                     // Row 1: Pass + V0 -> 8W
			"000000000001000000000001");
		std::vector<uint8_t> gr_payload;
		append_u32_be(gr_payload, 8u);
		append_u32_be(gr_payload, 2u);
		append_u32_be(gr_payload, 0u);
		append_u32_be(gr_payload, 0u);
		gr_payload.push_back(4u); // REPLACE
		gr_payload.push_back(0x01u); // MMR = 1
		gr_payload.insert(gr_payload.end(), mmr_8x2.begin(), mmr_8x2.end());
		append_jbig2_segment(grr_stream, 1u, 38u, {}, 1u, gr_payload);

		// Segment 2: Immediate Generic Refinement Region (seg_type = 42, referring to page bitmap, template 1, TPGRON = 0)
		// Refine the 8x2 page bitmap (initially {0x0F, 0xFF} in PDF) with {0xFF, 0xFF} MQ termination marker:
		// Under ISO/IEC 14492 Table E.1, state 0 has Qe = 0x5601 so the 2nd decode in the same context triggers
		// a conditional MPS/LPS exchange when C = 0, deterministically refining {0x0F, 0xFF} -> {0x16, 0x57}.
		std::vector<uint8_t> grr_payload;
		append_u32_be(grr_payload, 8u);
		append_u32_be(grr_payload, 2u);
		append_u32_be(grr_payload, 0u);
		append_u32_be(grr_payload, 0u);
		grr_payload.push_back(4u); // REPLACE
		grr_payload.push_back(0x01u); // GRTEMPLATE = 1 (bit 0 = 1), TPGRON = 0 (bit 1 = 0)
		grr_payload.push_back(0xFFu);
		grr_payload.push_back(0xFFu);
		append_jbig2_segment(grr_stream, 2u, 42u, {}, 1u, grr_payload);
		append_jbig2_segment(grr_stream, 3u, 49u, {}, 1u, {});

		auto dec_grr = decode_jbig2(grr_stream);
		RECTO_ASSERT_OK(dec_grr);
		ASSERT_EQ(dec_grr->size(), 2u);
		EXPECT_EQ((*dec_grr)[0], 0x16u);
		EXPECT_EQ((*dec_grr)[1], 0x57u);

		// (b) Huffman Symbol Dictionary (SDHUFF = 1, SDHUFFDH = 3 [custom seg 53], SDHUFFDW = 1 [B.3], SDHUFFBMSIZE = 0 [B.1])
		// + Huffman Text Region (SBHUFF = 1, SBHUFFFS = 1 [B.7], SBHUFFDS = 1 [B.9], SBHUFFDT = 1 [B.12])
		// with mandatory 35-runcode SBSYMCODES symbol ID Huffman table (ITU-T T.88 section 7.4.3.1.7).
		std::vector<uint8_t> huff_stream;
		append_jbig2_segment(huff_stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 2u, 0u));

		// Segment 1: Custom Huffman Table (seg_type = 53, ITU-T T.88 section 7.4.2):
		// HTOOB = 0, HTPS = 2, HTRS = 2 (ct_flags = 0x12), HTLOW = 1, HTHIGH = 3:
		// - Line 0 [1..2]: pref_len = 1 ("01"), range_len = 1 ("01") -> prefix "0" + 1-bit offset
		// - Lower line (<= 0): pref_len = 2 ("10")
		// - Upper line (>= 3): pref_len = 2 ("10")
		std::vector<uint8_t> ct_payload = {0x12u};
		append_u32_be(ct_payload, 1u); // HTLOW = 1
		append_u32_be(ct_payload, 3u); // HTHIGH = 3
		ct_payload.push_back(0x5Au);   // "01" + "01" + "10" + "10"
		append_jbig2_segment(huff_stream, 1u, 53u, {}, 1u, ct_payload);

		// Segment 2: Huffman Symbol Dictionary referencing custom table Segment 1 for SDHUFFDH (= 3)
		// and using Table B.3 for SDHUFFDW (= 1), exporting 2 symbols of width 4 and height 2:
		// - DH = +2 (custom table line 0: prefix "0" + 1-bit offset "1" = 2 bits) -> hc_height = 2
		// - Sym 0 DW = +4 (Table B.3: {3, 4, 3} prefix "1110" + 3-bit offset "001" = 7 bits) -> sym_w = 4
		// - Sym 1 DW = +0 (Table B.3: {0, 1, 0} prefix "0" = 1 bit) -> sym_w = 4
		// - DW = OOB (Table B.3: {0, 6, 0, oob} prefix "111110" = 6 bits) -> end of height class
		// - Collective BMSIZE = 0 (uncompressed 8x2 = 2 bytes: Table B.1 prefix "0" + 4-bit "0000" = 5 bits)
		// - Total header bits = 2 + 7 + 1 + 6 + 5 = 21 bits; pad with "000" -> 24 bits (3 bytes)
		// - Uncompressed 8x2 collective bitmap: row 0 = 0xAA, row 1 = 0x55 (16 bits)
		// - Export flags (Table B.1): skip 0 ("00000"), export 2 ("00010") + pad "000000"
		const auto sd_huff_bits = pack_bitstring(
			std::string("01") + "1110001" + "0" + "111110" + "00000" + "000" +
			"10101010" + "01010101" +
			"00000" + "00010" + "000000");
		std::vector<uint8_t> sd_huff_payload;
		// SDHUFF = 1 (bit 0), SDHUFFDH = 3 custom (bits 2..3 = 3), SDHUFFDW = 1 B.3 (bits 4..5 = 1) -> 0x001Du
		append_u16_be(sd_huff_payload, 0x001Du);
		append_u32_be(sd_huff_payload, 2u); // SDNUMEXSYMS = 2
		append_u32_be(sd_huff_payload, 2u); // SDNUMNEWSYMS = 2
		sd_huff_payload.insert(sd_huff_payload.end(), sd_huff_bits.begin(), sd_huff_bits.end());
		const uint8_t ref_ct[1] = {1u};
		append_jbig2_segment(huff_stream, 2u, 0u, ref_ct, 1u, sd_huff_payload);

		// Segment 3: Huffman Text Region (2 instances: Symbol 0 at x=0, Symbol 1 at x=4):
		// - Mandatory 35-runcode table (35 * 4 = 140 bits): runcode 1 has pref_len=1 ("0001"), all other 34 have pref_len=0 ("0000")
		// - 2 symbol code lengths using runcode 1 (prefix "0"): "0" (sym 0 len = 1) + "0" (sym 1 len = 1) = 2 bits
		// - Align to byte boundary: 140 + 2 = 142 bits -> pad with "00" (144 bits = 18 bytes)
		// - Initial STRIPT = 1 (Table B.12: prefix "0") -> stript = -1
		// - Strip DT = 1 (Table B.12: prefix "0") -> stript = -1 + 1 = 0
		// - First S (DFS = 0, Table B.7: {0, 4, 5} prefix "1011" + 5-bit "00000") -> firsts = 0, curs = 0
		// - Instance 0: Symbol ID 0 (prefix "0") -> draws at x=0..3, curs becomes 0 + (4 - 1) = 3
		// - Instance 1: IDS = 1 (Table B.9: {1, 3, 1} prefix "011" + 1-bit "0") -> curs becomes 3 + 1 = 4; Symbol ID 1 (prefix "1") -> draws at x=4..7
		std::string runcode_hdr = "0000" "0001";
		for (int i = 2; i < 35; ++i) {
			runcode_hdr += "0000";
		}
		runcode_hdr += "00" "00"; // two '0' bits for sym 0/1 lengths + two '0' bits byte-alignment padding
		const auto tr_huff_bits = pack_bitstring(
			runcode_hdr +
			"0" + "0" + "101100000" + "0" + "0110" + "1" + "000000");
		std::vector<uint8_t> tr_huff_payload;
		append_u32_be(tr_huff_payload, 8u);
		append_u32_be(tr_huff_payload, 2u);
		append_u32_be(tr_huff_payload, 0u);
		append_u32_be(tr_huff_payload, 0u);
		tr_huff_payload.push_back(0u); // OR
		append_u16_be(tr_huff_payload, 0x0011u); // SBHUFF = 1 (bit 0), REFCORNER = 1 TOPLEFT (bits 4..5 = 1)
		// SBHUFFFS = 1 [B.7] (bits 0..1 = 1), SBHUFFDS = 1 [B.9] (bits 2..3 = 1), SBHUFFDT = 1 [B.12] (bits 4..5 = 1) -> 0x0015u
		append_u16_be(tr_huff_payload, 0x0015u);
		append_u32_be(tr_huff_payload, 2u);      // SBNUMINSTANCES = 2
		tr_huff_payload.insert(tr_huff_payload.end(), tr_huff_bits.begin(), tr_huff_bits.end());
		const uint8_t ref_sd[1] = {2u};
		append_jbig2_segment(huff_stream, 3u, 6u, ref_sd, 1u, tr_huff_payload);
		append_jbig2_segment(huff_stream, 4u, 49u, {}, 1u, {});

		auto dec_huff = decode_jbig2(huff_stream);
		RECTO_ASSERT_OK(dec_huff);
		ASSERT_EQ(dec_huff->size(), 2u);
		// JBIG2 row 0 = 0xAA, row 1 = 0x55 -> PDF DeviceGray (0=black, 1=white): ~0xAA = 0x55, ~0x55 = 0xAA
		EXPECT_EQ((*dec_huff)[0], 0x55u);
		EXPECT_EQ((*dec_huff)[1], 0xAAu);

		// 5c. Multi-symbol refinement/aggregate coding (`SDREFAGG = 1`, `REFAGGNINST = 2`, ITU-T T.88 §6.5.8.2):
		// Verify that a Symbol Dictionary with `SDHUFF = 1` and `SDREFAGG = 1` aggregates 2 symbols from an imported
		// dictionary (`Segment 2` above: Symbol 0 = 4x2, Symbol 1 = 4x2) into a single 8x2 symbol via `decode_text_region`.
		std::vector<uint8_t> agg_stream;
		append_jbig2_segment(agg_stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 2u, 0u));
		append_jbig2_segment(agg_stream, 1u, 53u, {}, 1u, ct_payload);
		append_jbig2_segment(agg_stream, 2u, 0u, ref_ct, 1u, sd_huff_payload);

		// Segment 3: Symbol Dictionary referencing Segment 2 (2 imported symbols), producing 1 new symbol (8x2) with `REFAGGNINST = 2`:
		// - `SDHUFF = 1` (bit 0), `SDREFAGG = 1` (bit 1), `SDHUFFDH = 0` [B.4] (bits 2..3 = 0), `SDHUFFDW = 1` [B.3] (bits 4..5 = 1), `SDHUFFAGGINST = 0` [B.1] (bits 8..9 = 0) -> `0x0013u`
		// - DH = +2 (Table B.4: {2, 2, 0} prefix "10" = 2 bits) -> hc_height = 2
		// - Sym 0 DW = +8 (Table B.3: {3, 4, 3} prefix "1110" + 3-bit offset "101" = 7 bits) -> sym_w = 8
		// - REFAGGNINST = 2 (Table B.1: {0, 1, 4} prefix "0" + 4-bit offset "0010" = 5 bits)
		// - Because `REFAGGNINST > 1` (`2 > 1`) and `SDHUFF = 1` (ITU-T T.88 §6.5.8.2.1, Table 17 `REFCORNER = TOPLEFT`, & §6.5.8.2.3):
		//   - Fixed tables B.6 (FS), B.8 (DS), B.11 (DT), `REFCORNER = 1` (`TOPLEFT`), and fixed-length `sym_code_len = 2`-bit symbol IDs:
		//     - Initial STRIPT = 1 (Table B.11: `{1, 1, 0}` prefix `"0"`) -> stript = -1
		//     - Strip DT = 1 (Table B.11: `{1, 1, 0}` prefix `"0"`) -> stript = -1 + 1 = 0 (`TOPLEFT` top row of 8x2 symbol)
		//     - First S (DFS = 0, Table B.6: `{0, 2, 7}` prefix `"00"` + 7-bit `"0000000"`) -> firsts = 0, curs = 0
		//     - Instance 0: Symbol ID 0 (`"00"`, 2 bits), R_I = 0 (`"0"`) -> draws at x=0..3, y=0..1, curs becomes 0 + (4 - 1) = 3
		//     - Instance 1: IDS = 1 (Table B.8: `{0, 2, 1}` prefix `"00"` + 1-bit `"1"`) -> curs becomes 4; Symbol ID 1 (`"01"`, 2 bits), R_I = 0 (`"0"`) -> draws at x=4..7, y=0..1
		//     - Strip-ending IADS = OOB (Table B.8: `{0, 2, 0, 0, false, true}` prefix `"01"` = 2 bits)
		// - End of height class DW = OOB (Table B.3: prefix "111110" = 6 bits)
		// - Export flags (Table B.1): skip 2 imported ("00010", 5 bits), export 1 new ("00001", 5 bits) + pad `"0000"`
		const auto sd_agg_bits = pack_bitstring(
			std::string("10") + "1110101" + "00010" +
			"0" + "0" + "000000000" + "000" + "001" + "010" + "01" +
			"111110" + "00010" + "00001" + "0000");
		std::vector<uint8_t> sd_agg_payload;
		append_u16_be(sd_agg_payload, 0x0013u); // SDHUFF = 1, SDREFAGG = 1, SDHUFFDH = 0 (B.4), SDHUFFDW = 1 (B.3)
		sd_agg_payload.insert(sd_agg_payload.end(), {0u, 0u, 0u, 0u}); // 4 SDRAT bytes (SBRTEMPLATE = 0)
		append_u32_be(sd_agg_payload, 1u); // SDNUMEXSYMS = 1
		append_u32_be(sd_agg_payload, 1u); // SDNUMNEWSYMS = 1
		sd_agg_payload.insert(sd_agg_payload.end(), sd_agg_bits.begin(), sd_agg_bits.end());
		append_jbig2_segment(agg_stream, 3u, 0u, ref_sd, 1u, sd_agg_payload);

		// Segment 4: Text Region placing the single aggregated 8x2 symbol (ID 0, 1-bit symbol ID `"0"`) at (0, 0):
		std::string tr1_runcode = "0000" "0001";
		for (int i = 2; i < 35; ++i) {
			tr1_runcode += "0000";
		}
		tr1_runcode += "0" "000"; // 1 symbol length ('0' -> len 1) + 3 padding bits to align 141 -> 144 bits
		const auto tr1_bits = pack_bitstring(
			tr1_runcode +
			"0" + "0" + "101100000" + "0" + "0000");
		std::vector<uint8_t> tr1_payload;
		append_u32_be(tr1_payload, 8u);
		append_u32_be(tr1_payload, 2u);
		append_u32_be(tr1_payload, 0u);
		append_u32_be(tr1_payload, 0u);
		tr1_payload.push_back(0u);
		append_u16_be(tr1_payload, 0x0011u);
		append_u16_be(tr1_payload, 0x0015u);
		append_u32_be(tr1_payload, 1u); // SBNUMINSTANCES = 1
		tr1_payload.insert(tr1_payload.end(), tr1_bits.begin(), tr1_bits.end());
		const uint8_t ref_sd3[1] = {3u};
		append_jbig2_segment(agg_stream, 4u, 6u, ref_sd3, 1u, tr1_payload);
		append_jbig2_segment(agg_stream, 5u, 49u, {}, 1u, {});

		auto dec_agg = decode_jbig2(agg_stream);
		RECTO_ASSERT_OK(dec_agg);
		ASSERT_EQ(dec_agg->size(), 2u);
		EXPECT_EQ((*dec_agg)[0], 0x55u);
		EXPECT_EQ((*dec_agg)[1], 0xAAu);

		// 5d. Arithmetic multi-symbol aggregation (`SDHUFF = 0`, `SDREFAGG = 1`, `REFAGGNINST = 2`, ITU-T T.88 Table 17):
		// Verify that `REFCORNER = TOPLEFT` (`stript = 0` draws at `y = 0`) and strip-ending `IADS` OOB is consumed before `IADW = OOB` and `IAEX`.
		{
			TestMqEncoder arith_agg_enc;
			std::vector<TestMqContext> iadh(512u);
			std::vector<TestMqContext> iadw(512u);
			std::vector<TestMqContext> iaex(512u);
			std::vector<TestMqContext> iaai(512u);
			std::vector<TestMqContext> iadt(512u);
			std::vector<TestMqContext> iafs(512u);
			std::vector<TestMqContext> iads(512u);
			std::vector<TestMqContext> iari(512u);
			std::vector<TestMqContext> iaid(4u); // sym_code_len = 2 for 2 imported + 1 new = 3 total symbols

			arith_agg_enc.encode_arith_int(iadh, 2); // DH = +2 -> hc_height = 2
			arith_agg_enc.encode_arith_int(iadw, 8); // DW = +8 -> sym_w = 8
			arith_agg_enc.encode_arith_int(iaai, 2); // REFAGGNINST = 2
			arith_agg_enc.encode_arith_int(iadt, 0); // initial stript = 0
			arith_agg_enc.encode_arith_int(iadt, 0); // strip dt = 0 -> stript = 0 (TOPLEFT)
			arith_agg_enc.encode_arith_int(iafs, 0); // dfs = 0 -> firsts = 0, curs = 0
			arith_agg_enc.encode_iaid(iaid, 2u, 0u); // Instance 0: Symbol 0 (4x2)
			arith_agg_enc.encode_arith_int(iari, 0); // R_I = 0
			arith_agg_enc.encode_arith_int(iads, 1); // IDS = 1 -> curs = 3 + 1 = 4
			arith_agg_enc.encode_iaid(iaid, 2u, 1u); // Instance 1: Symbol 1 (4x2)
			arith_agg_enc.encode_arith_int(iari, 0); // R_I = 0
			arith_agg_enc.encode_arith_int(iads, 0, /*is_oob=*/true); // Strip-ending IADS OOB
			arith_agg_enc.encode_arith_int(iadw, 0, /*is_oob=*/true); // End of height class IADW OOB
			arith_agg_enc.encode_arith_int(iaex, 2); // skip 2 imported
			arith_agg_enc.encode_arith_int(iaex, 1); // export 1 new
			const auto arith_agg_bytes = arith_agg_enc.finish();

			std::vector<uint8_t> sd_arith_agg_payload;
			append_u16_be(sd_arith_agg_payload, 0x1802u); // SDHUFF = 0, SDREFAGG = 1, SDTEMPLATE = 2 (bits 10..11), SDRTEMPLATE = 1 (bit 12 -> 0 SDRAT bytes)
			sd_arith_agg_payload.push_back(2u);
			sd_arith_agg_payload.push_back(static_cast<uint8_t>(-1));
			append_u32_be(sd_arith_agg_payload, 1u); // SDNUMEXSYMS = 1
			append_u32_be(sd_arith_agg_payload, 1u); // SDNUMNEWSYMS = 1
			sd_arith_agg_payload.insert(sd_arith_agg_payload.end(), arith_agg_bytes.begin(), arith_agg_bytes.end());

			std::vector<uint8_t> arith_agg_stream;
			append_jbig2_segment(arith_agg_stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 2u, 0u));
			append_jbig2_segment(arith_agg_stream, 1u, 53u, {}, 1u, ct_payload);
			append_jbig2_segment(arith_agg_stream, 2u, 0u, ref_ct, 1u, sd_huff_payload);
			append_jbig2_segment(arith_agg_stream, 3u, 0u, ref_sd, 1u, sd_arith_agg_payload);
			append_jbig2_segment(arith_agg_stream, 4u, 6u, ref_sd3, 1u, tr1_payload);
			append_jbig2_segment(arith_agg_stream, 5u, 49u, {}, 1u, {});

			auto dec_arith_agg = decode_jbig2(arith_agg_stream);
			RECTO_ASSERT_OK(dec_arith_agg);
			ASSERT_EQ(dec_arith_agg->size(), 2u);
			EXPECT_EQ((*dec_arith_agg)[0], 0x55u);
			EXPECT_EQ((*dec_arith_agg)[1], 0xAAu);
		}

		// 5e. Huffman Text Region refinement (`SBHUFF = 1`, `SBREFINE = 1`, ITU-T T.88 §7.4.3.2) preserving `huff_gr_cx` across refined instances
		// + signed integer overflow regression check in JBIG2 refinement (`rdw = INT32_MAX` rejected cleanly with DamagedFormat):
		{
			// Build a Huffman Text Region with 2 refined instances of Symbol 0 (4x2) at x=0 and x=4:
			// Each instance has:
			// - R_I = 1 ("1")
			// - rdw = 0, rdh = 0, rdx = 0, rdy = 0 (Table B.14: {0, 1, 0} -> "0" each = "0000")
			// - rsize = 2 (Table B.1: "00010", 5 bits) + byte alignment + 2 bytes {0xFF, 0xFF} (16 bits of 1s)
			// Because `huff_gr_cx` is shared across both refined instances in the segment, the 2nd instance starts with the evolved
			// MqContext states from the 1st instance, so its 4-bit row output (low nibble of byte) differs from the 1st instance's (high nibble)!
			const auto tr_huff_ref_bits = pack_bitstring(
				runcode_hdr +
				"0" + "0" + "101100000" + // dt_init=1, dt=1 -> stript=0, dfs=0 -> firsts=0
				"0" + "1" + "0000" + "00010" + "00000" + // sym 0 ("0"), R_I=1 ("1"), rdw/rdh/rdx/rdy=0 ("0000"), rsize=2 ("00010") + 5 pad bits to byte-align (22 bits -> 24 bits)
				"1111111111111111" +                     // 2-byte refinement stream {0xFF, 0xFF}
				"0110" + "0" + "1" + "0000" + "00010" +  // IDS=1 (Table B.9: "0110"), sym 0 ("0"), R_I=1 ("1"), rdw/rdh/rdx/rdy=0 ("0000"), rsize=2 ("00010") -> 15 bits + 1 pad bit -> 16 bits
				"0" +
				"1111111111111111");                     // 2-byte refinement stream {0xFF, 0xFF}
			std::vector<uint8_t> tr_huff_ref_payload;
			append_u32_be(tr_huff_ref_payload, 8u);
			append_u32_be(tr_huff_ref_payload, 2u);
			append_u32_be(tr_huff_ref_payload, 0u);
			append_u32_be(tr_huff_ref_payload, 0u);
			tr_huff_ref_payload.push_back(0u);
			append_u16_be(tr_huff_ref_payload, 0x8013u); // SBHUFF = 1, SBREFINE = 1, REFCORNER = 1 (TOPLEFT), SBRTEMPLATE = 1 (0 AT bytes)
			append_u16_be(tr_huff_ref_payload, 0x0015u); // FS=B.7 (1), DS=B.9 (1), DT=B.12 (1), RDW/RDH/RDX/RDY=B.14 (0), RSIZE=B.1 (0)
			append_u32_be(tr_huff_ref_payload, 2u); // SBNUMINSTANCES = 2
			tr_huff_ref_payload.insert(tr_huff_ref_payload.end(), tr_huff_ref_bits.begin(), tr_huff_ref_bits.end());

			std::vector<uint8_t> huff_ref_stream;
			append_jbig2_segment(huff_ref_stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 2u, 0u));
			append_jbig2_segment(huff_ref_stream, 1u, 53u, {}, 1u, ct_payload);
			append_jbig2_segment(huff_ref_stream, 2u, 0u, ref_ct, 1u, sd_huff_payload);
			append_jbig2_segment(huff_ref_stream, 3u, 6u, ref_sd, 1u, tr_huff_ref_payload);
			append_jbig2_segment(huff_ref_stream, 4u, 49u, {}, 1u, {});

			auto dec_huff_ref = decode_jbig2(huff_ref_stream);
			RECTO_ASSERT_OK(dec_huff_ref);
			ASSERT_EQ(dec_huff_ref->size(), 2u);
			// Verify the 2nd instance (low nibble) evolved differently from the 1st instance (high nibble) due to shared huff_gr_cx!
			EXPECT_NE(((*dec_huff_ref)[0] >> 4u) & 0x0Fu, (*dec_huff_ref)[0] & 0x0Fu);

			TestMqEncoder ovf_enc;
			std::vector<TestMqContext> iadt(512u);
			std::vector<TestMqContext> iafs(512u);
			std::vector<TestMqContext> iari(512u);
			std::vector<TestMqContext> iardw(512u);
			std::vector<TestMqContext> iardh(512u);
			std::vector<TestMqContext> iardx(512u);
			std::vector<TestMqContext> iardy(512u);
			std::vector<TestMqContext> iaid(2u);

			ovf_enc.encode_arith_int(iadt, 0);
			ovf_enc.encode_arith_int(iadt, 0);
			ovf_enc.encode_arith_int(iafs, 0);
			ovf_enc.encode_iaid(iaid, 1u, 0u);
			ovf_enc.encode_arith_int(iari, 1); // R_I = 1
			ovf_enc.encode_arith_int(iardw, std::numeric_limits<int32_t>::max()); // rdw = INT32_MAX
			ovf_enc.encode_arith_int(iardh, 0);
			ovf_enc.encode_arith_int(iardx, 0);
			ovf_enc.encode_arith_int(iardy, 0);
			const auto ovf_bytes = ovf_enc.finish();

			std::vector<uint8_t> tr_ovf_payload;
			append_u32_be(tr_ovf_payload, 8u);
			append_u32_be(tr_ovf_payload, 2u);
			append_u32_be(tr_ovf_payload, 0u);
			append_u32_be(tr_ovf_payload, 0u);
			tr_ovf_payload.push_back(0u);
			append_u16_be(tr_ovf_payload, 0x8012u); // SBHUFF = 0, SBREFINE = 1 (bit 1), REFCORNER = 1, SBRTEMPLATE = 1 (bit 15)
			append_u32_be(tr_ovf_payload, 1u);
			tr_ovf_payload.insert(tr_ovf_payload.end(), ovf_bytes.begin(), ovf_bytes.end());

			std::vector<uint8_t> ovf_stream;
			append_jbig2_segment(ovf_stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 2u, 0u));
			append_jbig2_segment(ovf_stream, 1u, 53u, {}, 1u, ct_payload);
			append_jbig2_segment(ovf_stream, 2u, 0u, ref_ct, 1u, sd_huff_payload);
			append_jbig2_segment(ovf_stream, 3u, 6u, ref_sd, 1u, tr_ovf_payload);
			RECTO_EXPECT_ERR(decode_jbig2(ovf_stream), ErrorCode::DamagedFormat);

			// 5f. Page-backed Generic Refinement Region at nonzero origin (ITU-T T.88 §7.4.7.4):
			// Refining an 8x2 MMR region at x=8 on a 16x2 page must extract the 8x2 sub-bitmap at (8, 0) as GRREFERENCE
			// (with out-of-crop pixels treated as 0) and produce identical refined region bytes (`16 57`) as at x=0 on an 8x2 page.
			auto build_page_refinement_at_x = [&](uint32_t reg_x) -> std::vector<uint8_t> {
				const auto mmr_8x2 = pack_bitstring(
					std::string("001") + "00110101" + "011" + "1011" + "0001" + "1" + "000000000001000000000001");
				std::vector<uint8_t> s;
				append_jbig2_segment(s, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u + reg_x, 2u, 0u));
				std::vector<uint8_t> gen_reg;
				append_u32_be(gen_reg, 8u);
				append_u32_be(gen_reg, 2u);
				append_u32_be(gen_reg, reg_x);
				append_u32_be(gen_reg, 0u);
				gen_reg.push_back(4u); // REPLACE
				gen_reg.push_back(1u); // MMR = 1
				gen_reg.insert(gen_reg.end(), mmr_8x2.begin(), mmr_8x2.end());
				append_jbig2_segment(s, 1u, 38u, {}, 1u, gen_reg);

				std::vector<uint8_t> ref_reg;
				append_u32_be(ref_reg, 8u);
				append_u32_be(ref_reg, 2u);
				append_u32_be(ref_reg, reg_x);
				append_u32_be(ref_reg, 0u);
				ref_reg.push_back(4u); // REPLACE
				ref_reg.push_back(1u); // GRTEMPLATE = 1
				ref_reg.insert(ref_reg.end(), {0xFFu, 0xFFu});
				append_jbig2_segment(s, 2u, 42u, {}, 1u, ref_reg);
				append_jbig2_segment(s, 3u, 49u, {}, 1u, {});
				return s;
			};
			auto dec_gr_x0 = decode_jbig2(build_page_refinement_at_x(0u));
			RECTO_ASSERT_OK(dec_gr_x0);
			ASSERT_EQ(dec_gr_x0->size(), 2u);
			auto dec_gr_x8 = decode_jbig2(build_page_refinement_at_x(8u));
			RECTO_ASSERT_OK(dec_gr_x8);
			ASSERT_EQ(dec_gr_x8->size(), 4u);
			EXPECT_EQ((*dec_gr_x8)[0], 0xFFu);
			EXPECT_EQ((*dec_gr_x8)[1], (*dec_gr_x0)[0]);
			EXPECT_EQ((*dec_gr_x8)[2], 0xFFu);
			EXPECT_EQ((*dec_gr_x8)[3], (*dec_gr_x0)[1]);
		}
	}
}

TEST(PdfFilters, ConcurrentWicDecode)
{
	// Extract the 8x8 RGB JPEG stream (object 7 0 R) from render/images-and-vectors.pdf.
	const auto pdf_bytes = test::read_file_bytes(
		test::corpus_path("render/images-and-vectors.pdf"));
	auto xref_res = XrefTable::parse(pdf_bytes);
	RECTO_ASSERT_OK(xref_res);
	auto stm_obj = xref_res->resolve_object(pdf_bytes, IndirectRef{7u, 0u});
	RECTO_ASSERT_OK(stm_obj);
	ASSERT_TRUE(stm_obj->is_stream());
	const PdfStream& jpeg_stm = *stm_obj->as_stream();

	auto baseline = decode_stream(jpeg_stm);
	RECTO_ASSERT_OK(baseline);
	ASSERT_EQ(baseline->size(), 8u * 8u * 3u);

	constexpr size_t kNumThreads = 8;
	constexpr size_t kItersPerThread = 16;
	std::latch start_latch(kNumThreads);
	std::latch factory_latch(kNumThreads);
	std::array<uintptr_t, kNumThreads> factory_ids{};
	std::array<bool, kNumThreads> thread_ok{};
	std::vector<std::thread> workers;
	workers.reserve(kNumThreads);

	for (size_t t = 0; t < kNumThreads; ++t) {
		workers.emplace_back([&, t]() {
			start_latch.arrive_and_wait();
			factory_ids[t] = current_thread_wic_factory_id();
			// Keep all threads alive until every thread has sampled its thread-local
			// IWICImagingFactory pointer so COM addresses cannot be recycled after thread exit.
			factory_latch.arrive_and_wait();

			bool ok = (factory_ids[t] != 0u);
			for (size_t iter = 0; iter < kItersPerThread && ok; ++iter) {
				auto res = decode_stream(jpeg_stm);
				if (!res.has_value() || *res != *baseline) {
					ok = false;
				}
			}
			thread_ok[t] = ok;
		});
	}

	for (auto& w : workers) {
		w.join();
	}

	for (size_t t = 0; t < kNumThreads; ++t) {
		EXPECT_TRUE(thread_ok[t]) << "worker thread " << t << " failed concurrent WIC decode";
		EXPECT_NE(factory_ids[t], 0u);
		for (size_t u = t + 1; u < kNumThreads; ++u) {
			EXPECT_NE(factory_ids[t], factory_ids[u])
				<< "threads " << t << " and " << u << " unexpectedly shared an IWICImagingFactory";
		}
	}
}

namespace {

// Builds a minimal deterministic 8x8 4-component CMYK baseline JPEG decodable by WIC.
[[nodiscard]] std::vector<uint8_t> make_minimal_jpeg_8x8_cmyk()
{
	std::vector<uint8_t> out = {0xFFu, 0xD8u};
	auto append_seg = [&](uint8_t marker, std::span<const uint8_t> payload) {
		out.push_back(0xFFu);
		out.push_back(marker);
		append_u16_be(out, static_cast<uint16_t>(payload.size() + 2u));
		out.insert(out.end(), payload.begin(), payload.end());
	};

	// DQT: table 0 = all 16s
	std::vector<uint8_t> dqt(65u, 16u);
	dqt[0] = 0u;
	append_seg(0xDBu, dqt);

	// SOF0: 8-bit, 8x8, 4 components (C=1, M=2, Y=3, K=4), 1x1 sampling, quant table 0
	const std::array<uint8_t, 18> sof0 = {
		8u, 0u, 8u, 0u, 8u, 4u,
		1u, 0x11u, 0u,
		2u, 0x11u, 0u,
		3u, 0x11u, 0u,
		4u, 0x11u, 0u,
	};
	append_seg(0xC0u, sof0);

	// DHT: DC table 0 and AC table 0, each mapping 1-bit code '0' -> symbol 0x00
	std::vector<uint8_t> dht;
	for (uint8_t tc_id : {uint8_t{0x00u}, uint8_t{0x10u}}) {
		dht.push_back(tc_id);
		dht.push_back(1u);
		dht.insert(dht.end(), 15u, 0u);
		dht.push_back(0x00u);
	}
	append_seg(0xC4u, dht);

	// SOS: 4 components (all using DC0/AC0), Ss=0, Se=63, Ah/Al=0
	const std::array<uint8_t, 12> sos = {
		4u,
		1u, 0x00u,
		2u, 0x00u,
		3u, 0x00u,
		4u, 0x00u,
		0u, 63u, 0u,
	};
	append_seg(0xDAu, sos);

	// 1 MCU of 4 blocks * 2 zero bits (DC=0, AC=EOB) = 8 zero bits -> 0x00, 0x7F.
	out.push_back(0x00u);
	out.push_back(0x7Fu);
	out.push_back(0xFFu);
	out.push_back(0xD9u);
	return out;
}

// Encodes a 1x1 EBCOT code-block with a single signed coefficient `val` (at bitplane 0,
// `mb_total = 9`, `zero_bitplanes = 8 - top_bp`) using ITU-T T.800 Tier-1 MQ arithmetic coding.
struct EncodedJ2kSubband {
	uint32_t zero_bitplanes = 0u;
	uint32_t num_passes = 1u;
	std::vector<uint8_t> bytes;
};

[[nodiscard]] EncodedJ2kSubband encode_j2k_1x1_subband(int32_t val, uint32_t mb_total = 9u)
{
	EncodedJ2kSubband res{};
	std::array<TestMqContext, 19> ctxs{};
	ctxs[0].index = 4u;
	ctxs[17].index = 3u;
	ctxs[18].index = 46u;
	TestMqEncoder enc;

	if (val == 0) {
		res.zero_bitplanes = mb_total - 1u;
		res.num_passes = 1u;
		enc.encode(ctxs[0], 0u); // CUP: insignificant
		res.bytes = enc.finish();
		return res;
	}

	const uint8_t sgn = (val < 0) ? 1u : 0u;
	const uint32_t mag = static_cast<uint32_t>(val < 0 ? -val : val);
	const uint32_t top_bp = static_cast<uint32_t>(std::bit_width(mag) - 1u);
	res.zero_bitplanes = (mb_total - 1u) - top_bp;
	res.num_passes = 1u + 3u * top_bp;

	// First pass: Cleanup pass on `top_bp` -> becomes significant (ZC ctx 0 = 1), then sign (SC ctx 9, xor 0 = sgn).
	enc.encode(ctxs[0], 1u);
	enc.encode(ctxs[9], sgn);

	// Remaining bitplanes `bp = top_bp - 1` down to `0`: SPP (empty), MRP (ctx 14 first time, then ctx 16), CUP (empty).
	bool first_mr = true;
	for (int32_t bp = static_cast<int32_t>(top_bp) - 1; bp >= 0; --bp) {
		const uint8_t bit = static_cast<uint8_t>((mag >> bp) & 1u);
		enc.encode(ctxs[first_mr ? 14u : 16u], bit);
		first_mr = false;
	}
	res.bytes = enc.finish();
	return res;
}

class TestBitWriter {
public:
	void write_bit(uint32_t b)
	{
		cur_ = static_cast<uint8_t>((cur_ << 1u) | (b & 1u));
		++count_;
		const uint32_t limit = prev_ff_ ? 7u : 8u;
		if (count_ == limit) {
			bytes_.push_back(cur_);
			prev_ff_ = (cur_ == 0xFFu);
			cur_ = 0u;
			count_ = 0u;
		}
	}

	void write_bits(uint32_t val, uint32_t n)
	{
		for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
			write_bit((val >> i) & 1u);
		}
	}

	void encode_num_passes(uint32_t n)
	{
		if (n == 1u) {
			write_bit(0u);
		} else if (n == 2u) {
			write_bits(0b10u, 2u);
		} else if (n <= 5u) {
			write_bits(0b11u, 2u);
			write_bits(n - 3u, 2u);
		} else if (n <= 36u) {
			write_bits(0b1111u, 4u);
			write_bits(n - 6u, 5u);
		} else {
			write_bits(0b111111111u, 9u);
			write_bits(n - 37u, 7u);
		}
	}

	void flush_aligned()
	{
		if (count_ > 0u) {
			const uint32_t limit = prev_ff_ ? 7u : 8u;
			cur_ = static_cast<uint8_t>(cur_ << (limit - count_));
			bytes_.push_back(cur_);
			prev_ff_ = (cur_ == 0xFFu);
			cur_ = 0u;
			count_ = 0u;
		}
		if (prev_ff_) {
			bytes_.push_back(0x00u);
			prev_ff_ = false;
		}
	}

	[[nodiscard]] const std::vector<uint8_t>& bytes() const noexcept
	{
		return bytes_;
	}

private:
	std::vector<uint8_t> bytes_;
	uint8_t cur_ = 0u;
	uint32_t count_ = 0u;
	bool prev_ff_ = false;
};

[[nodiscard]] std::vector<uint8_t> build_j2k_packet_for_subbands(
	std::span<const EncodedJ2kSubband> sbs,
	bool with_eph = false)
{
	TestBitWriter bw;
	bw.write_bit(1u); // Non-empty packet
	for (const auto& sb : sbs) {
		bw.write_bit(1u); // Inclusion tag-tree (1x1): included in layer 0
		for (uint32_t z = 0; z < sb.zero_bitplanes; ++z) {
			bw.write_bit(0u);
		}
		bw.write_bit(1u); // Terminate zero-bitplane tag-tree
		bw.encode_num_passes(sb.num_passes);
		// Increase Lblock from 3 to 8 (five '1' bits + '0') so length fits comfortably.
		for (int i = 0; i < 5; ++i) {
			bw.write_bit(1u);
		}
		bw.write_bit(0u);
		const uint32_t pass_log2 =
			(sb.num_passes <= 1u) ? 0u : static_cast<uint32_t>(std::bit_width(sb.num_passes) - 1u);
		const uint32_t len_bits = 8u + pass_log2;
		bw.write_bits(static_cast<uint32_t>(sb.bytes.size()), len_bits);
	}
	bw.flush_aligned();
	std::vector<uint8_t> pkt = bw.bytes();
	if (with_eph) {
		pkt.push_back(0xFFu);
		pkt.push_back(0x92u);
	}
	for (const auto& sb : sbs) {
		pkt.insert(pkt.end(), sb.bytes.begin(), sb.bytes.end());
	}
	return pkt;
}

// An EBCOT Tier-1 encoder for one code-block of an LL (or LH) subband, written from ITU-T T.800 Annex D (contexts from
// Tables D.1 to D.4) rather than from the decoder, with every Part 1 code-block style: arithmetic bypass, context
// reset, termination on each pass, vertically causal contexts and segmentation symbols. It codes every bitplane down
// to zero, so a reversible decode is exact. Each codeword segment is returned with its pass count.
struct EncodedJ2kSegment {
	uint32_t passes = 0u;
	std::vector<uint8_t> bytes;
};

struct EncodedJ2kBlock {
	uint32_t zero_bitplanes = 0u;
	uint32_t num_passes = 0u;
	std::vector<EncodedJ2kSegment> segments;
};

[[nodiscard]] EncodedJ2kBlock encode_j2k_block(
	std::span<const int32_t> coeffs, uint32_t w, uint32_t h, uint32_t mb_total, uint8_t cb_style,
	int32_t wrong_symbol_bitplane = -1, bool trim_raw_ff = false)
{
	const bool bypass = (cb_style & 0x01u) != 0u;
	const bool reset = (cb_style & 0x02u) != 0u;
	const bool term_all = (cb_style & 0x04u) != 0u;
	const bool causal = (cb_style & 0x08u) != 0u;
	const bool segsym = (cb_style & 0x20u) != 0u;
	const auto at = [w](int32_t x, int32_t y) { return static_cast<size_t>(y) * w + static_cast<size_t>(x); };

	uint32_t max_mag = 0u;
	for (const int32_t c : coeffs) {
		max_mag = std::max(max_mag, static_cast<uint32_t>(c < 0 ? -c : c));
	}
	EncodedJ2kBlock out;
	if (max_mag == 0u) {
		out.zero_bitplanes = mb_total;
		return out;
	}
	const int32_t top = static_cast<int32_t>(std::bit_width(max_mag)) - 1;
	out.zero_bitplanes = mb_total - 1u - static_cast<uint32_t>(top);
	out.num_passes = 1u + 3u * static_cast<uint32_t>(top);

	std::vector<uint8_t> sig(coeffs.size(), 0u);
	std::vector<uint8_t> refined(coeffs.size(), 0u);
	std::vector<uint8_t> coded(coeffs.size(), 0u); // coded in this bitplane's significance pass
	std::array<TestMqContext, 19> ctxs{};
	const auto init_ctxs = [&ctxs] {
		ctxs = {};
		ctxs[0].index = 4u;
		ctxs[17].index = 3u;
		ctxs[18].index = 46u;
	};
	init_ctxs();

	int32_t ctx_h = static_cast<int32_t>(h);
	const auto is_sig = [&](int32_t x, int32_t y) -> int32_t {
		return (x >= 0 && x < static_cast<int32_t>(w) && y >= 0 && y < ctx_h && sig[at(x, y)] != 0u) ? 1 : 0;
	};
	const auto sign_of = [&](int32_t x, int32_t y) -> int32_t {
		if (is_sig(x, y) == 0) {
			return 0;
		}
		return coeffs[at(x, y)] < 0 ? -1 : 1;
	};
	const auto neighbours = [&](int32_t x, int32_t y) {
		return is_sig(x - 1, y - 1) + is_sig(x, y - 1) + is_sig(x + 1, y - 1) + is_sig(x - 1, y) + is_sig(x + 1, y) +
			is_sig(x - 1, y + 1) + is_sig(x, y + 1) + is_sig(x + 1, y + 1);
	};
	// Table D.1, LL and LH subbands: the horizontal sum leads.
	const auto zc_context = [&](int32_t x, int32_t y) -> uint32_t {
		const int32_t hs = is_sig(x - 1, y) + is_sig(x + 1, y);
		const int32_t vs = is_sig(x, y - 1) + is_sig(x, y + 1);
		const int32_t ds = is_sig(x - 1, y - 1) + is_sig(x + 1, y - 1) + is_sig(x - 1, y + 1) + is_sig(x + 1, y + 1);
		if (hs == 2) {
			return 8u;
		}
		if (hs == 1) {
			return vs >= 1 ? 7u : (ds >= 1 ? 6u : 5u);
		}
		if (vs == 2) {
			return 4u;
		}
		if (vs == 1) {
			return 3u;
		}
		return ds >= 2 ? 2u : (ds == 1 ? 1u : 0u);
	};
	// Tables D.2 and D.3: the sign context and the bit it is XORed with.
	const auto sc_context = [&](int32_t x, int32_t y, uint8_t& xor_bit) -> uint32_t {
		const int32_t hc = std::clamp(sign_of(x - 1, y) + sign_of(x + 1, y), -1, 1);
		const int32_t vc = std::clamp(sign_of(x, y - 1) + sign_of(x, y + 1), -1, 1);
		static constexpr uint32_t kCtx[3][3] = {{13u, 12u, 11u}, {10u, 9u, 10u}, {11u, 12u, 13u}}; // [h+1][v+1]
		static constexpr uint8_t kXor[3][3] = {{1u, 1u, 1u}, {1u, 0u, 0u}, {0u, 0u, 0u}};
		xor_bit = kXor[hc + 1][vc + 1];
		return kCtx[hc + 1][vc + 1];
	};

	// Segment bookkeeping: an MQ coder or a raw writer per codeword segment.
	std::optional<TestMqEncoder> mq;
	std::optional<TestBitWriter> raw;
	uint32_t segment_passes = 0u;
	const auto close_segment = [&] {
		if (segment_passes == 0u) {
			return;
		}
		EncodedJ2kSegment seg;
		seg.passes = segment_passes;
		if (mq.has_value()) {
			seg.bytes = mq->finish();
		} else if (raw.has_value()) {
			raw->flush_aligned();
			seg.bytes = raw->bytes();
			if (trim_raw_ff) {
				// As an encoder may (T.800 D.6, Note 2): the stuffed byte after a final 0xFF, then the trailing 0xFF
				// bytes, are left out; a decoder supplies 0xFF bytes in their place.
				if (seg.bytes.size() >= 2u && seg.bytes.back() == 0x00u && seg.bytes[seg.bytes.size() - 2u] == 0xFFu) {
					seg.bytes.pop_back();
				}
				while (!seg.bytes.empty() && seg.bytes.back() == 0xFFu) {
					seg.bytes.pop_back();
				}
			}
		}
		out.segments.push_back(std::move(seg));
		mq.reset();
		raw.reset();
		segment_passes = 0u;
	};
	const auto segment_end = [&](uint32_t pass) -> uint32_t {
		if (term_all) {
			return pass + 1u;
		}
		if (bypass) {
			if (pass < 10u) {
				return 10u;
			}
			return (pass - 1u) % 3u == 0u ? pass + 2u : pass + 1u;
		}
		return UINT32_MAX;
	};

	uint32_t pass = 0u;
	uint32_t current_end = 0u;
	const auto begin_pass = [&](bool is_raw) {
		if (pass >= current_end) {
			close_segment();
			current_end = segment_end(pass);
			if (is_raw) {
				raw.emplace();
			} else {
				mq.emplace();
			}
		}
		if (pass > 0u && reset) {
			init_ctxs();
		}
	};
	const auto end_pass = [&] {
		++segment_passes;
		++pass;
	};
	const auto code_sign = [&](int32_t x, int32_t y, bool is_raw) {
		const uint8_t negative = coeffs[at(x, y)] < 0 ? 1u : 0u;
		if (is_raw) {
			raw->write_bit(negative);
			return;
		}
		uint8_t xor_bit = 0u;
		const uint32_t ctx = sc_context(x, y, xor_bit);
		mq->encode(ctxs[ctx], static_cast<uint8_t>(negative ^ xor_bit));
	};
	const auto magnitude_bit = [&](int32_t x, int32_t y, int32_t bp) -> uint8_t {
		const int32_t c = coeffs[at(x, y)];
		return static_cast<uint8_t>(((c < 0 ? -c : c) >> bp) & 1);
	};
	const int32_t wi = static_cast<int32_t>(w);
	const int32_t hi = static_cast<int32_t>(h);

	for (int32_t bp = top; bp >= 0; --bp) {
		if (bp != top) {
			// Significance propagation.
			const bool is_raw = bypass && pass >= 10u;
			begin_pass(is_raw);
			std::fill(coded.begin(), coded.end(), uint8_t{0});
			for (int32_t y0 = 0; y0 < hi; y0 += 4) {
				ctx_h = causal ? std::min(hi, y0 + 4) : hi;
				for (int32_t x = 0; x < wi; ++x) {
					for (int32_t y = y0; y < std::min(hi, y0 + 4); ++y) {
						if (sig[at(x, y)] != 0u || neighbours(x, y) == 0) {
							continue;
						}
						const uint8_t bit = magnitude_bit(x, y, bp);
						if (is_raw) {
							raw->write_bit(bit);
						} else {
							mq->encode(ctxs[zc_context(x, y)], bit);
						}
						if (bit != 0u) {
							code_sign(x, y, is_raw);
							sig[at(x, y)] = 1u;
						}
						coded[at(x, y)] = 1u;
					}
				}
			}
			end_pass();
			// Magnitude refinement.
			begin_pass(is_raw);
			for (int32_t y0 = 0; y0 < hi; y0 += 4) {
				ctx_h = causal ? std::min(hi, y0 + 4) : hi;
				for (int32_t x = 0; x < wi; ++x) {
					for (int32_t y = y0; y < std::min(hi, y0 + 4); ++y) {
						if (sig[at(x, y)] == 0u || coded[at(x, y)] != 0u) {
							continue;
						}
						const uint8_t bit = magnitude_bit(x, y, bp);
						if (is_raw) {
							raw->write_bit(bit);
						} else {
							const uint32_t ctx = refined[at(x, y)] != 0u ? 16u : (neighbours(x, y) > 0 ? 15u : 14u);
							mq->encode(ctxs[ctx], bit);
						}
						refined[at(x, y)] = 1u;
					}
				}
			}
			end_pass();
		}
		// Cleanup, with the run-length mode on full stripe columns of insignificant samples with no significant
		// neighbours (D.3.4).
		begin_pass(false);
		for (int32_t y0 = 0; y0 < hi; y0 += 4) {
			ctx_h = causal ? std::min(hi, y0 + 4) : hi;
			const int32_t stripe_h = std::min(4, hi - y0);
			for (int32_t x = 0; x < wi; ++x) {
				int32_t y = y0;
				if (stripe_h == 4) {
					bool run = true;
					for (int32_t k = 0; k < 4; ++k) {
						if (sig[at(x, y0 + k)] != 0u || coded[at(x, y0 + k)] != 0u || neighbours(x, y0 + k) != 0) {
							run = false;
						}
					}
					if (run) {
						int32_t first = -1;
						for (int32_t k = 0; k < 4 && first < 0; ++k) {
							if (magnitude_bit(x, y0 + k, bp) != 0u) {
								first = k;
							}
						}
						mq->encode(ctxs[17], first >= 0 ? 1u : 0u);
						if (first < 0) {
							continue;
						}
						mq->encode(ctxs[18], static_cast<uint8_t>((first >> 1) & 1));
						mq->encode(ctxs[18], static_cast<uint8_t>(first & 1));
						code_sign(x, y0 + first, false);
						sig[at(x, y0 + first)] = 1u;
						y = y0 + first + 1;
					}
				}
				for (; y < y0 + stripe_h; ++y) {
					if (sig[at(x, y)] != 0u || coded[at(x, y)] != 0u) {
						continue;
					}
					const uint8_t bit = magnitude_bit(x, y, bp);
					mq->encode(ctxs[zc_context(x, y)], bit);
					if (bit != 0u) {
						code_sign(x, y, false);
						sig[at(x, y)] = 1u;
					}
				}
			}
		}
		if (segsym) {
			// 1010, or 1011 on the cleanup pass of `wrong_symbol_bitplane` when the test asks for a damaged one.
			const uint8_t last = (bp == wrong_symbol_bitplane) ? 1u : 0u;
			for (const uint8_t bit : {uint8_t{1u}, uint8_t{0u}, uint8_t{1u}, last}) {
				mq->encode(ctxs[18], bit);
			}
		}
		std::fill(coded.begin(), coded.end(), uint8_t{0});
		end_pass();
	}
	close_segment();
	return out;
}

// One component of a test codestream: its samples on its own grid (`w` x `h`, already subsampled by `dx`, `dy`),
// unsigned at `depth` bits.
struct J2kTestComponent {
	std::vector<uint16_t> samples;
	uint32_t w = 0u;
	uint32_t h = 0u;
	uint8_t depth = 8u;
	uint8_t dx = 1u;
	uint8_t dy = 1u;
};

struct J2kTestOptions {
	uint8_t cb_style = 0u;
	uint8_t levels = 0u;         // decomposition levels; above 0 only for 1 x 1 components (every other band empty)
	uint8_t roi_shift = 0u;      // Maxshift for component 0, with `roi` marking its region-of-interest samples
	std::vector<uint8_t> roi;
	uint32_t wrong_symbol_components = 0u; // bit i set: component i's last segmentation symbol reads 1011
	uint32_t origin = 0u;                   // XOsiz and YOsiz: the image area starts here on the reference grid
	bool trim_raw_ff = false;               // raw segments leave out their trailing 0xFF bytes (T.800 D.6, Note 2)
};

// A one-tile, one-layer LRCP JPEG 2000 codestream of reversible components with no decomposition (each component's
// LL band is its samples less 2^(depth - 1)), one code-block each (components up to 64 x 64), a QCC per component for
// its own depth, and an RGN marker when `roi_shift` is set. With `levels` above 0 every component must be 1 x 1: its
// LL band, after any number of 5-3 levels, is its one sample, and every other band is empty (T.800 B.5).
[[nodiscard]] std::vector<uint8_t> make_j2k_codestream(
	std::span<const J2kTestComponent> comps, uint32_t img_w, uint32_t img_h, const J2kTestOptions& opt = {})
{
	std::vector<uint8_t> packets;
	for (size_t ci = 0; ci < comps.size(); ++ci) {
		const J2kTestComponent& comp = comps[ci];
		if (comp.w == 0u || comp.h == 0u) {
			continue; // a component with no samples in the tile has no precinct, so no packet (T.800 B.6)
		}
		std::vector<int32_t> coeffs(comp.samples.size());
		for (size_t i = 0; i < coeffs.size(); ++i) {
			coeffs[i] = static_cast<int32_t>(comp.samples[i]) - (1 << (comp.depth - 1u));
			if (ci == 0u && opt.roi_shift > 0u && opt.roi[i] != 0u) {
				coeffs[i] *= (1 << opt.roi_shift); // Maxshift: the region's coefficients above every background one
			}
		}
		const uint32_t mb = comp.depth + (ci == 0u ? opt.roi_shift : 0u); // one guard bit + epsilon - 1, plus the shift
		const EncodedJ2kBlock block =
			encode_j2k_block(coeffs, comp.w, comp.h, mb, opt.cb_style, ((opt.wrong_symbol_components >> ci) & 1u) != 0u ? 0 : -1,
				opt.trim_raw_ff);
		TestBitWriter bw;
		if (block.num_passes == 0u) {
			bw.write_bit(0u); // an empty packet
		} else {
			bw.write_bit(1u);
			bw.write_bit(1u);
			for (uint32_t z = 0; z < block.zero_bitplanes; ++z) {
				bw.write_bit(0u);
			}
			bw.write_bit(1u);
			bw.encode_num_passes(block.num_passes);
			uint32_t lblock = 3u;
			for (const EncodedJ2kSegment& seg : block.segments) {
				const uint32_t extra = seg.passes <= 1u ? 0u : static_cast<uint32_t>(std::bit_width(seg.passes) - 1u);
				while (static_cast<uint32_t>(std::bit_width(seg.bytes.size())) > lblock + extra) {
					++lblock;
				}
			}
			for (uint32_t i = 3u; i < lblock; ++i) {
				bw.write_bit(1u);
			}
			bw.write_bit(0u);
			for (const EncodedJ2kSegment& seg : block.segments) {
				const uint32_t extra = seg.passes <= 1u ? 0u : static_cast<uint32_t>(std::bit_width(seg.passes) - 1u);
				bw.write_bits(static_cast<uint32_t>(seg.bytes.size()), lblock + extra);
			}
		}
		bw.flush_aligned();
		packets.insert(packets.end(), bw.bytes().begin(), bw.bytes().end());
		for (const EncodedJ2kSegment& seg : block.segments) {
			packets.insert(packets.end(), seg.bytes.begin(), seg.bytes.end());
		}
	}
	// LRCP: resolution 0 of each component above, then every higher resolution's packets, all empty.
	for (uint32_t r = 1u; r <= opt.levels; ++r) {
		for (size_t ci = 0; ci < comps.size(); ++ci) {
			packets.push_back(0x00u);
		}
	}

	std::vector<uint8_t> cs = {0xFFu, 0x4Fu};
	const auto u8 = [&cs](uint32_t v) { cs.push_back(static_cast<uint8_t>(v)); };
	const auto u16 = [&cs](uint32_t v) {
		cs.push_back(static_cast<uint8_t>(v >> 8u));
		cs.push_back(static_cast<uint8_t>(v));
	};
	const auto u32 = [&u16](uint32_t v) {
		u16(v >> 16u);
		u16(v & 0xFFFFu);
	};
	const uint32_t n = static_cast<uint32_t>(comps.size());
	u16(0xFF51u); // SIZ: the image from `origin`, one tile from the reference grid's corner covering it
	u16(38u + 3u * n);
	u16(0u);
	u32(opt.origin + img_w);
	u32(opt.origin + img_h);
	u32(opt.origin);
	u32(opt.origin);
	u32(opt.origin + img_w);
	u32(opt.origin + img_h);
	u32(0u);
	u32(0u);
	u16(n);
	for (const J2kTestComponent& comp : comps) {
		u8(comp.depth - 1u);
		u8(comp.dx);
		u8(comp.dy);
	}
	u16(0xFF52u); // COD: LRCP, one layer, no MCT, 64 x 64 code-blocks, 5-3 reversible
	u16(12u);
	u8(0u);
	u8(0u);
	u16(1u);
	u8(0u);
	u8(opt.levels);
	u8(4u);
	u8(4u);
	u8(opt.cb_style);
	u8(1u);
	const uint32_t bands = 1u + 3u * opt.levels;
	for (size_t ci = 0; ci < comps.size(); ++ci) {
		// QCC: one guard bit, no quantization; epsilon is the depth plus each band's gain (0 for LL, 1 for HL and LH,
		// 2 for HH; T.800 E.1.1).
		u16(0xFF5Du);
		u16(4u + bands);
		u8(static_cast<uint32_t>(ci));
		u8(0x20u);
		u8(static_cast<uint32_t>(comps[ci].depth) << 3u);
		for (uint32_t l = 0; l < opt.levels; ++l) {
			u8(static_cast<uint32_t>(comps[ci].depth + 1u) << 3u);
			u8(static_cast<uint32_t>(comps[ci].depth + 1u) << 3u);
			u8(static_cast<uint32_t>(comps[ci].depth + 2u) << 3u);
		}
	}
	// The main header needs a QCD; the QCCs above override it for every component.
	u16(0xFF5Cu);
	u16(3u + bands);
	u8(0x20u);
	u8(8u << 3u);
	for (uint32_t l = 0; l < opt.levels; ++l) {
		u8(9u << 3u);
		u8(9u << 3u);
		u8(10u << 3u);
	}
	if (opt.roi_shift > 0u) {
		u16(0xFF5Eu); // RGN: component 0, implicit (Maxshift), its shift
		u16(5u);
		u8(0u);
		u8(0u);
		u8(opt.roi_shift);
	}
	u16(0xFF90u); // SOT
	u16(10u);
	u16(0u);
	u32(static_cast<uint32_t>(12u + 2u + packets.size()));
	u8(0u);
	u8(1u);
	u16(0xFF93u); // SOD
	cs.insert(cs.end(), packets.begin(), packets.end());
	u16(0xFFD9u); // EOC
	return cs;
}

// A 16 x 4, 8-bit, one-component codestream in two 8 x 4 tiles, each with no decomposition and two 4 x 4 code-blocks
// in its LL band (so a code-block's ordinal in its tile-component is 0 or 1), segmentation symbols on, one layer.
// `damage` names the (tile, code-block, bitplane) whose cleanup pass ends with the wrong symbol 1011.
struct J2kBlockDamage {
	uint32_t tile = 0u;
	uint32_t block = 0u;
	int32_t bitplane = 0;
};

[[nodiscard]] std::vector<uint8_t> make_j2k_two_tile_codestream(
	std::span<const uint8_t> samples, std::span<const J2kBlockDamage> damage)
{
	constexpr uint32_t kMb = 8u;
	std::vector<uint8_t> cs = {0xFFu, 0x4Fu};
	const auto u8 = [&cs](uint32_t v) { cs.push_back(static_cast<uint8_t>(v)); };
	const auto u16 = [&cs](uint32_t v) {
		cs.push_back(static_cast<uint8_t>(v >> 8u));
		cs.push_back(static_cast<uint8_t>(v));
	};
	const auto u32 = [&u16](uint32_t v) {
		u16(v >> 16u);
		u16(v & 0xFFFFu);
	};
	u16(0xFF51u); // SIZ: 16 x 4 from the origin, 8 x 4 tiles, one 8-bit component
	u16(41u);
	u16(0u);
	u32(16u);
	u32(4u);
	u32(0u);
	u32(0u);
	u32(8u);
	u32(4u);
	u32(0u);
	u32(0u);
	u16(1u);
	u8(7u);
	u8(1u);
	u8(1u);
	u16(0xFF52u); // COD: LRCP, one layer, no MCT, no decomposition, 4 x 4 code-blocks, segmentation symbols, 5-3
	u16(12u);
	u8(0u);
	u8(0u);
	u16(1u);
	u8(0u);
	u8(0u);
	u8(0u);
	u8(0u);
	u8(0x20u);
	u8(1u);
	u16(0xFF5Cu); // QCD: one guard bit, no quantization, epsilon 8
	u16(4u);
	u8(0x20u);
	u8(8u << 3u);
	for (uint32_t tile = 0; tile < 2u; ++tile) {
		std::array<EncodedJ2kBlock, 2> blocks;
		for (uint32_t b = 0; b < 2u; ++b) {
			std::vector<int32_t> coeffs;
			for (uint32_t y = 0; y < 4u; ++y) {
				for (uint32_t x = 0; x < 4u; ++x) {
					coeffs.push_back(static_cast<int32_t>(samples[y * 16u + tile * 8u + b * 4u + x]) - 128);
				}
			}
			int32_t wrong = -1;
			for (const J2kBlockDamage& d : damage) {
				if (d.tile == tile && d.block == b) {
					wrong = d.bitplane;
				}
			}
			blocks[b] = encode_j2k_block(coeffs, 4u, 4u, kMb, 0x20u, wrong);
			EXPECT_GT(blocks[b].num_passes, 0u); // every code-block is included, so the tag trees below hold
			EXPECT_EQ(blocks[b].segments.size(), 1u);
		}
		// Packet header (T.800 B.10): per code-block its inclusion and zero-bitplane tag trees over a 2 x 1 grid under
		// one root, its pass count, its Lblock and its segment length.
		TestBitWriter bw;
		bw.write_bit(1u);
		const uint32_t root_zero = std::min(blocks[0].zero_bitplanes, blocks[1].zero_bitplanes);
		for (uint32_t b = 0; b < 2u; ++b) {
			if (b == 0u) {
				bw.write_bit(1u); // inclusion root: 0, below layer 1
			}
			bw.write_bit(1u); // inclusion leaf: 0
			if (b == 0u) {
				for (uint32_t z = 0; z < root_zero; ++z) {
					bw.write_bit(0u);
				}
				bw.write_bit(1u);
			}
			for (uint32_t z = root_zero; z < blocks[b].zero_bitplanes; ++z) {
				bw.write_bit(0u);
			}
			bw.write_bit(1u);
			bw.encode_num_passes(blocks[b].num_passes);
			const size_t len = blocks[b].segments[0].bytes.size();
			const uint32_t extra = blocks[b].num_passes <= 1u ? 0u : static_cast<uint32_t>(std::bit_width(blocks[b].num_passes) - 1u);
			uint32_t lblock = 3u;
			while (static_cast<uint32_t>(std::bit_width(len)) > lblock + extra) {
				++lblock;
			}
			for (uint32_t i = 3u; i < lblock; ++i) {
				bw.write_bit(1u);
			}
			bw.write_bit(0u);
			bw.write_bits(static_cast<uint32_t>(len), lblock + extra);
		}
		bw.flush_aligned();
		std::vector<uint8_t> packet = bw.bytes();
		for (const EncodedJ2kBlock& block : blocks) {
			packet.insert(packet.end(), block.segments[0].bytes.begin(), block.segments[0].bytes.end());
		}
		u16(0xFF90u); // SOT
		u16(10u);
		u16(tile);
		u32(static_cast<uint32_t>(12u + 2u + packet.size()));
		u8(0u);
		u8(1u);
		u16(0xFF93u); // SOD
		cs.insert(cs.end(), packet.begin(), packet.end());
	}
	u16(0xFFD9u); // EOC
	return cs;
}

// A JP2 file around `codestream`: signature, file type, a header with `ihdr` and the extra header boxes
// (`colr`, `pclr`, `cmap`, `cdef`, each given as its type and payload), and the codestream box.
[[nodiscard]] std::vector<uint8_t> make_jp2(std::span<const uint8_t> codestream, uint32_t w, uint32_t h, uint16_t comps,
	std::span<const std::pair<std::string_view, std::vector<uint8_t>>> header_boxes)
{
	std::vector<uint8_t> out;
	const auto u16 = [](std::vector<uint8_t>& v, uint32_t x) {
		v.push_back(static_cast<uint8_t>(x >> 8u));
		v.push_back(static_cast<uint8_t>(x));
	};
	const auto u32 = [&u16](std::vector<uint8_t>& v, uint32_t x) {
		u16(v, x >> 16u);
		u16(v, x & 0xFFFFu);
	};
	const auto box = [&u32](std::vector<uint8_t>& v, std::string_view type, std::span<const uint8_t> payload) {
		u32(v, static_cast<uint32_t>(8u + payload.size()));
		v.insert(v.end(), type.begin(), type.end());
		v.insert(v.end(), payload.begin(), payload.end());
	};
	box(out, "jP  ", std::vector<uint8_t>{0x0Du, 0x0Au, 0x87u, 0x0Au});
	box(out, "ftyp", std::vector<uint8_t>{'j', 'p', '2', ' ', 0u, 0u, 0u, 0u, 'j', 'p', '2', ' '});
	std::vector<uint8_t> ihdr;
	u32(ihdr, h);
	u32(ihdr, w);
	u16(ihdr, comps);
	ihdr.push_back(7u); // 8 bits per component
	ihdr.push_back(7u); // compression type: JPEG 2000
	ihdr.push_back(0u);
	ihdr.push_back(0u);
	std::vector<uint8_t> jp2h;
	box(jp2h, "ihdr", ihdr);
	for (const auto& [type, payload] : header_boxes) {
		box(jp2h, type, payload);
	}
	box(out, "jp2h", jp2h);
	box(out, "jp2c", codestream);
	return out;
}

// Forward 1D 5-3 reversible DWT for a 2-sample signal:
// d[0] = x[1] - x[0], s[0] = x[0] + floor(d[0] / 2).
void fdwt_53_2x2(const std::array<int32_t, 4>& img, int32_t& ll, int32_t& hl, int32_t& lh, int32_t& hh)
{
	// Horizontal analysis on row 0 and row 1
	const int32_t d0 = img[1] - img[0];
	const int32_t s0 = img[0] + (d0 >> 1);
	const int32_t d1 = img[3] - img[2];
	const int32_t s1 = img[2] + (d1 >> 1);
	// Vertical analysis on col 0 (s0, s1) and col 1 (d0, d1)
	lh = s1 - s0;
	ll = s0 + (lh >> 1);
	hh = d1 - d0;
	hl = d0 + (hh >> 1);
}

// Builds a genuine ITU-T T.800 2x2 3-component JP2 container + J2K codestream
// using 1-level 5-3 reversible DWT (`num_decomp_levels = 1`), RCT (`enable_mct`),
// Tier-2 packet headers with tag-trees, and Tier-1 EBCOT MQ-coded code-blocks.
[[nodiscard]] std::vector<uint8_t> make_genuine_jp2_2x2_rgb(
	std::span<const uint8_t, 12> rgb_samples,
	bool enable_mct = true,
	uint8_t prog_order = 0u,
	uint16_t num_layers = 1u)
{
	std::array<std::array<int32_t, 4>, 3> comp{};
	for (size_t p = 0; p < 4; ++p) {
		const int32_t r = static_cast<int32_t>(rgb_samples[p * 3 + 0]) - 128;
		const int32_t g = static_cast<int32_t>(rgb_samples[p * 3 + 1]) - 128;
		const int32_t b = static_cast<int32_t>(rgb_samples[p * 3 + 2]) - 128;
		if (enable_mct) {
			// Forward RCT (ITU-T T.800 Annex G.2)
			comp[0][p] = (r + 2 * g + b) >> 2;
			comp[1][p] = b - g;
			comp[2][p] = r - g;
		} else {
			comp[0][p] = r;
			comp[1][p] = g;
			comp[2][p] = b;
		}
	}

	std::array<int32_t, 3> ll{}, hl{}, lh{}, hh{};
	for (int c = 0; c < 3; ++c) {
		fdwt_53_2x2(comp[c], ll[c], hl[c], lh[c], hh[c]);
	}

	// Build packets per (layer, resolution, component): layer 0 carries the subband data, higher layers carry empty packet (0x00).
	auto make_rc_packet = [&](uint16_t l, int r, int c) -> std::vector<uint8_t> {
		if (l > 0u) {
			return {0x00u}; // Zero-length packet bit = 0
		}
		if (r == 0) {
			const EncodedJ2kSubband sb_ll = encode_j2k_1x1_subband(ll[c], 9u);
			return build_j2k_packet_for_subbands(std::span<const EncodedJ2kSubband>(&sb_ll, 1u));
		}
		const std::array<EncodedJ2kSubband, 3> sbs = {
			encode_j2k_1x1_subband(hl[c], 9u),
			encode_j2k_1x1_subband(lh[c], 9u),
			encode_j2k_1x1_subband(hh[c], 9u),
		};
		return build_j2k_packet_for_subbands(sbs);
	};

	std::vector<uint8_t> tile_packets;
	auto append_pkt = [&](uint16_t l, int r, int c) {
		const auto pkt = make_rc_packet(l, r, c);
		tile_packets.insert(tile_packets.end(), pkt.begin(), pkt.end());
	};
	if (prog_order == 0u) { // LRCP
		for (uint16_t l = 0; l < num_layers; ++l) {
			for (int r = 0; r <= 1; ++r) {
				for (int c = 0; c < 3; ++c) {
					append_pkt(l, r, c);
				}
			}
		}
	} else if (prog_order == 1u) { // RLCP
		for (int r = 0; r <= 1; ++r) {
			for (uint16_t l = 0; l < num_layers; ++l) {
				for (int c = 0; c < 3; ++c) {
					append_pkt(l, r, c);
				}
			}
		}
	} else if (prog_order == 2u) { // RPCL
		for (int r = 0; r <= 1; ++r) {
			for (int c = 0; c < 3; ++c) {
				for (uint16_t l = 0; l < num_layers; ++l) {
					append_pkt(l, r, c);
				}
			}
		}
	} else { // PCRL (3) and CPRL (4)
		for (int c = 0; c < 3; ++c) {
			for (int r = 0; r <= 1; ++r) {
				for (uint16_t l = 0; l < num_layers; ++l) {
					append_pkt(l, r, c);
				}
			}
		}
	}

	std::vector<uint8_t> cs;
	cs.push_back(0xFFu);
	cs.push_back(0x4Fu); // SOC

	// SIZ (0xFF51): Lsiz = 47
	cs.push_back(0xFFu);
	cs.push_back(0x51u);
	append_u16_be(cs, 47u);
	append_u16_be(cs, 0u);  // Rsiz
	append_u32_be(cs, 2u);  // Xsiz = 2
	append_u32_be(cs, 2u);  // Ysiz = 2
	append_u32_be(cs, 0u);  // XOsiz = 0
	append_u32_be(cs, 0u);  // YOsiz = 0
	append_u32_be(cs, 2u);  // XTsiz = 2
	append_u32_be(cs, 2u);  // YTsiz = 2
	append_u32_be(cs, 0u);  // XTOsiz = 0
	append_u32_be(cs, 0u);  // YTOsiz = 0
	append_u16_be(cs, 3u);  // Csiz = 3
	for (int c = 0; c < 3; ++c) {
		cs.push_back(7u); // Ssiz = 8-bit unsigned (7)
		cs.push_back(1u); // XRsiz = 1
		cs.push_back(1u); // YRsiz = 1
	}

	// COD (0xFF52): Lcod = 12, 1 decomposition level, 5-3 reversible DWT
	cs.push_back(0xFFu);
	cs.push_back(0x52u);
	append_u16_be(cs, 12u);
	cs.push_back(0u); // Scod
	cs.push_back(prog_order); // SGcod progression order (0..4)
	append_u16_be(cs, num_layers); // number of layers
	cs.push_back(enable_mct ? 1u : 0u); // MCT flag
	cs.push_back(1u); // 1 DWT decomposition level
	cs.push_back(4u); // code-block width exp (64)
	cs.push_back(4u); // code-block height exp (64)
	cs.push_back(0u); // code-block style
	cs.push_back(1u); // 5-3 reversible wavelet

	// QCD (0xFF5C): Lqcd = 3 + 4 = 7 (guard_bits = 2, eps = 8 -> mb_total = 8 + 2 - 1 = 9 for all 4 subbands)
	cs.push_back(0xFFu);
	cs.push_back(0x5Cu);
	append_u16_be(cs, 7u);
	cs.push_back(0x40u); // Sqcd: guard_bits = 2, qstyle = 0
	for (int sb = 0; sb < 4; ++sb) {
		cs.push_back(static_cast<uint8_t>(8u << 3u)); // eps = 8
	}

	// SOT (0xFF90) + SOD (0xFF93) + tile_packets + EOC (0xFFD9)
	cs.push_back(0xFFu);
	cs.push_back(0x90u);
	append_u16_be(cs, 10u);
	append_u16_be(cs, 0u);
	append_u32_be(cs, 14u + static_cast<uint32_t>(tile_packets.size()));
	cs.push_back(0u);
	cs.push_back(1u);

	cs.push_back(0xFFu);
	cs.push_back(0x93u);
	cs.insert(cs.end(), tile_packets.begin(), tile_packets.end());
	cs.push_back(0xFFu);
	cs.push_back(0xD9u);

	// Wrap in JP2 container: signature box + ihdr inside jp2h + jp2c
	std::vector<uint8_t> jp2 = {
		0x00u, 0x00u, 0x00u, 0x0Cu,
		0x6Au, 0x50u, 0x20u, 0x20u,
		0x0Du, 0x0Au, 0x87u, 0x0Au,
	};
	append_u32_be(jp2, 30u);
	append_u32_be(jp2, 0x6A703268u); // 'jp2h'
	append_u32_be(jp2, 22u);
	append_u32_be(jp2, 0x69686472u); // 'ihdr'
	append_u32_be(jp2, 2u);          // height = 2
	append_u32_be(jp2, 2u);          // width = 2
	append_u16_be(jp2, 3u);          // 3 components
	jp2.push_back(7u);               // 8 bpc
	jp2.push_back(7u);               // compression type = 7
	jp2.push_back(0u);               // UnkC
	jp2.push_back(0u);               // IPR

	append_u32_be(jp2, static_cast<uint32_t>(8u + cs.size()));
	append_u32_be(jp2, 0x6A703263u); // 'jp2c'
	jp2.insert(jp2.end(), cs.begin(), cs.end());
	return jp2;
}

} // namespace

// D06 T05 section 33: the colour transform a DCT image's samples went through is undone only when it was applied.
// Without an Adobe marker, /ColorTransform decides (default 1 for three components: YCbCr); an Adobe APP14 marker's
// transform takes precedence (0 none, 1 YCbCr, 2 YCCK). The fixtures are flat, non-neutral 8x8 blocks
// (scripts/build-corpus.py, make_dc_only_jpeg), so each block's expected colour is exact; converted values are
// allowed one level for rounding. The YCCK values are libjpeg's (Pillow before its Adobe inversion).
TEST(PdfFilters, DctColorTransformAndAdobeCmykYcck)
{
	const auto pixel = [](const WicDecodedImage& img, uint32_t x) {
		return std::vector<int>(img.pixels.begin() + x * img.components, img.pixels.begin() + (x + 1u) * img.components);
	};
	const auto within = [](const std::vector<int>& got, const std::vector<int>& want, int tolerance) {
		if (got.size() != want.size()) {
			return false;
		}
		for (size_t i = 0; i < got.size(); ++i) {
			if (std::abs(got[i] - want[i]) > tolerance) {
				return false;
			}
		}
		return true;
	};
	const auto decode = [](std::string_view name, std::optional<int64_t> color_transform) {
		const auto bytes = recto::test::read_file_bytes(recto::test::corpus_path(std::string("images/") + std::string(name)));
		PdfDict parms;
		if (color_transform.has_value()) {
			parms.set("ColorTransform", PdfValue(*color_transform));
		}
		return decode_dct_image(bytes, color_transform.has_value() ? &parms : nullptr, kMaxDecodedStreamBytes,
			DctOutput::Samples);
	};

	// Three components, no marker: YCbCr by default and with /ColorTransform 1, the samples as stored with 0.
	for (const std::optional<int64_t> ct : {std::optional<int64_t>{}, std::optional<int64_t>{1}}) {
		auto img = decode("dct-3c-no-marker.jpg", ct);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_TRUE(within(pixel(*img, 0u), {77, 255, 133}, 1));
		EXPECT_TRUE(within(pixel(*img, 8u), {159, 0, 87}, 1));
	}
	{
		auto img = decode("dct-3c-no-marker.jpg", 0);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_EQ(pixel(*img, 0u), (std::vector<int>{200, 90, 40}));
		EXPECT_EQ(pixel(*img, 8u), (std::vector<int>{30, 160, 220}));
	}
	// Adobe transform 0 wins over /ColorTransform 1: the samples are RGB as stored.
	{
		auto img = decode("dct-3c-adobe-rgb.jpg", 1);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_EQ(pixel(*img, 0u), (std::vector<int>{200, 90, 40}));
		EXPECT_EQ(pixel(*img, 8u), (std::vector<int>{30, 160, 220}));
	}
	// Adobe CMYK (transform 0): the four samples as stored (an Adobe file's inversion is the PDF /Decode's business).
	{
		auto img = decode("dct-4c-adobe-cmyk.jpg", std::nullopt);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_TRUE(img->is_cmyk);
		EXPECT_EQ(pixel(*img, 0u), (std::vector<int>{20, 200, 120, 60}));
		EXPECT_EQ(pixel(*img, 8u), (std::vector<int>{230, 10, 90, 180}));
	}
	// Adobe YCCK (transform 2): YCbCr to RGB on the first three, each complemented, K as stored.
	{
		auto img = decode("dct-4c-adobe-ycck.jpg", std::nullopt);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_TRUE(img->is_cmyk);
		EXPECT_TRUE(within(pixel(*img, 0u), {246, 254, 107, 60}, 1));
		EXPECT_TRUE(within(pixel(*img, 8u), {78, 0, 234, 180}, 1));
	}
	// A JFIF marker claims YCbCr, but /ColorTransform 0 still means the samples as stored; without it, converted.
	{
		auto raw = decode("dct-3c-jfif.jpg", 0);
		ASSERT_TRUE(raw.has_value()) << raw.error().message.view();
		EXPECT_EQ(pixel(*raw, 0u), (std::vector<int>{200, 90, 40}));
		EXPECT_EQ(pixel(*raw, 8u), (std::vector<int>{30, 160, 220}));
		auto converted = decode("dct-3c-jfif.jpg", std::nullopt);
		ASSERT_TRUE(converted.has_value()) << converted.error().message.view();
		EXPECT_TRUE(within(pixel(*converted, 0u), {77, 255, 133}, 1));
	}
	// The samples are exact, though converting them saturates a channel (G 255 for the first block, G 0 for the
	// second), whatever else the stream says: a JFIF marker, none, or component ids R, G, B, which WIC would take for
	// RGB where the PDF's default is YCbCr (D06 T05 §33 plan review gap 1, round 1).
	for (const std::string_view name : {std::string_view("dct-3c-no-marker.jpg"), std::string_view("dct-3c-jfif.jpg"),
			 std::string_view("dct-3c-rgb-ids.jpg")}) {
		SCOPED_TRACE(name);
		auto raw = decode(name, 0);
		ASSERT_TRUE(raw.has_value()) << raw.error().message.view();
		EXPECT_EQ(pixel(*raw, 0u), (std::vector<int>{200, 90, 40}));
		EXPECT_EQ(pixel(*raw, 8u), (std::vector<int>{30, 160, 220}));
		for (const std::optional<int64_t> ct : {std::optional<int64_t>{}, std::optional<int64_t>{1}}) {
			auto converted = decode(name, ct);
			ASSERT_TRUE(converted.has_value()) << converted.error().message.view();
			EXPECT_TRUE(within(pixel(*converted, 0u), {77, 255, 133}, 1));
			EXPECT_TRUE(within(pixel(*converted, 8u), {159, 0, 87}, 1));
		}
	}
	// Bytes a decoder skips before a marker (a stray 0x00, a fill byte, garbage) do not hide the JFIF marker from the
	// renaming: the header walk recovers as the decoders do (round 2).
	{
		const auto jfif = recto::test::read_file_bytes(recto::test::corpus_path("images/dct-3c-jfif.jpg"));
		for (const std::vector<uint8_t>& extra :
			{std::vector<uint8_t>{0x00u}, std::vector<uint8_t>{0xFFu}, std::vector<uint8_t>{0x12u, 0x34u}}) {
			SCOPED_TRACE(testing::Message() << "inserted after SOI: " << extra.size() << " bytes, first " << int{extra[0]});
			std::vector<uint8_t> bytes(jfif.begin(), jfif.begin() + 2);
			bytes.insert(bytes.end(), extra.begin(), extra.end());
			bytes.insert(bytes.end(), jfif.begin() + 2, jfif.end());
			PdfDict raw_parms;
			raw_parms.set("ColorTransform", PdfValue(int64_t{0}));
			auto raw = decode_dct_image(bytes, &raw_parms, kMaxDecodedStreamBytes, DctOutput::Samples);
			ASSERT_TRUE(raw.has_value()) << raw.error().message.view();
			EXPECT_EQ(pixel(*raw, 0u), (std::vector<int>{200, 90, 40}));
			auto converted = decode_dct_image(bytes, nullptr, kMaxDecodedStreamBytes, DctOutput::Samples);
			ASSERT_TRUE(converted.has_value()) << converted.error().message.view();
			EXPECT_TRUE(within(pixel(*converted, 0u), {77, 255, 133}, 1));
			PdfDict dict;
			dict.set("Filter", PdfValue(PdfName("DCTDecode")));
			PdfDict dp;
			dp.set("ColorTransform", PdfValue(int64_t{0}));
			dict.set("DecodeParms", PdfValue{std::move(dp)});
			auto streamed = decode_stream(bytes, dict);
			RECTO_ASSERT_OK(streamed);
			EXPECT_EQ(std::vector<int>(streamed->begin(), streamed->begin() + 3), (std::vector<int>{200, 90, 40}));
		}
	}
	// An Adobe transform of 2 on three components is read as YCbCr, as libjpeg reads it, whatever /ColorTransform says.
	for (const std::optional<int64_t> ct : {std::optional<int64_t>{}, std::optional<int64_t>{0}}) {
		auto img = decode("dct-3c-adobe-2.jpg", ct);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_TRUE(within(pixel(*img, 0u), {77, 255, 133}, 1));
		EXPECT_TRUE(within(pixel(*img, 8u), {159, 0, 87}, 1));
	}
	// An Adobe transform of 0 beside a JFIF marker: the Adobe marker wins, the samples as stored (round 1).
	for (const std::optional<int64_t> ct : {std::optional<int64_t>{}, std::optional<int64_t>{0}, std::optional<int64_t>{1}}) {
		auto img = decode("dct-3c-adobe-rgb-jfif.jpg", ct);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_EQ(pixel(*img, 0u), (std::vector<int>{200, 90, 40}));
		EXPECT_EQ(pixel(*img, 8u), (std::vector<int>{30, 160, 220}));
	}
	// Four components and no Adobe marker: CMYK as stored by default, YCCK when /ColorTransform 1 says so.
	{
		auto cmyk = decode("dct-4c-no-marker.jpg", std::nullopt);
		ASSERT_TRUE(cmyk.has_value()) << cmyk.error().message.view();
		EXPECT_EQ(pixel(*cmyk, 0u), (std::vector<int>{20, 200, 120, 60}));
		auto ycck = decode("dct-4c-no-marker.jpg", 1);
		ASSERT_TRUE(ycck.has_value()) << ycck.error().message.view();
		EXPECT_TRUE(within(pixel(*ycck, 0u), {246, 254, 107, 60}, 1));
		EXPECT_TRUE(within(pixel(*ycck, 8u), {78, 0, 234, 180}, 1));
	}
}

// D06 T05 §33 completion review, gaps 1 and 2, and round 1: a three-component decode holds only its samples (the
// marked stream WIC reads is made on the fly from the caller's bytes, nothing copied), raw or converted, so a ceiling
// of exactly the samples decodes, and a refusal one byte short keeps the bytes needed and the ceiling through the
// diagnostic ring.
TEST(PdfFilters, DctMarkedStreamCostsNothing)
{
	const auto jpeg = recto::test::read_file_bytes(recto::test::corpus_path("images/dct-3c-jfif.jpg"));
	const uint64_t needed = 16u * 8u * 3u;
	for (const int64_t ct : {int64_t{0}, int64_t{1}}) {
		SCOPED_TRACE(ct);
		PdfDict parms;
		parms.set("ColorTransform", PdfValue(ct));
		size_t lo = 1u;
		size_t hi = 1u << 16u;
		while (lo < hi) {
			const size_t mid = lo + (hi - lo) / 2u;
			if (decode_dct_image(jpeg, &parms, mid, DctOutput::Samples).has_value()) {
				hi = mid;
			} else {
				lo = mid + 1u;
			}
		}
		EXPECT_EQ(uint64_t{lo}, needed);
		auto fits = decode_dct_image(jpeg, &parms, static_cast<size_t>(needed), DctOutput::Samples);
		ASSERT_TRUE(fits.has_value()) << fits.error().message.view();
		EXPECT_EQ(int{fits->pixels[0]}, ct == 0 ? 200 : 77);
		auto refused = decode_dct_image(jpeg, &parms, static_cast<size_t>(needed - 1u), DctOutput::Samples);
		ASSERT_FALSE(refused.has_value());
		EXPECT_EQ(refused.error().code, ErrorCode::DecompressionLimitExceeded);
		EXPECT_EQ(refused.error().refusal_reason, RefusalReason::WorkingBytes);
		EXPECT_EQ(refused.error().observed, std::optional<uint64_t>(needed));
		EXPECT_EQ(refused.error().bound, std::optional<uint64_t>(needed - 1u));
		clear_diagnostics();
		record_diagnostic(refused.error());
		const auto tail = diagnostics_tail(1);
		ASSERT_EQ(tail.size(), 1u);
		EXPECT_EQ(tail[0].refusal_reason, RefusalReason::WorkingBytes);
		EXPECT_EQ(tail[0].observed, std::optional<uint64_t>(needed));
		EXPECT_EQ(tail[0].bound, std::optional<uint64_t>(needed - 1u));
	}
	clear_diagnostics();
}

// D06 T05 §33 completion review, gap 3: the same 29 x 13, 4:2:0 image as a baseline and as a progressive JPEG (an
// odd size, eight flat Y blocks, flat chroma that saturates a channel at both ends, scripts/build-corpus.py
// make_dc_only_jpeg_420), checked over every pixel: as stored for /ColorTransform 0, and converted by default within
// one level of the JFIF equations worked out here.
TEST(PdfFilters, DctSubsampledAndProgressive)
{
	constexpr uint32_t kW = 29u;
	constexpr uint32_t kH = 13u;
	constexpr std::array<std::array<int, 4>, 2> kY = {{{40, 90, 140, 200}, {60, 120, 180, 230}}};
	constexpr int kCb = 100;
	constexpr int kCr = 170;
	const auto clamp8 = [](double v) { return static_cast<int>(std::clamp(std::lround(v), 0L, 255L)); };
	for (const std::string_view name :
		{std::string_view("dct-3c-420-odd.jpg"), std::string_view("dct-3c-420-odd-progressive.jpg")}) {
		SCOPED_TRACE(name);
		const auto bytes = recto::test::read_file_bytes(recto::test::corpus_path(std::string("images/") + std::string(name)));
		PdfDict raw_parms;
		raw_parms.set("ColorTransform", PdfValue(int64_t{0}));
		{
			auto raw = decode_dct_image(bytes, &raw_parms, kMaxDecodedStreamBytes, DctOutput::Samples);
			ASSERT_TRUE(raw.has_value()) << raw.error().message.view();
			ASSERT_EQ(raw->width, kW);
			ASSERT_EQ(raw->height, kH);
			ASSERT_EQ(raw->pixels.size(), size_t{kW} * kH * 3u);
			size_t wrong = 0;
			for (uint32_t y = 0; y < kH; ++y) {
				for (uint32_t x = 0; x < kW; ++x) {
					const uint8_t* got = raw->pixels.data() + (size_t{y} * kW + x) * 3u;
					wrong += (got[0] != kY[y / 8u][x / 8u] || got[1] != kCb || got[2] != kCr) ? 1u : 0u;
				}
			}
			EXPECT_EQ(wrong, 0u);
		}
		auto converted = decode_dct_image(bytes, nullptr, kMaxDecodedStreamBytes, DctOutput::Samples);
		ASSERT_TRUE(converted.has_value()) << converted.error().message.view();
		size_t off = 0;
		for (uint32_t y = 0; y < kH; ++y) {
			for (uint32_t x = 0; x < kW; ++x) {
				const double yy = kY[y / 8u][x / 8u];
				const std::array<int, 3> want = {clamp8(yy + 1.402 * (kCr - 128)),
					clamp8(yy - 0.344136 * (kCb - 128) - 0.714136 * (kCr - 128)), clamp8(yy + 1.772 * (kCb - 128))};
				const uint8_t* got = converted->pixels.data() + (size_t{y} * kW + x) * 3u;
				for (size_t c = 0; c < 3u; ++c) {
					off += std::abs(int{got[c]} - want[c]) > 1 ? 1u : 0u;
				}
			}
		}
		EXPECT_EQ(off, 0u);
	}
}

// D06 T05 §33 rounds 1 and 2: the marked stream WIC reads is the stream with an Adobe segment carrying Recto's
// transform after SOI and the header's APP0 and APP14 markers renamed APP15, whatever the read sizes, wherever a read
// ends (a marker byte split from its 0xFF included) and after a seek back. The fixture's APP0 is at 2 and its APP14
// at 20; the variant with two garbage bytes after SOI moves them to 4 and 22.
TEST(PdfFilters, DctMarkedStreamBytes)
{
	const auto fixture = recto::test::read_file_bytes(recto::test::corpus_path("images/dct-3c-adobe-rgb-jfif.jpg"));
	ASSERT_EQ(fixture[3], 0xE0u);
	ASSERT_EQ(fixture[21], 0xEEu);
	std::vector<uint8_t> garbage(fixture.begin(), fixture.begin() + 2);
	garbage.insert(garbage.end(), {0x12u, 0x34u});
	garbage.insert(garbage.end(), fixture.begin() + 2, fixture.end());
	for (const auto& [input, app0, app14] :
		{std::tuple{fixture, size_t{2}, size_t{20}}, std::tuple{garbage, size_t{4}, size_t{22}}}) {
		for (const uint8_t transform : {uint8_t{0}, uint8_t{1}}) {
			std::vector<uint8_t> want(input.begin(), input.begin() + 2);
			want.insert(want.end(), {0xFFu, 0xEEu, 0x00u, 0x0Eu, 'A', 'd', 'o', 'b', 'e', 0x00u, 0x64u, 0x00u, 0x00u, 0x00u,
				0x00u, transform});
			want.insert(want.end(), input.begin() + 2, input.end());
			want[app0 + 16u + 1u] = 0xEFu;
			want[app14 + 16u + 1u] = 0xEFu;
			for (const size_t chunk : {size_t{1}, size_t{2}, size_t{3}, size_t{5}, size_t{7}, size_t{4096}}) {
				for (const size_t rewind : {size_t{0}, size_t{5}, size_t{40}}) {
					SCOPED_TRACE(testing::Message() << "app0 " << app0 << ", transform " << int{transform} << ", chunk "
													<< chunk << ", rewind " << rewind);
					EXPECT_EQ(detail::marked_jpeg_bytes(input, transform, chunk, rewind), want);
				}
			}
		}
	}
}

// D06 T05 §33 plan review, gap 2: the colour transform through the PDF pipeline (decode_stream), with /DecodeParms
// direct and indirect, /ColorTransform direct and indirect, an Adobe marker over a conflicting /ColorTransform, and an
// Adobe CMYK image's /Decode inversion applied once. Every expected colour is worked out here from the fixtures'
// stored samples (scripts/build-corpus.py, DCT_THREE and DCT_FOUR) or libjpeg's conversion of them, and the
// profile-less CMYK display formula (each ink and black multiply away their share of white).
TEST(PdfFilters, DctColorTransformThroughPipeline)
{
	// Objects 50 (a /DecodeParms dictionary with /ColorTransform 0), 51 (the integer 0) and 52 (the integer 1).
	const IndirectObjectResolver resolver = [](IndirectRef ref) -> PdfResult<PdfValue> {
		if (ref.obj_num == 50u) {
			PdfDict parms;
			parms.set("ColorTransform", PdfValue(int64_t{0}));
			return PdfValue{std::move(parms)};
		}
		if (ref.obj_num == 51u || ref.obj_num == 52u) {
			return PdfValue(int64_t{ref.obj_num == 52u ? 1 : 0});
		}
		return make_pdf_error(ErrorCode::DamagedFormat, "Unexpected object reference");
	};
	enum class Parms { None, Direct, IndirectDict };
	const auto run = [&](std::string_view name, Parms parms, std::optional<PdfValue> color_transform, bool adobe_decode) {
		const auto bytes = recto::test::read_file_bytes(recto::test::corpus_path(std::string("images/") + std::string(name)));
		PdfDict dict;
		dict.set("Filter", PdfValue(PdfName("DCTDecode")));
		if (parms == Parms::Direct) {
			PdfDict dp;
			if (color_transform.has_value()) {
				dp.set("ColorTransform", *color_transform);
			}
			dict.set("DecodeParms", PdfValue{std::move(dp)});
		} else if (parms == Parms::IndirectDict) {
			dict.set("DecodeParms", PdfValue(IndirectRef{50u, 0u}));
		}
		if (adobe_decode) {
			PdfArray decode;
			for (int c = 0; c < 4; ++c) {
				decode.push_back(PdfValue(int64_t{1}));
				decode.push_back(PdfValue(int64_t{0}));
			}
			dict.set("Decode", PdfValue(std::move(decode)));
		}
		return decode_stream(bytes, dict, kMaxDecodedStreamBytes, &resolver);
	};
	const auto px = [](const std::vector<uint8_t>& out, size_t components, size_t x) {
		return std::vector<int>(out.begin() + static_cast<std::ptrdiff_t>(x * components),
			out.begin() + static_cast<std::ptrdiff_t>(x * components + std::min<size_t>(components, 3u)));
	};
	const auto display = [](std::array<int, 4> cmyk) {
		const int k = 255 - cmyk[3];
		return std::vector<int>{((255 - cmyk[0]) * k + 127) / 255, ((255 - cmyk[1]) * k + 127) / 255,
			((255 - cmyk[2]) * k + 127) / 255};
	};
	const auto inverted = [](std::array<int, 4> cmyk) {
		return std::array<int, 4>{255 - cmyk[0], 255 - cmyk[1], 255 - cmyk[2], 255 - cmyk[3]};
	};
	const auto close_to = [](const std::vector<int>& got, const std::vector<int>& want, int tolerance) {
		bool ok = got.size() == want.size();
		for (size_t i = 0; ok && i < got.size(); ++i) {
			ok = std::abs(got[i] - want[i]) <= tolerance;
		}
		return ok;
	};
	const std::vector<int> stored_rgb = {200, 90, 40};
	const std::vector<int> converted_rgb = {77, 255, 133};

	// Three components, no marker: converted by default; as stored for /ColorTransform 0 however it is given.
	{
		auto out = run("dct-3c-no-marker.jpg", Parms::None, std::nullopt, false);
		RECTO_ASSERT_OK(out);
		ASSERT_EQ(out->size(), 16u * 8u * 3u);
		EXPECT_TRUE(close_to(px(*out, 3u, 0u), converted_rgb, 1));
	}
	for (const Parms parms : {Parms::Direct, Parms::IndirectDict}) {
		SCOPED_TRACE(parms == Parms::Direct ? "direct /DecodeParms" : "indirect /DecodeParms");
		auto out = run("dct-3c-no-marker.jpg", parms, PdfValue(int64_t{0}), false);
		RECTO_ASSERT_OK(out);
		EXPECT_EQ(px(*out, 3u, 0u), stored_rgb);
	}
	{
		SCOPED_TRACE("indirect /ColorTransform 0");
		auto out = run("dct-3c-jfif.jpg", Parms::Direct, PdfValue(IndirectRef{51u, 0u}), false);
		RECTO_ASSERT_OK(out);
		EXPECT_EQ(px(*out, 3u, 0u), stored_rgb);
	}
	// An Adobe transform of 0 wins over /ColorTransform 1, direct or indirect, and one of 1 over /ColorTransform 0.
	for (const PdfValue& ct : {PdfValue(int64_t{1}), PdfValue(IndirectRef{52u, 0u})}) {
		auto out = run("dct-3c-adobe-rgb.jpg", Parms::Direct, ct, false);
		RECTO_ASSERT_OK(out);
		EXPECT_EQ(px(*out, 3u, 0u), stored_rgb);
	}
	for (const PdfValue& ct : {PdfValue(int64_t{0}), PdfValue(IndirectRef{51u, 0u})}) {
		auto out = run("dct-3c-adobe-ycc.jpg", Parms::Direct, ct, false);
		RECTO_ASSERT_OK(out);
		EXPECT_TRUE(close_to(px(*out, 3u, 0u), converted_rgb, 1));
	}
	// Round 1: an Adobe transform of 0 wins over a JFIF marker too, and component ids R, G, B do not override the
	// default YCbCr or /ColorTransform.
	{
		auto out = run("dct-3c-adobe-rgb-jfif.jpg", Parms::Direct, PdfValue(int64_t{1}), false);
		RECTO_ASSERT_OK(out);
		EXPECT_EQ(px(*out, 3u, 0u), stored_rgb);
		auto ids_default = run("dct-3c-rgb-ids.jpg", Parms::None, std::nullopt, false);
		RECTO_ASSERT_OK(ids_default);
		EXPECT_TRUE(close_to(px(*ids_default, 3u, 0u), converted_rgb, 1));
		auto ids_raw = run("dct-3c-rgb-ids.jpg", Parms::Direct, PdfValue(int64_t{0}), false);
		RECTO_ASSERT_OK(ids_raw);
		EXPECT_EQ(px(*ids_raw, 3u, 0u), stored_rgb);
	}

	// Adobe CMYK, shown as RGBA: the stored inks without /Decode, the inverted inks with the Adobe /Decode, each once.
	const std::array<int, 4> cmyk0 = {20, 200, 120, 60};
	const std::array<int, 4> cmyk8 = {230, 10, 90, 180};
	{
		auto plain = run("dct-4c-adobe-cmyk.jpg", Parms::None, std::nullopt, false);
		RECTO_ASSERT_OK(plain);
		ASSERT_EQ(plain->size(), 16u * 8u * 4u);
		EXPECT_EQ(px(*plain, 4u, 0u), display(cmyk0));
		EXPECT_EQ(px(*plain, 4u, 8u), display(cmyk8));
		auto inverted_once = run("dct-4c-adobe-cmyk.jpg", Parms::None, std::nullopt, true);
		RECTO_ASSERT_OK(inverted_once);
		EXPECT_EQ(px(*inverted_once, 4u, 0u), display(inverted(cmyk0)));
		EXPECT_EQ(px(*inverted_once, 4u, 8u), display(inverted(cmyk8)));
		EXPECT_NE(display(cmyk0), display(inverted(cmyk0)));
		// An Adobe transform of 0 wins over /ColorTransform 1, direct or indirect: the inks are not taken for YCCK.
		for (const PdfValue& ct : {PdfValue(int64_t{1}), PdfValue(IndirectRef{52u, 0u})}) {
			auto out = run("dct-4c-adobe-cmyk.jpg", Parms::Direct, ct, false);
			RECTO_ASSERT_OK(out);
			EXPECT_EQ(px(*out, 4u, 0u), display(cmyk0));
			EXPECT_EQ(px(*out, 4u, 8u), display(cmyk8));
		}
	}
	// Adobe YCCK under a conflicting /ColorTransform 0, with the Adobe /Decode: the marker decides, then one inversion.
	const std::array<int, 4> ycck0 = {246, 254, 107, 60};
	const std::array<int, 4> ycck8 = {78, 0, 234, 180};
	{
		auto out = run("dct-4c-adobe-ycck.jpg", Parms::Direct, PdfValue(int64_t{0}), true);
		RECTO_ASSERT_OK(out);
		EXPECT_TRUE(close_to(px(*out, 4u, 0u), display(inverted(ycck0)), 2));
		EXPECT_TRUE(close_to(px(*out, 4u, 8u), display(inverted(ycck8)), 2));
	}
	// Four components, no marker: CMYK by default, YCCK for /ColorTransform 1 direct or indirect.
	{
		auto out = run("dct-4c-no-marker.jpg", Parms::None, std::nullopt, false);
		RECTO_ASSERT_OK(out);
		EXPECT_EQ(px(*out, 4u, 0u), display(cmyk0));
	}
	for (const PdfValue& ct : {PdfValue(int64_t{1}), PdfValue(IndirectRef{52u, 0u})}) {
		auto out = run("dct-4c-no-marker.jpg", Parms::Direct, ct, false);
		RECTO_ASSERT_OK(out);
		EXPECT_TRUE(close_to(px(*out, 4u, 0u), display(ycck0), 2));
		EXPECT_TRUE(close_to(px(*out, 4u, 8u), display(ycck8), 2));
	}
}

TEST(PdfFilters, DctRgbAndCmyk)
{
	// 1. Decode the 8x8 RGB JPEG in render/images-and-vectors.pdf (object 7 0 R).
	{
		const auto pdf_bytes = test::read_file_bytes(
			test::corpus_path("render/images-and-vectors.pdf"));
		auto xref_res = XrefTable::parse(pdf_bytes);
		RECTO_ASSERT_OK(xref_res);
		auto stm_obj = xref_res->resolve_object(pdf_bytes, IndirectRef{7u, 0u});
		RECTO_ASSERT_OK(stm_obj);
		ASSERT_TRUE(stm_obj->is_stream());

		auto img = decode_dct_image(stm_obj->as_stream()->raw_bytes);
		RECTO_ASSERT_OK(img);
		EXPECT_EQ(img->width, 8u);
		EXPECT_EQ(img->height, 8u);
		EXPECT_EQ(img->components, 3u);
		EXPECT_FALSE(img->is_cmyk);
		ASSERT_EQ(img->pixels.size(), 8u * 8u * 3u);
		ASSERT_EQ(img->rgba_pixels.size(), 8u * 8u * 4u);
		ASSERT_EQ(img->bgra_pixels.size(), 8u * 8u * 4u);
		// Every pixel in the all-zero DC/AC JPEG is neutral grey (128, 128, 128).
		EXPECT_NEAR(img->pixels[0], 128, 2);
		EXPECT_NEAR(img->pixels[1], 128, 2);
		EXPECT_NEAR(img->pixels[2], 128, 2);
		EXPECT_EQ(img->rgba_pixels[3], 255u);
		EXPECT_EQ(img->bgra_pixels[3], 255u);
	}

	// 2. Decode 4-component CMYK JPEG with and without /Decode array inversion
	// ([1 0 1 0 1 0 1 0] for Adobe inverted CMYK vs custom /Decode [0.8 0.2 0.0 1.0 1.0 0.0 0.0 0.0]).
	{
		const auto cmyk_jpeg = make_minimal_jpeg_8x8_cmyk();
		auto base_cmyk = decode_dct_image(cmyk_jpeg);
		RECTO_ASSERT_OK(base_cmyk);
		EXPECT_EQ(base_cmyk->width, 8u);
		EXPECT_EQ(base_cmyk->height, 8u);
		EXPECT_EQ(base_cmyk->components, 4u);
		EXPECT_TRUE(base_cmyk->is_cmyk);
		ASSERT_EQ(base_cmyk->pixels.size(), 256u);
		ASSERT_EQ(base_cmyk->rgba_pixels.size(), 256u);
		ASSERT_EQ(base_cmyk->bgra_pixels.size(), 256u);

		// Raw CMYK samples from all-zero DC/AC blocks are ~128 per channel.
		// Apply /Decode [1 0 1 0 1 0 1 0] (Adobe inverted CMYK) and verify inversion,
		// and apply /Decode [0 0 1 1 0 0 0 0] (forcing C=0%, M=100%, Y=0%, K=0% -> pure Magenta RGB(255, 0, 255)).
		PdfArray adobe_decode;
		for (int c = 0; c < 4; ++c) {
			adobe_decode.push_back(PdfValue(int64_t{1}));
			adobe_decode.push_back(PdfValue(int64_t{0}));
		}
		PdfDict adobe_parms;
		adobe_parms.set("Decode", PdfValue(std::move(adobe_decode)));
		auto inv_cmyk = decode_dct_image(cmyk_jpeg, &adobe_parms);
		RECTO_ASSERT_OK(inv_cmyk);
		EXPECT_EQ(inv_cmyk->pixels[0], static_cast<uint8_t>(255u - base_cmyk->pixels[0]));

		PdfArray magenta_decode;
		// C: [0, 0], M: [1, 1], Y: [0, 0], K: [0, 0] -> C=0, M=255, Y=0, K=0 -> sRGB = (255, 0, 255)
		magenta_decode.push_back(PdfValue(int64_t{0}));
		magenta_decode.push_back(PdfValue(int64_t{0}));
		magenta_decode.push_back(PdfValue(int64_t{1}));
		magenta_decode.push_back(PdfValue(int64_t{1}));
		magenta_decode.push_back(PdfValue(int64_t{0}));
		magenta_decode.push_back(PdfValue(int64_t{0}));
		magenta_decode.push_back(PdfValue(int64_t{0}));
		magenta_decode.push_back(PdfValue(int64_t{0}));

		PdfDict image_stm_dict;
		image_stm_dict.set("Filter", PdfValue(PdfName("DCTDecode")));
		image_stm_dict.set("Decode", PdfValue(std::move(magenta_decode)));
		PdfDict dp_dict;
		dp_dict.set("ColorTransform", PdfValue(int64_t{0}));
		image_stm_dict.set("DecodeParms", PdfValue(std::move(dp_dict)));

		auto magenta_rgba = decode_stream(cmyk_jpeg, image_stm_dict);
		RECTO_ASSERT_OK(magenta_rgba);
		ASSERT_EQ(magenta_rgba->size(), 256u);
		EXPECT_EQ((*magenta_rgba)[0], 255u); // R
		EXPECT_EQ((*magenta_rgba)[1], 0u);   // G
		EXPECT_EQ((*magenta_rgba)[2], 255u); // B
		EXPECT_EQ((*magenta_rgba)[3], 255u); // A

		// The same /Decode as an indirect reference (resolved one level by the caller's resolver) maps the same way.
		const IndirectObjectResolver decode_resolver = [](IndirectRef ref) -> PdfResult<PdfValue> {
			if (ref.obj_num != 42u) {
				return make_pdf_error(ErrorCode::DamagedFormat, "Unexpected object reference");
			}
			PdfArray arr;
			for (const int64_t v : {0, 0, 1, 1, 0, 0, 0, 0}) {
				arr.push_back(PdfValue(v));
			}
			return PdfValue(std::move(arr));
		};
		PdfDict indirect_stm_dict;
		indirect_stm_dict.set("Filter", PdfValue(PdfName("DCTDecode")));
		indirect_stm_dict.set("Decode", PdfValue(IndirectRef{42u, 0u}));
		PdfDict indirect_dp;
		indirect_dp.set("ColorTransform", PdfValue(int64_t{0}));
		indirect_stm_dict.set("DecodeParms", PdfValue(std::move(indirect_dp)));
		auto indirect_rgba = decode_stream(cmyk_jpeg, indirect_stm_dict, kMaxDecodedStreamBytes, &decode_resolver);
		RECTO_ASSERT_OK(indirect_rgba);
		ASSERT_EQ(indirect_rgba->size(), 256u);
		EXPECT_EQ((*indirect_rgba)[0], 255u);
		EXPECT_EQ((*indirect_rgba)[1], 0u);
		EXPECT_EQ((*indirect_rgba)[2], 255u);

		// A direct array whose first number is an indirect reference (to 0) maps the same way.
		const IndirectObjectResolver element_resolver = [](IndirectRef ref) -> PdfResult<PdfValue> {
			if (ref.obj_num != 43u) {
				return make_pdf_error(ErrorCode::DamagedFormat, "Unexpected object reference");
			}
			return PdfValue(int64_t{0});
		};
		PdfArray element_decode;
		element_decode.push_back(PdfValue(IndirectRef{43u, 0u}));
		for (const int64_t v : {0, 1, 1, 0, 0, 0, 0}) {
			element_decode.push_back(PdfValue(v));
		}
		PdfDict element_stm_dict;
		element_stm_dict.set("Filter", PdfValue(PdfName("DCTDecode")));
		element_stm_dict.set("Decode", PdfValue(std::move(element_decode)));
		PdfDict element_dp;
		element_dp.set("ColorTransform", PdfValue(int64_t{0}));
		element_stm_dict.set("DecodeParms", PdfValue(std::move(element_dp)));
		auto element_rgba = decode_stream(cmyk_jpeg, element_stm_dict, kMaxDecodedStreamBytes, &element_resolver);
		RECTO_ASSERT_OK(element_rgba);
		ASSERT_EQ(element_rgba->size(), 256u);
		EXPECT_EQ((*element_rgba)[0], 255u);
		EXPECT_EQ((*element_rgba)[1], 0u);
		EXPECT_EQ((*element_rgba)[2], 255u);

		// A direct /Decode holding an 8 MiB string under a 1 MiB ceiling is dropped as malformed without the string
		// (or the image dictionary that holds it) being copied first: the call never holds more than the ceiling.
		PdfArray string_decode;
		string_decode.push_back(PdfValue(PdfString(std::string(8u << 20u, 'x'))));
		PdfDict string_stm_dict;
		string_stm_dict.set("Filter", PdfValue(PdfName("DCTDecode")));
		string_stm_dict.set("Decode", PdfValue(std::move(string_decode)));
		PdfDict plain_stm_dict;
		plain_stm_dict.set("Filter", PdfValue(PdfName("DCTDecode")));
		auto plain_rgba = decode_stream(cmyk_jpeg, plain_stm_dict);
		RECTO_ASSERT_OK(plain_rgba);
		{
			const test::ScopedHeapMeter meter;
			auto string_rgba = decode_stream(cmyk_jpeg, string_stm_dict, 1u << 20u);
			const size_t peak = meter.peak_bytes();
			RECTO_ASSERT_OK(string_rgba);
			EXPECT_EQ(*string_rgba, *plain_rgba); // the mapping is dropped, as for any malformed /Decode
			if (test::ScopedHeapMeter::available()) {
				EXPECT_LT(peak, size_t{1} << 20u);
			}
		}
	}

	// 3. Decode genuine ITU-T T.800 JPXDecode (JP2 box container and raw J2K codestream
	// with 1-level 5-3 reversible DWT, RCT, Tier-2 tag-tree packet headers, and Tier-1 EBCOT MQ coding)
	// across all 5 ITU-T T.800 §B.12.1 progression orders (0=LRCP, 1=RLCP, 2=RPCL, 3=PCRL, 4=CPRL)
	// with multiple quality layers (`num_layers = 2`), multiple resolutions (`num_decomp_levels = 1`), and 3 components.
	{
		const std::array<uint8_t, 12> expected_rgb = {
			10, 20, 30,
			40, 50, 60,
			70, 80, 90,
			100, 150, 200,
		};
		for (bool mct : {false, true}) {
			for (uint8_t prog_order = 0u; prog_order <= 4u; ++prog_order) {
				const uint16_t layers = (prog_order == 0u && !mct) ? 1u : 2u;
				const auto jp2_bytes = make_genuine_jp2_2x2_rgb(expected_rgb, mct, prog_order, layers);
				auto dec_img = decode_jpx_image(jp2_bytes);
				RECTO_ASSERT_OK(dec_img);
				EXPECT_EQ(dec_img->width, 2u);
				EXPECT_EQ(dec_img->height, 2u);
				EXPECT_EQ(dec_img->components, 3u);
				EXPECT_EQ(dec_img->pixels, std::vector<uint8_t>(expected_rgb.begin(), expected_rgb.end()));

				auto dec_jp2 = decode_jpx(jp2_bytes);
				RECTO_ASSERT_OK(dec_jp2);
				EXPECT_EQ(*dec_jp2, std::vector<uint8_t>(expected_rgb.begin(), expected_rgb.end()));

				// Also test through decode_stream(/Filter /JPXDecode).
				PdfDict jpx_dict;
				jpx_dict.set("Filter", PdfValue(PdfName("JPXDecode")));
				auto dec_stm = decode_stream(jp2_bytes, jpx_dict);
				RECTO_ASSERT_OK(dec_stm);
				EXPECT_EQ(*dec_stm, std::vector<uint8_t>(expected_rgb.begin(), expected_rgb.end()));
			}
		}
		// Invalid progression order (> 4) in COD marker must be rejected with DamagedFormat.
		const auto bad_prog_jp2 = make_genuine_jp2_2x2_rgb(expected_rgb, true, 5u, 1u);
		RECTO_EXPECT_ERR(decode_jpx_image(bad_prog_jp2), ErrorCode::DamagedFormat);

		// 3a. Multi-precinct (`Scod = 0x01` with explicit `PPx`/`PPy` precinct size exponents) across all 5
		// progression orders (`0=LRCP`, `1=RLCP`, `2=RPCL`, `3=PCRL`, `4=CPRL`) with `num_layers = 2`,
		// `num_decomp_levels = 1`, `3` components, and `2` precincts (`k = 0, 1`) at both `r = 0` and `r = 1`
		// on a `4x2` tile so `PCRL` (`k -> c -> r -> l`) and `CPRL` (`c -> k -> r -> l`) have distinct packet orders.
		{
			constexpr std::array<std::array<int32_t, 2>, 3> kLlPrec = {{
				{-80, -40},
				{-20, 20},
				{40, 80},
			}};
			constexpr std::array<std::array<int32_t, 2>, 3> kLhPrec = {{
				{8, 16},
				{-8, 12},
				{16, -16},
			}};
			std::vector<uint8_t> expected_4x2_rgb(4u * 2u * 3u, 0u);
			for (int c = 0; c < 3; ++c) {
				const std::array<int32_t, 4> row_low = {
					kLlPrec[c][0],
					(kLlPrec[c][0] + kLlPrec[c][1]) / 2,
					kLlPrec[c][1],
					kLlPrec[c][1],
				};
				const std::array<int32_t, 4> row_high = {
					kLhPrec[c][0],
					(kLhPrec[c][0] + kLhPrec[c][1]) / 2,
					kLhPrec[c][1],
					kLhPrec[c][1],
				};
				for (uint32_t x = 0; x < 4u; ++x) {
					const int32_t e0 = row_low[x] - (row_high[x] / 2);
					const int32_t o0 = row_high[x] + e0;
					expected_4x2_rgb[(0u * 4u + x) * 3u + c] = static_cast<uint8_t>(e0 + 128);
					expected_4x2_rgb[(1u * 4u + x) * 3u + c] = static_cast<uint8_t>(o0 + 128);
				}
			}

			auto make_mp_packet = [&](uint16_t l, int r, int c, int k, bool with_eph) -> std::vector<uint8_t> {
				if (l > 0u) {
					if (with_eph) {
						return {0x00u, 0xFFu, 0x92u};
					}
					return {0x00u};
				}
				if (r == 0) {
					const EncodedJ2kSubband sb_ll = encode_j2k_1x1_subband(kLlPrec[c][k], 9u);
					return build_j2k_packet_for_subbands(std::span<const EncodedJ2kSubband>(&sb_ll, 1u), with_eph);
				}
				const std::array<EncodedJ2kSubband, 3> sbs = {
					encode_j2k_1x1_subband(0, 9u),
					encode_j2k_1x1_subband(kLhPrec[c][k], 9u),
					encode_j2k_1x1_subband(0, 9u),
				};
				return build_j2k_packet_for_subbands(sbs, with_eph);
			};

			auto build_mp_codestream = [&](uint8_t prog_order, uint8_t scod, bool emit_sop, bool emit_eph) -> std::vector<uint8_t> {
				std::vector<uint8_t> mp_packets;
				uint16_t pkt_seq = 0u;
				auto append_mp = [&](uint16_t l, int r, int c, int k) {
					if (emit_sop) {
						mp_packets.push_back(0xFFu);
						mp_packets.push_back(0x91u);
						append_u16_be(mp_packets, 4u);
						append_u16_be(mp_packets, pkt_seq);
					}
					const auto pkt = make_mp_packet(l, r, c, k, emit_eph);
					mp_packets.insert(mp_packets.end(), pkt.begin(), pkt.end());
					++pkt_seq;
				};
				if (prog_order == 0u) { // LRCP: l -> r -> c -> k
					for (uint16_t l = 0; l < 2u; ++l) {
						for (int r = 0; r <= 1; ++r) {
							for (int c = 0; c < 3; ++c) {
								for (int k = 0; k < 2; ++k) {
									append_mp(l, r, c, k);
								}
							}
						}
					}
				} else if (prog_order == 1u) { // RLCP: r -> l -> c -> k
					for (int r = 0; r <= 1; ++r) {
						for (uint16_t l = 0; l < 2u; ++l) {
							for (int c = 0; c < 3; ++c) {
								for (int k = 0; k < 2; ++k) {
									append_mp(l, r, c, k);
								}
							}
						}
					}
				} else if (prog_order == 2u) { // RPCL: r -> k -> c -> l
					for (int r = 0; r <= 1; ++r) {
						for (int k = 0; k < 2; ++k) {
							for (int c = 0; c < 3; ++c) {
								for (uint16_t l = 0; l < 2u; ++l) {
									append_mp(l, r, c, k);
								}
							}
						}
					}
				} else if (prog_order == 3u) { // PCRL: k -> c -> r -> l
					for (int k = 0; k < 2; ++k) {
						for (int c = 0; c < 3; ++c) {
							for (int r = 0; r <= 1; ++r) {
								for (uint16_t l = 0; l < 2u; ++l) {
									append_mp(l, r, c, k);
								}
							}
						}
					}
				} else { // CPRL: c -> k -> r -> l
					for (int c = 0; c < 3; ++c) {
						for (int k = 0; k < 2; ++k) {
							for (int r = 0; r <= 1; ++r) {
								for (uint16_t l = 0; l < 2u; ++l) {
									append_mp(l, r, c, k);
								}
							}
						}
					}
				}

				std::vector<uint8_t> cs_mp = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
				append_u16_be(cs_mp, 47u);
				append_u16_be(cs_mp, 0u);
				append_u32_be(cs_mp, 4u); // Xsiz = 4
				append_u32_be(cs_mp, 2u); // Ysiz = 2
				append_u32_be(cs_mp, 0u);
				append_u32_be(cs_mp, 0u);
				append_u32_be(cs_mp, 4u); // XTsiz = 4
				append_u32_be(cs_mp, 2u); // YTsiz = 2
				append_u32_be(cs_mp, 0u);
				append_u32_be(cs_mp, 0u);
				append_u16_be(cs_mp, 3u); // Csiz = 3
				for (int c = 0; c < 3; ++c) {
					cs_mp.push_back(7u);
					cs_mp.push_back(1u);
					cs_mp.push_back(1u);
				}
				cs_mp.push_back(0xFFu);
				cs_mp.push_back(0x52u);
				append_u16_be(cs_mp, 14u);
				cs_mp.push_back(scod);
				cs_mp.push_back(prog_order); // SGcod progression order (0..4)
				append_u16_be(cs_mp, 2u);   // 2 layers
				cs_mp.push_back(0u);        // no MCT
				cs_mp.push_back(1u);        // 1 DWT decomposition level
				cs_mp.push_back(4u);        // code-block width exp
				cs_mp.push_back(4u);        // code-block height exp
				cs_mp.push_back(0u);        // code-block style
				cs_mp.push_back(1u);        // 5-3 reversible wavelet
				cs_mp.push_back(0x00u);     // r = 0: PPx = 0, PPy = 0 (1x1 precinct -> 2 precincts across 2x1 LL1)
				cs_mp.push_back(0x11u);     // r = 1: PPx = 1, PPy = 1 (2x2 precinct -> 2 precincts across 4x2 r=1)

				cs_mp.push_back(0xFFu);
				cs_mp.push_back(0x5Cu);
				append_u16_be(cs_mp, 7u);
				cs_mp.push_back(0x40u);
				for (int sb = 0; sb < 4; ++sb) {
					cs_mp.push_back(static_cast<uint8_t>(8u << 3u));
				}
				cs_mp.push_back(0xFFu);
				cs_mp.push_back(0x90u);
				append_u16_be(cs_mp, 10u);
				append_u16_be(cs_mp, 0u);
				append_u32_be(cs_mp, 14u + static_cast<uint32_t>(mp_packets.size()));
				cs_mp.push_back(0u);
				cs_mp.push_back(1u);
				cs_mp.push_back(0xFFu);
				cs_mp.push_back(0x93u);
				cs_mp.insert(cs_mp.end(), mp_packets.begin(), mp_packets.end());
				cs_mp.push_back(0xFFu);
				cs_mp.push_back(0xD9u);
				return cs_mp;
			};

			for (uint8_t prog_order = 0u; prog_order <= 4u; ++prog_order) {
				for (uint8_t marker_bits : {uint8_t{0x00u}, uint8_t{0x02u}, uint8_t{0x04u}, uint8_t{0x06u}}) {
					const uint8_t scod = static_cast<uint8_t>(0x01u | marker_bits);
					const bool has_sop = (marker_bits & 0x02u) != 0u;
					const bool has_eph = (marker_bits & 0x04u) != 0u;
					const auto cs_mp = build_mp_codestream(prog_order, scod, has_sop, has_eph);
					auto dec_mp = decode_jpx_image(cs_mp);
					RECTO_ASSERT_OK(dec_mp);
					EXPECT_EQ(dec_mp->width, 4u);
					EXPECT_EQ(dec_mp->height, 2u);
					EXPECT_EQ(dec_mp->components, 3u);
					EXPECT_EQ(dec_mp->pixels, expected_4x2_rgb)
						<< "prog_order=" << static_cast<int>(prog_order)
						<< " scod=0x" << std::hex << static_cast<int>(scod);
				}
			}

			// Negative SOP/EPH/Scod framing tests:
			// (1) Unexpected SOP marker when Scod & 0x02 == 0 must be rejected with DamagedFormat.
			RECTO_EXPECT_ERR(decode_jpx_image(build_mp_codestream(0u, 0x01u, true, false)), ErrorCode::DamagedFormat);
			// (2) Missing required EPH marker when Scod & 0x04 != 0 must be rejected with DamagedFormat.
			RECTO_EXPECT_ERR(decode_jpx_image(build_mp_codestream(0u, 0x05u, false, false)), ErrorCode::DamagedFormat);
			// (3) Unexpected EPH marker when Scod & 0x04 == 0 must be rejected with DamagedFormat.
			RECTO_EXPECT_ERR(decode_jpx_image(build_mp_codestream(0u, 0x01u, false, true)), ErrorCode::DamagedFormat);
			// (4) Reserved Scod bits (0xF8) must be rejected with DamagedFormat.
			RECTO_EXPECT_ERR(decode_jpx_image(build_mp_codestream(0u, 0x09u, false, false)), ErrorCode::DamagedFormat);
			// (5) Out-of-sequence SOP Nsop (corrupting the first SOP's Nsop from 0 to 1) and invalid Lsop != 4 must fail.
			{
				auto bad_nsop = build_mp_codestream(3u, 0x07u, true, true);
				auto bad_lsop = bad_nsop;
				// Locate SOD (0xFF, 0x93) followed immediately by the first SOP (0xFF, 0x91, 0x00, 0x04, 0x00, 0x00).
				bool found_sop = false;
				for (size_t i = 0; i + 8u <= bad_nsop.size(); ++i) {
					if (bad_nsop[i] == 0xFFu && bad_nsop[i + 1u] == 0x93u &&
						bad_nsop[i + 2u] == 0xFFu && bad_nsop[i + 3u] == 0x91u) {
						bad_nsop[i + 7u] = 0x01u; // Nsop = 1 instead of 0
						bad_lsop[i + 5u] = 0x05u; // Lsop = 5 instead of 4
						found_sop = true;
						break;
					}
				}
				ASSERT_TRUE(found_sop);
				RECTO_EXPECT_ERR(decode_jpx_image(bad_nsop), ErrorCode::DamagedFormat);
				RECTO_EXPECT_ERR(decode_jpx_image(bad_lsop), ErrorCode::DamagedFormat);
			}
			// (6) Tile-part header COD override (ITU-T T.800 §A.6.1) and missing packet / missing tile checks:
			{
				auto build_tile_cod_1x1 = [](int tile_scod, bool emit_eph, bool empty_payload) -> std::vector<uint8_t> {
					std::vector<uint8_t> b = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
					append_u16_be(b, 41u);
					append_u16_be(b, 0u);
					for (uint32_t v : {1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u}) {
						append_u32_be(b, v);
					}
					append_u16_be(b, 1u);
					b.insert(b.end(), {7u, 1u, 1u});
					// Main header COD with Scod = 0
					b.insert(b.end(), {0xFFu, 0x52u, 0x00u, 12u, 0u, 0u, 0u, 1u, 0u, 0u, 4u, 4u, 0u, 1u});
					// Main header QCD
					b.insert(b.end(), {0xFFu, 0x5Cu, 0x00u, 4u, 0x40u, 0x40u});
					// SOT
					b.insert(b.end(), {0xFFu, 0x90u, 0x00u, 10u, 0x00u, 0x00u});
					const uint32_t psot =
						14u + (tile_scod >= 0 ? 14u : 0u) + (empty_payload ? 0u : 1u) + (emit_eph ? 2u : 0u);
					append_u32_be(b, psot);
					b.insert(b.end(), {0u, 1u});
					if (tile_scod >= 0) {
						b.insert(b.end(), {
							0xFFu, 0x52u, 0x00u, 12u,
							static_cast<uint8_t>(tile_scod), 0u, 0u, 1u, 0u, 0u, 4u, 4u, 0u, 1u,
						});
					}
					b.insert(b.end(), {0xFFu, 0x93u}); // SOD
					if (!empty_payload) {
						b.push_back(0x00u); // Valid empty packet header (zero-length bit = 0)
					}
					if (emit_eph) {
						b.insert(b.end(), {0xFFu, 0x92u}); // EPH
					}
					b.insert(b.end(), {0xFFu, 0xD9u}); // EOC
					return b;
				};

				// Baseline valid empty packet header (0x00) -> 1x1 sample 128
				auto dec_base = decode_jpx_image(build_tile_cod_1x1(-1, false, false));
				RECTO_ASSERT_OK(dec_base);
				ASSERT_EQ(dec_base->pixels.size(), 1u);
				EXPECT_EQ(dec_base->pixels[0], 128u);

				// Tile-header COD enabling EPH (Scod = 0x04) with EPH present succeeds
				auto dec_tile_eph = decode_jpx_image(build_tile_cod_1x1(0x04, true, false));
				RECTO_ASSERT_OK(dec_tile_eph);
				ASSERT_EQ(dec_tile_eph->pixels.size(), 1u);
				EXPECT_EQ(dec_tile_eph->pixels[0], 128u);

				// Tile-header COD enabling EPH (Scod = 0x04) with EPH missing fails with DamagedFormat
				RECTO_EXPECT_ERR(decode_jpx_image(build_tile_cod_1x1(0x04, false, false)), ErrorCode::DamagedFormat);

				// Tile-header COD with reserved Scod bit (Scod = 0x08) fails with DamagedFormat
				RECTO_EXPECT_ERR(decode_jpx_image(build_tile_cod_1x1(0x08, false, false)), ErrorCode::DamagedFormat);

				// Missing required packet header (empty tile payload between SOD and EOC) fails with DamagedFormat
				RECTO_EXPECT_ERR(decode_jpx_image(build_tile_cod_1x1(-1, false, true)), ErrorCode::DamagedFormat);

				// Main-header and tile-header COD raw field validation (wavelet_type=2, xcb_offset=255, cb_style=0x40, mct=1 on 1-comp):
				auto build_custom_cod_qcd_1x1 = [](
					std::span<const uint8_t> main_cod_body,
					std::span<const uint8_t> main_qcd_body,
					std::span<const uint8_t> tile_cod_body,
					std::span<const uint8_t> tile_qcd_body,
					std::span<const uint8_t> pkt_bytes) -> std::vector<uint8_t> {
					std::vector<uint8_t> b = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
					append_u16_be(b, 41u);
					append_u16_be(b, 0u);
					for (uint32_t v : {1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u}) {
						append_u32_be(b, v);
					}
					append_u16_be(b, 1u);
					b.insert(b.end(), {7u, 1u, 1u});
					b.insert(b.end(), {0xFFu, 0x52u});
					append_u16_be(b, static_cast<uint16_t>(2u + main_cod_body.size()));
					b.insert(b.end(), main_cod_body.begin(), main_cod_body.end());
					b.insert(b.end(), {0xFFu, 0x5Cu});
					append_u16_be(b, static_cast<uint16_t>(2u + main_qcd_body.size()));
					b.insert(b.end(), main_qcd_body.begin(), main_qcd_body.end());
					b.insert(b.end(), {0xFFu, 0x90u, 0x00u, 10u, 0x00u, 0x00u});
					const uint32_t tile_hdr_extra =
						(tile_cod_body.empty() ? 0u : static_cast<uint32_t>(4u + tile_cod_body.size())) +
						(tile_qcd_body.empty() ? 0u : static_cast<uint32_t>(4u + tile_qcd_body.size()));
					append_u32_be(b, 14u + tile_hdr_extra + static_cast<uint32_t>(pkt_bytes.size()));
					b.insert(b.end(), {0u, 1u});
					if (!tile_cod_body.empty()) {
						b.insert(b.end(), {0xFFu, 0x52u});
						append_u16_be(b, static_cast<uint16_t>(2u + tile_cod_body.size()));
						b.insert(b.end(), tile_cod_body.begin(), tile_cod_body.end());
					}
					if (!tile_qcd_body.empty()) {
						b.insert(b.end(), {0xFFu, 0x5Cu});
						append_u16_be(b, static_cast<uint16_t>(2u + tile_qcd_body.size()));
						b.insert(b.end(), tile_qcd_body.begin(), tile_qcd_body.end());
					}
					b.insert(b.end(), {0xFFu, 0x93u});
					b.insert(b.end(), pkt_bytes.begin(), pkt_bytes.end());
					b.insert(b.end(), {0xFFu, 0xD9u});
					return b;
				};

				const std::array<uint8_t, 10> valid_cod0 = {0u, 0u, 0u, 1u, 0u, 0u, 4u, 4u, 0u, 1u};
				const std::array<uint8_t, 2> valid_qcd0 = {0x40u, 0x40u};
				const std::array<uint8_t, 1> pkt_1 = {0x00u};
				for (bool in_tile : {false, true}) {
					// wavelet_type = 2
					auto bad_wv = valid_cod0;
					bad_wv[9] = 2u;
					RECTO_EXPECT_ERR(
						decode_jpx_image(build_custom_cod_qcd_1x1(
							in_tile ? std::span<const uint8_t>(valid_cod0) : std::span<const uint8_t>(bad_wv),
							valid_qcd0,
							in_tile ? std::span<const uint8_t>(bad_wv) : std::span<const uint8_t>{},
							{},
							pkt_1)),
						ErrorCode::DamagedFormat);

					// width offset = 255
					auto bad_xcb = valid_cod0;
					bad_xcb[6] = 255u;
					RECTO_EXPECT_ERR(
						decode_jpx_image(build_custom_cod_qcd_1x1(
							in_tile ? std::span<const uint8_t>(valid_cod0) : std::span<const uint8_t>(bad_xcb),
							valid_qcd0,
							in_tile ? std::span<const uint8_t>(bad_xcb) : std::span<const uint8_t>{},
							{},
							pkt_1)),
						ErrorCode::DamagedFormat);

					// cb_style = 0x40
					auto bad_style = valid_cod0;
					bad_style[8] = 0x40u;
					RECTO_EXPECT_ERR(
						decode_jpx_image(build_custom_cod_qcd_1x1(
							in_tile ? std::span<const uint8_t>(valid_cod0) : std::span<const uint8_t>(bad_style),
							valid_qcd0,
							in_tile ? std::span<const uint8_t>(bad_style) : std::span<const uint8_t>{},
							{},
							pkt_1)),
						ErrorCode::DamagedFormat);
				}

				// Positive & negative QCD override tests:
				// Tile COD with decomposition=1 and inherited 1-subband QCD (style=0) must be rejected with DamagedFormat.
				const std::array<uint8_t, 10> cod_decomp1 = {0u, 0u, 0u, 1u, 0u, 1u, 4u, 4u, 0u, 1u};
				const std::array<uint8_t, 2> pkt_2 = {0x00u, 0x00u};
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_custom_cod_qcd_1x1(valid_cod0, valid_qcd0, cod_decomp1, {}, pkt_2)),
					ErrorCode::DamagedFormat);

				// Main COD with decomposition=1 and 1-subband main QCD (style=0) must be rejected with DamagedFormat.
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_custom_cod_qcd_1x1(cod_decomp1, valid_qcd0, {}, {}, pkt_2)),
					ErrorCode::DamagedFormat);

				// Positive tile QCD override: tile COD with decomposition=1 + tile QCD with 4 subband entries succeeds!
				const std::array<uint8_t, 5> valid_qcd1 = {0x40u, 0x40u, 0x40u, 0x40u, 0x40u};
				auto dec_tile_qcd = decode_jpx_image(
					build_custom_cod_qcd_1x1(valid_cod0, valid_qcd0, cod_decomp1, valid_qcd1, pkt_2));
				RECTO_ASSERT_OK(dec_tile_qcd);
				ASSERT_EQ(dec_tile_qcd->pixels.size(), 1u);
				EXPECT_EQ(dec_tile_qcd->pixels[0], 128u);

				// Incomplete 16-bit entry in scalar-expounded QCD (qstyle = 2, 3 bytes of SPqcd) must be rejected.
				const std::array<uint8_t, 4> odd_qcd2 = {0x42u, 0x40u, 0x00u, 0x40u};
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_custom_cod_qcd_1x1(valid_cod0, odd_qcd2, {}, {}, pkt_1)),
					ErrorCode::DamagedFormat);
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_custom_cod_qcd_1x1(valid_cod0, valid_qcd0, {}, odd_qcd2, pkt_1)),
					ErrorCode::DamagedFormat);

				// 64-bit tile/grid coordinate arithmetic with 0x80000000 origin (Xsiz=Ysiz=0x80000001, XOsiz=YOsiz=XTOsiz=YTOsiz=XTsiz=YTsiz=0x80000000):
				auto build_high_origin_1x1 = [](uint8_t prog_order, std::span<const uint8_t> qcd_body) -> std::vector<uint8_t> {
					std::vector<uint8_t> b = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
					append_u16_be(b, 41u);
					append_u16_be(b, 0u);
					for (uint32_t v : {
						0x80000001u, 0x80000001u,
						0x80000000u, 0x80000000u,
						0x80000000u, 0x80000000u,
						0x80000000u, 0x80000000u
					}) {
						append_u32_be(b, v);
					}
					append_u16_be(b, 1u);
					b.insert(b.end(), {7u, 1u, 1u});
					b.insert(b.end(), {0xFFu, 0x52u, 0x00u, 12u, 0u, prog_order, 0u, 1u, 0u, 0u, 4u, 4u, 0u, 1u});
					b.insert(b.end(), {0xFFu, 0x5Cu});
					append_u16_be(b, static_cast<uint16_t>(2u + qcd_body.size()));
					b.insert(b.end(), qcd_body.begin(), qcd_body.end());
					b.insert(b.end(), {0xFFu, 0x90u, 0x00u, 10u, 0x00u, 0x00u});
					append_u32_be(b, 15u);
					b.insert(b.end(), {0u, 1u, 0xFFu, 0x93u, 0x00u, 0xFFu, 0xD9u});
					return b;
				};
				for (uint8_t prog : {uint8_t{0u}, uint8_t{3u}}) {
					auto dec_hi = decode_jpx_image(build_high_origin_1x1(prog, valid_qcd0));
					RECTO_ASSERT_OK(dec_hi);
					ASSERT_EQ(dec_hi->pixels.size(), 1u);
					EXPECT_EQ(dec_hi->pixels[0], 128u);
				}
				// Malformed non-(1 + 3*k) QCD subband count (2 entries) at 0x80000000 origin must fail with DamagedFormat (not be skipped by 32-bit wrap):
				const std::array<uint8_t, 3> malformed_qcd_2sb = {0x40u, 0x40u, 0x40u};
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_high_origin_1x1(0u, malformed_qcd_2sb)),
					ErrorCode::DamagedFormat);

				// ITU-T T.800 §A.6.4: Retained higher-resolution QCD subband entries (4 entries = 1 + 3*1) are permitted when
				// main COD decomposition depth is truncated to 0, or when a tile overrides COD depth from 1 down to 0 while inheriting main QCD:
				auto dec_retained_main_qcd = decode_jpx_image(
					build_custom_cod_qcd_1x1(valid_cod0, valid_qcd1, {}, {}, pkt_1));
				RECTO_ASSERT_OK(dec_retained_main_qcd);
				ASSERT_EQ(dec_retained_main_qcd->pixels.size(), 1u);
				EXPECT_EQ(dec_retained_main_qcd->pixels[0], 128u);

				auto dec_tile_down_cod = decode_jpx_image(
					build_custom_cod_qcd_1x1(cod_decomp1, valid_qcd1, valid_cod0, {}, pkt_1));
				RECTO_ASSERT_OK(dec_tile_down_cod);
				ASSERT_EQ(dec_tile_down_cod->pixels.size(), 1u);
				EXPECT_EQ(dec_tile_down_cod->pixels[0], 128u);

				// Per-component COC (0xFF53) and QCC (0xFF5D) overrides in main header and tile-part header:
				auto build_coc_qcc_1x1 = [](
					std::span<const uint8_t> main_cod_body,
					std::span<const uint8_t> main_coc_body,
					std::span<const uint8_t> main_qcd_body,
					std::span<const uint8_t> main_qcc_body,
					std::span<const uint8_t> tile_coc_body,
					std::span<const uint8_t> tile_qcc_body,
					std::span<const uint8_t> pkt_bytes) -> std::vector<uint8_t> {
					std::vector<uint8_t> b = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
					append_u16_be(b, 41u);
					append_u16_be(b, 0u);
					for (uint32_t v : {1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u}) {
						append_u32_be(b, v);
					}
					append_u16_be(b, 1u);
					b.insert(b.end(), {7u, 1u, 1u});
					b.insert(b.end(), {0xFFu, 0x52u});
					append_u16_be(b, static_cast<uint16_t>(2u + main_cod_body.size()));
					b.insert(b.end(), main_cod_body.begin(), main_cod_body.end());
					if (!main_coc_body.empty()) {
						b.insert(b.end(), {0xFFu, 0x53u});
						append_u16_be(b, static_cast<uint16_t>(2u + main_coc_body.size()));
						b.insert(b.end(), main_coc_body.begin(), main_coc_body.end());
					}
					b.insert(b.end(), {0xFFu, 0x5Cu});
					append_u16_be(b, static_cast<uint16_t>(2u + main_qcd_body.size()));
					b.insert(b.end(), main_qcd_body.begin(), main_qcd_body.end());
					if (!main_qcc_body.empty()) {
						b.insert(b.end(), {0xFFu, 0x5Du});
						append_u16_be(b, static_cast<uint16_t>(2u + main_qcc_body.size()));
						b.insert(b.end(), main_qcc_body.begin(), main_qcc_body.end());
					}
					b.insert(b.end(), {0xFFu, 0x90u, 0x00u, 10u, 0x00u, 0x00u});
					const uint32_t tile_extra =
						(tile_coc_body.empty() ? 0u : static_cast<uint32_t>(4u + tile_coc_body.size())) +
						(tile_qcc_body.empty() ? 0u : static_cast<uint32_t>(4u + tile_qcc_body.size()));
					append_u32_be(b, 14u + tile_extra + static_cast<uint32_t>(pkt_bytes.size()));
					b.insert(b.end(), {0u, 1u});
					if (!tile_coc_body.empty()) {
						b.insert(b.end(), {0xFFu, 0x53u});
						append_u16_be(b, static_cast<uint16_t>(2u + tile_coc_body.size()));
						b.insert(b.end(), tile_coc_body.begin(), tile_coc_body.end());
					}
					if (!tile_qcc_body.empty()) {
						b.insert(b.end(), {0xFFu, 0x5Du});
						append_u16_be(b, static_cast<uint16_t>(2u + tile_qcc_body.size()));
						b.insert(b.end(), tile_qcc_body.begin(), tile_qcc_body.end());
					}
					b.insert(b.end(), {0xFFu, 0x93u});
					b.insert(b.end(), pkt_bytes.begin(), pkt_bytes.end());
					b.insert(b.end(), {0xFFu, 0xD9u});
					return b;
				};
				// Main COD has decomp=0, main COC[0] overrides to decomp=1, main QCD has 4 subbands -> succeeds!
				const std::array<uint8_t, 7> coc0_decomp1 = {0u, 0u, 1u, 4u, 4u, 0u, 1u};
				auto dec_coc = decode_jpx_image(
					build_coc_qcc_1x1(valid_cod0, coc0_decomp1, valid_qcd1, {}, {}, {}, pkt_2));
				RECTO_ASSERT_OK(dec_coc);
				ASSERT_EQ(dec_coc->pixels.size(), 1u);
				EXPECT_EQ(dec_coc->pixels[0], 128u);

				// Main COD has decomp=0, main COC[0] overrides to decomp=1, main QCD has 4 subbands, main QCC[0] overrides to 4 subbands -> succeeds,
				// whereas undersized 1-subband main QCD with decomp=1 COC[0] fails with DamagedFormat even when QCC[0] is present:
				const std::array<uint8_t, 6> qcc0_decomp1 = {0u, 0x40u, 0x40u, 0x40u, 0x40u, 0x40u};
				auto dec_qcc = decode_jpx_image(
					build_coc_qcc_1x1(valid_cod0, coc0_decomp1, valid_qcd1, qcc0_decomp1, {}, {}, pkt_2));
				RECTO_ASSERT_OK(dec_qcc);
				ASSERT_EQ(dec_qcc->pixels.size(), 1u);
				EXPECT_EQ(dec_qcc->pixels[0], 128u);
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_coc_qcc_1x1(valid_cod0, coc0_decomp1, valid_qcd0, qcc0_decomp1, {}, {}, pkt_2)),
					ErrorCode::DamagedFormat);

				// Tile-part COC[0] and QCC[0] overriding main COD/QCD -> succeeds!
				auto dec_tp_coc_qcc = decode_jpx_image(
					build_coc_qcc_1x1(valid_cod0, {}, valid_qcd0, {}, coc0_decomp1, qcc0_decomp1, pkt_2));
				RECTO_ASSERT_OK(dec_tp_coc_qcc);
				ASSERT_EQ(dec_tp_coc_qcc->pixels.size(), 1u);
				EXPECT_EQ(dec_tp_coc_qcc->pixels[0], 128u);

				// Invalid COC component index (Ccoc = 1 on 1-component image) and reserved Scoc bit (Scoc = 0x02) -> DamagedFormat:
				const std::array<uint8_t, 7> bad_ccoc = {1u, 0u, 1u, 4u, 4u, 0u, 1u};
				const std::array<uint8_t, 7> bad_scoc = {0u, 2u, 1u, 4u, 4u, 0u, 1u};
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_coc_qcc_1x1(valid_cod0, bad_ccoc, valid_qcd1, {}, {}, {}, pkt_2)),
					ErrorCode::DamagedFormat);
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_coc_qcc_1x1(valid_cod0, bad_scoc, valid_qcd1, {}, {}, {}, pkt_2)),
					ErrorCode::DamagedFormat);

				// Mixed-component decomposition depths (3 components, COD decomp=1, COC[0] decomp=0, inherited 4-subband QCD):
				auto build_mixed_depth_3comp = [](std::span<const uint8_t> qcc_body) -> std::vector<uint8_t> {
					std::vector<uint8_t> b = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
					append_u16_be(b, 47u);
					append_u16_be(b, 0u);
					for (uint32_t v : {1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u}) {
						append_u32_be(b, v);
					}
					append_u16_be(b, 3u);
					for (int c = 0; c < 3; ++c) {
						b.insert(b.end(), {7u, 1u, 1u});
					}
					// COD: decomp=1
					b.insert(b.end(), {0xFFu, 0x52u, 0x00u, 12u, 0u, 0u, 0u, 1u, 0u, 1u, 4u, 4u, 0u, 1u});
					// COC[0]: decomp=0
					b.insert(b.end(), {0xFFu, 0x53u, 0x00u, 9u, 0u, 0u, 0u, 4u, 4u, 0u, 1u});
					// QCD: 4 subband entries (1 + 3 * max_decomp_levels)
					b.insert(b.end(), {0xFFu, 0x5Cu, 0x00u, 7u, 0x40u, 0x40u, 0x40u, 0x40u, 0x40u});
					if (!qcc_body.empty()) {
						b.insert(b.end(), {0xFFu, 0x5Du});
						append_u16_be(b, static_cast<uint16_t>(2u + qcc_body.size()));
						b.insert(b.end(), qcc_body.begin(), qcc_body.end());
					}
					// SOT + SOD + 5 empty packets (3 at r=0 for c=0,1,2; 2 at r=1 for c=1,2) + EOC
					b.insert(b.end(), {0xFFu, 0x90u, 0x00u, 10u, 0x00u, 0x00u});
					append_u32_be(b, 19u);
					b.insert(b.end(), {0u, 1u, 0xFFu, 0x93u, 0u, 0u, 0u, 0u, 0u, 0xFFu, 0xD9u});
					return b;
				};
				// Inherited 4-entry QCD with mixed component depths (c=0 at level 0, c=1,2 at level 1) succeeds:
				auto dec_mixed_inh = decode_jpx_image(build_mixed_depth_3comp({}));
				RECTO_ASSERT_OK(dec_mixed_inh);
				ASSERT_EQ(dec_mixed_inh->pixels.size(), 3u);
				EXPECT_EQ(dec_mixed_inh->pixels[0], 128u);
				EXPECT_EQ(dec_mixed_inh->pixels[1], 128u);
				EXPECT_EQ(dec_mixed_inh->pixels[2], 128u);

				// Explicit 1-entry or retained 4-entry QCC[0] for level-0 component 0 succeeds:
				const std::array<uint8_t, 3> qcc0_1sb = {0u, 0x40u, 0x40u};
				auto dec_mixed_qcc = decode_jpx_image(build_mixed_depth_3comp(qcc0_1sb));
				RECTO_ASSERT_OK(dec_mixed_qcc);
				ASSERT_EQ(dec_mixed_qcc->pixels.size(), 3u);
				auto dec_mixed_retained_qcc = decode_jpx_image(build_mixed_depth_3comp(qcc0_decomp1));
				RECTO_ASSERT_OK(dec_mixed_retained_qcc);
				ASSERT_EQ(dec_mixed_retained_qcc->pixels.size(), 3u);

				// Malformed 2-entry QCC[0] (non-3k+1 count) for level-0 component 0 fails with DamagedFormat:
				const std::array<uint8_t, 4> qcc0_bad_2sb = {0u, 0x40u, 0x40u, 0x40u};
				RECTO_EXPECT_ERR(
					decode_jpx_image(build_mixed_depth_3comp(qcc0_bad_2sb)),
					ErrorCode::DamagedFormat);

				// Component depths [1, 0, 0] (COD decomp=0, COC[0] decomp=1) with 4-entry QCC[0]:
				// 4-entry QCD succeeds, whereas 1-entry (undersized) QCD is rejected with DamagedFormat:
				auto build_depths_100 = [](bool short_qcd) -> std::vector<uint8_t> {
					std::vector<uint8_t> b = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
					append_u16_be(b, 47u);
					append_u16_be(b, 0u);
					for (uint32_t v : {1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u}) {
						append_u32_be(b, v);
					}
					append_u16_be(b, 3u);
					for (int c = 0; c < 3; ++c) {
						b.insert(b.end(), {7u, 1u, 1u});
					}
					b.insert(b.end(), {0xFFu, 0x52u, 0x00u, 12u, 0u, 0u, 0u, 1u, 0u, 0u, 4u, 4u, 0u, 1u}); // COD decomp=0
					b.insert(b.end(), {0xFFu, 0x53u, 0x00u, 9u, 0u, 0u, 1u, 4u, 4u, 0u, 1u});             // COC[0] decomp=1
					b.insert(b.end(), {0xFFu, 0x5Cu});
					append_u16_be(b, short_qcd ? 4u : 7u);
					b.push_back(0x40u);
					for (int n = 0; n < (short_qcd ? 1 : 4); ++n) {
						b.push_back(0x40u);
					}
					b.insert(b.end(), {0xFFu, 0x5Du, 0x00u, 8u, 0u, 0x40u, 0x40u, 0x40u, 0x40u, 0x40u}); // QCC[0] 4 entries
					b.insert(b.end(), {0xFFu, 0x90u, 0x00u, 10u, 0x00u, 0x00u});
					append_u32_be(b, 18u);
					b.insert(b.end(), {0u, 1u, 0xFFu, 0x93u, 0u, 0u, 0u, 0u, 0xFFu, 0xD9u});
					return b;
				};
				auto dec_100_ok = decode_jpx_image(build_depths_100(false));
				RECTO_ASSERT_OK(dec_100_ok);
				ASSERT_EQ(dec_100_ok->pixels.size(), 3u);
				RECTO_EXPECT_ERR(decode_jpx_image(build_depths_100(true)), ErrorCode::DamagedFormat);
			}
		}

		// 3b. Decode synthetic JP2 streams covering:
		// - Multi-sample code-block exercising ITU-T T.800 Table D.1 ZC contexts (`v_sum == 1` -> ctx 3, `v_sum == 0 && d_sum >= 2` -> ctx 2)
		// - 2x2 multi-tile (4x4 image split into four 2x2 tiles) JP2 codestream
		// - 9-7 irreversible lossy DWT with non-zero 11-bit mantissa step sizes (`mu_b != 0`) and ICT
		{
			// (i) 2x2 single-level (0 DWT levels, 2x2 LL0 code-block) where samples (0,0), (1,0), (0,1), (1,1)
			// become significant in column-stripe order:
			// - (0,0) = 64: h=0, v=0, d=0 -> ctx 0
			// - (0,1) = 64: top neighbor (0,0) is significant -> h=0, v=1, d=0 -> ctx 3 (`v_sum == 1`)
			// - (1,0) = 64: left (0,0) and bottom-left (0,1) are significant -> h=1, v=0, d=1 -> ctx 6
			// - (1,1) = 64: left (0,1), top (1,0), top-left (0,0) are significant -> h=1, v=1, d=1 -> ctx 7
			auto encode_2x2_all64_ll0 = []() -> EncodedJ2kSubband {
				EncodedJ2kSubband res{};
				res.zero_bitplanes = 2u; // mb_total = 9, top_bp = 6 (val = 64 = 1 << 6) -> zbp = 8 - 6 = 2
				res.num_passes = 1u + 3u * 6u; // 19 passes (CUP on bp=6, then 6*(SPP, MRP, CUP) on bp=5..0)
				std::array<TestMqContext, 19> ctxs{};
				ctxs[0].index = 4u;
				ctxs[17].index = 3u;
				ctxs[18].index = 46u;
				TestMqEncoder enc;
				// Pass 0 (CUP on bp=6, stripe_h=2 so no RLC):
				// x=0, y=0: ZC ctx 0 -> 1, SC (h=0, v=0 -> ctx 9, xor 0) -> 0
				enc.encode(ctxs[0], 1u);
				enc.encode(ctxs[9], 0u);
				// x=0, y=1: top (0,0) sig -> v_sum=1 -> ZC ctx 3 -> 1, SC (h=0, v=1 -> ctx 10, xor 0) -> 0
				enc.encode(ctxs[3], 1u);
				enc.encode(ctxs[10], 0u);
				// x=1, y=0: left (0,0) & bottom-left (0,1) sig -> h=1, v=0, d=1 -> ZC ctx 6 -> 1, SC (h=1, v=0 -> ctx 12, xor 0) -> 0
				enc.encode(ctxs[6], 1u);
				enc.encode(ctxs[12], 0u);
				// x=1, y=1: left (0,1), top (1,0), top-left (0,0) sig -> h=1, v=1, d=1 -> ZC ctx 7 -> 1, SC (h=1, v=1 -> ctx 13, xor 0) -> 0
				enc.encode(ctxs[7], 1u);
				enc.encode(ctxs[13], 0u);
				// Remaining 6 bitplanes (bp=5..0): all 4 samples are already significant, so SPP and CUP do nothing,
				// and MRP decodes 4 zero bits (ctx 15 first time since each has significant neighbors, then ctx 16).
				for (int bp = 5; bp >= 0; --bp) {
					const uint8_t mr_ctx = (bp == 5) ? 15u : 16u;
					for (int k = 0; k < 4; ++k) {
						enc.encode(ctxs[mr_ctx], 0u);
					}
				}
				res.bytes = enc.finish();
				return res;
			};

			const EncodedJ2kSubband sb_2x2 = encode_2x2_all64_ll0();
			std::vector<uint8_t> pkt_0lvl;
			for (int c = 0; c < 3; ++c) {
				const auto p = build_j2k_packet_for_subbands(std::span<const EncodedJ2kSubband>(&sb_2x2, 1u));
				pkt_0lvl.insert(pkt_0lvl.end(), p.begin(), p.end());
			}
			std::vector<uint8_t> cs_0lvl = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
			append_u16_be(cs_0lvl, 47u);
			append_u16_be(cs_0lvl, 0u);
			append_u32_be(cs_0lvl, 2u);
			append_u32_be(cs_0lvl, 2u);
			append_u32_be(cs_0lvl, 0u);
			append_u32_be(cs_0lvl, 0u);
			append_u32_be(cs_0lvl, 2u);
			append_u32_be(cs_0lvl, 2u);
			append_u32_be(cs_0lvl, 0u);
			append_u32_be(cs_0lvl, 0u);
			append_u16_be(cs_0lvl, 3u);
			for (int c = 0; c < 3; ++c) {
				cs_0lvl.push_back(7u);
				cs_0lvl.push_back(1u);
				cs_0lvl.push_back(1u);
			}
			cs_0lvl.push_back(0xFFu);
			cs_0lvl.push_back(0x52u);
			append_u16_be(cs_0lvl, 12u);
			cs_0lvl.push_back(0u);
			cs_0lvl.push_back(0u);
			append_u16_be(cs_0lvl, 1u);
			cs_0lvl.push_back(0u); // no MCT
			cs_0lvl.push_back(0u); // 0 DWT levels -> 2x2 LL0 code-block!
			cs_0lvl.push_back(4u);
			cs_0lvl.push_back(4u);
			cs_0lvl.push_back(0u);
			cs_0lvl.push_back(1u); // 5-3 reversible
			cs_0lvl.push_back(0xFFu);
			cs_0lvl.push_back(0x5Cu);
			append_u16_be(cs_0lvl, 4u);
			cs_0lvl.push_back(0x40u); // guard=2, qstyle=0
			cs_0lvl.push_back(static_cast<uint8_t>(8u << 3u)); // eps=8 -> mb_total=9
			cs_0lvl.push_back(0xFFu);
			cs_0lvl.push_back(0x90u);
			append_u16_be(cs_0lvl, 10u);
			append_u16_be(cs_0lvl, 0u);
			append_u32_be(cs_0lvl, 14u + static_cast<uint32_t>(pkt_0lvl.size()));
			cs_0lvl.push_back(0u);
			cs_0lvl.push_back(1u);
			cs_0lvl.push_back(0xFFu);
			cs_0lvl.push_back(0x93u);
			cs_0lvl.insert(cs_0lvl.end(), pkt_0lvl.begin(), pkt_0lvl.end());
			cs_0lvl.push_back(0xFFu);
			cs_0lvl.push_back(0xD9u);

			auto dec_2x2_cb = decode_jpx_image(cs_0lvl);
			RECTO_ASSERT_OK(dec_2x2_cb);
			ASSERT_EQ(dec_2x2_cb->pixels.size(), 12u);
			for (uint8_t px : dec_2x2_cb->pixels) {
				EXPECT_EQ(px, 192u); // 64 + 128 DC shift = 192
			}

			// (ii) 2x2 multi-tile codestream (4x4 image split into four 2x2 tiles, each tile constant colour):
			std::vector<uint8_t> cs_tiled = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
			append_u16_be(cs_tiled, 47u);
			append_u16_be(cs_tiled, 0u);
			append_u32_be(cs_tiled, 4u); // Xsiz = 4
			append_u32_be(cs_tiled, 4u); // Ysiz = 4
			append_u32_be(cs_tiled, 0u);
			append_u32_be(cs_tiled, 0u);
			append_u32_be(cs_tiled, 2u); // XTsiz = 2
			append_u32_be(cs_tiled, 2u); // YTsiz = 2
			append_u32_be(cs_tiled, 0u);
			append_u32_be(cs_tiled, 0u);
			append_u16_be(cs_tiled, 3u);
			for (int c = 0; c < 3; ++c) {
				cs_tiled.push_back(7u);
				cs_tiled.push_back(1u);
				cs_tiled.push_back(1u);
			}
			cs_tiled.push_back(0xFFu);
			cs_tiled.push_back(0x52u);
			append_u16_be(cs_tiled, 12u);
			cs_tiled.push_back(0u);
			cs_tiled.push_back(0u);
			append_u16_be(cs_tiled, 1u);
			cs_tiled.push_back(0u); // no MCT
			cs_tiled.push_back(1u); // 1 DWT level per 2x2 tile
			cs_tiled.push_back(4u);
			cs_tiled.push_back(4u);
			cs_tiled.push_back(0u);
			cs_tiled.push_back(1u);
			cs_tiled.push_back(0xFFu);
			cs_tiled.push_back(0x5Cu);
			append_u16_be(cs_tiled, 7u);
			cs_tiled.push_back(0x40u);
			for (int sb = 0; sb < 4; ++sb) {
				cs_tiled.push_back(static_cast<uint8_t>(8u << 3u));
			}
			const std::array<int32_t, 4> tile_vals = {-100, -50, 25, 100};
			for (uint16_t t = 0; t < 4u; ++t) {
				std::vector<uint8_t> t_pkts;
				const EncodedJ2kSubband sb_dc = encode_j2k_1x1_subband(tile_vals[t], 9u);
				const EncodedJ2kSubband sb_zero = encode_j2k_1x1_subband(0, 9u);
				for (int c = 0; c < 3; ++c) {
					const auto p0 = build_j2k_packet_for_subbands(std::span<const EncodedJ2kSubband>(&sb_dc, 1u));
					t_pkts.insert(t_pkts.end(), p0.begin(), p0.end());
				}
				const std::array<EncodedJ2kSubband, 3> zero_sbs = {sb_zero, sb_zero, sb_zero};
				for (int c = 0; c < 3; ++c) {
					const auto p1 = build_j2k_packet_for_subbands(zero_sbs);
					t_pkts.insert(t_pkts.end(), p1.begin(), p1.end());
				}
				cs_tiled.push_back(0xFFu);
				cs_tiled.push_back(0x90u);
				append_u16_be(cs_tiled, 10u);
				append_u16_be(cs_tiled, t); // Isot = t
				append_u32_be(cs_tiled, 14u + static_cast<uint32_t>(t_pkts.size()));
				cs_tiled.push_back(0u);
				cs_tiled.push_back(1u);
				cs_tiled.push_back(0xFFu);
				cs_tiled.push_back(0x93u);
				cs_tiled.insert(cs_tiled.end(), t_pkts.begin(), t_pkts.end());
			}
			cs_tiled.push_back(0xFFu);
			cs_tiled.push_back(0xD9u);

			auto dec_tiled = decode_jpx_image(cs_tiled);
			RECTO_ASSERT_OK(dec_tiled);
			ASSERT_EQ(dec_tiled->width, 4u);
			ASSERT_EQ(dec_tiled->height, 4u);
			for (uint32_t y = 0; y < 4u; ++y) {
				for (uint32_t x = 0; x < 4u; ++x) {
					const uint32_t tid = (y / 2u) * 2u + (x / 2u);
					const uint8_t exp_v = static_cast<uint8_t>(tile_vals[tid] + 128);
					const size_t idx = (static_cast<size_t>(y) * 4u + x) * 3u;
					EXPECT_EQ(dec_tiled->pixels[idx + 0u], exp_v);
					EXPECT_EQ(dec_tiled->pixels[idx + 1u], exp_v);
					EXPECT_EQ(dec_tiled->pixels[idx + 2u], exp_v);
				}
			}

			// (iii) 9-7 irreversible lossy DWT (`wavelet_type = 0`) with scalar expounded QCD (`qstyle = 2`,
			// `eps = 8`, `mu = 1024` -> step size `Delta_b = 1.5 * 2^G_b`) and ICT (`enable_mct = 1`):
			// Encode Y = 40 (so Y_dequant = 40 * 1.5 = 60 -> +128 = 188), Cb = 0, Cr = 20 (Cr_dequant = 30 -> R = 188 + 1.402*30 = 230).
			std::vector<uint8_t> cs_97 = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
			append_u16_be(cs_97, 47u);
			append_u16_be(cs_97, 0u);
			append_u32_be(cs_97, 2u);
			append_u32_be(cs_97, 2u);
			append_u32_be(cs_97, 0u);
			append_u32_be(cs_97, 0u);
			append_u32_be(cs_97, 2u);
			append_u32_be(cs_97, 2u);
			append_u32_be(cs_97, 0u);
			append_u32_be(cs_97, 0u);
			append_u16_be(cs_97, 3u);
			for (int c = 0; c < 3; ++c) {
				cs_97.push_back(7u);
				cs_97.push_back(1u);
				cs_97.push_back(1u);
			}
			cs_97.push_back(0xFFu);
			cs_97.push_back(0x52u);
			append_u16_be(cs_97, 12u);
			cs_97.push_back(0u);
			cs_97.push_back(0u);
			append_u16_be(cs_97, 1u);
			cs_97.push_back(1u); // MCT = 1 (ICT)
			cs_97.push_back(1u); // 1 DWT level
			cs_97.push_back(4u);
			cs_97.push_back(4u);
			cs_97.push_back(0u);
			cs_97.push_back(0u); // 9-7 irreversible wavelet!
			cs_97.push_back(0xFFu);
			cs_97.push_back(0x5Cu);
			append_u16_be(cs_97, 11u); // 3 + 4 * 2 bytes
			cs_97.push_back(0x42u);     // guard_bits = 2, qstyle = 2 (scalar expounded)
			for (int sb = 0; sb < 4; ++sb) {
				append_u16_be(cs_97, static_cast<uint16_t>((8u << 11u) | 1024u)); // eps = 8, mu = 1024 (1 + 1024/2048 = 1.5)
			}
			std::vector<uint8_t> pkts_97;
			const std::array<int32_t, 3> ycbcr_ll = {40, 0, 20};
			const EncodedJ2kSubband sb_z = encode_j2k_1x1_subband(0, 9u);
			for (int c = 0; c < 3; ++c) {
				const EncodedJ2kSubband sb_c = encode_j2k_1x1_subband(ycbcr_ll[c], 9u);
				const auto p0 = build_j2k_packet_for_subbands(std::span<const EncodedJ2kSubband>(&sb_c, 1u));
				pkts_97.insert(pkts_97.end(), p0.begin(), p0.end());
			}
			const std::array<EncodedJ2kSubband, 3> z3 = {sb_z, sb_z, sb_z};
			for (int c = 0; c < 3; ++c) {
				const auto p1 = build_j2k_packet_for_subbands(z3);
				pkts_97.insert(pkts_97.end(), p1.begin(), p1.end());
			}
			cs_97.push_back(0xFFu);
			cs_97.push_back(0x90u);
			append_u16_be(cs_97, 10u);
			append_u16_be(cs_97, 0u);
			append_u32_be(cs_97, 14u + static_cast<uint32_t>(pkts_97.size()));
			cs_97.push_back(0u);
			cs_97.push_back(1u);
			cs_97.push_back(0xFFu);
			cs_97.push_back(0x93u);
			cs_97.insert(cs_97.end(), pkts_97.begin(), pkts_97.end());
			cs_97.push_back(0xFFu);
			cs_97.push_back(0xD9u);

			auto dec_97 = decode_jpx_image(cs_97);
			RECTO_ASSERT_OK(dec_97);
			ASSERT_EQ(dec_97->pixels.size(), 12u);
			// With eps=8, mu=1024 (Delta_0 = 1.5), Y_dequant = 40 * 1.5 = 60, Cb_dequant = 0, Cr_dequant = 20 * 1.5 = 30.
			// After 2D 9-7 inverse DWT and ICT: R = round(60 + 1.402 * 30) + 128 = 230, G = round(60 - 0.71414 * 30) + 128 = 167, B = 60 + 128 = 188.
			EXPECT_EQ(dec_97->pixels[0], 230u);
			EXPECT_EQ(dec_97->pixels[1], 167u);
			EXPECT_EQ(dec_97->pixels[2], 188u);

			// (iv) Odd-origin JPX tiles (`(x0 & 1) != 0` and `(y0 & 1) != 0`) with 1-level 5-3 and 9-7 DWT:
			// Test both `n == 1` (`[1, 2) x [1, 2)`, 1x1 high-pass `HH1` subband) and `n == 3` (`[1, 4) x [1, 4)`,
			// `LL1` = 1x1, `HL1` = 2x1, `LH1` = 1x2, `HH1` = 2x2) under ASan.
			for (uint8_t wv_type : {uint8_t{1u}, uint8_t{0u}}) {
				// 3x3 odd-origin tile `[1, 4) x [1, 4)` (`XOsiz = 1, YOsiz = 1, Xsiz = 4, Ysiz = 4`):
				// Resolution 0 (`LL1` is 1x1) = 30; Resolution 1 (`HL1`, `LH1`, `HH1`) uses an empty packet (`0x00`).
				const EncodedJ2kSubband sb_ll30 = encode_j2k_1x1_subband(30, 9u);
				std::vector<uint8_t> odd_pkts =
					build_j2k_packet_for_subbands(std::span<const EncodedJ2kSubband>(&sb_ll30, 1u));
				odd_pkts.push_back(0x00u); // Empty packet for Resolution 1 (all detail subbands zero)

				std::vector<uint8_t> cs_odd3 = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
				append_u16_be(cs_odd3, 41u); // Lsiz = 38 + 3*1 = 41 (1 component)
				append_u16_be(cs_odd3, 0u);
				append_u32_be(cs_odd3, 4u);  // Xsiz = 4
				append_u32_be(cs_odd3, 4u);  // Ysiz = 4
				append_u32_be(cs_odd3, 1u);  // XOsiz = 1 (odd origin!)
				append_u32_be(cs_odd3, 1u);  // YOsiz = 1 (odd origin!)
				append_u32_be(cs_odd3, 4u);  // XTsiz = 4
				append_u32_be(cs_odd3, 4u);  // YTsiz = 4
				append_u32_be(cs_odd3, 0u);  // XTOsiz = 0
				append_u32_be(cs_odd3, 0u);  // YTOsiz = 0
				append_u16_be(cs_odd3, 1u);  // Csiz = 1
				cs_odd3.push_back(7u);       // 8-bit unsigned
				cs_odd3.push_back(1u);
				cs_odd3.push_back(1u);
				cs_odd3.push_back(0xFFu);
				cs_odd3.push_back(0x52u);
				append_u16_be(cs_odd3, 12u);
				cs_odd3.push_back(0u);
				cs_odd3.push_back(0u);
				append_u16_be(cs_odd3, 1u);
				cs_odd3.push_back(0u);
				cs_odd3.push_back(1u); // 1 DWT decomposition level
				cs_odd3.push_back(4u);
				cs_odd3.push_back(4u);
				cs_odd3.push_back(0u);
				cs_odd3.push_back(wv_type);
				cs_odd3.push_back(0xFFu);
				cs_odd3.push_back(0x5Cu);
				append_u16_be(cs_odd3, 7u);
				cs_odd3.push_back(0x40u);
				for (int sb = 0; sb < 4; ++sb) {
					cs_odd3.push_back(static_cast<uint8_t>(8u << 3u));
				}
				cs_odd3.push_back(0xFFu);
				cs_odd3.push_back(0x90u);
				append_u16_be(cs_odd3, 10u);
				append_u16_be(cs_odd3, 0u);
				append_u32_be(cs_odd3, 14u + static_cast<uint32_t>(odd_pkts.size()));
				cs_odd3.push_back(0u);
				cs_odd3.push_back(1u);
				cs_odd3.push_back(0xFFu);
				cs_odd3.push_back(0x93u);
				cs_odd3.insert(cs_odd3.end(), odd_pkts.begin(), odd_pkts.end());
				cs_odd3.push_back(0xFFu);
				cs_odd3.push_back(0xD9u);

				auto dec_odd3 = decode_jpx_image(cs_odd3);
				RECTO_ASSERT_OK(dec_odd3);
				EXPECT_EQ(dec_odd3->width, 3u);
				EXPECT_EQ(dec_odd3->height, 3u);
				ASSERT_EQ(dec_odd3->pixels.size(), 9u);
				for (uint8_t px : dec_odd3->pixels) {
					EXPECT_EQ(px, 158u); // 30 + 128 = 158 across all 9 samples
				}
			}

			// 1x1 singleton tiles `[1, 2) x [1, 2)` (`XOsiz = 1, YOsiz = 1, Xsiz = 2, Ysiz = 2`) and `[0, 1) x [0, 1)`:
			// Per ITU-T T.800 Annex F.3.6 (`1D_SR` when `n == 1`), both 5-3 reversible and 9-7 irreversible synthesis
			// halve odd-origin `HH1` (`40 / 4 + 128 = 138` in 2D) and leave even-origin `LL1` unscaled (`40 + 128 = 168`).
			for (uint8_t wv_type : {uint8_t{1u}, uint8_t{0u}}) {
				for (bool odd_origin : {true, false}) {
					const EncodedJ2kSubband sb_40 = encode_j2k_1x1_subband(40, 9u);
					std::vector<uint8_t> s1_pkts;
					if (odd_origin) {
						// Per ITU-T T.800 §B.6 Eq. (B-16), at r = 0 trx0 == trx1 == 1 so num_precincts == 0 (no packet at r = 0).
						const auto p1 = build_j2k_packet_for_subbands(std::span<const EncodedJ2kSubband>(&sb_40, 1u));
						s1_pkts.insert(s1_pkts.end(), p1.begin(), p1.end());
					} else {
						const auto p0 = build_j2k_packet_for_subbands(std::span<const EncodedJ2kSubband>(&sb_40, 1u));
						s1_pkts.insert(s1_pkts.end(), p0.begin(), p0.end());
						s1_pkts.push_back(0x00u); // Empty packet for Resolution 1 (0x0 HL1/LH1/HH1)
					}

					std::vector<uint8_t> cs_s1 = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
					append_u16_be(cs_s1, 41u);
					append_u16_be(cs_s1, 0u);
					append_u32_be(cs_s1, odd_origin ? 2u : 1u); // Xsiz
					append_u32_be(cs_s1, odd_origin ? 2u : 1u); // Ysiz
					append_u32_be(cs_s1, odd_origin ? 1u : 0u); // XOsiz
					append_u32_be(cs_s1, odd_origin ? 1u : 0u); // YOsiz
					append_u32_be(cs_s1, odd_origin ? 2u : 1u); // XTsiz
					append_u32_be(cs_s1, odd_origin ? 2u : 1u); // YTsiz
					append_u32_be(cs_s1, 0u);
					append_u32_be(cs_s1, 0u);
					append_u16_be(cs_s1, 1u); // Csiz = 1
					cs_s1.push_back(7u);
					cs_s1.push_back(1u);
					cs_s1.push_back(1u);
					cs_s1.push_back(0xFFu);
					cs_s1.push_back(0x52u);
					append_u16_be(cs_s1, 12u);
					cs_s1.push_back(0u);
					cs_s1.push_back(0u);
					append_u16_be(cs_s1, 1u);
					cs_s1.push_back(0u);
					cs_s1.push_back(1u);
					cs_s1.push_back(4u);
					cs_s1.push_back(4u);
					cs_s1.push_back(0u);
					cs_s1.push_back(wv_type);
					cs_s1.push_back(0xFFu);
					cs_s1.push_back(0x5Cu);
					append_u16_be(cs_s1, 7u);
					cs_s1.push_back(0x40u);
					for (int sb = 0; sb < 4; ++sb) {
						// For 9-7 irreversible (`wv_type == 0`), subband `gain` is `{0, 1, 1, 2}` so setting `eps = 8 + gain`
						// gives `rb - eps = 0` (`delta_b = 1.0f`) and keeps `mb_total = 9` when `guard_bits` adjusts or we use `eps = 8`
						// and verify `40 * 4 / 4 + 128 = 168` vs `40 / 4 + 128 = 138`.
						cs_s1.push_back(static_cast<uint8_t>(8u << 3u));
					}
					cs_s1.push_back(0xFFu);
					cs_s1.push_back(0x90u);
					append_u16_be(cs_s1, 10u);
					append_u16_be(cs_s1, 0u);
					append_u32_be(cs_s1, 14u + static_cast<uint32_t>(s1_pkts.size()));
					cs_s1.push_back(0u);
					cs_s1.push_back(1u);
					cs_s1.push_back(0xFFu);
					cs_s1.push_back(0x93u);
					cs_s1.insert(cs_s1.end(), s1_pkts.begin(), s1_pkts.end());
					cs_s1.push_back(0xFFu);
					cs_s1.push_back(0xD9u);

					auto dec_s1 = decode_jpx_image(cs_s1);
					RECTO_ASSERT_OK(dec_s1);
					ASSERT_EQ(dec_s1->pixels.size(), 1u);
					// For 5-3 (`wv_type == 1`): odd-origin `HH1` = `40 / 4 + 128 = 138`; even-origin `LL1` = `40 + 128 = 168`.
					// For 9-7 (`wv_type == 0`, `eps = 8` for all bands): `HH1` has `gain = 2` (`delta_b = 4.0f`), so
					// `q = 40 -> 160.0f`, halved twice by odd-origin 2D `1D_SR` (`* 0.5f * 0.5f`) to `40.0f + 128 = 168`
					// (without the ITU-T T.800 §F.3.6 `n == 1` fix, `160.0f / (kK^2) = 105.6f + 128 = 234`!).
					const uint8_t expected_px = (wv_type == 1u && odd_origin) ? 138u : 168u;
					EXPECT_EQ(dec_s1->pixels[0], expected_px);
				}
			}
		}
	}

	// 4. Oversized image header rejection (width * height * 4 > 256 MB) and cumulative buffer budget:
	// Verify that 65535 x 65535 and 100000 x 100000 headers in CCITTFaxDecode, JBIG2Decode,
	// DCTDecode, and JPXDecode are rejected with ErrorCode::DecompressionLimitExceeded before
	// allocating pixel buffers, and leave diagnostics_tail() empty (pure stateless filter contract).
	{
		clear_diagnostics();

		// (a) CCITTFaxDecode: 65535 x 65535 and 100000 x 100000
		for (int64_t dim : {int64_t{65535}, int64_t{100000}}) {
			PdfDict ccitt_huge;
			ccitt_huge.set("K", PdfValue(int64_t{-1}));
			ccitt_huge.set("Columns", PdfValue(dim));
			ccitt_huge.set("Rows", PdfValue(dim));
			const std::array<uint8_t, 4> dummy = {0xFFu, 0xFFu, 0xFFu, 0xFFu};
			RECTO_EXPECT_ERR(
				decode_ccitt_fax(dummy, &ccitt_huge),
				ErrorCode::DecompressionLimitExceeded);
		}

		// (b) JBIG2Decode: Page Information segment claiming 65535 x 65535 and 100000 x 100000
		for (uint32_t dim : {65535u, 100000u}) {
			std::vector<uint8_t> jbig2_huge;
			append_jbig2_segment(
				jbig2_huge,
				0u,
				48u,
				{},
				1u,
				make_jbig2_page_info_payload(dim, dim, 0u));
			RECTO_EXPECT_ERR(
				decode_jbig2(jbig2_huge),
				ErrorCode::DecompressionLimitExceeded);
		}

		// (c) DCTDecode: SOF0 header claiming 65535 x 65535 pixels, plus cumulative buffer budget check
		// on an 8x8 RGB JPEG (pixels=192 + rgba=256 + bgra=256 = 704 bytes > max_decoded_bytes=256).
		{
			std::vector<uint8_t> jpeg_huge = {
				0xFFu, 0xD8u,
				0xFFu, 0xC0u, 0x00u, 0x11u, // SOF0, length 17
				0x08u,                      // 8-bit
				0xFFu, 0xFFu,               // height = 65535
				0xFFu, 0xFFu,               // width = 65535
				0x03u,                      // 3 components
				1u, 0x11u, 0u,
				2u, 0x11u, 0u,
				3u, 0x11u, 0u,
				0xFFu, 0xD9u,
			};
			RECTO_EXPECT_ERR(
				decode_dct(jpeg_huge),
				ErrorCode::DecompressionLimitExceeded);

			const auto pdf_bytes = test::read_file_bytes(
				test::corpus_path("render/images-and-vectors.pdf"));
			auto xref_res = XrefTable::parse(pdf_bytes);
			RECTO_ASSERT_OK(xref_res);
			auto stm_obj = xref_res->resolve_object(pdf_bytes, IndirectRef{7u, 0u});
			RECTO_ASSERT_OK(stm_obj);
			RECTO_EXPECT_ERR(
				decode_dct_image(stm_obj->as_stream()->raw_bytes, nullptr, 256u),
				ErrorCode::DecompressionLimitExceeded);
		}

		// (d) JPXDecode: J2K SIZ header claiming 100000 x 100000 pixels, plus cumulative buffer budget check
		// on a 2x2 RGB JP2 (pixels=12 + rgba=16 + bgra=16 = 44 bytes > max_decoded_bytes=32, and
		// max_decoded_bytes=64 where total_wic_bytes=44 fits but tile working-set buffers exceed 64).
		{
			std::vector<uint8_t> j2k_huge = {
				0xFFu, 0x4Fu, // SOC
				0xFFu, 0x51u, // SIZ
			};
			append_u16_be(j2k_huge, 47u);
			append_u16_be(j2k_huge, 0u);
			append_u32_be(j2k_huge, 100000u); // Xsiz
			append_u32_be(j2k_huge, 100000u); // Ysiz
			append_u32_be(j2k_huge, 0u);
			append_u32_be(j2k_huge, 0u);
			append_u32_be(j2k_huge, 100000u);
			append_u32_be(j2k_huge, 100000u);
			append_u32_be(j2k_huge, 0u);
			append_u32_be(j2k_huge, 0u);
			append_u16_be(j2k_huge, 3u);
			for (int c = 0; c < 3; ++c) {
				j2k_huge.push_back(7u);
				j2k_huge.push_back(1u);
				j2k_huge.push_back(1u);
			}
			RECTO_EXPECT_ERR(
				decode_jpx(j2k_huge),
				ErrorCode::DecompressionLimitExceeded);

			const std::array<uint8_t, 12> rgb_2x2 = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 150, 200};
			const auto jp2_2x2 = make_genuine_jp2_2x2_rgb(rgb_2x2, true);
			RECTO_EXPECT_ERR(
				decode_jpx_image(jp2_2x2, nullptr, 32u),
				ErrorCode::DecompressionLimitExceeded);
			RECTO_EXPECT_ERR(
				decode_jpx_image(jp2_2x2, nullptr, 64u),
				ErrorCode::DecompressionLimitExceeded);

			// 1x1 image with 4096 tiles (XOsiz = 4095, Xsiz = 4096, XTsiz = 1) under max_decoded_bytes = 2048:
			// Must be rejected with DecompressionLimitExceeded before allocating tile_part_spans(4096).
			std::vector<uint8_t> j2k_4096_tiles = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
			append_u16_be(j2k_4096_tiles, 41u);
			append_u16_be(j2k_4096_tiles, 0u);
			append_u32_be(j2k_4096_tiles, 4096u); // Xsiz = 4096
			append_u32_be(j2k_4096_tiles, 1u);    // Ysiz = 1
			append_u32_be(j2k_4096_tiles, 4095u); // XOsiz = 4095 -> 1x1 image
			append_u32_be(j2k_4096_tiles, 0u);    // YOsiz = 0
			append_u32_be(j2k_4096_tiles, 1u);    // XTsiz = 1 -> 4096 tiles
			append_u32_be(j2k_4096_tiles, 1u);    // YTsiz = 1
			append_u32_be(j2k_4096_tiles, 0u);
			append_u32_be(j2k_4096_tiles, 0u);
			append_u16_be(j2k_4096_tiles, 1u);    // Csiz = 1
			j2k_4096_tiles.push_back(7u);
			j2k_4096_tiles.push_back(1u);
			j2k_4096_tiles.push_back(1u);
			RECTO_EXPECT_ERR(
				decode_jpx_image(j2k_4096_tiles, nullptr, 2048u),
				ErrorCode::DecompressionLimitExceeded);
		}

		EXPECT_TRUE(diagnostics_tail().empty());
	}
}

// CCITT and JBIG2 MMR bounds: the row transition buffers fit the ceiling, the reference-line search is linear (two
// 131,072-pixel alternating rows decode quickly), and a lone EOL in MMR data is a damaged block, not a finished page.
TEST(PdfFilters, CcittAndMmrBounds)
{
	{
		PdfDict parms;
		parms.set("K", PdfValue(int64_t{-1}));
		parms.set("Columns", PdfValue(int64_t{200000}));
		parms.set("Rows", PdfValue(int64_t{1}));
		const std::vector<uint8_t> input = {0x00u, 0x10u};
		RECTO_EXPECT_ERR(decode_ccitt_fax(input, &parms, 1u << 20u), ErrorCode::DecompressionLimitExceeded);
	}
	{
		constexpr int64_t kColumns = 131072;
		std::string bits;
		bits.reserve(static_cast<size_t>(kColumns) * 7u + 64u);
		for (int64_t x = 0; x < kColumns; x += 2) {
			bits += "001";    // horizontal mode
			bits += "000111"; // white run 1
			bits += "010";    // black run 1
		}
		bits.append(static_cast<size_t>(kColumns), '1'); // row 2: V(0) at every transition of row 1
		bits += "000000000001000000000001";               // EOFB
		const auto g4 = pack_bitstring(bits);
		PdfDict parms;
		parms.set("K", PdfValue(int64_t{-1}));
		parms.set("Columns", PdfValue(kColumns));
		parms.set("Rows", PdfValue(int64_t{2}));
		const auto started = std::chrono::steady_clock::now();
		auto rows = decode_ccitt_fax(g4, &parms);
		const auto elapsed = std::chrono::steady_clock::now() - started;
		RECTO_ASSERT_OK(rows);
		ASSERT_EQ(rows->size(), static_cast<size_t>(kColumns / 8) * 2u);
		EXPECT_TRUE(std::all_of(rows->begin(), rows->end(), [](uint8_t b) { return b == 0xAAu; }));
		// Quadratic search takes billions of comparisons here; linear takes well under a second even under ASan.
		EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 3000);

		// The transition buffers (1 MiB at 131,072 columns) and the 32 KiB output share one ceiling: 1 MiB is refused,
		// and at 2 MiB the decode holds no more than its ceiling.
		RECTO_EXPECT_ERR(decode_ccitt_fax(g4, &parms, 1u << 20u), ErrorCode::DecompressionLimitExceeded);

		// With /Rows unknown the output grows, and while it does the old block is live beside the new one: two white
		// 126,000-pixel rows fit 1 MiB with the transition buffers only if that is not counted, so they are refused
		// there and decode at 2 MiB.
		PdfDict open_rows;
		open_rows.set("K", PdfValue(int64_t{-1}));
		open_rows.set("Columns", PdfValue(int64_t{126000}));
		const std::vector<uint8_t> two_white_rows = {0xC0u, 0x04u, 0x00u, 0x40u};
		RECTO_EXPECT_ERR(
			decode_ccitt_fax(two_white_rows, &open_rows, 1u << 20u), ErrorCode::DecompressionLimitExceeded);
		auto two_rows = decode_ccitt_fax(two_white_rows, &open_rows, 2u << 20u);
		RECTO_ASSERT_OK(two_rows);
		EXPECT_EQ(two_rows->size(), 2u * 15750u);
		const test::ScopedHeapMeter meter;
		auto bounded = decode_ccitt_fax(g4, &parms, 2u << 20u);
		const size_t peak = meter.peak_bytes();
		RECTO_ASSERT_OK(bounded);
		EXPECT_EQ(*bounded, *rows);
		if (test::ScopedHeapMeter::available()) {
			EXPECT_LE(peak, size_t{2} << 20u);
		}
	}
	{
		const auto make_page = [](const std::string& mmr_bits) {
			std::vector<uint8_t> stream = {
				0x97u, 0x4Au, 0x42u, 0x32u, 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0x01u, 0x00u, 0x00u, 0x00u, 0x01u};
			append_jbig2_segment(stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 2u, 0u));
			std::vector<uint8_t> gr_payload;
			append_u32_be(gr_payload, 8u);
			append_u32_be(gr_payload, 2u);
			append_u32_be(gr_payload, 0u);
			append_u32_be(gr_payload, 0u);
			gr_payload.push_back(0u);
			gr_payload.push_back(0x01u); // MMR
			const auto mmr = pack_bitstring(mmr_bits);
			gr_payload.insert(gr_payload.end(), mmr.begin(), mmr.end());
			append_jbig2_segment(stream, 1u, 38u, {}, 1u, gr_payload);
			append_jbig2_segment(stream, 2u, 49u, {}, 1u, {});
			append_jbig2_segment(stream, 3u, 51u, {}, 0u, {});
			return stream;
		};
		RECTO_EXPECT_ERR(decode_jbig2(make_page("0000000000010000")), ErrorCode::DamagedFormat); // one EOL only
		RECTO_ASSERT_OK(decode_jbig2(make_page("000000000001000000000001")));                 // a whole EOFB

		// A one-row JBIG2 MMR region passes the bitmap ceiling (width x height x 4 within 1 MiB) but needs
		// transition buffers past it, alone at 200,000 pixels or together with its bitmap at 131,000 (1,048,000
		// transition bytes plus a 16,375-byte row): refused before decoding, as for CCITTFaxDecode. An 8,192-pixel
		// region fits and decodes.
		const auto make_wide = [](uint32_t width) {
			std::vector<uint8_t> wide = {
				0x97u, 0x4Au, 0x42u, 0x32u, 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0x01u, 0x00u, 0x00u, 0x00u, 0x01u};
			append_jbig2_segment(wide, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 1u, 0u));
			std::vector<uint8_t> wide_region;
			append_u32_be(wide_region, width);
			append_u32_be(wide_region, 1u);
			append_u32_be(wide_region, 0u);
			append_u32_be(wide_region, 0u);
			wide_region.push_back(0u);
			wide_region.push_back(0x01u); // MMR
			const auto wide_mmr = pack_bitstring("000000000001000000000001");
			wide_region.insert(wide_region.end(), wide_mmr.begin(), wide_mmr.end());
			append_jbig2_segment(wide, 1u, 38u, {}, 1u, wide_region);
			append_jbig2_segment(wide, 2u, 49u, {}, 1u, {});
			return wide;
		};
		RECTO_EXPECT_ERR(decode_jbig2(make_wide(200000u), nullptr, 1u << 20u), ErrorCode::DecompressionLimitExceeded);
		RECTO_EXPECT_ERR(decode_jbig2(make_wide(131000u), nullptr, 1u << 20u), ErrorCode::DecompressionLimitExceeded);
		RECTO_ASSERT_OK(decode_jbig2(make_wide(8192u), nullptr, 1u << 20u));
	}
}

// JBIG2 conformance (D06 T05 §31): a page of unknown height grows with its stripes (T.88 7.4.8.2, 7.4.10); each MMR
// halftone bitplane starts on a byte boundary (T.88 6.2.6); HENABLESKIP skips grid cells outside the region without
// spending symbols on them (T.88 6.6.5.1); and a symbol dictionary can use the contexts another retained (7.4.2.2).
TEST(PdfFilters, Jbig2StripesAlignmentAndSkip)
{
	const std::vector<uint8_t> header = {0x97u, 0x4Au, 0x42u, 0x32u, 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0x01u, 0x00u, 0x00u, 0x00u, 0x01u};
	const auto mmr_region = [](int32_t y, const std::string& bits) {
		std::vector<uint8_t> payload;
		append_u32_be(payload, 8u);
		append_u32_be(payload, 1u);
		append_u32_be(payload, 0u);
		append_u32_be(payload, static_cast<uint32_t>(y));
		payload.push_back(0u);
		payload.push_back(0x01u); // MMR
		const auto mmr = pack_bitstring(bits);
		payload.insert(payload.end(), mmr.begin(), mmr.end());
		return payload;
	};

	// 1. An 8-pixel page of unknown height, striped one row at a time: a black row then a white row.
	{
		std::vector<uint8_t> stream = header;
		std::vector<uint8_t> page_info;
		append_u32_be(page_info, 8u);
		append_u32_be(page_info, 0xFFFFFFFFu);
		append_u32_be(page_info, 72u);
		append_u32_be(page_info, 72u);
		page_info.push_back(0u);
		append_u16_be(page_info, 0x8001u); // striped, at most one row per stripe
		append_jbig2_segment(stream, 0u, 48u, {}, 1u, page_info);
		const std::string eofb = "000000000001000000000001";
		append_jbig2_segment(stream, 1u, 38u, {}, 1u, mmr_region(0, "001" + std::string("00110101") + "000101" + eofb));
		std::vector<uint8_t> stripe0;
		append_u32_be(stripe0, 0u);
		append_jbig2_segment(stream, 2u, 50u, {}, 1u, stripe0);
		append_jbig2_segment(stream, 3u, 38u, {}, 1u, mmr_region(1, "1" + eofb));
		std::vector<uint8_t> stripe1;
		append_u32_be(stripe1, 1u);
		append_jbig2_segment(stream, 4u, 50u, {}, 1u, stripe1);
		append_jbig2_segment(stream, 5u, 49u, {}, 1u, {});
		auto dec = decode_jbig2(stream);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(*dec, (std::vector<uint8_t>{0x00u, 0xFFu})); // black row, white row (PDF gray: 0 is black)
	}

	// The 4x2 patterns of the Jbig2Decode fixture: patterns 0 to 2 white, pattern 3 black.
	const auto pattern_dict = [](std::vector<uint8_t>& stream) {
		const auto pat_mmr = pack_bitstring(std::string("001") + "001000" + "011" + "11" + "000000000001000000000001");
		std::vector<uint8_t> pd;
		pd.push_back(0x01u);
		pd.push_back(4u);
		pd.push_back(2u);
		append_u32_be(pd, 3u);
		pd.insert(pd.end(), pat_mmr.begin(), pat_mmr.end());
		append_jbig2_segment(stream, 1u, 16u, {}, 1u, pd);
	};
	const auto halftone_page = [&](uint8_t ht_flags, uint32_t hgw, uint16_t hrx, const std::vector<uint8_t>& data) {
		std::vector<uint8_t> stream = header;
		append_jbig2_segment(stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(4u, 2u, 0u));
		pattern_dict(stream);
		std::vector<uint8_t> ht;
		append_u32_be(ht, 4u);
		append_u32_be(ht, 2u);
		append_u32_be(ht, 0u);
		append_u32_be(ht, 0u);
		ht.push_back(0u);
		ht.push_back(ht_flags);
		append_u32_be(ht, hgw);
		append_u32_be(ht, 1u);
		append_u32_be(ht, 0u);
		append_u32_be(ht, 0u);
		append_u16_be(ht, hrx);
		append_u16_be(ht, 0u);
		ht.insert(ht.end(), data.begin(), data.end());
		const uint8_t ref1[1] = {1u};
		append_jbig2_segment(stream, 2u, 22u, ref1, 1u, ht);
		append_jbig2_segment(stream, 3u, 49u, {}, 1u, {});
		return stream;
	};
	const std::vector<uint8_t> all_black = {0x00u, 0x00u};

	// 2. MMR bitplanes selecting pattern 3 (gray 10): byte-aligned planes decode; the unaligned form does not.
	const std::string eofb = "000000000001000000000001";
	const std::string plane1 = std::string("001") + "00110101" + "010" + eofb; // 38 bits
	const std::string plane0 = "1" + eofb;
	auto aligned = decode_jbig2(halftone_page(0x01u, 1u, 0x0400u, pack_bitstring(plane1 + "00" + plane0)));
	RECTO_ASSERT_OK(aligned);
	EXPECT_EQ(*aligned, all_black);
	auto unaligned = decode_jbig2(halftone_page(0x01u, 1u, 0x0400u, pack_bitstring(plane1 + plane0)));
	EXPECT_FALSE(unaligned.has_value() && *unaligned == all_black);
	// Round 7: a gray-scale bitplane has no length of its own, so it must end with EOFB (T.88 C.5).
	RECTO_EXPECT_ERR(decode_jbig2(halftone_page(0x01u, 1u, 0x0400u, pack_bitstring(plane1 + "00" + "1"))), ErrorCode::DamagedFormat);

	// 3. HENABLESKIP: a 16x2 region with a 4x2 grid at a 4-pixel pitch, whose second grid row (y = 4) lies outside
	// the region and is skipped. Row 0 selects patterns 3, 2, 3, 1 (gray 10, 11, 10, 01), so black at x 0..3 and
	// 8..11; a decoder that spends symbols on the skipped row reads gray plane 0 out of step.
	{
		TestMqEncoder enc;
		std::vector<TestMqContext> cx(1024u);
		const std::vector<uint8_t> skip = {0u, 0u, 0u, 0u, 1u, 1u, 1u, 1u};
		encode_test_generic_region_t2(enc, cx, 4u, 2u, 2, -1, {1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u}, &skip); // plane 1
		encode_test_generic_region_t2(enc, cx, 4u, 2u, 2, -1, {0u, 1u, 0u, 1u, 0u, 0u, 0u, 0u}, &skip); // plane 0
		const auto data = enc.finish();
		std::vector<uint8_t> stream = header;
		append_jbig2_segment(stream, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(16u, 2u, 0u));
		pattern_dict(stream);
		std::vector<uint8_t> ht;
		append_u32_be(ht, 16u);
		append_u32_be(ht, 2u);
		append_u32_be(ht, 0u);
		append_u32_be(ht, 0u);
		ht.push_back(0u);
		ht.push_back(0x04u | 0x08u); // HTTEMPLATE = 2, HENABLESKIP
		append_u32_be(ht, 4u);       // HGW
		append_u32_be(ht, 2u);       // HGH
		append_u32_be(ht, 0u);
		append_u32_be(ht, 0u);
		append_u16_be(ht, 0x0400u); // HRX: 4 pixels per cell across, and 4 rows down per grid row
		append_u16_be(ht, 0u);
		ht.insert(ht.end(), data.begin(), data.end());
		const uint8_t ref1[1] = {1u};
		append_jbig2_segment(stream, 2u, 22u, ref1, 1u, ht);
		append_jbig2_segment(stream, 3u, 49u, {}, 1u, {});
		auto skipped = decode_jbig2(stream);
		RECTO_ASSERT_OK(skipped);
		EXPECT_EQ(*skipped, (std::vector<uint8_t>{0x0Fu, 0x0Fu, 0x0Fu, 0x0Fu})); // black 0..3 and 8..11, both rows
	}

	// 4. Dictionary B uses the generic contexts dictionary A retained: B's symbol is coded with A's statistics.
	{
		const std::vector<uint8_t> sym_a = {1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u};
		const std::vector<uint8_t> sym_b = {0u, 0u, 1u, 1u, 0u, 0u, 1u, 1u};
		std::vector<TestMqContext> gb_cx(1024u);
		const auto dictionary = [&](const std::vector<uint8_t>& sym, uint16_t flags, uint32_t ex_skip) {
			TestMqEncoder enc;
			std::vector<TestMqContext> iadh(512u);
			std::vector<TestMqContext> iadw(512u);
			std::vector<TestMqContext> iaex(512u);
			enc.encode_arith_int(iadh, 2);
			enc.encode_arith_int(iadw, 4);
			encode_test_generic_region_t2(enc, gb_cx, 4u, 2u, 2, -1, sym); // gb_cx carries on from the last dictionary
			enc.encode_arith_int(iadw, 0, /*is_oob=*/true);
			enc.encode_arith_int(iaex, static_cast<int32_t>(ex_skip));
			enc.encode_arith_int(iaex, 1);
			const auto arith = enc.finish();
			std::vector<uint8_t> payload;
			append_u16_be(payload, static_cast<uint16_t>(0x0800u | flags));
			payload.push_back(2u);
			payload.push_back(static_cast<uint8_t>(-1));
			append_u32_be(payload, 1u);
			append_u32_be(payload, 1u);
			payload.insert(payload.end(), arith.begin(), arith.end());
			return payload;
		};
		std::vector<uint8_t> stream = header;
		append_jbig2_segment(stream, 0u, 0u, {}, 1u, dictionary(sym_a, 0x0200u, 0u)); // retains
		const uint8_t ref_a[1] = {0u};
		append_jbig2_segment(stream, 1u, 0u, ref_a, 1u, dictionary(sym_b, 0x0100u, 1u)); // uses; exports B's own
		append_jbig2_segment(stream, 2u, 48u, {}, 1u, make_jbig2_page_info_payload(4u, 2u, 0u));
		TestMqEncoder tr_enc;
		std::array<TestMqContext, 512> iadt{};
		std::array<TestMqContext, 512> iafs{};
		std::vector<TestMqContext> iaid(2u);
		tr_enc.encode_arith_int(iadt, 0);
		tr_enc.encode_arith_int(iadt, 0);
		tr_enc.encode_arith_int(iafs, 0);
		tr_enc.encode_iaid(iaid, 1u, 0u);
		const auto tr_arith = tr_enc.finish();
		std::vector<uint8_t> tr;
		append_u32_be(tr, 4u);
		append_u32_be(tr, 2u);
		append_u32_be(tr, 0u);
		append_u32_be(tr, 0u);
		tr.push_back(0u);
		append_u16_be(tr, 0x0010u); // REFCORNER = TOPLEFT
		append_u32_be(tr, 1u);
		tr.insert(tr.end(), tr_arith.begin(), tr_arith.end());
		const uint8_t ref_b[1] = {1u};
		append_jbig2_segment(stream, 3u, 6u, ref_b, 1u, tr);
		append_jbig2_segment(stream, 4u, 49u, {}, 1u, {});
		auto dec = decode_jbig2(stream);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(*dec, (std::vector<uint8_t>{0xC0u, 0xC0u})); // [0 0 1 1]: white white black black

		// Reuse is refused when the coding parameters differ (template 3 against A's template 2, the same table
		// size) and when the last dictionary referred to did not retain its contexts, though an earlier one did.
		// Each user below is encoded from A's contexts and placed on a page, so the stream would decode if the reuse
		// were (wrongly) allowed. Its symbol has an empty top row, so the adaptive pixel reads 0 wherever it sits.
		const auto place_on_page = [&](std::vector<uint8_t>& s, uint32_t dict_seg, uint32_t first_seg) {
			append_jbig2_segment(s, first_seg, 48u, {}, 1u, make_jbig2_page_info_payload(4u, 2u, 0u));
			TestMqEncoder place;
			std::array<TestMqContext, 512> dt{};
			std::array<TestMqContext, 512> fs{};
			std::vector<TestMqContext> id(2u);
			place.encode_arith_int(dt, 0);
			place.encode_arith_int(dt, 0);
			place.encode_arith_int(fs, 0);
			place.encode_iaid(id, 1u, 0u);
			const auto data = place.finish();
			std::vector<uint8_t> region;
			append_u32_be(region, 4u);
			append_u32_be(region, 2u);
			append_u32_be(region, 0u);
			append_u32_be(region, 0u);
			region.push_back(0u);
			append_u16_be(region, 0x0010u);
			append_u32_be(region, 1u);
			region.insert(region.end(), data.begin(), data.end());
			const uint8_t ref[1] = {static_cast<uint8_t>(dict_seg)};
			append_jbig2_segment(s, first_seg + 1u, 6u, ref, 1u, region);
			append_jbig2_segment(s, first_seg + 2u, 49u, {}, 1u, {});
		};
		const std::vector<uint8_t> sym_flat = {0u, 0u, 0u, 0u, 1u, 1u, 1u, 1u};
		std::vector<uint8_t> other_at = header;
		gb_cx.assign(1024u, TestMqContext{});
		append_jbig2_segment(other_at, 0u, 0u, {}, 1u, dictionary(sym_a, 0x0200u, 0u));
		std::vector<uint8_t> b_other_at = dictionary(sym_flat, 0x0100u, 1u);
		b_other_at[2] = 3u; // SDATX1 3 instead of A's 2: a different coding parameter, the same table size
		append_jbig2_segment(other_at, 1u, 0u, ref_a, 1u, b_other_at);
		place_on_page(other_at, 1u, 2u);
		RECTO_EXPECT_ERR(decode_jbig2(other_at), ErrorCode::DamagedFormat);

		std::vector<uint8_t> not_last = header;
		gb_cx.assign(1024u, TestMqContext{});
		append_jbig2_segment(not_last, 0u, 0u, {}, 1u, dictionary(sym_a, 0x0200u, 0u)); // retains
		const std::vector<TestMqContext> after_a = gb_cx;
		gb_cx.assign(1024u, TestMqContext{});
		append_jbig2_segment(not_last, 1u, 0u, {}, 1u, dictionary(sym_a, 0x0000u, 0u)); // does not
		gb_cx = after_a;
		const uint8_t ref_both[2] = {0u, 1u};
		append_jbig2_segment(not_last, 2u, 0u, ref_both, 1u, dictionary(sym_b, 0x0100u, 2u));
		place_on_page(not_last, 2u, 3u);
		RECTO_EXPECT_ERR(decode_jbig2(not_last), ErrorCode::DamagedFormat);
	}

	// 5. Stripe framing is checked: an unknown height without striping, a short or non-advancing End of Stripe, and
	// a striped page that never ends a stripe are refused (T.88 7.4.8.6, 7.4.9, 7.4.10).
	{
		const auto striped = [&](uint16_t striping, const std::vector<std::vector<uint8_t>>& stripes) {
			std::vector<uint8_t> stream = header;
			std::vector<uint8_t> page_info;
			append_u32_be(page_info, 8u);
			append_u32_be(page_info, 0xFFFFFFFFu);
			append_u32_be(page_info, 72u);
			append_u32_be(page_info, 72u);
			page_info.push_back(0u);
			append_u16_be(page_info, striping);
			append_jbig2_segment(stream, 0u, 48u, {}, 1u, page_info);
			append_jbig2_segment(stream, 1u, 38u, {}, 1u, mmr_region(0, "1" + eofb));
			uint32_t seg = 2u;
			for (const auto& eos : stripes) {
				append_jbig2_segment(stream, seg++, 50u, {}, 1u, eos);
			}
			append_jbig2_segment(stream, seg, 49u, {}, 1u, {});
			return stream;
		};
		const std::vector<uint8_t> row0 = {0u, 0u, 0u, 0u};
		RECTO_ASSERT_OK(decode_jbig2(striped(0x8001u, {row0})));
		// Round 6: the first stripe's end row is measured from row 0, so with a maximum of 1 it may end at row 1 (two rows);
		// a later stripe still spans at most one row past the previous end.
		const std::vector<uint8_t> row1 = {0u, 0u, 0u, 1u};
		RECTO_ASSERT_OK(decode_jbig2(striped(0x8001u, {row1})));
		RECTO_EXPECT_ERR(decode_jbig2(striped(0x8001u, {row1, std::vector<uint8_t>{0u, 0u, 0u, 3u}})), ErrorCode::DamagedFormat);
		RECTO_EXPECT_ERR(decode_jbig2(striped(0x0001u, {row0})), ErrorCode::DamagedFormat);      // not striped
		RECTO_EXPECT_ERR(decode_jbig2(striped(0x8001u, {{0u, 0u}})), ErrorCode::DamagedFormat);  // short record
		RECTO_EXPECT_ERR(decode_jbig2(striped(0x8001u, {row0, row0})), ErrorCode::DamagedFormat); // not advancing
		RECTO_EXPECT_ERR(decode_jbig2(striped(0x8001u, {})), ErrorCode::DamagedFormat);          // no stripe end
		const std::vector<uint8_t> row3 = {0u, 0u, 0u, 3u};
		RECTO_EXPECT_ERR(decode_jbig2(striped(0x8001u, {row0, row3})), ErrorCode::DamagedFormat); // longer than 1 row

		// A region after the last End of Stripe (round 1 of D06 T05 §31): refused, not trimmed away.
		std::vector<uint8_t> trailing = header;
		std::vector<uint8_t> page_info;
		append_u32_be(page_info, 8u);
		append_u32_be(page_info, 0xFFFFFFFFu);
		append_u32_be(page_info, 72u);
		append_u32_be(page_info, 72u);
		page_info.push_back(0u);
		append_u16_be(page_info, 0x8001u);
		append_jbig2_segment(trailing, 0u, 48u, {}, 1u, page_info);
		append_jbig2_segment(trailing, 1u, 38u, {}, 1u, mmr_region(0, "1" + eofb));
		append_jbig2_segment(trailing, 2u, 50u, {}, 1u, row0);
		append_jbig2_segment(trailing, 3u, 38u, {}, 1u, mmr_region(1, "1" + eofb));
		append_jbig2_segment(trailing, 4u, 49u, {}, 1u, {});
		RECTO_EXPECT_ERR(decode_jbig2(trailing), ErrorCode::DamagedFormat);

		// Round 3: an intermediate region does not modify the page, so it takes no placement check: one for a later stripe
		// is drawn there by the refinement that refers to it. Round 4: it is still a region segment, so one after the last
		// End of Stripe and before End of Page is out of order (T.88 7.4.9) and refused.
		std::vector<uint8_t> trailing_intermediate = header;
		append_jbig2_segment(trailing_intermediate, 0u, 48u, {}, 1u, page_info);
		append_jbig2_segment(trailing_intermediate, 1u, 38u, {}, 1u, mmr_region(0, "1" + eofb));
		append_jbig2_segment(trailing_intermediate, 2u, 50u, {}, 1u, row0);
		append_jbig2_segment(trailing_intermediate, 3u, 36u, {}, 1u, mmr_region(1, "1" + eofb));
		append_jbig2_segment(trailing_intermediate, 4u, 49u, {}, 1u, {});
		RECTO_EXPECT_ERR(decode_jbig2(trailing_intermediate), ErrorCode::DamagedFormat);
		std::vector<uint8_t> later_stripe = header;
		append_jbig2_segment(later_stripe, 0u, 48u, {}, 1u, page_info);
		append_jbig2_segment(later_stripe, 1u, 38u, {}, 1u, mmr_region(0, "1" + eofb));
		append_jbig2_segment(later_stripe, 2u, 50u, {}, 1u, row0);
		append_jbig2_segment(later_stripe, 3u, 36u, {}, 1u, mmr_region(2, "1" + eofb)); // for the stripe after next
		append_jbig2_segment(later_stripe, 4u, 38u, {}, 1u, mmr_region(1, "1" + eofb));
		append_jbig2_segment(later_stripe, 5u, 50u, {}, 1u, std::vector<uint8_t>{0u, 0u, 0u, 1u});
		std::vector<uint8_t> refine_intermediate;
		append_u32_be(refine_intermediate, 8u);
		append_u32_be(refine_intermediate, 1u);
		append_u32_be(refine_intermediate, 0u);
		append_u32_be(refine_intermediate, 2u);
		refine_intermediate.push_back(4u);    // REPLACE
		refine_intermediate.push_back(0x01u); // GRTEMPLATE 1, TPGRON 0
		refine_intermediate.push_back(0xFFu);
		refine_intermediate.push_back(0xFFu);
		const uint8_t refers_to_3[1] = {3u};
		append_jbig2_segment(later_stripe, 6u, 42u, refers_to_3, 1u, refine_intermediate);
		append_jbig2_segment(later_stripe, 7u, 50u, {}, 1u, std::vector<uint8_t>{0u, 0u, 0u, 2u});
		append_jbig2_segment(later_stripe, 8u, 49u, {}, 1u, {});
		auto drawn_later = decode_jbig2(later_stripe);
		RECTO_ASSERT_OK(drawn_later);
		EXPECT_EQ(drawn_later->size(), 3u);

		// Round 5: End of Page ends the page, so an End of Stripe after it cannot close the stripe a region left open.
		std::vector<uint8_t> after_page_end = header;
		append_jbig2_segment(after_page_end, 0u, 48u, {}, 1u, page_info);
		append_jbig2_segment(after_page_end, 1u, 38u, {}, 1u, mmr_region(0, "1" + eofb));
		append_jbig2_segment(after_page_end, 2u, 50u, {}, 1u, row0);
		append_jbig2_segment(after_page_end, 3u, 38u, {}, 1u, mmr_region(1, "1" + eofb));
		append_jbig2_segment(after_page_end, 4u, 49u, {}, 1u, {});
		append_jbig2_segment(after_page_end, 5u, 50u, {}, 1u, std::vector<uint8_t>{0u, 0u, 0u, 1u});
		RECTO_EXPECT_ERR(decode_jbig2(after_page_end), ErrorCode::DamagedFormat);

		// Round 2: a refinement of the page reads rows the page grows to as its default pixel (black here), exactly as
		// on a page whose height is known (T.88 7.4.7.4): the fixed arithmetic stream decodes differently on white. The
		// region is in the second stripe, past the rows the page starts with (one maximum stripe).
		const auto refine_page = [&](bool unknown_height) {
			std::vector<uint8_t> stream = header;
			std::vector<uint8_t> info;
			append_u32_be(info, 8u);
			append_u32_be(info, unknown_height ? 0xFFFFFFFFu : 4u);
			append_u32_be(info, 72u);
			append_u32_be(info, 72u);
			info.push_back(0x04u); // page default pixel 1
			append_u16_be(info, unknown_height ? 0x8002u : 0u);
			append_jbig2_segment(stream, 0u, 48u, {}, 1u, info);
			if (unknown_height) {
				append_jbig2_segment(stream, 1u, 50u, {}, 1u, std::vector<uint8_t>{0u, 0u, 0u, 1u});
			}
			std::vector<uint8_t> grr;
			append_u32_be(grr, 8u);
			append_u32_be(grr, 2u);
			append_u32_be(grr, 0u);
			append_u32_be(grr, 2u);
			grr.push_back(4u);    // REPLACE
			grr.push_back(0x01u); // GRTEMPLATE 1, TPGRON 0
			grr.push_back(0xFFu);
			grr.push_back(0xFFu);
			append_jbig2_segment(stream, 2u, 42u, {}, 1u, grr);
			if (unknown_height) {
				append_jbig2_segment(stream, 3u, 50u, {}, 1u, std::vector<uint8_t>{0u, 0u, 0u, 3u});
			}
			append_jbig2_segment(stream, 4u, 49u, {}, 1u, {});
			return stream;
		};
		auto known_height = decode_jbig2(refine_page(false));
		auto grown = decode_jbig2(refine_page(true));
		RECTO_ASSERT_OK(known_height);
		RECTO_ASSERT_OK(grown);
		ASSERT_EQ(known_height->size(), 4u);
		EXPECT_EQ(*grown, *known_height);
	}
}

// JPX precinct tag trees are charged to the ceiling before they are built. A 256x256 grayscale codestream with 1x1
// precincts at resolution 0 has 65,536 precincts, each a one-code-block subband with an inclusion and a zero-bitplane
// tree, and 65,536 empty packets. Its code-block and precinct records take about 13 MB and the trees about 19 MB more,
// so a 24 MiB ceiling refuses it, while 64 MiB decodes it to the level-shifted zero image.
TEST(PdfFilters, JpxTagTreesCharged)
{
	std::vector<uint8_t> cs = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
	append_u16_be(cs, 41u);
	append_u16_be(cs, 0u);
	for (uint32_t v : {256u, 256u, 0u, 0u, 256u, 256u, 0u, 0u}) {
		append_u32_be(cs, v);
	}
	append_u16_be(cs, 1u);
	cs.insert(cs.end(), {7u, 1u, 1u});
	// COD: user-defined precincts (Scod bit 0), LRCP, one layer, no MCT, no decomposition, 64x64 code blocks, 5-3
	// reversible, and PPx = PPy = 0 at resolution 0 (T.800 A.6.1).
	cs.insert(cs.end(), {0xFFu, 0x52u});
	append_u16_be(cs, 13u);
	cs.insert(cs.end(), {0x01u, 0u, 0u, 1u, 0u, 0u, 4u, 4u, 0u, 1u, 0x00u});
	// QCD: no quantization, two guard bits, one subband exponent.
	cs.insert(cs.end(), {0xFFu, 0x5Cu, 0x00u, 0x04u, 0x40u, 0x40u});
	const std::vector<uint8_t> packets(65536u, 0x00u); // a zero header bit: every packet is empty
	cs.insert(cs.end(), {0xFFu, 0x90u, 0x00u, 10u, 0x00u, 0x00u});
	append_u32_be(cs, 14u + static_cast<uint32_t>(packets.size()));
	cs.insert(cs.end(), {0u, 1u});
	cs.insert(cs.end(), {0xFFu, 0x93u});
	cs.insert(cs.end(), packets.begin(), packets.end());
	cs.insert(cs.end(), {0xFFu, 0xD9u});

	const detail::ScopedJpxPath native(detail::JpxPath::NativeOnly); // the native decoder's budget is under test
	RECTO_EXPECT_ERR(decode_jpx_image(cs, nullptr, 24u << 20u), ErrorCode::DecompressionLimitExceeded);
	auto img = decode_jpx_image(cs, nullptr, 64u << 20u);
	RECTO_ASSERT_OK(img);
	EXPECT_EQ(img->width, 256u);
	EXPECT_EQ(img->height, 256u);
	ASSERT_EQ(img->pixels.size(), 65536u);
	EXPECT_TRUE(std::all_of(img->pixels.begin(), img->pixels.end(), [](uint8_t v) { return v == 128u; }));
}

// A document cannot pick the DCT output layout: /TargetFormat is a direct caller's choice, so in a stream dictionary
// it is ignored and a CMYK JPEG still decodes to RGBA.
TEST(PdfFilters, DocumentCannotSetTargetFormat)
{
	const auto cmyk_jpeg = make_minimal_jpeg_8x8_cmyk();
	PdfDict plain;
	plain.set("Filter", PdfValue(PdfName("DCTDecode")));
	auto expected = decode_stream(cmyk_jpeg, plain);
	RECTO_ASSERT_OK(expected);
	for (const char* format : {"BGRA", "CMYK"}) {
		PdfDict with_format;
		with_format.set("Filter", PdfValue(PdfName("DCTDecode")));
		with_format.set("TargetFormat", PdfValue(PdfName(format)));
		auto dec = decode_stream(cmyk_jpeg, with_format);
		RECTO_ASSERT_OK(dec);
		EXPECT_EQ(*dec, *expected) << format;
	}
}

// JPX coding parameters are bounded where they are parsed and charged where they are kept: a QCD listing more
// subbands than 32 decomposition levels allow is refused at once (not copied into every tile first), and a COD
// override in each of 4,096 tiles is charged to the ceiling (D06 T05 §22, round 6).
TEST(PdfFilters, JpxCodingParametersBounded)
{
	const detail::ScopedJpxPath native(detail::JpxPath::NativeOnly);
	// A 64x64 grayscale codestream with 1x1 tiles; `main_qcd` is the QCD body, and each listed tile gets a tile-part
	// with an optional COD override and one empty packet.
	const auto make = [](const std::vector<uint8_t>& main_qcd, uint32_t tiles, bool cod_override) {
		std::vector<uint8_t> cs = {0xFFu, 0x4Fu, 0xFFu, 0x51u};
		append_u16_be(cs, 41u);
		append_u16_be(cs, 0u);
		for (uint32_t v : {64u, 64u, 0u, 0u, 1u, 1u, 0u, 0u}) {
			append_u32_be(cs, v);
		}
		append_u16_be(cs, 1u);
		cs.insert(cs.end(), {7u, 1u, 1u});
		const std::vector<uint8_t> cod_body = {0u, 0u, 0u, 1u, 0u, 0u, 4u, 4u, 0u, 1u};
		cs.insert(cs.end(), {0xFFu, 0x52u});
		append_u16_be(cs, static_cast<uint16_t>(2u + cod_body.size()));
		cs.insert(cs.end(), cod_body.begin(), cod_body.end());
		cs.insert(cs.end(), {0xFFu, 0x5Cu});
		append_u16_be(cs, static_cast<uint16_t>(2u + main_qcd.size()));
		cs.insert(cs.end(), main_qcd.begin(), main_qcd.end());
		for (uint32_t t = 0; t < tiles; ++t) {
			const uint32_t header = cod_override ? 4u + static_cast<uint32_t>(cod_body.size()) : 0u;
			cs.insert(cs.end(), {0xFFu, 0x90u, 0x00u, 10u});
			append_u16_be(cs, static_cast<uint16_t>(t));
			append_u32_be(cs, 12u + header + 2u + 1u);
			cs.insert(cs.end(), {0u, 1u});
			if (cod_override) {
				cs.insert(cs.end(), {0xFFu, 0x52u});
				append_u16_be(cs, static_cast<uint16_t>(2u + cod_body.size()));
				cs.insert(cs.end(), cod_body.begin(), cod_body.end());
			}
			cs.insert(cs.end(), {0xFFu, 0x93u, 0x00u});
		}
		cs.insert(cs.end(), {0xFFu, 0xD9u});
		return cs;
	};
	const std::vector<uint8_t> valid_qcd = {0x40u, 0x40u};

	// 65,532 subband entries: refused at the QCD, before any tile override copies the table.
	std::vector<uint8_t> huge_qcd = {0x40u};
	huge_qcd.insert(huge_qcd.end(), 65532u - 1u, 0x40u);
	const auto huge = make(huge_qcd, 16u, true);
	{
		const test::ScopedHeapMeter meter;
		auto refused = decode_jpx_image(huge);
		const size_t peak = meter.peak_bytes();
		RECTO_EXPECT_ERR(refused, ErrorCode::DamagedFormat);
		if (test::ScopedHeapMeter::available()) {
			EXPECT_LT(peak, size_t{1} << 20u);
		}
	}

	// All 4,096 tiles decode without overrides at 1 MiB; with a COD override in each, the overrides' coding sets no
	// longer fit and are refused, and 16 MiB holds them.
	RECTO_ASSERT_OK(decode_jpx_image(make(valid_qcd, 4096u, false), nullptr, 1u << 20u));
	RECTO_EXPECT_ERR(
		decode_jpx_image(make(valid_qcd, 4096u, true), nullptr, 1u << 20u), ErrorCode::DecompressionLimitExceeded);
	auto overrides = decode_jpx_image(make(valid_qcd, 4096u, true), nullptr, 16u << 20u);
	RECTO_ASSERT_OK(overrides);
	EXPECT_EQ(overrides->pixels, std::vector<uint8_t>(64u * 64u, 128u));

	// Each tile also carrying a 97-entry QCD and a 97-entry QCC for component 0: the tables each parse stores are
	// charged too, so 3.6 MiB no longer holds them (it held the per-component estimate), and 8 MiB does.
	std::vector<uint8_t> tables;
	{
		std::vector<uint8_t> qcd_body = {0x40u};
		qcd_body.insert(qcd_body.end(), 97u, 0x40u);
		std::vector<uint8_t> qcc_body = {0x00u, 0x40u}; // Cqcc = 0, then the same table
		qcc_body.insert(qcc_body.end(), 97u, 0x40u);
		const auto base = make(valid_qcd, 0u, false);
		tables.assign(base.begin(), base.end() - 2); // drop EOC
		for (uint32_t t = 0; t < 4096u; ++t) {
			const uint32_t header = 4u + static_cast<uint32_t>(qcd_body.size()) + 4u + static_cast<uint32_t>(qcc_body.size());
			tables.insert(tables.end(), {0xFFu, 0x90u, 0x00u, 10u});
			append_u16_be(tables, static_cast<uint16_t>(t));
			append_u32_be(tables, 12u + header + 2u + 1u);
			tables.insert(tables.end(), {0u, 1u});
			tables.insert(tables.end(), {0xFFu, 0x5Cu});
			append_u16_be(tables, static_cast<uint16_t>(2u + qcd_body.size()));
			tables.insert(tables.end(), qcd_body.begin(), qcd_body.end());
			tables.insert(tables.end(), {0xFFu, 0x5Du});
			append_u16_be(tables, static_cast<uint16_t>(2u + qcc_body.size()));
			tables.insert(tables.end(), qcc_body.begin(), qcc_body.end());
			tables.insert(tables.end(), {0xFFu, 0x93u, 0x00u});
		}
		tables.insert(tables.end(), {0xFFu, 0xD9u});
	}
	RECTO_EXPECT_ERR(decode_jpx_image(tables, nullptr, (36u << 20u) / 10u), ErrorCode::DecompressionLimitExceeded);
	auto with_tables = decode_jpx_image(tables, nullptr, 8u << 20u);
	RECTO_ASSERT_OK(with_tables);
	EXPECT_EQ(with_tables->pixels, std::vector<uint8_t>(64u * 64u, 128u));
}

// A JPX image that is not an /ImageMask ignores /Decode, so a /Decode the resolver cannot resolve does not fail it.
TEST(PdfFilters, JpxIgnoredDecodeIsNotResolved)
{
	const std::array<uint8_t, 12> rgb = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 150, 200};
	const auto jp2 = make_genuine_jp2_2x2_rgb(rgb, true);
	const IndirectObjectResolver failing = [](IndirectRef) -> PdfResult<PdfValue> {
		return PdfError{ErrorCode::DamagedFormat, "missing object"};
	};
	PdfDict dict;
	dict.set("Filter", PdfValue(PdfName("JPXDecode")));
	dict.set("ImageMask", PdfValue(false));
	PdfArray decode;
	decode.push_back(PdfValue(IndirectRef{99u, 0u}));
	decode.push_back(PdfValue(int64_t{1}));
	dict.set("Decode", PdfValue(std::move(decode)));
	RECTO_ASSERT_OK(decode_stream(jp2, dict, kMaxDecodedStreamBytes, &failing));
	dict.set("Decode", PdfValue(IndirectRef{99u, 0u}));
	RECTO_ASSERT_OK(decode_stream(jp2, dict, kMaxDecodedStreamBytes, &failing));
}

// Each JPX implementation is tested as itself: NativeOnly never reaches WIC, and WicOnly decodes through a registered
// JPEG 2000 codec or refuses with UnsupportedFeature, never falling back to the native decoder.
// The style tests' image: one 8-bit component, no decomposition, coded in `cb_style`.
[[nodiscard]] std::vector<uint8_t> make_j2k_gray_codestream(
	std::span<const uint8_t> samples, uint32_t w, uint32_t h, uint8_t cb_style)
{
	const std::array<J2kTestComponent, 1> comps = {
		J2kTestComponent{std::vector<uint16_t>(samples.begin(), samples.end()), w, h, 8u, 1u, 1u}};
	J2kTestOptions opt;
	opt.cb_style = cb_style;
	return make_j2k_codestream(comps, w, h, opt);
}

// A 16 x 16 image whose samples use all eight bitplanes, so every style's raw passes (after the first ten) occur.
std::vector<uint8_t> j2k_style_samples()
{
	std::vector<uint8_t> samples(16u * 16u);
	for (uint32_t y = 0; y < 16u; ++y) {
		for (uint32_t x = 0; x < 16u; ++x) {
			samples[y * 16u + x] = static_cast<uint8_t>((x * 37u + y * 91u + (x * y) % 23u) & 0xFFu);
		}
	}
	return samples;
}

constexpr std::array<uint8_t, 11> kJ2kStyles = {
	0x00u, 0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x20u, 0x05u, 0x29u, 0x0Eu, 0x3Fu,
};

// D06 T05 section 32: every ITU-T T.800 Part 1 code-block style decodes (bypass, context reset, termination on each
// pass, vertically causal contexts, predictable termination, segmentation symbols, and combinations), exactly, since
// the codestreams are reversible; the two bits later parts define are refused.
TEST(PdfFilters, JpxComponentsAndCodingStyles)
{
	const detail::ScopedJpxPath native(detail::JpxPath::NativeOnly);
	const std::vector<uint8_t> samples = j2k_style_samples();
	for (const uint8_t style : kJ2kStyles) {
		const auto cs = make_j2k_gray_codestream(samples, 16u, 16u, style);
		auto img = decode_jpx_image(cs);
		ASSERT_TRUE(img.has_value()) << "style 0x" << std::hex << int{style} << ": " << img.error().message.view();
		EXPECT_EQ(img->pixels, samples) << "style 0x" << std::hex << int{style};
	}
	for (const uint8_t style : {uint8_t{0x40u}, uint8_t{0x80u}}) {
		RECTO_EXPECT_ERR(decode_jpx_image(make_j2k_gray_codestream(samples, 16u, 16u, style)), ErrorCode::DamagedFormat);
	}
	// A segmentation symbol that does not read 1010 (here the last cleanup pass's) marks that bitplane damaged: it is
	// dropped, so every sample stays within one of the original instead of taking the damaged pass's decisions.
	{
		const std::array<J2kTestComponent, 1> comps = {
			J2kTestComponent{std::vector<uint16_t>(samples.begin(), samples.end()), 16u, 16u, 8u, 1u, 1u}};
		J2kTestOptions opt;
		opt.cb_style = 0x20u;
		opt.wrong_symbol_components = 1u;
		auto damaged = decode_jpx_image(make_j2k_codestream(comps, 16u, 16u, opt));
		ASSERT_TRUE(damaged.has_value()) << damaged.error().message.view();
		int max_diff = 0;
		for (size_t i = 0; i < samples.size(); ++i) {
			max_diff = std::max(max_diff, std::abs(int{damaged->pixels[i]} - int{samples[i]}));
		}
		EXPECT_EQ(max_diff, 1);
	}
	// Per-component precision: 8-, 12- and 4-bit components each decode from their own range to 8 bits.
	{
		J2kTestComponent eight{{}, 4u, 4u, 8u, 1u, 1u};
		J2kTestComponent twelve{{}, 4u, 4u, 12u, 1u, 1u};
		J2kTestComponent four{{}, 4u, 4u, 4u, 1u, 1u};
		for (uint16_t i = 0; i < 16u; ++i) {
			eight.samples.push_back(static_cast<uint16_t>(i * 17u));
			twelve.samples.push_back(static_cast<uint16_t>(i * 273u)); // 0 .. 4095
			four.samples.push_back(i);
		}
		const std::array<J2kTestComponent, 3> comps = {eight, twelve, four};
		auto img = decode_jpx_image(make_j2k_codestream(comps, 4u, 4u));
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		ASSERT_EQ(img->components, 3u);
		for (size_t i = 0; i < 16u; ++i) {
			EXPECT_EQ(img->pixels[i * 3u + 0u], eight.samples[i]) << i;
			EXPECT_EQ(img->pixels[i * 3u + 1u], twelve.samples[i] >> 4u) << i;
			EXPECT_EQ(img->pixels[i * 3u + 2u], four.samples[i] * 255u / 15u) << i;
		}
	}
	// 4:2:0: chroma components at half resolution reconstruct at full resolution, each chroma sample covering its
	// 2 x 2 block (no MCT, as T.800 G.1 requires equal grids for it).
	{
		J2kTestComponent luma{{}, 4u, 4u, 8u, 1u, 1u};
		J2kTestComponent cb{{}, 2u, 2u, 8u, 2u, 2u};
		J2kTestComponent cr{{}, 2u, 2u, 8u, 2u, 2u};
		for (uint16_t i = 0; i < 16u; ++i) {
			luma.samples.push_back(static_cast<uint16_t>(10u + i * 15u));
		}
		cb.samples = {20u, 60u, 100u, 140u};
		cr.samples = {200u, 160u, 120u, 80u};
		const std::array<J2kTestComponent, 3> comps = {luma, cb, cr};
		auto img = decode_jpx_image(make_j2k_codestream(comps, 4u, 4u));
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		ASSERT_EQ(img->components, 3u);
		for (uint32_t y = 0; y < 4u; ++y) {
			for (uint32_t x = 0; x < 4u; ++x) {
				const size_t px = (static_cast<size_t>(y) * 4u + x) * 3u;
				EXPECT_EQ(img->pixels[px + 0u], luma.samples[y * 4u + x]) << x << "," << y;
				EXPECT_EQ(img->pixels[px + 1u], cb.samples[(y / 2u) * 2u + x / 2u]) << x << "," << y;
				EXPECT_EQ(img->pixels[px + 2u], cr.samples[(y / 2u) * 2u + x / 2u]) << x << "," << y;
			}
		}
	}
	// 32 decomposition levels (T.800 A.6.1), on a 1 x 1 image whose every band but LL is empty.
	{
		const std::array<J2kTestComponent, 1> comps = {J2kTestComponent{{173u}, 1u, 1u, 8u, 1u, 1u}};
		for (const uint8_t levels : {uint8_t{11u}, uint8_t{32u}}) {
			J2kTestOptions opt;
			opt.levels = levels;
			auto img = decode_jpx_image(make_j2k_codestream(comps, 1u, 1u, opt));
			ASSERT_TRUE(img.has_value()) << int{levels} << ": " << img.error().message.view();
			EXPECT_EQ(img->pixels, std::vector<uint8_t>{173u}) << int{levels};
		}
		J2kTestOptions too_many;
		too_many.levels = 33u;
		RECTO_EXPECT_ERR(decode_jpx_image(make_j2k_codestream(comps, 1u, 1u, too_many)), ErrorCode::DamagedFormat);
	}
	// Region of interest (Maxshift, T.800 Annex H): the region's coefficients are coded 2^8 higher and come back.
	{
		J2kTestComponent gray{{}, 8u, 8u, 8u, 1u, 1u};
		J2kTestOptions opt;
		opt.roi_shift = 8u;
		for (uint32_t i = 0; i < 64u; ++i) {
			gray.samples.push_back(static_cast<uint16_t>((i * 53u) & 0xFFu));
			opt.roi.push_back((i % 8u) < 4u ? 1u : 0u); // the left half is the region
		}
		const std::array<J2kTestComponent, 1> comps = {gray};
		auto img = decode_jpx_image(make_j2k_codestream(comps, 8u, 8u, opt));
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		std::vector<uint8_t> expected;
		for (const uint16_t v : gray.samples) {
			expected.push_back(static_cast<uint8_t>(v));
		}
		EXPECT_EQ(img->pixels, expected);
	}
	// JP2 channels (T.800 Annex I): a palette image keeps its colours, a four-component CMYK image stays four colour
	// channels, and only an opacity channel cdef declares becomes alpha.
	{
		const std::vector<uint8_t> enum_srgb = {1u, 0u, 0u, 0u, 0u, 0u, 16u};
		const std::vector<uint8_t> enum_cmyk = {1u, 0u, 0u, 0u, 0u, 0u, 12u};
		// Palette: two entries, three 8-bit columns (red, then blue); the index component maps through each column.
		{
			const std::array<J2kTestComponent, 1> idx = {J2kTestComponent{{0u, 1u, 1u, 0u}, 2u, 2u, 8u, 1u, 1u}};
			const std::vector<uint8_t> pclr = {0u, 2u, 3u, 7u, 7u, 7u, 255u, 0u, 0u, 0u, 0u, 255u};
			const std::vector<uint8_t> cmap = {0u, 0u, 1u, 0u, 0u, 0u, 1u, 1u, 0u, 0u, 1u, 2u};
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 3> boxes = {{
				{"colr", enum_srgb}, {"pclr", pclr}, {"cmap", cmap}}};
			auto img = decode_jpx_image(make_jp2(make_j2k_codestream(idx, 2u, 2u), 2u, 2u, 1u, boxes));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			ASSERT_EQ(img->components, 3u);
			EXPECT_EQ(img->pixels, (std::vector<uint8_t>{255u, 0u, 0u, 0u, 0u, 255u, 0u, 0u, 255u, 255u, 0u, 0u}));
		}
		std::array<J2kTestComponent, 4> four{};
		for (uint32_t c = 0; c < 4u; ++c) {
			four[c] = J2kTestComponent{{static_cast<uint16_t>(40u * c), static_cast<uint16_t>(40u * c + 10u)}, 2u, 1u, 8u, 1u, 1u};
		}
		const auto cs4 = make_j2k_codestream(four, 2u, 1u);
		const std::vector<uint8_t> interleaved = {0u, 40u, 80u, 120u, 10u, 50u, 90u, 130u};
		// CMYK: four colour channels, and opaque.
		{
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 1> boxes = {{{"colr", enum_cmyk}}};
			auto img = decode_jpx_image(make_jp2(cs4, 2u, 1u, 4u, boxes));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			EXPECT_EQ(img->components, 4u);
			EXPECT_TRUE(img->is_cmyk);
			EXPECT_EQ(img->pixels, interleaved);
			EXPECT_EQ(img->rgba_pixels[3], 255u);
		}
		// sRGB with a fourth channel cdef declares opacity: three colour channels and that alpha.
		{
			const std::vector<uint8_t> cdef = {0u, 4u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 0u, 2u,
				0u, 2u, 0u, 0u, 0u, 3u, 0u, 3u, 0u, 1u, 0u, 0u};
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> boxes = {{
				{"colr", enum_srgb}, {"cdef", cdef}}};
			auto img = decode_jpx_image(make_jp2(cs4, 2u, 1u, 4u, boxes));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			EXPECT_EQ(img->components, 3u);
			EXPECT_FALSE(img->is_cmyk);
			EXPECT_EQ(img->pixels, (std::vector<uint8_t>{0u, 40u, 80u, 10u, 50u, 90u}));
			EXPECT_EQ(img->rgba_pixels[3], 120u);
			EXPECT_EQ(img->rgba_pixels[7], 130u);
		}
		// sRGB with a fourth channel and no cdef: that channel is not alpha.
		{
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 1> boxes = {{{"colr", enum_srgb}}};
			auto img = decode_jpx_image(make_jp2(cs4, 2u, 1u, 4u, boxes));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			EXPECT_EQ(img->components, 3u);
			EXPECT_EQ(img->rgba_pixels[3], 255u);
		}
	}
	// Completion review gaps (D06 T05 section 32).
	{
		const std::vector<uint8_t> enum_srgb = {1u, 0u, 0u, 0u, 0u, 0u, 16u};
		// C1: a 1 x 1 image at origin 1 whose 2 x 2 subsampled components have no sample in the tile decodes, those
		// components at their mid value, instead of indexing an empty buffer.
		{
			const std::array<J2kTestComponent, 3> comps = {J2kTestComponent{{90u}, 1u, 1u, 8u, 1u, 1u},
				J2kTestComponent{{}, 0u, 0u, 8u, 2u, 2u}, J2kTestComponent{{}, 0u, 0u, 8u, 2u, 2u}};
			J2kTestOptions opt;
			opt.origin = 1u;
			auto img = decode_jpx_image(make_j2k_codestream(comps, 1u, 1u, opt));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			EXPECT_EQ(img->pixels, (std::vector<uint8_t>{90u, 128u, 128u}));
		}
		// C3: sYCC channels become sRGB (a mid-gray Y with zero chroma stays gray; a red-shifted one turns red).
		{
			const std::array<J2kTestComponent, 3> ycc = {J2kTestComponent{{128u, 100u}, 2u, 1u, 8u, 1u, 1u},
				J2kTestComponent{{128u, 128u}, 2u, 1u, 8u, 1u, 1u}, J2kTestComponent{{128u, 228u}, 2u, 1u, 8u, 1u, 1u}};
			const std::vector<uint8_t> enum_sycc = {1u, 0u, 0u, 0u, 0u, 0u, 18u};
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 1> boxes = {{{"colr", enum_sycc}}};
			auto img = decode_jpx_image(make_jp2(make_j2k_codestream(ycc, 2u, 1u), 2u, 1u, 3u, boxes));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			EXPECT_EQ(img->pixels, (std::vector<uint8_t>{128u, 128u, 128u, 240u, 29u, 100u}));
		}
		// C4: a restricted ICC profile (colr method 2) comes back byte for byte.
		{
			const std::array<J2kTestComponent, 1> gray = {J2kTestComponent{{10u, 20u}, 2u, 1u, 8u, 1u, 1u}};
			const std::vector<uint8_t> profile = {0u, 0u, 0u, 9u, 'p', 'r', 'o', 'f', 0xA5u};
			std::vector<uint8_t> colr = {2u, 0u, 0u};
			colr.insert(colr.end(), profile.begin(), profile.end());
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 1> boxes = {{{"colr", colr}}};
			auto img = decode_jpx_image(make_jp2(make_j2k_codestream(gray, 2u, 1u), 2u, 1u, 1u, boxes));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			EXPECT_EQ(img->icc_profile, profile);
		}
		// C5: signed 8-bit palette entries (-128 and 127) become 0 and 255; C6: one 4-bit component drives a palette
		// column and a direct channel, and the direct one is still normalized.
		{
			const std::array<J2kTestComponent, 1> idx = {J2kTestComponent{{0u, 1u, 15u}, 3u, 1u, 4u, 1u, 1u}};
			// 16 entries, 2 signed 8-bit columns: column 0 is -128 for entry 0 and 127 otherwise; column 1 counts up.
			std::vector<uint8_t> pclr = {0u, 16u, 2u, 0x87u, 0x87u};
			for (uint32_t e = 0; e < 16u; ++e) {
				pclr.push_back(e == 0u ? 0x80u : 0x7Fu);
				pclr.push_back(static_cast<uint8_t>(static_cast<int8_t>(static_cast<int32_t>(e) * 16 - 128)));
			}
			// Channel 0: palette column 0; channel 1: the component directly; channel 2: palette column 1.
			const std::vector<uint8_t> cmap = {0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 1u};
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 3> boxes = {{
				{"colr", enum_srgb}, {"pclr", pclr}, {"cmap", cmap}}};
			auto img = decode_jpx_image(make_jp2(make_j2k_codestream(idx, 3u, 1u), 3u, 1u, 1u, boxes));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			EXPECT_EQ(img->pixels, (std::vector<uint8_t>{0u, 0u, 0u, 255u, 17u, 16u, 255u, 255u, 240u}));
		}
		std::array<J2kTestComponent, 4> rgba{};
		rgba[0] = J2kTestComponent{{100u, 0u}, 2u, 1u, 8u, 1u, 1u};
		rgba[1] = J2kTestComponent{{50u, 0u}, 2u, 1u, 8u, 1u, 1u};
		rgba[2] = J2kTestComponent{{25u, 0u}, 2u, 1u, 8u, 1u, 1u};
		rgba[3] = J2kTestComponent{{128u, 0u}, 2u, 1u, 8u, 1u, 1u};
		const auto cs_rgba = make_j2k_codestream(rgba, 2u, 1u);
		const auto cdef_of = [](std::initializer_list<std::array<uint16_t, 3>> entries) {
			std::vector<uint8_t> out = {0u, static_cast<uint8_t>(entries.size())};
			for (const auto& e : entries) {
				for (const uint16_t v : e) {
					out.push_back(static_cast<uint8_t>(v >> 8u));
					out.push_back(static_cast<uint8_t>(v));
				}
			}
			return out;
		};
		// C7: premultiplied opacity (type 2) is divided back out: 100, 50, 25 at alpha 128 are straight 199, 100, 50.
		{
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> boxes = {{{"colr", enum_srgb},
				{"cdef", cdef_of({{0u, 0u, 1u}, {1u, 0u, 2u}, {2u, 0u, 3u}, {3u, 2u, 0u}})}}};
			auto img = decode_jpx_image(make_jp2(cs_rgba, 2u, 1u, 4u, boxes));
			ASSERT_TRUE(img.has_value()) << img.error().message.view();
			EXPECT_EQ(img->pixels, (std::vector<uint8_t>{199u, 100u, 50u, 0u, 0u, 0u}));
			EXPECT_EQ(img->rgba_pixels[3], 128u);
		}
		// C8: a colour association used twice, a colour left without a channel, a channel defined twice and two
		// opacity channels are refused instead of inventing pixels.
		for (const auto& cdef : {cdef_of({{0u, 0u, 1u}, {1u, 0u, 1u}, {2u, 0u, 3u}}),
				 cdef_of({{0u, 0u, 1u}, {1u, 0u, 3u}, {2u, 1u, 0u}}),
				 cdef_of({{0u, 0u, 1u}, {0u, 0u, 2u}, {2u, 0u, 3u}}),
				 cdef_of({{0u, 0u, 1u}, {1u, 1u, 0u}, {2u, 1u, 0u}})}) {
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> boxes = {{{"colr", enum_srgb}, {"cdef", cdef}}};
			RECTO_EXPECT_ERR(decode_jpx_image(make_jp2(cs_rgba, 2u, 1u, 4u, boxes)), ErrorCode::DamagedFormat);
		}
	}
	// The corpus seed with context reset set in its COD marker (byte 58 of the seed file) still decodes.
	{
		auto seed = recto::test::read_file_bytes(recto::test::corpus_path("seeds/seed-filter-09-jpx.bin"));
		ASSERT_GT(seed.size(), 58u);
		seed[58] = 0x02u;
		auto img = decode_jpx_image(std::span<const uint8_t>(seed).subspan(1u));
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_EQ(img->pixels, std::vector<uint8_t>(64u, 128u));
	}
}

// Writes the style codestreams and their expected samples for a cross-check with an independent decoder (OpenJPEG,
// through Pillow): run with --gtest_also_run_disabled_tests and decode the files it names.
TEST(PdfFilters, DISABLED_JpxStyleCodestreamsForCrossCheck)
{
	const std::filesystem::path dir = std::filesystem::path(::testing::TempDir()) / "recto-j2k-styles";
	std::filesystem::create_directories(dir);
	const std::vector<uint8_t> samples = j2k_style_samples();
	const auto write = [](const std::filesystem::path& path, std::span<const uint8_t> bytes) {
		std::ofstream out(path, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	};
	for (const uint8_t style : kJ2kStyles) {
		char name[32];
		std::snprintf(name, sizeof(name), "style-%02X", unsigned{style});
		write(dir / (std::string(name) + ".j2k"), make_j2k_gray_codestream(samples, 16u, 16u, style));
		write(dir / (std::string(name) + ".raw"), samples);
	}
	{
		const std::array<J2kTestComponent, 1> one = {J2kTestComponent{{173u}, 1u, 1u, 8u, 1u, 1u}};
		J2kTestOptions opt;
		opt.levels = 32u;
		write(dir / "levels-32.j2k", make_j2k_codestream(one, 1u, 1u, opt));
		write(dir / "levels-32.raw", std::vector<uint8_t>{173u});
	}
	{
		J2kTestComponent gray{{}, 8u, 8u, 8u, 1u, 1u};
		J2kTestOptions opt;
		opt.roi_shift = 8u;
		std::vector<uint8_t> expected;
		for (uint32_t i = 0; i < 64u; ++i) {
			gray.samples.push_back(static_cast<uint16_t>((i * 53u) & 0xFFu));
			expected.push_back(static_cast<uint8_t>((i * 53u) & 0xFFu));
			opt.roi.push_back((i % 8u) < 4u ? 1u : 0u);
		}
		const std::array<J2kTestComponent, 1> comps = {gray};
		write(dir / "roi-8.j2k", make_j2k_codestream(comps, 8u, 8u, opt));
		write(dir / "roi-8.raw", expected);
	}
	std::printf("wrote %s\n", dir.string().c_str());
}


// Plan review of D06 T05 §32, gap 6: on the default path (WIC when a codec is registered) the images whose JP2 channels
// WIC would misread go to Recto's own decoder: the routing rule sends a palette image, a CMYK image and one with a cdef
// opacity channel native and leaves plain sRGB to WIC, on any host; and the default path decodes each exactly as the
// native one. Whether WIC is registered on this host is printed: the WIC-equivalence half needs a host with a codec.
// Round 1 of D06 T05 §32 under the second schedule.
TEST(PdfFilters, JpxRoundOneFixes)
{
	const detail::ScopedJpxPath native(detail::JpxPath::NativeOnly);
	const std::vector<uint8_t> enum_srgb = {1u, 0u, 0u, 0u, 0u, 0u, 16u};
	// P1 (T.800 D.6, Note 2): raw segments whose trailing 0xFF bytes the encoder left out decode exactly: the reader
	// supplies 0xFF, not 0, so all-ones refinement bits survive.
	{
		// 53 samples, every refinement bit a one: raw bytes alternate 0xFF (8 bits) and 0x7F (7 bits after a 0xFF),
		// so 53 = 3 x 15 + 8 bits end each refinement segment on a 0xFF the encoder may leave out.
		const std::vector<uint16_t> ones(53u, 255u);
		const std::array<J2kTestComponent, 1> comps = {J2kTestComponent{ones, 53u, 1u, 8u, 1u, 1u}};
		J2kTestOptions opt;
		opt.cb_style = 0x01u; // bypass
		opt.trim_raw_ff = true;
		const auto trimmed = make_j2k_codestream(comps, 53u, 1u, opt);
		opt.trim_raw_ff = false;
		ASSERT_LT(trimmed.size(), make_j2k_codestream(comps, 53u, 1u, opt).size()); // something was left out
		auto img = decode_jpx_image(trimmed);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		std::vector<uint8_t> expected;
		for (const uint16_t v : ones) {
			expected.push_back(static_cast<uint8_t>(v));
		}
		EXPECT_EQ(img->pixels, expected);
	}
	// P1: a signed palette index is the component's own value: 0 selects entry 0 (red), not entry 128 (clamped to 1).
	{
		std::array<J2kTestComponent, 1> idx = {J2kTestComponent{{128u}, 1u, 1u, 8u, 1u, 1u}}; // stored 0 after the shift
		J2kTestOptions opt;
		auto cs = make_j2k_codestream(idx, 1u, 1u, opt);
		// Mark the component signed in SIZ (Ssiz bit 7): its decoded value is then 0, used as the index as it is.
		const size_t ssiz = 4u + 38u; // the first component's Ssiz, after SOC, the SIZ marker and length, and 36 bytes
		ASSERT_EQ(cs[ssiz], 7u);
		cs[ssiz] = 0x87u;
		const std::vector<uint8_t> pclr = {0u, 2u, 3u, 7u, 7u, 7u, 255u, 0u, 0u, 0u, 0u, 255u};
		const std::vector<uint8_t> cmap = {0u, 0u, 1u, 0u, 0u, 0u, 1u, 1u, 0u, 0u, 1u, 2u};
		const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 3> boxes = {{
			{"colr", enum_srgb}, {"pclr", pclr}, {"cmap", cmap}}};
		auto img = decode_jpx_image(make_jp2(cs, 1u, 1u, 1u, boxes));
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_EQ(img->pixels, (std::vector<uint8_t>{255u, 0u, 0u}));
	}
	// P1: a cmap mapping more channels than an image can have is refused before its entries are kept.
	{
		const std::array<J2kTestComponent, 1> idx = {J2kTestComponent{{0u}, 1u, 1u, 8u, 1u, 1u}};
		const std::vector<uint8_t> pclr = {0u, 1u, 1u, 7u, 9u};
		std::vector<uint8_t> cmap;
		for (size_t i = 0; i < 16'385u; ++i) {
			cmap.insert(cmap.end(), {0u, 0u, 1u, 0u});
		}
		const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 3> boxes = {{
			{"colr", std::vector<uint8_t>{1u, 0u, 0u, 0u, 0u, 0u, 17u}}, {"pclr", pclr}, {"cmap", cmap}}};
		RECTO_EXPECT_ERR(decode_jpx_image(make_jp2(make_j2k_codestream(idx, 1u, 1u), 1u, 1u, 1u, boxes)),
			ErrorCode::DamagedFormat);
	}
	// P1 (T.800 I.5.3.6): an sRGB image's cdef must give every one of its three colours a channel; red and an
	// opacity channel alone are refused rather than read as grey with alpha.
	{
		std::array<J2kTestComponent, 4> four{};
		for (uint32_t c = 0; c < 4u; ++c) {
			four[c] = J2kTestComponent{{static_cast<uint16_t>(40u * c), static_cast<uint16_t>(40u * c + 10u)}, 2u, 1u, 8u, 1u, 1u};
		}
		const std::vector<uint8_t> cdef = {0u, 2u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 3u, 0u, 1u, 0u, 0u};
		const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> boxes = {{
			{"colr", enum_srgb}, {"cdef", cdef}}};
		RECTO_EXPECT_ERR(decode_jpx_image(make_jp2(make_j2k_codestream(four, 2u, 1u), 2u, 1u, 4u, boxes)),
			ErrorCode::DamagedFormat);
	}
}

// Round 2 of D06 T05 §32 under the second schedule: one 4 x 4 code-block coded "terminate each pass", whose packet
// header declares `passes` zero-length segments. Zero-length bodies cost no compressed bytes, so only charging the
// segment records stops a header of many of them; 164 of them need more than a limit that fits one with a margin.
// With `layers` above 1, each later layer adds `later_passes` more zero-length segments (0: its packet is empty).
[[nodiscard]] std::vector<uint8_t> make_j2k_empty_segments(uint32_t passes, uint32_t layers = 1u, uint32_t later_passes = 0u)
{
	std::vector<uint8_t> cs = {0xFFu, 0x4Fu};
	const auto u8 = [&cs](uint32_t v) { cs.push_back(static_cast<uint8_t>(v)); };
	const auto u16 = [&cs](uint32_t v) {
		cs.push_back(static_cast<uint8_t>(v >> 8u));
		cs.push_back(static_cast<uint8_t>(v));
	};
	const auto u32 = [&u16](uint32_t v) {
		u16(v >> 16u);
		u16(v & 0xFFFFu);
	};
	u16(0xFF51u); // SIZ: 4 x 4, one 4 x 4 tile, one 8-bit component
	u16(41u);
	u16(0u);
	u32(4u);
	u32(4u);
	u32(0u);
	u32(0u);
	u32(4u);
	u32(4u);
	u32(0u);
	u32(0u);
	u16(1u);
	u8(7u);
	u8(1u);
	u8(1u);
	u16(0xFF52u); // COD: LRCP, one layer, no MCT, no decomposition, 4 x 4 code-blocks, terminate each pass, 5-3
	u16(12u);
	u8(0u);
	u8(0u);
	u16(layers);
	u8(0u);
	u8(0u);
	u8(0u);
	u8(0u);
	u8(0x04u);
	u8(1u);
	u16(0xFF5Cu); // QCD: one guard bit, no quantization, epsilon 8
	u16(4u);
	u8(0x20u);
	u8(8u << 3u);
	std::vector<uint8_t> packet;
	for (uint32_t layer = 0; layer < layers; ++layer) {
		const uint32_t n = layer == 0u ? passes : later_passes;
		TestBitWriter bw;
		if (n == 0u) {
			bw.write_bit(0u); // an empty packet
		} else {
			bw.write_bit(1u); // the packet is not empty
			bw.write_bit(1u); // inclusion: in this layer (the first), or again (a later one)
			if (layer == 0u) {
				bw.write_bit(1u); // zero bitplanes: 0
			}
			bw.encode_num_passes(n);
			bw.write_bit(0u); // Lblock stays 3
			for (uint32_t i = 0; i < n; ++i) {
				bw.write_bits(0u, 3u); // each pass its own segment, of length 0
			}
		}
		bw.flush_aligned();
		packet.insert(packet.end(), bw.bytes().begin(), bw.bytes().end());
	}
	u16(0xFF90u); // SOT
	u16(10u);
	u16(0u);
	u32(static_cast<uint32_t>(12u + 2u + packet.size()));
	u8(0u);
	u8(1u);
	u16(0xFF93u); // SOD
	cs.insert(cs.end(), packet.begin(), packet.end());
	u16(0xFFD9u); // EOC
	return cs;
}

TEST(PdfFilters, JpxSegmentRecordsCharged)
{
	const detail::ScopedJpxPath native(detail::JpxPath::NativeOnly);
	const auto one = make_j2k_empty_segments(1u);
	RECTO_ASSERT_OK(decode_jpx_image(one));
	// The smallest limit one empty segment decodes under.
	size_t lo = 1u;
	size_t hi = 1u << 20u;
	while (lo < hi) {
		const size_t mid = lo + (hi - lo) / 2u;
		if (decode_jpx_image(one, nullptr, mid).has_value()) {
			hi = mid;
		} else {
			lo = mid + 1u;
		}
	}
	const size_t limit = lo + 512u; // less than 163 more segment records take
	RECTO_ASSERT_OK(decode_jpx_image(one, nullptr, limit));
	const auto many = make_j2k_empty_segments(164u);
	// Round 3: one packet's pending list and the kept segments are live together, so the smallest limit 164 of them
	// decode under covers both lists (each grown to capacity 256, each record at least 20 bytes), not only the larger.
	{
		size_t many_lo = 1u;
		size_t many_hi = 1u << 20u;
		while (many_lo < many_hi) {
			const size_t mid = many_lo + (many_hi - many_lo) / 2u;
			if (decode_jpx_image(many, nullptr, mid).has_value()) {
				many_hi = mid;
			} else {
				many_lo = mid + 1u;
			}
		}
		// Measured on x64: about 256 x 80 bytes for both lists, 256 x 40 for the larger alone; half again the larger
		// alone is the bound.
		EXPECT_GE(many_lo - lo, 256u * 60u);
	}
	RECTO_ASSERT_OK(decode_jpx_image(many)); // a valid header, decoded under the default ceiling
	RECTO_EXPECT_ERR(decode_jpx_image(many, nullptr, limit), ErrorCode::DecompressionLimitExceeded);

	// The kept segments are charged while the tile lives, not only one packet's: six layers of 160 segments each fit
	// a limit that holds one packet's worth with room to spare, but not all 960 the code-block keeps.
	const auto base6 = make_j2k_empty_segments(1u, 6u, 0u);
	lo = 1u;
	hi = 1u << 20u;
	while (lo < hi) {
		const size_t mid = lo + (hi - lo) / 2u;
		if (decode_jpx_image(base6, nullptr, mid).has_value()) {
			hi = mid;
		} else {
			lo = mid + 1u;
		}
	}
	const size_t six_limit = lo + 160u * 64u; // room for one packet's 160 records, pending and kept, twice over
	const auto layered = make_j2k_empty_segments(160u, 6u, 160u);
	RECTO_ASSERT_OK(decode_jpx_image(layered));
	RECTO_EXPECT_ERR(decode_jpx_image(layered, nullptr, six_limit), ErrorCode::DecompressionLimitExceeded);
}

// A `side` x `side`, 8-bit, one-component codestream of `tile` x `tile` tiles (each one code-block, no decomposition,
// one layer), every sample `value`: small tiles keep the per-tile buffers small next to the whole image's.
[[nodiscard]] std::vector<uint8_t> make_j2k_tiled_flat(uint32_t side, uint32_t tile, uint8_t value)
{
	constexpr uint32_t kMb = 8u;
	std::vector<uint8_t> cs = {0xFFu, 0x4Fu};
	const auto u8 = [&cs](uint32_t v) { cs.push_back(static_cast<uint8_t>(v)); };
	const auto u16 = [&cs](uint32_t v) {
		cs.push_back(static_cast<uint8_t>(v >> 8u));
		cs.push_back(static_cast<uint8_t>(v));
	};
	const auto u32 = [&u16](uint32_t v) {
		u16(v >> 16u);
		u16(v & 0xFFFFu);
	};
	u16(0xFF51u); // SIZ
	u16(41u);
	u16(0u);
	u32(side);
	u32(side);
	u32(0u);
	u32(0u);
	u32(tile);
	u32(tile);
	u32(0u);
	u32(0u);
	u16(1u);
	u8(7u);
	u8(1u);
	u8(1u);
	u16(0xFF52u); // COD: LRCP, one layer, no MCT, no decomposition, 64 x 64 code-blocks, no style, 5-3
	u16(12u);
	u8(0u);
	u8(0u);
	u16(1u);
	u8(0u);
	u8(0u);
	u8(4u);
	u8(4u);
	u8(0u);
	u8(1u);
	u16(0xFF5Cu); // QCD: one guard bit, no quantization, epsilon 8
	u16(4u);
	u8(0x20u);
	u8(8u << 3u);
	const uint32_t tiles = (side / tile) * (side / tile);
	const std::vector<int32_t> coeffs(static_cast<size_t>(tile) * tile, static_cast<int32_t>(value) - 128);
	const EncodedJ2kBlock block = encode_j2k_block(coeffs, tile, tile, kMb, 0u);
	TestBitWriter bw;
	bw.write_bit(1u);
	bw.write_bit(1u); // inclusion
	for (uint32_t z = 0; z < block.zero_bitplanes; ++z) {
		bw.write_bit(0u);
	}
	bw.write_bit(1u);
	bw.encode_num_passes(block.num_passes);
	const size_t len = block.segments[0].bytes.size();
	const uint32_t extra = block.num_passes <= 1u ? 0u : static_cast<uint32_t>(std::bit_width(block.num_passes) - 1u);
	uint32_t lblock = 3u;
	while (static_cast<uint32_t>(std::bit_width(len)) > lblock + extra) {
		++lblock;
	}
	for (uint32_t i = 3u; i < lblock; ++i) {
		bw.write_bit(1u);
	}
	bw.write_bit(0u);
	bw.write_bits(static_cast<uint32_t>(len), lblock + extra);
	bw.flush_aligned();
	std::vector<uint8_t> packet = bw.bytes();
	packet.insert(packet.end(), block.segments[0].bytes.begin(), block.segments[0].bytes.end());
	for (uint32_t t_idx = 0; t_idx < tiles; ++t_idx) {
		u16(0xFF90u); // SOT
		u16(10u);
		u16(t_idx);
		u32(static_cast<uint32_t>(12u + 2u + packet.size()));
		u8(0u);
		u8(1u);
		u16(0xFF93u); // SOD
		cs.insert(cs.end(), packet.begin(), packet.end());
	}
	u16(0xFFD9u); // EOC
	return cs;
}

// Round 4 of D06 T05 §32 under the second schedule: a palette expands one component into four CMYK columns, so the
// output the ceiling must cover is the expanded layout and every buffer live with it (samples, palette indices, four
// colours, two four-byte display buffers): at least 14 bytes a pixel, where the codestream's one component suggests
// 9. Small tiles keep the tile buffers from deciding the limit first.
TEST(PdfFilters, JpxPaletteExpansionCharged)
{
	const detail::ScopedJpxPath native(detail::JpxPath::NativeOnly);
	constexpr uint32_t kSide = 64u;
	const std::vector<uint8_t> pclr = {0u, 1u, 4u, 7u, 7u, 7u, 7u, 10u, 20u, 30u, 40u};
	const std::vector<uint8_t> cmap = {0u, 0u, 1u, 0u, 0u, 0u, 1u, 1u, 0u, 0u, 1u, 2u, 0u, 0u, 1u, 3u};
	const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 3> boxes = {{
		{"colr", std::vector<uint8_t>{1u, 0u, 0u, 0u, 0u, 0u, 12u}}, {"pclr", pclr}, {"cmap", cmap}}};
	const auto jp2 = make_jp2(make_j2k_tiled_flat(kSide, 8u, 0u), kSide, kSide, 1u, boxes);
	auto img = decode_jpx_image(jp2);
	ASSERT_TRUE(img.has_value()) << img.error().message.view();
	ASSERT_EQ(img->components, 4u);
	EXPECT_EQ(img->pixels[3], 40u);
	size_t lo = 1u;
	size_t hi = 1u << 22u;
	while (lo < hi) {
		const size_t mid = lo + (hi - lo) / 2u;
		if (decode_jpx_image(jp2, nullptr, mid).has_value()) {
			hi = mid;
		} else {
			lo = mid + 1u;
		}
	}
	EXPECT_GE(lo, size_t{kSide} * kSide * 14u);
	RECTO_EXPECT_ERR(decode_jpx_image(jp2, nullptr, lo - 1u), ErrorCode::DecompressionLimitExceeded);
}

TEST(PdfFilters, JpxDefaultPathRoutesChannelsNative)
{
	const std::vector<uint8_t> enum_srgb = {1u, 0u, 0u, 0u, 0u, 0u, 16u};
	const std::vector<uint8_t> enum_cmyk = {1u, 0u, 0u, 0u, 0u, 0u, 12u};
	const std::array<J2kTestComponent, 1> idx = {J2kTestComponent{{0u, 1u, 1u, 0u}, 2u, 2u, 8u, 1u, 1u}};
	const std::vector<uint8_t> pclr = {0u, 2u, 3u, 7u, 7u, 7u, 255u, 0u, 0u, 0u, 0u, 255u};
	const std::vector<uint8_t> cmap = {0u, 0u, 1u, 0u, 0u, 0u, 1u, 1u, 0u, 0u, 1u, 2u};
	const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 3> palette_boxes = {{
		{"colr", enum_srgb}, {"pclr", pclr}, {"cmap", cmap}}};
	std::array<J2kTestComponent, 4> four{};
	for (uint32_t c = 0; c < 4u; ++c) {
		four[c] = J2kTestComponent{{static_cast<uint16_t>(40u * c), static_cast<uint16_t>(40u * c + 10u)}, 2u, 1u, 8u, 1u, 1u};
	}
	const auto cs4 = make_j2k_codestream(four, 2u, 1u);
	const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 1> cmyk_boxes = {{{"colr", enum_cmyk}}};
	const std::vector<uint8_t> cdef = {0u, 4u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 0u, 2u,
		0u, 2u, 0u, 0u, 0u, 3u, 0u, 3u, 0u, 1u, 0u, 0u};
	const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> alpha_boxes = {{
		{"colr", enum_srgb}, {"cdef", cdef}}};
	const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 3> files = {{
		{"palette", make_jp2(make_j2k_codestream(idx, 2u, 2u), 2u, 2u, 1u, palette_boxes)},
		{"cmyk", make_jp2(cs4, 2u, 1u, 4u, cmyk_boxes)},
		{"opacity", make_jp2(cs4, 2u, 1u, 4u, alpha_boxes)},
	}};
	{
		const std::array<uint8_t, 12> rgb = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 150, 200};
		const detail::ScopedJpxPath wic(detail::JpxPath::WicOnly);
		std::printf("JPX WIC codec registered on this host: %s\n",
			decode_jpx_image(make_genuine_jp2_2x2_rgb(rgb, true))
					.has_value() ? "yes" : "no");
	}
	for (const auto& [name, file] : files) {
		auto routed = detail::jpx_default_path_is_native(file);
		ASSERT_TRUE(routed.has_value()) << name;
		EXPECT_TRUE(*routed) << name;
	}
	{
		const std::array<uint8_t, 12> rgb = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 150, 200};
		auto plain = detail::jpx_default_path_is_native(make_genuine_jp2_2x2_rgb(rgb, true));
		ASSERT_TRUE(plain.has_value());
		EXPECT_FALSE(*plain); // plain sRGB may go to WIC
	}
	for (const auto& [name, file] : files) {
		PdfResult<WicDecodedImage> native = make_pdf_error(ErrorCode::InternalError, "not run");
		{
			const detail::ScopedJpxPath only(detail::JpxPath::NativeOnly);
			native = decode_jpx_image(file);
		}
		ASSERT_TRUE(native.has_value()) << name;
		const detail::ScopedJpxPath automatic(detail::JpxPath::Default);
		auto chosen = decode_jpx_image(file);
		ASSERT_TRUE(chosen.has_value()) << name;
		EXPECT_EQ(chosen->components, native->components) << name;
		EXPECT_EQ(chosen->is_cmyk, native->is_cmyk) << name;
		EXPECT_EQ(chosen->pixels, native->pixels) << name;
		EXPECT_EQ(chosen->rgba_pixels, native->rgba_pixels) << name;
	}
}

TEST(PdfFilters, JpxPathPinned)
{
	const std::array<uint8_t, 12> rgb = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 150, 200};
	const auto jp2 = make_genuine_jp2_2x2_rgb(rgb, true);
	{
		const detail::ScopedJpxPath native(detail::JpxPath::NativeOnly);
		auto img = decode_jpx_image(jp2);
		RECTO_ASSERT_OK(img);
		EXPECT_EQ(img->pixels, std::vector<uint8_t>(rgb.begin(), rgb.end()));
	}
	{
		const detail::ScopedJpxPath wic(detail::JpxPath::WicOnly);
		auto img = decode_jpx_image(jp2);
		if (img.has_value()) {
			EXPECT_EQ(img->pixels, std::vector<uint8_t>(rgb.begin(), rgb.end()));
		} else {
			EXPECT_EQ(img.error().code, ErrorCode::UnsupportedFeature);
		}
	}
	// The pin is scoped: after both scopes the default path decodes again.
	RECTO_ASSERT_OK(decode_jpx_image(jp2));
}

// A baseline RGB JPEG of `width` x `height` mid-gray pixels, encoded by WIC's own JPEG encoder (so the decoder under
// test meets an encoder it did not write). Empty if this machine cannot encode one.
std::vector<uint8_t> make_wic_rgb_jpeg(uint32_t width, uint32_t height, bool gray = false, bool cmyk = false)
{
	using Microsoft::WRL::ComPtr;
	(void)CoInitializeEx(nullptr, COINIT_MULTITHREADED); // S_FALSE or a different mode already set is fine here
	ComPtr<IWICImagingFactory> factory;
	if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
		return {};
	}
	const UINT stride = width * (gray ? 1u : (cmyk ? 4u : 3u));
	std::vector<uint8_t> source(static_cast<size_t>(stride) * height, 0x80u);
	for (size_t i = 0; i < source.size(); ++i) {
		source[i] = static_cast<uint8_t>(0x40u + (i * 7u) % 0x80u); // varied, so channel order shows
	}
	ComPtr<IWICBitmap> bitmap;
	ComPtr<IStream> stream;
	ComPtr<IWICBitmapEncoder> encoder;
	ComPtr<IWICBitmapFrameEncode> frame;
	ComPtr<IPropertyBag2> options;
	WICPixelFormatGUID format = gray ? GUID_WICPixelFormat8bppGray : (cmyk ? GUID_WICPixelFormat32bppCMYK : GUID_WICPixelFormat24bppBGR);
	if (FAILED(factory->CreateBitmapFromMemory(width, height, format, stride,
			static_cast<UINT>(source.size()), source.data(), &bitmap)) ||
		FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
		FAILED(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) ||
		FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
		FAILED(encoder->CreateNewFrame(&frame, &options)) || FAILED(frame->Initialize(options.Get())) ||
		FAILED(frame->SetSize(width, height)) || FAILED(frame->SetPixelFormat(&format)) ||
		FAILED(frame->WriteSource(bitmap.Get(), nullptr)) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
		return {};
	}
	HGLOBAL global = nullptr;
	if (FAILED(GetHGlobalFromStream(stream.Get(), &global))) {
		return {};
	}
	STATSTG stat{};
	if (FAILED(stream->Stat(&stat, STATFLAG_NONAME))) {
		return {};
	}
	const auto* bytes = static_cast<const uint8_t*>(GlobalLock(global));
	std::vector<uint8_t> jpeg(bytes, bytes + static_cast<size_t>(stat.cbSize.QuadPart));
	GlobalUnlock(global);
	return jpeg;
}

// A camera-sized photo decodes under the default ceiling (D06 T05 §38): the stream filter builds one buffer, the
// 81,000,000 bytes of RGB samples, not the samples plus an RGBA and a BGRA copy (297,000,000 bytes, refused before).
TEST(PdfFilters, DctLargePhotoWithinCeiling)
{
	constexpr uint32_t kWidth = 6000u;
	constexpr uint32_t kHeight = 4500u;
	constexpr size_t kOneBuffer = size_t{kWidth} * kHeight * 3u;
	const std::vector<uint8_t> jpeg = make_wic_rgb_jpeg(kWidth, kHeight);
	ASSERT_FALSE(jpeg.empty()) << "WIC could not encode the test JPEG";
	PdfDict dct;
	dct.set("Filter", PdfValue(PdfName("DCTDecode")));
	const test::ScopedHeapMeter meter;
	auto decoded = decode_stream(jpeg, dct);
	const size_t peak = meter.peak_bytes();
	RECTO_ASSERT_OK(decoded);
	EXPECT_EQ(decoded->size(), kOneBuffer);
	if (test::ScopedHeapMeter::available()) {
		EXPECT_LT(peak, kOneBuffer + kOneBuffer / 10u) << "peak " << peak;
	}

	// One requested layout is one buffer: RGBA alone has no samples or BGRA beside it.
	auto rgba_only = decode_dct_image(jpeg, nullptr, kMaxDecodedStreamBytes, DctOutput::Rgba);
	RECTO_ASSERT_OK(rgba_only);
	EXPECT_EQ(rgba_only->rgba_pixels.size(), size_t{kWidth} * kHeight * 4u);
	EXPECT_TRUE(rgba_only->pixels.empty());
	EXPECT_TRUE(rgba_only->bgra_pixels.empty());
}

// Each DCT representation is exactly one buffer, for RGB, gray and CMYK alike (D06 T05 §38, completion review): it
// matches what All builds (channel order, alpha, /Decode applied), it decodes when it fits the ceiling exactly and is
// refused one byte under with its numbers, and its measured peak is that one buffer.
TEST(PdfFilters, DctRepresentationsAreOneBufferEach)
{
	struct Fixture {
		const char* name;
		std::vector<uint8_t> jpeg;
		uint32_t components;
	};
	const std::array<Fixture, 4> fixtures = {{
		{"rgb", make_wic_rgb_jpeg(512u, 256u), 3u},
		{"gray", make_wic_rgb_jpeg(512u, 256u, true), 1u},
		{"cmyk", make_minimal_jpeg_8x8_cmyk(), 4u},
		{"cmyk-large", make_wic_rgb_jpeg(512u, 256u, false, true), 4u}, // large enough for the memory check
	}};
	PdfDict inverted;
	for (const Fixture& fx : fixtures) {
		ASSERT_FALSE(fx.jpeg.empty()) << fx.name;
		PdfArray decode;
		for (uint32_t c = 0; c < fx.components; ++c) {
			decode.push_back(PdfValue(int64_t{1}));
			decode.push_back(PdfValue(int64_t{0}));
		}
		inverted.set("Decode", PdfValue(std::move(decode)));
		for (const PdfDict* parms : {static_cast<const PdfDict*>(nullptr), static_cast<const PdfDict*>(&inverted)}) {
			auto all = decode_dct_image(fx.jpeg, parms, kMaxDecodedStreamBytes, DctOutput::All);
			RECTO_ASSERT_OK(all);
			const size_t pixels = size_t{all->width} * all->height;
			const std::array<std::pair<DctOutput, size_t>, 4> outputs = {{
				{DctOutput::Samples, fx.components},
				{DctOutput::Rgba, 4u},
				{DctOutput::Bgra, 4u},
				{DctOutput::Stream, fx.components == 4u ? 4u : fx.components},
			}};
			for (const auto& [output, bpp] : outputs) {
				const size_t required = pixels * bpp;
				const test::ScopedHeapMeter meter;
				auto one = decode_dct_image(fx.jpeg, parms, required, output);
				const size_t peak = meter.peak_bytes();
				ASSERT_TRUE(one.has_value()) << fx.name << " output " << static_cast<int>(output) << ": "
											 << one.error().message.view();
				const std::vector<uint8_t>* built = output == DctOutput::Rgba ? &one->rgba_pixels
					: output == DctOutput::Bgra || (output == DctOutput::Stream && fx.components == 4u) ? nullptr
					: &one->pixels;
				if (output == DctOutput::Stream && fx.components == 4u) {
					built = &one->rgba_pixels; // a CMYK stream is RGBA by default
				} else if (output == DctOutput::Bgra) {
					built = &one->bgra_pixels;
				}
				const std::vector<uint8_t>& expected = output == DctOutput::Rgba || (output == DctOutput::Stream && fx.components == 4u)
					? all->rgba_pixels
					: output == DctOutput::Bgra ? all->bgra_pixels : all->pixels;
				EXPECT_EQ(*built, expected) << fx.name << " output " << static_cast<int>(output);
				EXPECT_EQ(one->pixels.size() + one->rgba_pixels.size() + one->bgra_pixels.size(), required) << fx.name;
				if (test::ScopedHeapMeter::available() && required >= 65536u) {
					EXPECT_LT(peak, required + required / 10u) << fx.name << " output " << static_cast<int>(output);
				}
				auto under = decode_dct_image(fx.jpeg, parms, required - 1u, output);
				ASSERT_FALSE(under.has_value()) << fx.name;
				EXPECT_EQ(under.error().code, ErrorCode::DecompressionLimitExceeded);
				EXPECT_EQ(under.error().refusal_reason, RefusalReason::WorkingBytes);
				EXPECT_EQ(under.error().observed, std::optional<uint64_t>(required));
				EXPECT_EQ(under.error().bound, std::optional<uint64_t>(required - 1u));
			}
		}
	}
}

// Damaged Group 3 rows follow ISO 32000-1 Table 11 (D06 T05 §34): with /EndOfLine true each is found up to the next
// EOL and replaced by the previous row if that row was good, or a white row if it was damaged too, up to
// /DamagedRowsBeforeError; mixed Group 3 (K > 0) recovers the same way; without /EndOfLine nothing is recovered.
// The JPX hand-over's message keeps WIC's step, class and HRESULT however memory runs out: when the full text's
// buffer cannot be had (the first large allocation), and when the message's own storage cannot (the second), which the
// message type would otherwise answer by cutting the text short (D06 T05 section 37, round 4).
TEST(PdfFilters, WicCauseSurvivesAllocationFailure)
{
	if (!recto::test::ScopedAllocationFailure::available()) {
		GTEST_SKIP() << "allocation failure injection is unavailable under AddressSanitizer";
	}
	PdfError cause = make_pdf_error(ErrorCode::UnsupportedFeature,
		"WicCreateDecoder failed: no codec for this image format is installed (HRESULT 0x88982F50)");
	cause.decoder_step = DecoderStep::WicCreateDecoder;
	cause.platform_status = 0x88982F50u;
	const std::string first(140, 'n'); // longer than the inline capacity, so the full text needs the heap
	for (const uint32_t nth : {1u, 2u}) {
		PdfError error = make_pdf_error(ErrorCode::OutOfMemory, "x");
		{
			recto::test::ScopedAllocationFailure fail(nth, PdfErrorMessage::kInlineCapacity);
			recto::pdf::detail::compose_message_after(error, first, cause);
		}
		const std::string_view text = error.message.view();
		EXPECT_NE(text.find("no codec"), std::string_view::npos) << "allocation " << nth << ": " << text;
		EXPECT_NE(text.find("0x88982F50"), std::string_view::npos) << "allocation " << nth << ": " << text;
	}
	PdfError whole = make_pdf_error(ErrorCode::OutOfMemory, "x");
	recto::pdf::detail::compose_message_after(whole, first, cause);
	EXPECT_EQ(whole.message.view(), first + "; before it, " + std::string(cause.message.view()));

	// The first WIC message too: when its own storage cannot be had, it is the compact form, not a cut one (round 5).
	const std::string step(90, 's');
	PdfError cut = make_pdf_error(ErrorCode::OutOfMemory, "x");
	{
		recto::test::ScopedAllocationFailure fail(1u, PdfErrorMessage::kInlineCapacity);
		cut = recto::pdf::detail::wic_failure_error(static_cast<long>(0x88982F50u), step);
	}
	EXPECT_EQ(cut.code, ErrorCode::UnsupportedFeature);
	EXPECT_NE(cut.message.view().find("no codec"), std::string_view::npos) << cut.message.view();
	EXPECT_NE(cut.message.view().find("0x88982F50"), std::string_view::npos) << cut.message.view();
	const PdfError full = recto::pdf::detail::wic_failure_error(static_cast<long>(0x88982F50u), step);
	EXPECT_NE(full.message.view().find("no Windows Imaging Component codec"), std::string_view::npos);
}

TEST(PdfFilters, CcittDamagedRowRecovery)
{
	const std::string eol = "000000000001";
	const std::string good = "1011" "000101" "1011"; // 4 white, 8 black, 4 white: 0xF0 0x0F
	const std::string damaged = "00000001";          // no valid code
	const std::string white = "101010";               // 16 white
	const std::vector<uint8_t> expected = {0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
	for (const int64_t k : {int64_t{0}, int64_t{2}}) {
		const std::string tag = k > 0 ? "1" : ""; // every row 1D in mixed Group 3
		const std::string bits = eol + tag + good + eol + tag + damaged + eol + tag + damaged + eol + tag + white +
			(k > 0 ? eol + "1" + eol + "1" : eol + eol);
		const auto bytes = pack_bitstring(bits);
		PdfDict parms;
		parms.set("K", PdfValue(k));
		parms.set("Columns", PdfValue(int64_t{16}));
		parms.set("Rows", PdfValue(int64_t{4}));
		parms.set("EndOfLine", PdfValue(true));
		parms.set("DamagedRowsBeforeError", PdfValue(int64_t{2}));
		auto decoded = decode_ccitt_fax(bytes, &parms);
		ASSERT_TRUE(decoded.has_value()) << "K " << k << ": " << decoded.error().message.view();
		EXPECT_EQ(*decoded, expected) << "K " << k; // the good row once, then white

		PdfDict one_allowed = parms;
		one_allowed.set("DamagedRowsBeforeError", PdfValue(int64_t{1}));
		RECTO_EXPECT_ERR(decode_ccitt_fax(bytes, &one_allowed), ErrorCode::DamagedFormat);

		PdfDict no_eol = parms;
		no_eol.set("EndOfLine", PdfValue(false));
		RECTO_EXPECT_ERR(decode_ccitt_fax(bytes, &no_eol), ErrorCode::DamagedFormat);

		// Why recovery stopped is said, with the row and the allowance.
		auto used_up = decode_ccitt_fax(bytes, &one_allowed);
		ASSERT_FALSE(used_up.has_value());
		EXPECT_NE(used_up.error().message.view().find("allowance of damaged rows is used up"), std::string_view::npos)
			<< used_up.error().message.view();
		EXPECT_NE(used_up.error().message.view().find("row 2"), std::string_view::npos) << used_up.error().message.view();
		auto not_allowed = decode_ccitt_fax(bytes, &no_eol);
		ASSERT_FALSE(not_allowed.has_value());
		EXPECT_NE(not_allowed.error().message.view().find("/EndOfLine true"), std::string_view::npos)
			<< not_allowed.error().message.view();
	}

	const auto parms_for = [](int64_t k, int64_t rows, int64_t allowance) {
		PdfDict parms;
		parms.set("K", PdfValue(k));
		parms.set("Columns", PdfValue(int64_t{16}));
		parms.set("Rows", PdfValue(rows));
		parms.set("EndOfLine", PdfValue(true));
		parms.set("DamagedRowsBeforeError", PdfValue(allowance));
		return parms;
	};

	// Mixed Group 3: a damaged 2D row (tag 0, one VR1 code, then nothing) runs into the next row's EOL, which the 2D
	// decoder reads; that next row is still decoded, and a good 2D row (V0 on a white reference) follows the recovery.
	{
		const std::string bits = eol + "1" + good + eol + "0" + "011" + eol + "1" + white + eol + "0" + "1" + eol + "1" + eol + "1";
		const PdfDict parms = parms_for(2, 4, 1);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}));
	}

	// Mixed Group 3: an empty 2D row (`EOL + 0` straight into the next EOL) is a damaged row, not the start of RTC
	// (six `EOL + 1`, T.4 4.2.4): it is substituted, the row after it decoded, and refused with no allowance.
	{
		std::string bits = eol + "1" + good + eol + "0" + eol + "1" + white;
		for (int i = 0; i < 6; ++i) {
			bits += eol + "1";
		}
		const PdfDict parms = parms_for(2, 3, 1);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu}));
		const PdfDict none_allowed = parms_for(2, 3, 0);
		RECTO_EXPECT_ERR(decode_ccitt_fax(pack_bitstring(bits), &none_allowed), ErrorCode::DamagedFormat);
	}

	// An empty 1D row (two signals with a row after them) is damage too, in mixed (`EOL + 1 + EOL + 1`) and pure
	// (`EOL + EOL`) Group 3 alike: RTC needs six signals, or nothing but signals and fill after them (D06 T05 section
	// 34, round 2).
	for (const int64_t k : {int64_t{2}, int64_t{0}}) {
		const std::string tag = k > 0 ? "1" : "";
		std::string bits = eol + tag + good + eol + tag + eol + tag + white;
		for (int i = 0; i < 6; ++i) {
			bits += eol + tag;
		}
		const PdfDict parms = parms_for(k, 3, 1);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << "K " << k << ": " << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu})) << "K " << k;
		const PdfDict none_allowed = parms_for(k, 3, 0);
		RECTO_EXPECT_ERR(decode_ccitt_fax(pack_bitstring(bits), &none_allowed), ErrorCode::DamagedFormat);
	}

	// /EndOfBlock true overrides /Rows throughout (Table 11): damage after /Rows rows still goes through recovery and
	// the rows after it are decoded, in both Group 3 modes; and a last EOL with padding after it ends the data (D06
	// T05 section 34, round 3).
	for (const int64_t k : {int64_t{0}, int64_t{2}}) {
		const std::string tag = k > 0 ? "1" : "";
		std::string bits = eol + tag + good + eol + tag + damaged + eol + tag + white;
		for (int i = 0; i < 6; ++i) {
			bits += eol + tag;
		}
		PdfDict parms = parms_for(k, 1, 1);
		parms.set("EndOfBlock", PdfValue(true));
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << "K " << k << ": " << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu})) << "K " << k;
		PdfDict none_allowed = parms_for(k, 1, 0);
		none_allowed.set("EndOfBlock", PdfValue(true));
		RECTO_EXPECT_ERR(decode_ccitt_fax(pack_bitstring(bits), &none_allowed), ErrorCode::DamagedFormat);
	}
	{
		const std::string bits = eol + good + eol + "00"; // a last EOL, then padding to the byte
		const PdfDict parms = parms_for(0, 0, 0);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu}));
	}

	// A good row resets the allowance: damaged, good, damaged under an allowance of one.
	{
		const std::string bits = eol + good + eol + damaged + eol + white + eol + damaged + eol + eol;
		const PdfDict parms = parms_for(0, 4, 1);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}));
	}

	// A damaged first row has no previous row, so it is white (the reference line before the first row).
	{
		const std::string bits = eol + damaged + eol + good + eol + eol;
		const PdfDict parms = parms_for(0, 2, 1);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xFFu, 0xFFu, 0xF0u, 0x0Fu}));
	}

	// No EOL after the damaged row: nothing to resynchronize at, so the stream is refused and says so.
	{
		const std::string bits = eol + good + eol + damaged;
		const PdfDict parms = parms_for(0, 2, 1);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_FALSE(decoded.has_value());
		EXPECT_NE(decoded.error().message.view().find("no EOL follows"), std::string_view::npos) << decoded.error().message.view();
	}

	// /BlackIs1 applies to a substituted row as to any other.
	{
		const std::string bits = eol + good + eol + damaged + eol + eol;
		PdfDict parms = parms_for(0, 2, 1);
		parms.set("BlackIs1", PdfValue(true));
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0x0Fu, 0xF0u, 0x0Fu, 0xF0u}));
	}
}

// D06 T05 §34 plan review: the cases its first build did not prove. The fill a T.4 encoder writes (zeros before each
// EOL so that the EOL ends on a byte boundary and the row after it begins on one, ITU-T T.4 4.1.2) with
// /EncodedByteAlign true, for good rows and for damage ending at every bit offset; a 2D row whose reference is a
// substituted row; the substitution order after a good row between damaged runs; no EOL to resume at in mixed
// Group 3; and substituted rows held to the decoded-bytes ceiling.
TEST(PdfFilters, CcittRecoveryPlanReviewCases)
{
	const std::string eol = "000000000001";
	const std::string good = "1011" "000101" "1011"; // 4 white, 8 black, 4 white: 0xF0 0x0F
	const std::string halves = "10011" "000101";      // 8 white, 8 black: 0xFF 0x00
	const std::string white = "101010";               // 16 white
	const auto parms_for = [](int64_t k, int64_t rows, int64_t allowance) {
		PdfDict parms;
		parms.set("K", PdfValue(k));
		parms.set("Columns", PdfValue(int64_t{16}));
		parms.set("Rows", PdfValue(rows));
		parms.set("EndOfLine", PdfValue(true));
		parms.set("DamagedRowsBeforeError", PdfValue(allowance));
		return parms;
	};
	// Each row as T.4 writes it with fill: zeros, then an EOL ending on a byte boundary, then the tag (mixed mode) and
	// the row's codes; RTC the same way.
	const auto aligned = [&eol](const std::vector<std::string>& rows, const std::string& tag) {
		std::string bits;
		const auto signal = [&] {
			while ((bits.size() + eol.size()) % 8u != 0u) {
				bits += '0';
			}
			bits += eol;
		};
		for (const std::string& row : rows) {
			signal();
			bits += tag + row;
		}
		for (int i = 0; i < 6; ++i) {
			signal();
			bits += tag;
		}
		return bits;
	};

	// Good rows with T.4 fill and /EncodedByteAlign true decode exactly, whatever bit their codes end on.
	for (const int64_t k : {int64_t{0}, int64_t{2}}) {
		const std::string tag = k > 0 ? "1" : "";
		PdfDict parms = parms_for(k, 3, 0);
		parms.set("EncodedByteAlign", PdfValue(true));
		auto decoded = decode_ccitt_fax(pack_bitstring(aligned({good, halves, white}, tag)), &parms);
		ASSERT_TRUE(decoded.has_value()) << "K " << k << ": " << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xFFu, 0x00u, 0xFFu, 0xFFu})) << "K " << k;
	}
	// Damage ending at each bit offset: the row after it survives exactly.
	for (const int64_t k : {int64_t{0}, int64_t{2}}) {
		const std::string tag = k > 0 ? "1" : "";
		for (size_t extra = 0; extra < 8u; ++extra) {
			const std::string damaged = "00000001" + std::string(extra, '1');
			PdfDict parms = parms_for(k, 3, 1);
			parms.set("EncodedByteAlign", PdfValue(true));
			auto decoded = decode_ccitt_fax(pack_bitstring(aligned({good, damaged, halves}, tag)), &parms);
			ASSERT_TRUE(decoded.has_value()) << "K " << k << ", extra " << extra << ": " << decoded.error().message.view();
			EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0x00u}))
				<< "K " << k << ", extra " << extra;
		}
	}

	// A damaged 2D row is replaced by the good row before it, and that substituted row is the reference of the 2D row
	// after it: three V0 codes copy it (a white reference would end the row at the first).
	{
		const std::string bits = eol + "1" + good + eol + "0" + "011" + eol + "0" + "111" + eol + "1" + eol + "1" + eol +
			"1" + eol + "1" + eol + "1" + eol + "1";
		const PdfDict parms = parms_for(2, 3, 1);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xF0u, 0x0Fu}));
	}

	// After a second damaged row (substituted white) the next 2D row's reference is that white row: one V0 code is a
	// white row (on the good row before the damage it would end at column 4 and the row be damaged a third time).
	{
		const std::string bits = eol + "1" + good + eol + "0" + "011" + eol + "0" + "011" + eol + "0" + "1" + eol + "1" +
			eol + "1" + eol + "1" + eol + "1" + eol + "1" + eol + "1";
		const PdfDict parms = parms_for(2, 4, 2);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}));
	}

	// After a good row between damaged runs, the next damage repeats that row once, then white.
	for (const int64_t k : {int64_t{0}, int64_t{2}}) {
		const std::string tag = k > 0 ? "1" : "";
		const std::string damaged = "00000001";
		const std::string bits = eol + tag + good + eol + tag + damaged + eol + tag + halves + eol + tag + damaged + eol +
			tag + damaged + aligned({}, tag);
		const PdfDict parms = parms_for(k, 5, 2);
		auto decoded = decode_ccitt_fax(pack_bitstring(bits), &parms);
		ASSERT_TRUE(decoded.has_value()) << "K " << k << ": " << decoded.error().message.view();
		EXPECT_EQ(*decoded,
			(std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0x00u, 0xFFu, 0x00u, 0xFFu, 0xFFu}))
			<< "K " << k;
	}

	// Mixed Group 3 with nothing to resume at: a damaged 1D or 2D row with no EOL after it is refused, with /Rows and
	// with /EndOfBlock true alike, never returned as a shorter image.
	for (const std::string& tail : {std::string("1") + "00000001", std::string("0") + "011"}) {
		for (const bool end_of_block : {true, false}) {
			PdfDict parms = parms_for(2, 2, 1);
			parms.set("EndOfBlock", PdfValue(end_of_block));
			auto decoded = decode_ccitt_fax(pack_bitstring(eol + "1" + good + eol + tail), &parms);
			ASSERT_FALSE(decoded.has_value()) << "tail " << tail << ", EndOfBlock " << end_of_block;
			EXPECT_EQ(decoded.error().code, ErrorCode::DamagedFormat);
			EXPECT_NE(decoded.error().message.view().find("no EOL follows"), std::string_view::npos)
				<< decoded.error().message.view();
		}
	}

	// Substituted rows count against the decoded-bytes ceiling like decoded ones: under /EndOfBlock true with /Rows 1
	// (so the check before decoding charges one row), four rows of which two are substituted need the same smallest
	// ceiling as the same four rows decoded, at least four rows of the expanded bitmap (16 x 4 x 4 bytes), and one byte
	// less is refused.
	{
		const std::string damaged = "00000001";
		const auto smallest_fit = [](const std::vector<uint8_t>& bytes, const PdfDict& parms) {
			size_t lo = 1u;
			size_t hi = 1u << 20u;
			while (lo < hi) {
				const size_t mid = lo + (hi - lo) / 2u;
				if (decode_ccitt_fax(bytes, &parms, mid).has_value()) {
					hi = mid;
				} else {
					lo = mid + 1u;
				}
			}
			return lo;
		};
		PdfDict parms = parms_for(0, 1, 2);
		parms.set("EndOfBlock", PdfValue(true));
		const auto recovered = pack_bitstring(eol + good + eol + damaged + eol + damaged + eol + white + aligned({}, ""));
		const auto decoded = pack_bitstring(eol + good + eol + good + eol + white + eol + white + aligned({}, ""));
		auto full = decode_ccitt_fax(recovered, &parms);
		ASSERT_TRUE(full.has_value()) << full.error().message.view();
		ASSERT_EQ(*full, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}));
		const size_t limit = smallest_fit(recovered, parms);
		EXPECT_EQ(limit, smallest_fit(decoded, parms));
		EXPECT_GE(limit, size_t{16u * 4u * 4u});
		RECTO_EXPECT_ERR(decode_ccitt_fax(recovered, &parms, limit - 1u), ErrorCode::DecompressionLimitExceeded);
	}
}

// D06 T05 §34 review round 1, each reproduction byte for byte: damage after /Rows rows that an EOL introduced is a
// row (refused with no EOL after it, with any allowance); a mixed-mode row that lacks its tag does not swallow the
// next row's EOL; EOLs with T.4 fill under /EncodedByteAlign are read whether or not /EndOfLine says they are there;
// and fill longer than 64 zeros is fill.
TEST(PdfFilters, CcittRecoveryRoundOne)
{
	const auto decode = [](std::vector<uint8_t> bytes, int64_t k, int64_t rows, int64_t allowance, bool end_of_line,
							bool end_of_block, bool aligned) {
		PdfDict parms;
		parms.set("K", PdfValue(k));
		parms.set("Columns", PdfValue(int64_t{16}));
		parms.set("Rows", PdfValue(rows));
		parms.set("EndOfLine", PdfValue(end_of_line));
		parms.set("EndOfBlock", PdfValue(end_of_block));
		parms.set("EncodedByteAlign", PdfValue(aligned));
		parms.set("DamagedRowsBeforeError", PdfValue(allowance));
		return decode_ccitt_fax(bytes, &parms);
	};
	// Finding 1: a good row, then an EOL and an invalid code, under /Rows 1 and /EndOfBlock true.
	for (const auto& [k, bytes] : {std::pair{int64_t{0}, std::vector<uint8_t>{0x00, 0x1B, 0x16, 0xC0, 0x04, 0x04}},
			 std::pair{int64_t{2}, std::vector<uint8_t>{0x00, 0x1D, 0x8B, 0x60, 0x03, 0x01}}}) {
		for (const int64_t allowance : {int64_t{1}, int64_t{0}}) {
			auto decoded = decode(bytes, k, 1, allowance, true, true, false);
			ASSERT_FALSE(decoded.has_value()) << "K " << k << ", allowance " << allowance;
			EXPECT_EQ(decoded.error().code, ErrorCode::DamagedFormat);
		}
	}
	// Round 2: the same after /Rows rows with /EndOfLine false, where recovery is off: the EOL-introduced damaged row is
	// refused as recovery-off, not the end of a shorter image, in pure and mixed Group 3.
	{
		const std::string eol = "000000000001";
		const std::string good = "1011" "000101" "1011";
		for (const int64_t k : {int64_t{0}, int64_t{2}}) {
			const std::string tag = k > 0 ? "1" : "";
			std::string bits = eol + tag + good + eol + tag + "00000001" + eol + tag + "101010";
			for (int i = 0; i < 6; ++i) {
				bits += eol + tag;
			}
			std::vector<uint8_t> bytes = pack_bitstring(bits);
			if (k == 0) {
				ASSERT_EQ(bytes, (std::vector<uint8_t>{0x00, 0x1B, 0x16, 0xC0, 0x04, 0x04, 0x00, 0x6A, 0x00, 0x10, 0x01, 0x00,
									 0x10, 0x01, 0x00, 0x10, 0x01}));
			}
			auto decoded = decode(bytes, k, 1, 0, false, true, false);
			ASSERT_FALSE(decoded.has_value()) << "K " << k;
			EXPECT_EQ(decoded.error().code, ErrorCode::DamagedFormat);
			EXPECT_EQ(decoded.error().refusal_reason, RefusalReason::DamagedRowRecoveryOff) << "K " << k;
		}
	}
	// Finding 2: a patterned row, an empty row without its tag, a white row, then RTC.
	{
		auto decoded = decode({0x00, 0x1D, 0x8B, 0x60, 0x02, 0x00, 0x3A, 0x80, 0x06, 0x00, 0x30, 0x01, 0x80, 0x0C,
								  0x00, 0x60, 0x03},
			2, 3, 1, true, true, false);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu}));
	}
	// Finding 3: T.4-filled EOLs with /EndOfLine false under /EncodedByteAlign.
	{
		auto decoded = decode({0x00, 0x01, 0x98, 0xA0, 0x01, 0xA8}, 0, 2, 0, false, false, true);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xFFu, 0x00u, 0xFFu, 0xFFu}));
	}
	// Finding 4: 57 zeros of fill before the second EOL.
	{
		auto decoded = decode({0x00, 0x01, 0x98, 0xA0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xA8}, 0, 2, 0,
			true, false, true);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xFFu, 0x00u, 0xFFu, 0xFFu}));
	}
	// With fill of any length, the search for an EOL to resume at stays linear: a damaged row followed by a MiB of
	// zeros (no EOL in it) is refused at once, where a scan from every bit would read the run millions of times.
	{
		std::vector<uint8_t> bytes = pack_bitstring("000000000001" "1011" "000101" "1011" "000000000001" "00000001");
		bytes.resize(bytes.size() + (1u << 20u), 0u);
		const auto started = std::chrono::steady_clock::now();
		auto decoded = decode(bytes, 0, 4, 1, true, true, false);
		const auto elapsed = std::chrono::steady_clock::now() - started;
		ASSERT_FALSE(decoded.has_value());
		EXPECT_NE(decoded.error().message.view().find("no EOL follows"), std::string_view::npos)
			<< decoded.error().message.view();
		EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 3000);
	}
}

// A recovered fax stream records one outcome with the rows replaced and the first of them, an intact one none, and
// every refusal cause (the allowance spent, no EOL to resume at, /EndOfLine false, Group 4) records exactly one entry
// with its reason, row and allowance in the PdfError, the ring and ETW alike; a stream that recovers a row and is then
// refused records only the refusal (D01 T02 section 26).
TEST(PdfFilters, CcittRecoveryReachesRingAndEtw)
{
	const std::string eol = "000000000001";
	const std::string good = "1011" "000101" "1011";
	const std::string damaged = "00000001";
	const std::string white = "101010";
	const auto parms_for = [](int64_t k, int64_t rows, int64_t allowance, bool end_of_line = true) {
		PdfDict parms;
		parms.set("K", PdfValue(k));
		parms.set("Columns", PdfValue(int64_t{16}));
		parms.set("Rows", PdfValue(rows));
		parms.set("EndOfLine", PdfValue(end_of_line));
		parms.set("DamagedRowsBeforeError", PdfValue(allowance));
		return parms;
	};
	const auto start = [] {
		force_enable_etw_provider_for_testing();
		clear_diagnostics();
		clear_captured_etw_events_for_testing();
		set_etw_capture_for_testing(true);
	};
	const std::string two_damaged = eol + good + eol + damaged + eol + damaged + eol + white + eol + eol;

	// Recovered: rows 1 and 2 replaced.
	{
		start();
		const PdfDict parms = parms_for(0, 4, 2);
		auto decoded = decode_ccitt_fax(pack_bitstring(two_damaged), &parms);
		set_etw_capture_for_testing(false);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		// Row 1 follows a clean row, so it repeats it; row 2 follows a damaged row, so it is white (the message says so).
		EXPECT_EQ(*decoded, (std::vector<uint8_t>{0xF0u, 0x0Fu, 0xF0u, 0x0Fu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}));
		const std::string_view says = diagnostic_id_message(DiagnosticId::RecoveredDamagedRows);
		EXPECT_NE(says.find("by the row above when that row decoded cleanly"), std::string_view::npos) << says;
		EXPECT_NE(says.find("by white when it was damaged too"), std::string_view::npos) << says;
		const auto tail = diagnostics_tail(10);
		const auto captured = captured_etw_events_for_testing();
		ASSERT_EQ(tail.size(), 1u);
		ASSERT_EQ(captured.size(), 1u);
		EXPECT_EQ(tail[0].code, ErrorCode::DamagedFormat);
		EXPECT_EQ(tail[0].diagnostic_id, DiagnosticId::RecoveredDamagedRows);
		EXPECT_EQ(tail[0].refusal_reason, RefusalReason::None);
		EXPECT_EQ(tail[0].recovered_count, 2u);
		EXPECT_EQ(tail[0].first_recovered, std::optional<uint64_t>(1u));
		EXPECT_FALSE(tail[0].tile_index.has_value());
		EXPECT_FALSE(tail[0].component_index.has_value());
		EXPECT_NE(tail[0].format().find("RecoveredDamagedRows"), std::string::npos) << tail[0].format();
		EXPECT_NE(tail[0].format().find(" [recovered=2 first=1]"), std::string::npos) << tail[0].format();
		EXPECT_EQ(captured[0].diagnostic_id_name, "RecoveredDamagedRows");
		EXPECT_EQ(captured[0].recovered_count, 2u);
		EXPECT_TRUE(captured[0].has_first_recovered);
		EXPECT_EQ(captured[0].first_recovered, 1u);
		EXPECT_FALSE(captured[0].has_tile);
		EXPECT_FALSE(captured[0].has_component);
	}
	// Intact: nothing at all.
	{
		start();
		const PdfDict parms = parms_for(0, 2, 2);
		auto decoded = decode_ccitt_fax(pack_bitstring(eol + good + eol + good + eol + eol), &parms);
		set_etw_capture_for_testing(false);
		ASSERT_TRUE(decoded.has_value()) << decoded.error().message.view();
		EXPECT_TRUE(diagnostics_tail(10).empty());
		EXPECT_TRUE(captured_etw_events_for_testing().empty());
	}

	struct Refusal {
		const char* name;
		std::string bits;
		PdfDict parms;
		RefusalReason reason;
		uint64_t row;
		uint64_t allowance;
	};
	const std::array<Refusal, 4> refusals = {{
		// Row 1 is replaced, then row 2 spends the allowance of 1: recover-then-fail records only the refusal.
		{"allowance", two_damaged, parms_for(0, 4, 1), RefusalReason::DamagedRowAllowance, 2u, 1u},
		{"no sync", eol + good + eol + damaged, parms_for(0, 2, 1), RefusalReason::DamagedRowNoSync, 1u, 1u},
		{"end of line false", two_damaged, parms_for(0, 4, 2, false), RefusalReason::DamagedRowRecoveryOff, 1u, 2u},
		// Group 4: a white first row (V0), then a 2D extension code the decoder does not take.
		{"group 4", "1" "0000001000" "1111111111", parms_for(-1, 2, 3), RefusalReason::DamagedRowRecoveryOff, 1u, 3u},
	}};
	for (const Refusal& r : refusals) {
		start();
		auto decoded = decode_ccitt_fax(pack_bitstring(r.bits), &r.parms);
		set_etw_capture_for_testing(false);
		ASSERT_FALSE(decoded.has_value()) << r.name;
		EXPECT_EQ(decoded.error().code, ErrorCode::DamagedFormat) << r.name;
		EXPECT_EQ(decoded.error().refusal_reason, r.reason) << r.name << ": " << decoded.error().message.view();
		EXPECT_EQ(decoded.error().observed, std::optional<uint64_t>(r.row)) << r.name;
		EXPECT_EQ(decoded.error().bound, std::optional<uint64_t>(r.allowance)) << r.name;
		EXPECT_NE(decoded.error().message.view().find("row " + std::to_string(r.row)), std::string_view::npos)
			<< r.name << ": " << decoded.error().message.view();
		const auto tail = diagnostics_tail(10);
		const auto captured = captured_etw_events_for_testing();
		ASSERT_EQ(tail.size(), 1u) << r.name;
		ASSERT_EQ(captured.size(), 1u) << r.name;
		EXPECT_EQ(tail[0].diagnostic_id, DiagnosticId::DamagedStream) << r.name;
		EXPECT_EQ(tail[0].refusal_reason, r.reason) << r.name;
		EXPECT_EQ(tail[0].observed, std::optional<uint64_t>(r.row)) << r.name;
		EXPECT_EQ(tail[0].bound, std::optional<uint64_t>(r.allowance)) << r.name;
		EXPECT_EQ(tail[0].recovered_count, 0u) << r.name;
		const std::string line = tail[0].format();
		const std::string expected = "[reason=" + std::string(refusal_reason_name(r.reason)) + " observed=" +
			std::to_string(r.row) + " bound=" + std::to_string(r.allowance) + "]";
		EXPECT_NE(line.find(expected), std::string::npos) << r.name << ": " << line;
		EXPECT_EQ(line.find(" [recovered="), std::string::npos) << r.name << ": " << line;
		EXPECT_EQ(captured[0].refusal_reason, static_cast<uint16_t>(r.reason)) << r.name;
		EXPECT_EQ(captured[0].refusal_reason_name, refusal_reason_name(r.reason)) << r.name;
		EXPECT_TRUE(captured[0].has_observed) << r.name;
		EXPECT_EQ(captured[0].observed, r.row) << r.name;
		EXPECT_TRUE(captured[0].has_bound) << r.name;
		EXPECT_EQ(captured[0].bound, r.allowance) << r.name;
		EXPECT_EQ(captured[0].recovered_count, 0u) << r.name;
		const std::string_view why = refusal_reason_description(r.reason);
		EXPECT_NE(why.find("zero-based"), std::string_view::npos) << r.name;
		EXPECT_NE(why.find("/DamagedRowsBeforeError"), std::string_view::npos) << r.name;
		EXPECT_NE(why.find("scan the page again or ask for the original"), std::string_view::npos) << r.name;
	}
	EXPECT_NE(refusal_reason_description(RefusalReason::DamagedRowAllowance).find("more damaged rows"), std::string_view::npos);
	EXPECT_NE(refusal_reason_description(RefusalReason::DamagedRowNoSync).find("no end-of-line code after"),
		std::string_view::npos);
	EXPECT_NE(refusal_reason_description(RefusalReason::DamagedRowRecoveryOff).find("do not allow damaged rows to be replaced"),
		std::string_view::npos);
	clear_diagnostics();
	clear_captured_etw_events_for_testing();
}

// Recto's own JPEG 2000 decoder records what it recovered when it returns the image: code-blocks whose damaged bitplane
// was dropped (the count, and the first one's tile, component and ordinal) and tile-components left empty by
// subsampling (Ok, since the standard allows them); an intact decode records nothing, and a decode refused after its
// tiles decoded records only the refusal (D01 T02 section 26).
TEST(PdfFilters, JpxRecoveryReachesRingAndEtw)
{
	const detail::ScopedJpxPath native(detail::JpxPath::NativeOnly);
	const std::vector<uint8_t> samples = j2k_style_samples();
	const auto start = [] {
		force_enable_etw_provider_for_testing();
		clear_diagnostics();
		clear_captured_etw_events_for_testing();
		set_etw_capture_for_testing(true);
	};
	const auto recoveries = [](const std::vector<DiagnosticEntry>& tail) {
		size_t n = 0;
		for (const DiagnosticEntry& e : tail) {
			n += (e.diagnostic_id == DiagnosticId::RecoveredJpxCodeBlocks ||
					 e.diagnostic_id == DiagnosticId::RecoveredJpxEmptyComponents)
				? 1u
				: 0u;
		}
		return n;
	};
	const J2kTestComponent full{std::vector<uint16_t>(samples.begin(), samples.end()), 16u, 16u, 8u, 1u, 1u};

	struct Dropped {
		const char* name;
		size_t components;
		uint32_t mask;
		uint64_t count;
		uint32_t component;
	};
	for (const Dropped& d : {Dropped{"one component", 1u, 1u, 1u, 0u}, Dropped{"components 1 and 2", 3u, 6u, 2u, 1u}}) {
		const std::vector<J2kTestComponent> comps(d.components, full);
		J2kTestOptions opt;
		opt.cb_style = 0x20u;
		opt.wrong_symbol_components = d.mask;
		start();
		auto img = decode_jpx_image(make_j2k_codestream(comps, 16u, 16u, opt));
		set_etw_capture_for_testing(false);
		ASSERT_TRUE(img.has_value()) << d.name << ": " << img.error().message.view();
		if (d.components == 1u) {
			int max_diff = 0;
			for (size_t i = 0; i < samples.size(); ++i) {
				max_diff = std::max(max_diff, std::abs(int{img->pixels[i]} - int{samples[i]}));
			}
			EXPECT_EQ(max_diff, 1);
		}
		const auto tail = diagnostics_tail(10);
		const auto captured = captured_etw_events_for_testing();
		ASSERT_EQ(tail.size(), 1u) << d.name;
		ASSERT_EQ(captured.size(), 1u) << d.name;
		EXPECT_EQ(tail[0].code, ErrorCode::DamagedFormat) << d.name;
		EXPECT_EQ(tail[0].diagnostic_id, DiagnosticId::RecoveredJpxCodeBlocks) << d.name;
		EXPECT_EQ(tail[0].recovered_count, d.count) << d.name;
		EXPECT_EQ(tail[0].first_recovered, std::optional<uint64_t>(0u)) << d.name;
		EXPECT_EQ(tail[0].tile_index, std::optional<uint32_t>(0u)) << d.name;
		EXPECT_EQ(tail[0].component_index, std::optional<uint32_t>(d.component)) << d.name;
		const std::string expected =
			" [recovered=" + std::to_string(d.count) + " first=0 tile=0 component=" + std::to_string(d.component) + "]";
		EXPECT_NE(tail[0].format().find(expected), std::string::npos) << d.name << ": " << tail[0].format();
		EXPECT_EQ(captured[0].diagnostic_id_name, "RecoveredJpxCodeBlocks") << d.name;
		EXPECT_EQ(captured[0].recovered_count, d.count) << d.name;
		EXPECT_TRUE(captured[0].has_first_recovered) << d.name;
		EXPECT_EQ(captured[0].first_recovered, 0u) << d.name;
		EXPECT_TRUE(captured[0].has_tile) << d.name;
		EXPECT_EQ(captured[0].tile_index, 0u) << d.name;
		EXPECT_TRUE(captured[0].has_component) << d.name;
		EXPECT_EQ(captured[0].component_index, d.component) << d.name;
	}

	// Two tiles of two code-blocks each: the first damaged code-block's tile and ordinal are not zero, and damage at a
	// code-block's top bitplane loses all of its detail (every sample mid-grey), not only a little precision.
	{
		std::vector<uint8_t> grid(64u);
		for (size_t i = 0; i < grid.size(); ++i) {
			grid[i] = static_cast<uint8_t>((i * 53u + 7u) % 256u);
		}
		for (uint32_t block = 0; block < 4u; ++block) {
			grid[block * 4u] = 0u; // magnitude 128: every code-block's top bitplane is 7
		}
		struct Case {
			const char* name;
			std::vector<J2kBlockDamage> damage;
			uint64_t count;
			uint64_t first;
			uint32_t tile;
		};
		const std::array<Case, 3> cases = {{
			{"intact", {}, 0u, 0u, 0u},
			{"tile 1 block 1 at the top", {{1u, 1u, 7}}, 1u, 1u, 1u},
			{"tile 0 block 1 low, tile 1 block 0 top", {{0u, 1u, 0}, {1u, 0u, 7}}, 2u, 1u, 0u},
		}};
		const std::string_view says = diagnostic_id_message(DiagnosticId::RecoveredJpxCodeBlocks);
		EXPECT_NE(says.find("up to all of it when the top bitplane is damaged"), std::string_view::npos) << says;
		EXPECT_EQ(says.find("slightly"), std::string_view::npos) << says;
		for (const Case& k : cases) {
			start();
			auto img = decode_jpx_image(make_j2k_two_tile_codestream(grid, k.damage));
			set_etw_capture_for_testing(false);
			ASSERT_TRUE(img.has_value()) << k.name << ": " << img.error().message.view();
			ASSERT_EQ(img->pixels.size(), grid.size()) << k.name;
			for (size_t i = 0; i < grid.size(); ++i) {
				const uint32_t tile = static_cast<uint32_t>((i % 16u) / 8u);
				const uint32_t block = static_cast<uint32_t>((i % 8u) / 4u);
				int32_t plane = -1;
				for (const J2kBlockDamage& d : k.damage) {
					if (d.tile == tile && d.block == block) {
						plane = d.bitplane;
					}
				}
				const int diff = std::abs(int{img->pixels[i]} - int{grid[i]});
				if (plane == 7) {
					EXPECT_EQ(img->pixels[i], 128u) << k.name << " at " << i;
				} else if (plane == 0) {
					EXPECT_LE(diff, 1) << k.name << " at " << i;
				} else {
					EXPECT_EQ(diff, 0) << k.name << " at " << i;
				}
			}
			const auto tail = diagnostics_tail(10);
			const auto captured = captured_etw_events_for_testing();
			if (k.count == 0u) {
				EXPECT_TRUE(tail.empty()) << k.name;
				EXPECT_TRUE(captured.empty()) << k.name;
				continue;
			}
			ASSERT_EQ(tail.size(), 1u) << k.name;
			ASSERT_EQ(captured.size(), 1u) << k.name;
			EXPECT_EQ(tail[0].diagnostic_id, DiagnosticId::RecoveredJpxCodeBlocks) << k.name;
			EXPECT_EQ(tail[0].recovered_count, k.count) << k.name;
			EXPECT_EQ(tail[0].first_recovered, std::optional<uint64_t>(k.first)) << k.name;
			EXPECT_EQ(tail[0].tile_index, std::optional<uint32_t>(k.tile)) << k.name;
			EXPECT_EQ(tail[0].component_index, std::optional<uint32_t>(0u)) << k.name;
			const std::string expected = " [recovered=" + std::to_string(k.count) + " first=" + std::to_string(k.first) +
				" tile=" + std::to_string(k.tile) + " component=0]";
			EXPECT_NE(tail[0].format().find(expected), std::string::npos) << k.name << ": " << tail[0].format();
			EXPECT_EQ(captured[0].recovered_count, k.count) << k.name;
			EXPECT_TRUE(captured[0].has_first_recovered) << k.name;
			EXPECT_EQ(captured[0].first_recovered, k.first) << k.name;
			EXPECT_TRUE(captured[0].has_tile) << k.name;
			EXPECT_EQ(captured[0].tile_index, k.tile) << k.name;
			EXPECT_TRUE(captured[0].has_component) << k.name;
			EXPECT_EQ(captured[0].component_index, 0u) << k.name;
		}
	}

	// C1's 1 x 1 image at origin 1: both 2 x 2 subsampled components are empty in the one tile.
	{
		const std::array<J2kTestComponent, 3> comps = {J2kTestComponent{{90u}, 1u, 1u, 8u, 1u, 1u},
			J2kTestComponent{{}, 0u, 0u, 8u, 2u, 2u}, J2kTestComponent{{}, 0u, 0u, 8u, 2u, 2u}};
		J2kTestOptions opt;
		opt.origin = 1u;
		start();
		auto img = decode_jpx_image(make_j2k_codestream(comps, 1u, 1u, opt));
		set_etw_capture_for_testing(false);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_EQ(img->pixels, (std::vector<uint8_t>{90u, 128u, 128u}));
		const auto tail = diagnostics_tail(10);
		const auto captured = captured_etw_events_for_testing();
		ASSERT_EQ(tail.size(), 1u);
		ASSERT_EQ(captured.size(), 1u);
		EXPECT_EQ(tail[0].code, ErrorCode::Ok);
		EXPECT_EQ(tail[0].diagnostic_id, DiagnosticId::RecoveredJpxEmptyComponents);
		EXPECT_EQ(tail[0].recovered_count, 2u);
		EXPECT_FALSE(tail[0].first_recovered.has_value());
		EXPECT_EQ(tail[0].tile_index, std::optional<uint32_t>(0u));
		EXPECT_EQ(tail[0].component_index, std::optional<uint32_t>(1u));
		EXPECT_NE(tail[0].format().find(" [recovered=2 tile=0 component=1]"), std::string::npos) << tail[0].format();
		EXPECT_EQ(captured[0].error_code, static_cast<uint32_t>(ErrorCode::Ok));
		EXPECT_EQ(captured[0].diagnostic_id_name, "RecoveredJpxEmptyComponents");
		EXPECT_EQ(captured[0].recovered_count, 2u);
		EXPECT_FALSE(captured[0].has_first_recovered);
		EXPECT_EQ(captured[0].tile_index, 0u);
		EXPECT_EQ(captured[0].component_index, 1u);
	}

	// Intact: nothing at all.
	{
		start();
		auto img = decode_jpx_image(make_j2k_gray_codestream(samples, 16u, 16u, 0x20u));
		set_etw_capture_for_testing(false);
		ASSERT_TRUE(img.has_value()) << img.error().message.view();
		EXPECT_EQ(img->pixels, samples);
		EXPECT_TRUE(diagnostics_tail(10).empty());
		EXPECT_TRUE(captured_etw_events_for_testing().empty());
	}

	// The damaged three-component codestream in a JP2 whose channel definition gives two channels the same colour: the
	// tiles decode (dropping two bitplanes) and the image is then refused, so no recovery outcome is recorded.
	{
		const std::vector<J2kTestComponent> comps(3u, full);
		J2kTestOptions opt;
		opt.cb_style = 0x20u;
		opt.wrong_symbol_components = 6u;
		const std::vector<uint8_t> enum_srgb = {1u, 0u, 0u, 0u, 0u, 0u, 16u};
		const std::vector<uint8_t> cdef = {0u, 3u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 0u, 1u, 0u, 2u, 0u, 0u, 0u, 3u};
		const std::vector<uint8_t> codestream = make_j2k_codestream(comps, 16u, 16u, opt);
		// The control: the same JP2 with a valid channel definition returns the image and records the recovery.
		{
			const std::vector<uint8_t> valid = {0u, 3u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 0u, 2u, 0u, 2u, 0u, 0u, 0u, 3u};
			const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> ok_boxes = {
				{{"colr", enum_srgb}, {"cdef", valid}}};
			start();
			auto ok = decode_jpx_image(make_jp2(codestream, 16u, 16u, 3u, ok_boxes));
			set_etw_capture_for_testing(false);
			ASSERT_TRUE(ok.has_value()) << ok.error().message.view();
			const auto tail = diagnostics_tail(10);
			ASSERT_EQ(recoveries(tail), 1u);
			EXPECT_EQ(tail.back().recovered_count, 2u);
		}
		const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> boxes = {{{"colr", enum_srgb}, {"cdef", cdef}}};
		start();
		auto img = decode_jpx_image(make_jp2(codestream, 16u, 16u, 3u, boxes));
		set_etw_capture_for_testing(false);
		ASSERT_FALSE(img.has_value());
		EXPECT_EQ(img.error().code, ErrorCode::DamagedFormat);
		EXPECT_NE(img.error().message.view().find("cdef"), std::string_view::npos) << img.error().message.view();
		EXPECT_EQ(recoveries(diagnostics_tail(10)), 0u);
		for (const CapturedEtwEvent& e : captured_etw_events_for_testing()) {
			EXPECT_NE(e.diagnostic_id_name, "RecoveredJpxCodeBlocks");
			EXPECT_NE(e.diagnostic_id_name, "RecoveredJpxEmptyComponents");
			EXPECT_EQ(e.recovered_count, 0u);
		}
	}
	clear_diagnostics();
	clear_captured_etw_events_for_testing();
}

// The DCT ceiling is charged with what the representation needs before any WIC work, and a refusal says so: an 8 x 8 RGB
// image needs 192 bytes of samples or 256 of RGBA, not its 64 pixels (D06 T05 §38, round 1).
TEST(PdfFilters, DctRefusalNamesTheRepresentationsNeed)
{
	const std::vector<uint8_t> jpeg = make_wic_rgb_jpeg(8u, 8u);
	ASSERT_FALSE(jpeg.empty());
	for (const auto& [output, needed] : {std::pair{DctOutput::Samples, uint64_t{192}}, std::pair{DctOutput::Rgba, uint64_t{256}}}) {
		auto refused = decode_dct_image(jpeg, nullptr, 63u, output);
		ASSERT_FALSE(refused.has_value());
		EXPECT_EQ(refused.error().code, ErrorCode::DecompressionLimitExceeded);
		EXPECT_EQ(refused.error().observed, std::optional<uint64_t>(needed));
		EXPECT_EQ(refused.error().bound, std::optional<uint64_t>(63u));
	}
}

// A WIC failure keeps its step and HRESULT as numbers in the diagnostic ring, its line and the ETW event, where the
// message is never kept; a native JPEG 2000 failure after WIC's keeps WIC's step and HRESULT beside its own (D01 T02
// section 25).
TEST(PdfError, DecoderContextReachesRingAndEtw)
{
	constexpr int32_t kOutOfMemory = static_cast<int32_t>(0x8007000Eu);
	constexpr int32_t kBadImage = static_cast<int32_t>(0x88982F60u);
	const auto jpeg = make_minimal_jpeg_8x8_cmyk();
	PdfDict dct;
	dct.set("Filter", PdfValue(PdfName("DCTDecode")));
	const std::array<std::pair<detail::WicStage, DecoderStep>, 4> stages = {{
		{detail::WicStage::Factory, DecoderStep::WicFactory},
		{detail::WicStage::CreateDecoder, DecoderStep::WicCreateDecoder},
		{detail::WicStage::GetFrame, DecoderStep::WicGetFrame},
		{detail::WicStage::CopyPixels, DecoderStep::WicCopyPixels},
	}};
	force_enable_etw_provider_for_testing();
	clear_diagnostics();
	clear_captured_etw_events_for_testing();
	set_etw_capture_for_testing(true);
	for (const auto& [stage, step] : stages) {
		const detail::ScopedWicFailure fail(stage, kOutOfMemory);
		auto dec = decode_stream(jpeg, dct);
		ASSERT_FALSE(dec.has_value());
		EXPECT_EQ(dec.error().decoder_step, step);
		record_diagnostic(dec.error());
	}
	// The conversion step, reached on any machine by sending an RGB frame through the converter.
	{
		const std::vector<uint8_t> rgb_jpeg = make_wic_rgb_jpeg(8u, 8u);
		const detail::ScopedDctForceConverter convert;
		const detail::ScopedWicFailure fail(detail::WicStage::ConvertFormat, kOutOfMemory);
		auto dec = decode_stream(rgb_jpeg, dct);
		ASSERT_FALSE(dec.has_value());
		EXPECT_EQ(dec.error().decoder_step, DecoderStep::WicConvertFormat);
		record_diagnostic(dec.error());
	}
	const std::array<uint8_t, 12> rgb = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 150, 200};
	{
		const detail::ScopedWicFailure fail(detail::WicStage::CreateDecoder, kBadImage);
		auto img = decode_jpx_image(make_genuine_jp2_2x2_rgb(rgb, true, 5u, 1u)); // the native decoder refuses it too
		ASSERT_FALSE(img.has_value());
		record_diagnostic(img.error());
	}
	set_etw_capture_for_testing(false);

	const auto tail = diagnostics_tail(10);
	const auto captured = captured_etw_events_for_testing();
	ASSERT_EQ(tail.size(), stages.size() + 2u);
	ASSERT_EQ(captured.size(), stages.size() + 2u);
	EXPECT_EQ(tail[stages.size()].decoder_step, DecoderStep::WicConvertFormat);
	EXPECT_EQ(tail[stages.size()].platform_status, std::optional<uint32_t>(0x8007000Eu));
	EXPECT_EQ(captured[stages.size()].decoder_step_name, "WicConvertFormat");
	for (size_t i = 0; i < stages.size(); ++i) {
		EXPECT_EQ(tail[i].decoder_step, stages[i].second);
		EXPECT_EQ(tail[i].platform_status, std::optional<uint32_t>(0x8007000Eu));
		EXPECT_NE(tail[i].format().find("hresult=0x8007000E"), std::string::npos) << tail[i].format();
		EXPECT_EQ(captured[i].decoder_step_name, decoder_step_name(stages[i].second));
		EXPECT_EQ(captured[i].decoder_step, static_cast<uint16_t>(stages[i].second));
		EXPECT_TRUE(captured[i].has_platform_status);
		EXPECT_EQ(captured[i].platform_status, 0x8007000Eu);
		EXPECT_FALSE(captured[i].has_prior_status); // no earlier attempt
		EXPECT_EQ(captured[i].prior_step, static_cast<uint16_t>(DecoderStep::None));
		// The ring speaks of Windows running out of memory for an image, not of a configured limit or a document.
		EXPECT_EQ(tail[i].message, decoder_failure_message(ErrorCode::OutOfMemory));
	}
	const DiagnosticEntry& handed_over = tail.back();
	EXPECT_EQ(handed_over.decoder_step, DecoderStep::NativeJpx);
	EXPECT_EQ(handed_over.prior_step, DecoderStep::WicCreateDecoder);
	EXPECT_EQ(handed_over.prior_status, std::optional<uint32_t>(0x88982F60u));
	EXPECT_NE(handed_over.format().find("[after step=WicCreateDecoder hresult=0x88982F60]"), std::string::npos)
		<< handed_over.format();
	EXPECT_EQ(captured.back().prior_step_name, "WicCreateDecoder");
	EXPECT_EQ(captured.back().prior_status, 0x88982F60u);
	EXPECT_TRUE(captured.back().has_prior_status);
	EXPECT_EQ(captured.back().decoder_step, static_cast<uint16_t>(DecoderStep::NativeJpx));
	EXPECT_FALSE(captured.back().has_platform_status); // the native decoder reports no Windows status
	EXPECT_FALSE(handed_over.platform_status.has_value());
	clear_diagnostics();
	clear_captured_etw_events_for_testing();
}

// WIC failures are classified by their HRESULT at every step (D06 T05 §37): out of memory, a cancel, a missing
// capability, rejected data, or a failure of WIC itself, each with its own code, words that match it and the HRESULT in
// hex; only a missing capability or rejected data hands a JPX stream to the native decoder, and when that fails too
// its error still names WIC's cause.
TEST(PdfFilters, WicFailureClasses)
{
	constexpr int32_t kOutOfMemory = static_cast<int32_t>(0x8007000Eu);     // E_OUTOFMEMORY
	constexpr int32_t kAbort = static_cast<int32_t>(0x80004004u);           // E_ABORT
	constexpr int32_t kNoComponent = static_cast<int32_t>(0x88982F50u);     // WINCODEC_ERR_COMPONENTNOTFOUND
	constexpr int32_t kUnsupportedOp = static_cast<int32_t>(0x88982F81u);   // WINCODEC_ERR_UNSUPPORTEDOPERATION
	constexpr int32_t kNoPixelFormat = static_cast<int32_t>(0x88982F80u);   // WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT
	constexpr int32_t kBadImage = static_cast<int32_t>(0x88982F60u);        // WINCODEC_ERR_BADIMAGE
	constexpr int32_t kAccessDenied = static_cast<int32_t>(0x80070005u);    // E_ACCESSDENIED
	struct Case {
		int32_t hresult;
		ErrorCode code;
		std::string_view hex;
		std::string_view words;
	};
	const std::array<Case, 7> cases = {{
		{kOutOfMemory, ErrorCode::OutOfMemory, "0x8007000E", "out of memory"},
		{kAbort, ErrorCode::Cancelled, "0x80004004", "cancelled"},
		{kNoComponent, ErrorCode::UnsupportedFeature, "0x88982F50", "no Windows Imaging Component codec"},
		{kUnsupportedOp, ErrorCode::UnsupportedFeature, "0x88982F81", "no Windows Imaging Component codec"},
		{kNoPixelFormat, ErrorCode::UnsupportedFeature, "0x88982F80", "no Windows Imaging Component codec"},
		{kBadImage, ErrorCode::DamagedFormat, "0x88982F60", "rejected the image data"},
		{kAccessDenied, ErrorCode::InternalError, "0x80070005", "Windows Imaging Component failed"},
	}};
	const auto jpeg = make_minimal_jpeg_8x8_cmyk();
	PdfDict dct;
	dct.set("Filter", PdfValue(PdfName("DCTDecode")));
	for (const detail::WicStage stage :
		{detail::WicStage::Factory, detail::WicStage::CreateDecoder, detail::WicStage::GetFrame, detail::WicStage::CopyPixels}) {
		for (const Case& c : cases) {
			const detail::ScopedWicFailure fail(stage, c.hresult);
			auto dec = decode_stream(jpeg, dct);
			ASSERT_FALSE(dec.has_value()) << c.hex << " at stage " << static_cast<int>(stage);
			const std::string_view message = dec.error().message.view();
			EXPECT_EQ(dec.error().code, c.code) << message;
			EXPECT_NE(message.find(c.hex), std::string_view::npos) << message;
			EXPECT_NE(message.find(c.words), std::string_view::npos) << message;
			if (c.code != ErrorCode::DamagedFormat) {
				EXPECT_EQ(message.find("reject"), std::string_view::npos) << message; // no blame on the file
				EXPECT_EQ(message.find("corrupt"), std::string_view::npos) << message;
			}
		}
	}
	RECTO_ASSERT_OK(decode_stream(jpeg, dct)); // the scopes ended, so WIC decodes again
	{
		const std::vector<uint8_t> rgb_jpeg = make_wic_rgb_jpeg(8u, 8u);
		const detail::ScopedDctForceConverter convert;
		RECTO_ASSERT_OK(decode_stream(rgb_jpeg, dct)); // the converter path itself decodes
		for (const Case& c : cases) {
			const detail::ScopedWicFailure fail(detail::WicStage::ConvertFormat, c.hresult);
			auto dec = decode_stream(rgb_jpeg, dct);
			ASSERT_FALSE(dec.has_value()) << c.hex << " at the conversion step";
			EXPECT_EQ(dec.error().code, c.code) << dec.error().message.view();
			EXPECT_NE(dec.error().message.view().find(c.hex), std::string_view::npos) << dec.error().message.view();
		}
	}

	const std::array<uint8_t, 12> rgb = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 150, 200};
	const auto jp2 = make_genuine_jp2_2x2_rgb(rgb, true);
	for (const detail::WicStage stage : {detail::WicStage::Factory, detail::WicStage::CreateDecoder}) {
		for (const Case& c : cases) {
			const detail::ScopedWicFailure fail(stage, c.hresult);
			const uint64_t native_before = detail::native_jpx_attempts();
			auto img = decode_jpx_image(jp2);
			const bool hands_over = c.code == ErrorCode::UnsupportedFeature || c.code == ErrorCode::DamagedFormat;
			EXPECT_EQ(detail::native_jpx_attempts() - native_before, hands_over ? 1u : 0u) << c.hex;
			if (hands_over) {
				RECTO_ASSERT_OK(img); // the native decoder took over
				EXPECT_EQ(img->pixels, std::vector<uint8_t>(rgb.begin(), rgb.end()));
			} else {
				ASSERT_FALSE(img.has_value()) << c.hex;
				EXPECT_EQ(img.error().code, c.code) << c.hex;
				EXPECT_NE(img.error().message.view().find(c.hex), std::string_view::npos) << img.error().message.view();
			}
		}
	}

	// WIC rejects the data and the native decoder rejects the stream too: the native error stands, naming WIC's cause.
	{
		const auto bad_progression = make_genuine_jp2_2x2_rgb(rgb, true, 5u, 1u);
		const detail::ScopedWicFailure fail(detail::WicStage::CreateDecoder, kBadImage);
		auto img = decode_jpx_image(bad_progression);
		ASSERT_FALSE(img.has_value());
		EXPECT_EQ(img.error().code, ErrorCode::DamagedFormat);
		const std::string_view message = img.error().message.view();
		EXPECT_NE(message.find("progression order"), std::string_view::npos) << message;
		EXPECT_NE(message.find("0x88982F60"), std::string_view::npos) << message;
		EXPECT_NE(message.find("(WicCreateDecoder)"), std::string_view::npos) << message; // the step that stopped WIC
	}

	// With a JPEG 2000 codec registered, the later WIC steps (frame, conversion, pixel copy) classify and hand over the
	// same way; without one, WIC stops at the decoder, which the cases above cover.
	bool codec_registered = false;
	{
		const detail::ScopedJpxPath wic_only(detail::JpxPath::WicOnly);
		codec_registered = decode_jpx_image(jp2).has_value();
	}
	if (codec_registered) {
		for (const detail::WicStage stage :
			{detail::WicStage::GetFrame, detail::WicStage::ConvertFormat, detail::WicStage::CopyPixels}) {
			for (const Case& c : cases) {
				const detail::ScopedWicFailure fail(stage, c.hresult);
				const uint64_t native_before = detail::native_jpx_attempts();
				auto img = decode_jpx_image(jp2);
				const bool hands_over = c.code == ErrorCode::UnsupportedFeature || c.code == ErrorCode::DamagedFormat;
				EXPECT_EQ(detail::native_jpx_attempts() - native_before, hands_over ? 1u : 0u) << c.hex;
				if (!hands_over) {
					ASSERT_FALSE(img.has_value()) << c.hex;
					EXPECT_EQ(img.error().code, c.code) << c.hex;
				}
			}
		}
	}
}


// Native Flate compressor (D01 T02 section 34). Every output is checked by `detail::inflate_zlib_strict`, which takes
// the exact RFC 1950 framing (header, final block, Adler-32 trailer, nothing after), not `decode_flate`'s recovery.
namespace {

std::vector<uint8_t> flate_fixture(std::string_view name)
{
	std::ifstream in(recto::test::corpus_path(std::string(name)), std::ios::binary);
	EXPECT_TRUE(in.good()) << name;
	return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Checks `compressed` is a strict zlib stream of `input` and returns its header pair.
void expect_strict(std::span<const uint8_t> compressed, std::span<const uint8_t> input, std::string_view what)
{
	ASSERT_GE(compressed.size(), 6u) << what;
	EXPECT_EQ(static_cast<unsigned>(compressed[0]), 0x78u) << what;
	EXPECT_EQ((compressed[0] * 256u + compressed[1]) % 31u, 0u) << what << ": FCHECK";
	EXPECT_EQ(compressed[1] & 0x20u, 0u) << what << ": no preset dictionary";
	auto inflated = detail::inflate_zlib_strict(compressed);
	ASSERT_TRUE(inflated.has_value()) << what << ": " << inflated.error().message.view();
	EXPECT_TRUE(std::ranges::equal(*inflated, input)) << what;
}

std::vector<uint8_t> repetitive(size_t n)
{
	std::vector<uint8_t> out(n);
	for (size_t i = 0; i < n; ++i) {
		out[i] = static_cast<uint8_t>("abcabcabd"[i % 9u]);
	}
	return out;
}

std::vector<uint8_t> pseudo_random(size_t n, uint32_t seed)
{
	std::vector<uint8_t> out(n);
	uint32_t x = seed;
	for (size_t i = 0; i < n; ++i) {
		x ^= x << 13u;
		x ^= x >> 17u;
		x ^= x << 5u;
		out[i] = static_cast<uint8_t>(x);
	}
	return out;
}

constexpr std::array<FlateLevel, 3> kLevels = {FlateLevel::Fast, FlateLevel::Default, FlateLevel::Best};

} // namespace

TEST(PdfFilters, FlateCompressStrict)
{
	const std::vector<uint8_t> text = flate_fixture("flate/content-stream.txt");
	const std::vector<std::pair<std::string_view, std::vector<uint8_t>>> inputs = {
		{"empty", {}},
		{"one byte", {0x42u}},
		{"repetitive", repetitive(100'000u)},
		{"random", pseudo_random(100'000u, 7u)},
		{"content stream", text},
		{"skewed", [] {
			 // Symbol i appears Fibonacci(i) times, shuffled: a Huffman tree 25 deep, so the 15-bit limit must act.
			 std::vector<uint8_t> out;
			 uint32_t f0 = 1;
			 uint32_t f1 = 1;
			 for (uint8_t s = 0; s < 25u; ++s) {
				 out.insert(out.end(), f0, s);
				 const uint32_t next = f0 + f1;
				 f0 = f1;
				 f1 = next;
			 }
			 uint32_t x = 99u;
			 for (size_t i = out.size(); i > 1u; --i) {
				 x ^= x << 13u;
				 x ^= x >> 17u;
				 x ^= x << 5u;
				 std::swap(out[i - 1u], out[x % i]);
			 }
			 return out;
		 }()},
	};
	for (const auto& [what, input] : inputs) {
		for (const FlateLevel level : kLevels) {
			auto compressed = flate_compress(input, level);
			ASSERT_TRUE(compressed.has_value()) << what;
			expect_strict(*compressed, input, what);
			// FLEVEL says which level wrote it (RFC 1950 2.2).
			EXPECT_EQ(static_cast<unsigned>((*compressed)[1]) >> 6u, static_cast<unsigned>(level) + 1u) << what;
		}
	}
	// Every single byte at every level: a one-byte stream is a fixed block, so this covers each fixed literal code,
	// the 9-bit ones for 0x90 to 0xFF among them (RFC 1951 3.2.6 builds them over 288 symbols).
	for (const FlateLevel level : kLevels) {
		for (unsigned v = 0; v < 256u; ++v) {
			const std::array<uint8_t, 1> one = {static_cast<uint8_t>(v)};
			FlateCompressStats stats;
			auto compressed = flate_compress(one, level, &stats);
			ASSERT_TRUE(compressed.has_value()) << v;
			ASSERT_EQ(stats.blocks.size(), 1u);
			EXPECT_EQ(stats.blocks[0].type, FlateBlockType::Fixed) << v;
			expect_strict(*compressed, one, "single byte");
		}
	}
	// A short run of high bytes with matches in it, also fixed: 9-bit literals beside length and distance codes.
	std::vector<uint8_t> high;
	for (int r = 0; r < 3; ++r) {
		for (unsigned v = 0xF0u; v <= 0xFFu; ++v) {
			high.push_back(static_cast<uint8_t>(v));
		}
	}
	FlateCompressStats high_stats;
	auto high_compressed = flate_compress(high, FlateLevel::Default, &high_stats);
	ASSERT_TRUE(high_compressed.has_value());
	ASSERT_EQ(high_stats.blocks.size(), 1u);
	EXPECT_EQ(high_stats.blocks[0].type, FlateBlockType::Fixed);
	expect_strict(*high_compressed, high, "high bytes");

	// The strict inflater refuses what `decode_flate` recovers: a missing trailer, a wrong one, and bytes after it.
	auto good = flate_compress(text);
	ASSERT_TRUE(good.has_value());
	std::vector<uint8_t> no_trailer(good->begin(), good->end() - 4);
	std::vector<uint8_t> wrong_trailer = *good;
	wrong_trailer.back() ^= 1u;
	std::vector<uint8_t> trailing = *good;
	trailing.push_back(0u);
	for (const auto* bad : {&no_trailer, &wrong_trailer, &trailing}) {
		EXPECT_FALSE(detail::inflate_zlib_strict(*bad).has_value());
	}
	EXPECT_TRUE(decode_flate(no_trailer).has_value()); // the lenient reader still recovers it
}

TEST(PdfFilters, FlateCompressBlocks)
{
	const std::vector<uint8_t> text = flate_fixture("flate/content-stream.txt");
	// Text (dynamic blocks), random bytes (stored), and a short input (fixed).
	std::vector<uint8_t> mixed(text.begin(), text.begin() + 200'000);
	const std::vector<uint8_t> noise = pseudo_random(150'000u, 11u); // several 65,535-byte stored blocks
	mixed.insert(mixed.end(), noise.begin(), noise.end());
	mixed.insert(mixed.end(), text.begin(), text.begin() + 50'000); // matches reaching back across blocks and the window
	const std::vector<uint8_t> short_text(text.begin(), text.begin() + 60);
	std::array<bool, 3> seen{};
	for (const std::vector<uint8_t>* input : std::array<const std::vector<uint8_t>*, 2>{&mixed, &short_text}) {
		FlateCompressStats stats;
		auto compressed = flate_compress(*input, FlateLevel::Default, &stats);
		ASSERT_TRUE(compressed.has_value());
		expect_strict(*compressed, *input, "mixed");
		ASSERT_FALSE(stats.blocks.empty());
		size_t covered = 0;
		uint64_t chosen_total = 0;
		for (const FlateBlockStats& b : stats.blocks) {
			const uint64_t chosen = b.type == FlateBlockType::Stored ? b.stored_bits
				: b.type == FlateBlockType::Fixed                    ? b.fixed_bits
																	 : b.dynamic_bits;
			EXPECT_LE(chosen, b.stored_bits);
			EXPECT_LE(chosen, b.fixed_bits);
			EXPECT_LE(chosen, b.dynamic_bits);
			seen[static_cast<size_t>(b.type)] = true;
			covered += b.input_bytes;
			chosen_total += chosen;
		}
		EXPECT_EQ(covered, input->size());
		// The costs are exact, not estimates: header and trailer (48 bits) and the chosen blocks are the stream, short
		// of the last byte's padding.
		const uint64_t written = 8u * compressed->size();
		EXPECT_LE(chosen_total + 48u, written);
		EXPECT_LT(written - (chosen_total + 48u), 8u);
		if (input == &mixed) {
			EXPECT_GE(stats.stored_runs, 3u); // 150,000 random bytes need three stored blocks
		}
	}
	EXPECT_TRUE(seen[0] && seen[1] && seen[2]);

	// A match across the 32 KiB window boundary and back into an earlier block: 40,000 random bytes repeated.
	std::vector<uint8_t> echo = pseudo_random(20'000u, 3u);
	echo.insert(echo.end(), echo.begin(), echo.end());
	FlateCompressStats echo_stats;
	auto echoed = flate_compress(echo, FlateLevel::Default, &echo_stats);
	ASSERT_TRUE(echoed.has_value());
	expect_strict(*echoed, echo, "echo");
	EXPECT_LT(echoed->size(), 21'000u); // the second copy is matches, not bytes
}

TEST(PdfFilters, FlateCompressLevels)
{
	const std::vector<uint8_t> text = flate_fixture("flate/content-stream.txt");
	constexpr std::array<uint64_t, 3> kChainBudget = {8u, 64u, 1'024u};
	std::array<size_t, 3> sizes{};
	for (const FlateLevel level : kLevels) {
		FlateCompressStats stats;
		auto compressed = flate_compress(text, level, &stats);
		ASSERT_TRUE(compressed.has_value());
		expect_strict(*compressed, text, "content stream");
		const size_t i = static_cast<size_t>(level);
		sizes[i] = compressed->size();
		EXPECT_LE(stats.chain_steps, kChainBudget[i] * text.size()) << i;
		EXPECT_LE(stats.max_chain_steps, kChainBudget[i]) << i; // per position, not only on average
		EXPECT_GE(stats.max_chain_steps, kChainBudget[i] / 4u) << i; // and the search does reach its budget
		EXPECT_GT(stats.chain_steps, 0u) << i;
	}
	EXPECT_LE(sizes[2], sizes[1]);
	EXPECT_LE(sizes[1], sizes[0]);
	EXPECT_LT(sizes[1], sizes[0]); // the levels differ in what they find, not only in name

	// Size ceilings on every compressor input: `Default` at the sizes D01 T02 section 37 measured when it was tuned
	// (smaller than section 34 on all but the hostile-budgets font, 11 bytes larger; section 39 owns that one), and
	// `Best` at the sizes section 34 stamped with at 5eed8f8, so a faster search cannot buy speed with size.
	struct Ceiling {
		std::string_view path;
		size_t default_bytes;
		size_t best_bytes;
	};
	constexpr Ceiling kCeilings[] = {
		{"flate/collisions.bin", 62'161u, 60'988u},
		{"flate/content-stream.txt", 360'736u, 357'043u},
		{"flate/image-rows.bin", 48'758u, 48'475u},
		{"flate/random.bin", 65'552u, 65'552u},
		{"fonts/opentype-cff.otf", 417u, 421u},
		{"fonts/truetype-composites.ttf", 592u, 598u},
		{"fonts/truetype-full-long-loca.ttf", 509u, 518u},
		{"fonts/truetype-full-short-loca.ttf", 507u, 516u},
		{"fonts/truetype-hostile-budgets.ttf", 1'339u, 1'096u},
		{"fonts/truetype-subset-short-loca.ttf", 345u, 349u},
	};
	for (const Ceiling& c : kCeilings) {
		const std::vector<uint8_t> data = flate_fixture(c.path);
		for (const auto& [level, ceiling] : {std::pair{FlateLevel::Default, c.default_bytes}, std::pair{FlateLevel::Best, c.best_bytes}}) {
			auto compressed = flate_compress(data, level);
			ASSERT_TRUE(compressed.has_value()) << c.path;
			expect_strict(*compressed, data, c.path);
			EXPECT_LE(compressed->size(), ceiling) << c.path << (level == FlateLevel::Best ? " Best" : " Default");
		}
	}
}

TEST(PdfFilters, FlateCompressBounds)
{
	const std::vector<uint8_t> noise = flate_fixture("flate/random.bin");
	for (const FlateLevel level : kLevels) {
		auto compressed = flate_compress(noise, level);
		ASSERT_TRUE(compressed.has_value());
		const size_t blocks = std::max<size_t>(1u, (noise.size() + 65'534u) / 65'535u);
		EXPECT_LE(compressed->size(), noise.size() + 5u * blocks + 6u);
	}
	const std::vector<uint8_t> text = flate_fixture("flate/content-stream.txt");
	for (const std::vector<uint8_t>* input : {&noise, &text}) {
		const std::vector<uint8_t> zeros(300'000u, 0u);
		for (const std::vector<uint8_t>* in : {input, &zeros}) {
			FlateCompressStats stats;
			ASSERT_TRUE(flate_compress(*in, FlateLevel::Best, &stats).has_value());
			EXPECT_GT(stats.working_bytes, 0u);
			EXPECT_LE(stats.working_bytes, 256u * 1024u);
		}
	}
	// The bound holds however long the input, statistics on: 16 MiB of incompressible bytes, about 2,000 blocks.
	{
		const std::vector<uint8_t> large = pseudo_random(16u * 1024u * 1024u, 21u);
		FlateCompressStats stats;
		auto compressed = flate_compress(large, FlateLevel::Default, &stats);
		ASSERT_TRUE(compressed.has_value());
		EXPECT_GE(stats.blocks.size(), 2'000u);
		EXPECT_LE(stats.working_bytes, 256u * 1024u);
		EXPECT_LE(compressed->size(), large.size() + 5u * ((large.size() + 65'534u) / 65'535u) + 6u);
	}
	// A level that keeps no 3-byte table allocates none: Default (without it) holds at least its 64 KiB less than Best.
	{
		FlateCompressStats default_stats;
		FlateCompressStats best_stats;
		ASSERT_TRUE(flate_compress(text, FlateLevel::Default, &default_stats).has_value());
		ASSERT_TRUE(flate_compress(text, FlateLevel::Best, &best_stats).has_value());
		EXPECT_LE(default_stats.working_bytes + 64u * 1024u, best_stats.working_bytes);
	}
	// Input larger than a stream may be is refused before any work.
	const std::span<const uint8_t> oversized(noise.data(), kMaxDecodedStreamBytes + 1u); // never read
	auto refused = flate_compress(oversized);
	ASSERT_FALSE(refused.has_value());
	EXPECT_EQ(refused.error().code, ErrorCode::ResourceLimit);
	EXPECT_EQ(refused.error().refusal_reason, RefusalReason::WorkingBytes);
	{
		detail::ScopedFlateCompressAllocFailure fail;
		auto starved = flate_compress(noise);
		ASSERT_FALSE(starved.has_value());
		EXPECT_EQ(starved.error().code, ErrorCode::OutOfMemory);
	}
	EXPECT_TRUE(flate_compress(noise).has_value());
}

TEST(PdfFilters, FlateCompressRatio)
{
	const std::vector<uint8_t> listing = flate_fixture("flate/reference-sizes.json");
	const std::string json(listing.begin(), listing.end());
	// The listing is written by `scripts/build-corpus.py` with sorted keys: per file "bytes", "path", "sha256", "zlib6".
	const auto field = [&](size_t from, std::string_view key) -> std::pair<std::string, size_t> {
		const size_t k = json.find("\"" + std::string(key) + "\": ", from);
		EXPECT_NE(k, std::string::npos) << key;
		size_t v = k + key.size() + 4u;
		const bool quoted = json[v] == '"';
		v += quoted ? 1u : 0u;
		const size_t end = json.find_first_of(quoted ? "\"" : ",\n}", v);
		return {json.substr(v, end - v), end};
	};
	size_t at = json.find("\"files\"");
	ASSERT_NE(at, std::string::npos);
	size_t checked = 0;
	while ((at = json.find("\"bytes\": ", at)) != std::string::npos) {
		const auto [bytes, a] = field(at, "bytes");
		const auto [path, b] = field(a, "path");
		const auto [sha, c] = field(b, "sha256");
		const auto [zlib6, d] = field(c, "zlib6");
		at = d;
		const std::vector<uint8_t> data = flate_fixture(path);
		ASSERT_EQ(data.size(), std::stoull(bytes)) << path << " is missing or changed";
		ASSERT_EQ(recto::test::sha256_hex(data), sha) << path << " changed since reference-sizes.json was written";
		auto compressed = flate_compress(data);
		ASSERT_TRUE(compressed.has_value()) << path;
		expect_strict(*compressed, data, path); // every size counted is of a stream that reads back
		const double ratio = static_cast<double>(compressed->size()) / static_cast<double>(std::stoull(zlib6));
		EXPECT_LE(ratio, 1.05) << path << ": " << compressed->size() << " bytes against zlib's " << zlib6;
		RecordProperty(std::string("ratio:") + path, std::to_string(ratio));
		std::printf("flate_compress Default: %s %zu -> %zu bytes, %.4f of zlib level 6 (%s)\n", path.c_str(), data.size(),
			compressed->size(), ratio, zlib6.c_str());
		++checked;
	}
	EXPECT_GE(checked, 8u); // the two samples and the six font fixtures
}

TEST(PdfFilters, FlateCompressSpeed)
{
#if defined(__SANITIZE_ADDRESS__) || defined(_DEBUG)
	GTEST_SKIP() << "throughput is measured in Release without ASan";
#else
	// Shared CI runners are not a measurement environment (their throughput varies with the host they land on): there
	// the figure is reported, not held to, and the gate is the Windows host the checkpoint names. Per-machine
	// throughput baselines belong to D06 T01 section 7.
	char ci[8]{};
	const bool on_ci = GetEnvironmentVariableA("GITHUB_ACTIONS", ci, sizeof(ci)) > 0u;
	// The floor is held on the content sample at `Default`; every level on every sample is reported as the median and
	// the slowest of seven runs, so a regression on images or long chains shows in the log.
	const auto measure = [](const std::vector<uint8_t>& data, FlateLevel level) {
		std::array<double, 7> seconds{};
		size_t bytes = 0;
		for (double& s : seconds) {
			const auto start = std::chrono::steady_clock::now();
			auto out = flate_compress(data, level);
			s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			EXPECT_TRUE(out.has_value());
			bytes = out.has_value() ? out->size() : 0u;
		}
		std::sort(seconds.begin(), seconds.end());
		const double mb = static_cast<double>(data.size()) / 1e6;
		return std::tuple<double, double, size_t>{mb / seconds[3], mb / seconds.back(), bytes};
	};
	double mb_per_s = 0.0;
	for (const std::string_view name : {"flate/content-stream.txt", "flate/image-rows.bin", "flate/collisions.bin"}) {
		const std::vector<uint8_t> data = flate_fixture(name);
		for (const FlateLevel level : kLevels) {
			const auto [median, slowest, bytes] = measure(data, level);
			const char* level_name = level == FlateLevel::Fast ? "Fast" : level == FlateLevel::Default ? "Default" : "Best";
			// One line per level and sample, which scripts/flate-bench.py reads: level, sample, median, slowest, and the
			// input and output sizes (the script refuses a result on other input than it timed zlib-ng on).
			std::printf("flate_compress %-7s %-26s median %6.1f MB/s, slowest %6.1f MB/s, %zu -> %zu bytes\n", level_name,
				std::string(name).c_str(), median, slowest, data.size(), bytes);
			RecordProperty(std::string("mb_per_s:") + level_name + ":" + std::string(name), std::to_string(median));
			if (name == "flate/content-stream.txt" && level == FlateLevel::Default) {
				mb_per_s = median;
			}
		}
	}
	if (on_ci) {
		GTEST_SKIP() << "measured " << mb_per_s << " MB/s on a shared CI runner, not held to the 20 MB/s floor";
	}
	EXPECT_GE(mb_per_s, 20.0);
#endif
}

// An image stream's data through the chain (D01 T02 section 44): /Decode is left to the caller, and the last image filter
// reports its image, not a flat buffer.
TEST(PdfFilters, ImageStream)
{
	const auto corpus = [](std::string_view name) {
		std::ifstream in(recto::test::corpus_path(std::string("images/") + std::string(name)), std::ios::binary);
		EXPECT_TRUE(in.good()) << name;
		return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	};
	const auto with_filter = [](PdfValue filter, std::vector<uint8_t> data, std::optional<PdfValue> decode = std::nullopt) {
		PdfStream stream;
		stream.dict.set(PdfName::from_decoded("Filter"), std::move(filter));
		if (decode.has_value()) {
			stream.dict.set(PdfName::from_decoded("Decode"), std::move(*decode));
		}
		stream.raw_length = data.size();
		stream.raw_bytes = std::move(data);
		return stream;
	};
	const PdfValue flate(PdfName::from_decoded("FlateDecode"));
	const PdfValue hex(PdfName::from_decoded("ASCIIHexDecode"));
	const PdfValue dct(PdfName::from_decoded("DCTDecode"));
	// A raw chain's packed samples.
	{
		auto packed = flate_compress(std::vector<uint8_t>{1u, 2u, 3u});
		ASSERT_TRUE(packed.has_value());
		const auto data = decode_image_stream(with_filter(flate, *packed));
		RECTO_ASSERT_OK(data);
		EXPECT_FALSE(data->image.has_value());
		EXPECT_EQ(data->samples, (std::vector<uint8_t>{1u, 2u, 3u}));
	}
	// A DCT image at the end of a chain: its first cell is 200, 90, 40 as stored.
	const std::vector<uint8_t> rgb = corpus("dct-3c-adobe-rgb.jpg");
	{
		std::string text;
		char digits[3]{};
		for (const uint8_t b : rgb) {
			std::snprintf(digits, sizeof(digits), "%02X", b);
			text += digits;
		}
		text += ">";
		const auto data = decode_image_stream(with_filter(PdfValue(PdfArray{hex, dct}), std::vector<uint8_t>(text.begin(), text.end())));
		RECTO_ASSERT_OK(data);
		ASSERT_TRUE(data->image.has_value());
		EXPECT_EQ(data->image->components, 3u);
		EXPECT_EQ(data->image->width, 16u);
		EXPECT_EQ(data->samples.size(), 0u);
		EXPECT_EQ(data->image->pixels[0], 200u);
		EXPECT_EQ(data->image->pixels[1], 90u);
		EXPECT_EQ(data->image->pixels[2], 40u);
	}
	// /Decode is not applied here: the same samples with it and without, while the stream path applies it.
	{
		const PdfValue invert(PdfArray{PdfValue(int64_t{1}), PdfValue(int64_t{0}), PdfValue(int64_t{1}), PdfValue(int64_t{0}), PdfValue(int64_t{1}), PdfValue(int64_t{0})});
		const auto plain = decode_image_stream(with_filter(dct, rgb));
		const auto decoded = decode_image_stream(with_filter(dct, rgb, invert));
		RECTO_ASSERT_OK(plain);
		RECTO_ASSERT_OK(decoded);
		EXPECT_EQ(plain->image->pixels, decoded->image->pixels);
		const auto stream_path = decode_stream(with_filter(dct, rgb, invert));
		RECTO_ASSERT_OK(stream_path);
		EXPECT_EQ((*stream_path)[0], 255u - 200u);
	}
	// A CMYK DCT image gives its four components, where the stream path gives RGBA.
	{
		const auto data = decode_image_stream(with_filter(dct, corpus("dct-4c-no-marker.jpg")));
		RECTO_ASSERT_OK(data);
		ASSERT_TRUE(data->image.has_value());
		EXPECT_EQ(data->image->components, 4u);
		EXPECT_EQ(data->image->pixels.size(), size_t{data->image->width} * data->image->height * 4u);
		EXPECT_EQ(data->image->pixels[0], 20u);
		EXPECT_EQ(data->image->pixels[1], 200u);
		EXPECT_EQ(data->image->pixels[2], 120u);
		EXPECT_EQ(data->image->pixels[3], 60u);
	}
	// The limit holds across the chain's stages, not each alone: a hex stage after an inflate stage spends what the first
	// produced, where the stream path gives each stage the whole limit.
	{
		std::vector<uint8_t> hex_text(size_t{1} << 16u, '4');
		hex_text.push_back('>');
		auto packed = flate_compress(hex_text);
		ASSERT_TRUE(packed.has_value());
		const auto stream = with_filter(PdfValue(PdfArray{flate, hex}), *packed);
		const size_t one_stage = hex_text.size() + 1024u; // room for the inflate alone, not for the hex stage too
		RECTO_EXPECT_ERR(decode_image_stream(stream, one_stage), ErrorCode::DecompressionLimitExceeded);
		RECTO_ASSERT_OK(decode_stream(stream, one_stage));
		RECTO_ASSERT_OK(decode_image_stream(stream, hex_text.size() + hex_text.size() / 2u + 1024u));
	}
	// A JPX image with its alpha.
	{
		std::array<J2kTestComponent, 4> four{};
		for (uint32_t c = 0; c < 4u; ++c) {
			four[c] = J2kTestComponent{{static_cast<uint16_t>(40u * c), static_cast<uint16_t>(40u * c + 10u)}, 2u, 1u, 8u, 1u, 1u};
		}
		const std::vector<uint8_t> enum_srgb = {1u, 0u, 0u, 0u, 0u, 0u, 16u};
		const std::vector<uint8_t> cdef = {0u, 4u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 0u, 2u, 0u, 2u, 0u, 0u, 0u, 3u, 0u, 3u, 0u, 1u, 0u, 0u};
		const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> boxes = {{{"colr", enum_srgb}, {"cdef", cdef}}};
		const auto jp2 = make_jp2(make_j2k_codestream(four, 2u, 1u), 2u, 1u, 4u, boxes);
		const auto data = decode_image_stream(with_filter(PdfValue(PdfName::from_decoded("JPXDecode")), jp2));
		RECTO_ASSERT_OK(data);
		ASSERT_TRUE(data->image.has_value());
		EXPECT_EQ(data->image->components, 3u);
		EXPECT_EQ(data->image->rgba_pixels[3], 120u);
	}
}

// /SMaskInData (D01 T02 section 44): this file holds the JP2 builders.
TEST(PdfInterpreter, ImageJpxAlpha)
{
	std::array<J2kTestComponent, 4> four{};
	for (uint32_t c = 0; c < 4u; ++c) {
		four[c] = J2kTestComponent{{static_cast<uint16_t>(40u * c), static_cast<uint16_t>(40u * c + 10u)}, 2u, 1u, 8u, 1u, 1u};
	}
	const std::vector<uint8_t> enum_srgb = {1u, 0u, 0u, 0u, 0u, 0u, 16u};
	const std::vector<uint8_t> cdef = {0u, 4u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 0u, 2u, 0u, 2u, 0u, 0u, 0u, 3u, 0u, 3u, 0u, 1u, 0u, 0u};
	const std::array<std::pair<std::string_view, std::vector<uint8_t>>, 2> boxes = {{{"colr", enum_srgb}, {"cdef", cdef}}};
	const auto jp2 = make_jp2(make_j2k_codestream(four, 2u, 1u), 2u, 1u, 4u, boxes);
	size_t images_drawn = 0;
	const auto draw_command = [&](std::string_view entry, const std::vector<uint8_t>& image, const std::vector<uint8_t>& second, std::string_view content = "/X Do") -> std::optional<DrawImageCommand> {
		std::string pdf = "%PDF-1.7\n";
		std::vector<size_t> offsets;
		const auto object = [&](const std::string& body) {
			offsets.push_back(pdf.size());
			pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n";
		};
		object("<< /Type /Catalog /Pages 2 0 R >>");
		object("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
		object("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R /Resources << /XObject << /X 5 0 R /S 7 0 R >> >> >>");
		object("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + std::string(content) + "\nendstream");
		object("<< /Type /XObject /Subtype /Image /Width 2 /Height 1 /Filter /JPXDecode " + std::string(entry) + " /Length " +
			std::to_string(image.size()) + " >>\nstream\n" + std::string(image.begin(), image.end()) + "\nendstream");
		object("<< /Type /XObject /Subtype /Image /Width 2 /Height 1 /Filter /JPXDecode /Decode [1 0] /Length " +
			std::to_string(second.size()) + " >>\nstream\n" + std::string(second.begin(), second.end()) + "\nendstream");
		object("<< /Type /XObject /Subtype /Image /Width 100 /Height 100 /ImageMask true /Length 1300 >>\nstream\n" + std::string(1300u, '\0') + "\nendstream");
		const size_t xref = pdf.size();
		pdf += "xref\n0 " + std::to_string(offsets.size() + 1u) + "\n0000000000 65535 f \n";
		for (const size_t off : offsets) {
			char line[32]{};
			std::snprintf(line, sizeof(line), "%010llu 00000 n \n", static_cast<unsigned long long>(off));
			pdf += line;
		}
		pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1u) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
		const std::vector<uint8_t> bytes(pdf.begin(), pdf.end());
		auto doc = Document::open_memory(bytes);
		EXPECT_TRUE(doc.has_value());
		auto list = interpret_page(**doc, 0u);
		EXPECT_TRUE(list.has_value());
		std::optional<DrawImageCommand> first;
		images_drawn = 0;
		for (const DisplayCommand& command : (*list)->commands()) {
			if (const auto* drawn = command.as<DrawImageCommand>()) {
				++images_drawn;
				if (!first.has_value()) {
					first = *drawn;
				}
			}
		}
		EXPECT_TRUE(first.has_value()) << "no image drawn";
		return first;
	};
	const std::array<J2kTestComponent, 1> gray_cells = {J2kTestComponent{{0u, 255u}, 2u, 1u, 8u, 1u, 1u}};
	const std::vector<uint8_t> gray_jpx = make_j2k_codestream(gray_cells, 2u, 1u);
	const auto draw = [&](std::string_view entry) -> std::shared_ptr<const DecodedBitmap> {
		const auto command = draw_command(entry, jp2, gray_jpx);
		return command.has_value() ? command->bitmap : nullptr;
	};
	// Its alpha counts against the page's bitmap budget: a stencil leaves room for the alpha and the samples, not for
	// the alpha and a bitmap. (40,000 bytes for the stencil, 2 of alpha, 6 of samples, which give way to 8 of bitmap.)
	{
		const detail::ScopedPageImageBudgetForTesting budget(40'008u);
		clear_diagnostics();
		ASSERT_TRUE(draw_command("/SMaskInData 1", jp2, gray_jpx, "/S Do /X Do").has_value());
		EXPECT_EQ(images_drawn, 1u) << "a JPX image's alpha was not charged";
	}
	// An inline image cannot use JPXDecode (8.9.7): framed, not drawn, recorded, and the stream goes on.
	{
		clear_diagnostics();
		const std::string content = "/S Do BI /W 2 /H 1 /BPC 8 /CS /G /F /JPXDecode ID " + std::string(gray_jpx.begin(), gray_jpx.end()) + " EI /S Do";
		ASSERT_TRUE(draw_command("", jp2, gray_jpx, content).has_value());
		EXPECT_EQ(images_drawn, 2u) << "the inline JPX image drew, or the operators after its EI did not run";
		const auto tail = diagnostics_tail(32u);
		EXPECT_TRUE(std::any_of(tail.begin(), tail.end(), [](const DiagnosticEntry& e) { return e.code == ErrorCode::DamagedFormat; }));
	}
	// A JPX /SMask ignores /Decode, as every JPX image does unless it is an image mask (Table 89).
	{
		const auto command = draw_command("/SMask 6 0 R", jp2, gray_jpx);
		ASSERT_TRUE(command.has_value());
		ASSERT_NE(command->soft_mask, nullptr);
		EXPECT_EQ(command->soft_mask->pixels[3], 0u) << "a JPX /SMask took its /Decode";
		EXPECT_EQ(command->soft_mask->pixels[7], 255u);
	}
	// An Indexed JPX image of two-bit samples draws its palette entries, though the decoder scaled them to eight bits.
	{
		const std::array<J2kTestComponent, 1> two_bit = {J2kTestComponent{{1u, 2u}, 2u, 1u, 2u, 1u, 1u}};
		const auto command = draw_command("/ColorSpace [/Indexed /DeviceRGB 3 <000000FF000000FF000000FF>]", make_j2k_codestream(two_bit, 2u, 1u), gray_jpx);
		ASSERT_TRUE(command.has_value());
		const auto& pixels = command->bitmap->pixels; // BGRA
		EXPECT_EQ(pixels[2], 255u) << "the first sample is not palette entry 1, red";
		EXPECT_EQ(pixels[0], 0u);
		EXPECT_EQ(pixels[5], 255u) << "the second sample is not palette entry 2, green";
		EXPECT_EQ(pixels[4], 0u);
	}
	const auto alpha = [](const std::shared_ptr<const DecodedBitmap>& bitmap, uint32_t x) { return bitmap != nullptr ? bitmap->pixels[x * 4u + 3u] : uint8_t{0}; };
	for (const char* entry : {"/SMaskInData 1", "/SMaskInData 2"}) {
		SCOPED_TRACE(entry);
		const auto bitmap = draw(entry);
		EXPECT_EQ(alpha(bitmap, 0u), 120u);
		EXPECT_EQ(alpha(bitmap, 1u), 130u);
	}
	for (const char* entry : {"/SMaskInData 0", ""}) {
		SCOPED_TRACE(entry);
		const auto bitmap = draw(entry);
		EXPECT_EQ(alpha(bitmap, 0u), 255u);
	}
}

// A cancel during each stage of each image decoder, the same bytes then decoding whole (D01 T02 section 7).
TEST(PdfFilters, CancelDuringDecode)
{
	using detail::CancelSite;
	using detail::ScopedCancelScope;
	// One wavelet level, tier-2 packets and tier-1 code-blocks, each of which the decoder polls.
	const std::array<uint8_t, 12> rgb{10u, 20u, 30u, 40u, 50u, 60u, 70u, 80u, 90u, 100u, 110u, 120u};
	const std::vector<uint8_t> jpx = make_genuine_jp2_2x2_rgb(std::span<const uint8_t, 12>(rgb));
	const auto jpx_whole = decode_jpx_image(jpx);
	ASSERT_TRUE(jpx_whole.has_value());
	for (const CancelSite site : {CancelSite::JpxPacket, CancelSite::JpxCodeBlock, CancelSite::JpxWavelet}) {
		(void)recto::test::expect_cancelled_at(site, 1u, [&](const CancelToken& token) {
			const ScopedCancelScope scope(token);
			return decode_jpx_image(jpx);
		});
		const auto again = decode_jpx_image(jpx);
		ASSERT_TRUE(again.has_value());
		EXPECT_EQ(again->pixels, jpx_whole->pixels) << "nothing was cached by the cancelled decode";
	}
	// Inside the transform at every point the last component's last level polls: `Cancelled`, never partial pixels as a
	// success. Counted first, so the last poll of the whole decode is among them.
	struct Counter {
		uint32_t wavelet{0u};
	} counter;
	{
		const detail::ScopedCancelPollHookForTesting counting(
			[](CancelSite site, void* context) noexcept {
				if (site == CancelSite::JpxWavelet) {
					++static_cast<Counter*>(context)->wavelet;
				}
			},
			&counter);
		ASSERT_TRUE(decode_jpx_image(jpx).has_value());
	}
	ASSERT_GE(counter.wavelet, 6u) << "each level polls before it and in each pass";
	for (uint32_t nth = 1u; nth <= counter.wavelet; ++nth) {
		SCOPED_TRACE(nth);
		(void)recto::test::expect_cancelled_at(CancelSite::JpxWavelet, nth, [&](const CancelToken& token) {
			const ScopedCancelScope scope(token);
			return decode_jpx_image(jpx);
		});
	}
	const auto jpeg = recto::test::read_file_bytes(recto::test::corpus_path("images/dct-3c-jfif.jpg"));
	const auto jpeg_whole = decode_dct_image(jpeg);
	ASSERT_TRUE(jpeg_whole.has_value());
	(void)recto::test::expect_cancelled_at(CancelSite::DctStrip, 1u, [&](const CancelToken& token) {
		const ScopedCancelScope scope(token);
		return decode_dct_image(jpeg);
	});
	const auto jpeg_again = decode_dct_image(jpeg);
	ASSERT_TRUE(jpeg_again.has_value());
	EXPECT_EQ(jpeg_again->bgra_pixels, jpeg_whole->bgra_pixels);
	// JBIG2: a generic region, a poll per row.
	std::vector<uint8_t> jbig2;
	append_jbig2_segment(jbig2, 0u, 48u, {}, 1u, make_jbig2_page_info_payload(8u, 4u, 0u));
	std::vector<uint8_t> region;
	append_u32_be(region, 8u);
	append_u32_be(region, 4u);
	append_u32_be(region, 0u);
	append_u32_be(region, 0u);
	region.push_back(0u);
	region.push_back(0u); // arithmetic, template 0
	const int8_t adaptive[8] = {3, -1, -3, -1, 2, -2, -2, -2};
	region.insert(region.end(), reinterpret_cast<const uint8_t*>(adaptive), reinterpret_cast<const uint8_t*>(adaptive) + 8);
	region.insert(region.end(), 16u, 0xFFu);
	append_jbig2_segment(jbig2, 1u, 39u, {}, 1u, region);
	append_jbig2_segment(jbig2, 2u, 49u, {}, 1u, {});
	(void)recto::test::expect_cancelled_at(CancelSite::Jbig2Row, 2u, [&](const CancelToken& token) {
		const ScopedCancelScope scope(token);
		return decode_jbig2(jbig2);
	});
}

// A flat 8-bit grayscale baseline JPEG of any size: one 1-bit Huffman code each for DC 0 and end-of-block, so every block is
// two zero bits, and the decode's cost is its IDCT and its rows.
[[nodiscard]] std::vector<uint8_t> flat_jpeg(uint32_t width, uint32_t height)
{
	std::vector<uint8_t> out = {0xFFu, 0xD8u};
	const auto segment = [&](uint8_t marker, std::initializer_list<uint8_t> body) {
		out.push_back(0xFFu);
		out.push_back(marker);
		append_u16_be(out, static_cast<uint16_t>(body.size() + 2u));
		out.insert(out.end(), body);
	};
	std::vector<uint8_t> quant(65u, 1u);
	quant[0] = 0u;
	out.insert(out.end(), {0xFFu, 0xDBu, 0x00u, 0x43u});
	out.insert(out.end(), quant.begin(), quant.end());
	segment(0xC0u, {8u, static_cast<uint8_t>(height >> 8u), static_cast<uint8_t>(height), static_cast<uint8_t>(width >> 8u), static_cast<uint8_t>(width), 1u, 1u, 0x11u, 0u});
	segment(0xC4u, {0x00u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
	segment(0xC4u, {0x10u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
	segment(0xDAu, {1u, 1u, 0x00u, 0u, 63u, 0u});
	const size_t blocks = size_t{(width + 7u) / 8u} * ((height + 7u) / 8u);
	out.insert(out.end(), blocks / 4u + 1u, 0u);
	out.push_back(0xFFu);
	out.push_back(0xD9u);
	return out;
}

// The remaining input-sized loops, and a cancel that lands while each is running (D01 T02 section 7).
// `data` as a zlib stream (RFC 1950) of stored deflate blocks (RFC 1951 3.2.4), 65,535 bytes each, with its Adler-32.
std::vector<uint8_t> stored_zlib_stream(std::span<const uint8_t> data)
{
	std::vector<uint8_t> out;
	out.reserve(data.size() + (data.size() / 65'535u + 1u) * 5u + 6u);
	out.push_back(0x78u);
	out.push_back(0x01u);
	size_t at = 0;
	do {
		const size_t chunk = std::min<size_t>(data.size() - at, 65'535u);
		const auto len = static_cast<uint16_t>(chunk);
		const auto nlen = static_cast<uint16_t>(~len);
		out.push_back(at + chunk == data.size() ? 0x01u : 0x00u);
		out.push_back(static_cast<uint8_t>(len & 0xFFu));
		out.push_back(static_cast<uint8_t>(len >> 8u));
		out.push_back(static_cast<uint8_t>(nlen & 0xFFu));
		out.push_back(static_cast<uint8_t>(nlen >> 8u));
		out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + chunk));
		at += chunk;
	} while (at < data.size());
	// Adler-32, reduced every 5,552 bytes (the most that cannot overflow 32 bits, RFC 1950 9.2 sample code's NMAX).
	uint32_t a = 1u;
	uint32_t b = 0u;
	for (size_t i = 0; i < data.size();) {
		const size_t stop = std::min<size_t>(data.size(), i + 5'552u);
		for (; i < stop; ++i) {
			a += data[i];
			b += a;
		}
		a %= 65'521u;
		b %= 65'521u;
	}
	const uint32_t adler = (b << 16u) | a;
	for (int shift = 24; shift >= 0; shift -= 8) {
		out.push_back(static_cast<uint8_t>((adler >> shift) & 0xFFu));
	}
	return out;
}

TEST(PdfFilters, CancelWhileRunning)
{
	using detail::CancelSite;
	using detail::ScopedCancelScope;
	const auto stream_with = [](std::string_view filter, std::vector<uint8_t> data) {
		PdfDict dictionary;
		dictionary.set("Filter", PdfValue(PdfName(filter)));
		return PdfStream{std::move(dictionary), std::move(data)};
	};
	constexpr size_t kLimit = size_t{256} << 20u;
	const auto decodes = [&](const PdfStream& stream) {
		return [&, stream_ptr = &stream](const CancelToken& token) {
			const ScopedCancelScope scope(token);
			return decode_stream(*stream_ptr, kLimit);
		};
	};
	// A cancel at the poll, on a short stream of each: a poll is there, and the same bytes decode whole after it.
	{
		const std::vector<uint8_t> hex(64u << 20u, 'A');
		const PdfStream stream = stream_with("ASCIIHexDecode", hex);
		(void)recto::test::expect_cancelled_while_running(CancelSite::FilterLoop, "ASCIIHexDecode", decodes(stream));
	}
	{
		const std::vector<uint8_t> ascii85(32u << 20u, 'z');
		const PdfStream stream = stream_with("ASCII85Decode", ascii85);
		(void)recto::test::expect_cancelled_while_running(CancelSite::FilterLoop, "ASCII85Decode", decodes(stream));
	}
	{
		std::vector<uint8_t> runs(64u << 20u);
		uint8_t* dst = runs.data();
		for (size_t i = 0; i < (32u << 20u); ++i) {
			dst[0] = 0u;
			dst[1] = 'x';
			dst += 2u;
		}
		const PdfStream stream = stream_with("RunLengthDecode", std::move(runs));
		(void)recto::test::expect_cancelled_while_running(CancelSite::FilterLoop, "RunLengthDecode", decodes(stream));
	}
	{
		// LZW: a clear code, then literals, 9 bits each, clearing before the table grows.
		uint32_t accumulator = 0u;
		uint32_t bits = 0u;
		const auto code = [&](std::vector<uint8_t>& out, uint32_t value) {
			accumulator = (accumulator << 9u) | value;
			bits += 9u;
			while (bits >= 8u) {
				out.push_back(static_cast<uint8_t>((accumulator >> (bits - 8u)) & 0xFFu));
				bits -= 8u;
			}
		};
		std::vector<uint8_t> tile;
		tile.reserve(1809u);
		for (int block = 0; block < 8; ++block) {
			code(tile, 256u);
			for (int i = 0; i < 200; ++i) {
				code(tile, 'x');
			}
		}
		// 8 * 201 * 9 = 14,472 bits = 1,809 bytes; bits == 0u so tiling 25,000 times matches 200,000 blocks exactly.
		ASSERT_EQ(bits, 0u);
		constexpr size_t kTiles = 25'000u;
		std::vector<uint8_t> lzw(tile.size() * kTiles);
		uint8_t* dst = lzw.data();
		for (size_t t = 0; t < kTiles; ++t) {
			std::memcpy(dst + t * tile.size(), tile.data(), tile.size());
		}
		code(lzw, 257u);
		if (bits != 0u) {
			lzw.push_back(static_cast<uint8_t>((accumulator << (8u - bits)) & 0xFFu));
		}
		const PdfStream stream = stream_with("LZWDecode", std::move(lzw));
		(void)recto::test::expect_cancelled_while_running(CancelSite::FilterLoop, "LZWDecode", decodes(stream));
	}
	{
		// Flate with random bytes: incompressible, so the compressor writes them as stored blocks, the longest inflate of
		// 64 MiB of input.
		std::vector<uint8_t> noise(64u << 20u);
		uint8_t* dst = noise.data();
		const size_t n = noise.size();
		uint32_t state = 12345u;
		for (size_t i = 0; i < n; ++i) {
			state = state * 1664525u + 1013904223u;
			dst[i] = static_cast<uint8_t>(state >> 24u);
		}
		// The stream is built here as those stored blocks: compressing all 64 MiB to get them was 10.7 s of this test's
		// 12.0 s in Debug (D00 T04 section 15). The compressor stores the first MiB of this same noise, every block.
		FlateCompressStats sample{};
		ASSERT_TRUE(flate_compress(std::span<const uint8_t>(noise).first(size_t{1} << 20u), FlateLevel::Default, &sample).has_value());
		ASSERT_FALSE(sample.blocks.empty());
		for (const FlateBlockStats& block : sample.blocks) {
			ASSERT_EQ(block.type, FlateBlockType::Stored);
		}
		const PdfStream stream = stream_with("FlateDecode", stored_zlib_stream(noise));
		(void)recto::test::expect_cancelled_while_running(CancelSite::Inflate, "FlateDecode", decodes(stream));
		// The checksum at the end of it, reached by cancelling there: a cancel, not a mismatch.
		(void)recto::test::expect_cancelled_at(CancelSite::FilterLoop, 3u, decodes(stream));
		EXPECT_TRUE(decode_stream(stream, kLimit).has_value()) << "the same stream, uncancelled";
	}
	{
		// PNG predictor rows.
		std::vector<uint8_t> rows(size_t{1025u} * 4096u, 0u);
		auto packed = flate_compress(rows);
		ASSERT_TRUE(packed.has_value());
		PdfDict parms;
		parms.set("Predictor", PdfValue(int64_t{12}));
		parms.set("Columns", PdfValue(int64_t{1024}));
		PdfDict dictionary;
		dictionary.set("Filter", PdfValue(PdfName("FlateDecode")));
		dictionary.set("DecodeParms", PdfValue(std::move(parms)));
		const PdfStream stream{std::move(dictionary), std::move(*packed)};
		(void)recto::test::expect_cancelled_at(CancelSite::FilterLoop, 3u, decodes(stream));
	}
	// JPEG: strips, each a WIC call, a cancel waiting for at most one.
	{
		const std::vector<uint8_t> jpeg = flat_jpeg(4096u, 4096u);
		const auto whole = decode_dct_image(jpeg);
		ASSERT_TRUE(whole.has_value()) << whole.error().message.view();
		const double ms =recto::test::expect_cancelled_while_running(CancelSite::DctStrip, "a baseline 4,096 by 4,096 JPEG", [&](const CancelToken& token) {
			const ScopedCancelScope scope(token);
			return decode_dct_image(jpeg);
		});
		(void)ms;
	}
}

} // namespace
} // namespace recto::pdf
