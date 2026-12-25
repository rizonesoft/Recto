#pragma once

// PDF cross-reference table and stream parser (classic `xref` tables, PDF 1.5+
// `/Type /XRef` streams, `/Type /ObjStm` compressed object streams, hybrid
// `/XRefStm`), trailer merger, incremental `/Prev` chain follower,
// damaged-file recovery scanner, and cycle-guarded indirect object resolver
// (ISO 32000-1 sections 7.5.4, 7.5.6, 7.5.7, and 7.5.8; D01 T01 sections 5-6).

#include "error.h"
#include "filters.h"
#include "object.h"
#include "parser.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace recto::pdf {

inline constexpr size_t kHeaderSearchBytes = 1024;
inline constexpr size_t kTailSearchBytes = 1024;
inline constexpr size_t kMaxXrefRevisions = 256;
inline constexpr size_t kMaxIndirectRefDepth = 32;
inline constexpr uint32_t kMaxXrefSubsectionCount = 1'000'000;
inline constexpr uint64_t kMaxXrefTotalEntries = 1'000'000;
inline constexpr uint32_t kMaxObjStmEntries = 1'000'000;
inline constexpr size_t kMaxCachedObjStreams = 64;

// The kind of a file's newest cross-reference section (ISO 32000-1 sections 7.5.4, 7.5.8 and 7.5.8.4), which an
// incremental revision appended to it must match (D01 T02 section 5). `None` when recovery rebuilt the table.
enum class XrefSectionKind : uint8_t {
	None,
	Classic, // an `xref` table and `trailer`
	Stream,  // a `/Type /XRef` cross-reference stream
	Hybrid,  // an `xref` table whose trailer names a supplemental `/XRefStm`
};

enum class XrefEntryKind : uint8_t {
	Free = 0,
	Uncompressed = 1,
	Compressed = 2,
};

struct XrefEntry {
	XrefEntryKind kind{XrefEntryKind::Free};
	uint64_t byte_offset{0};
	uint32_t obj_stm_num{0};
	uint32_t obj_stm_index{0};
	uint16_t generation{0};

	constexpr bool is_free() const noexcept
	{
		return kind == XrefEntryKind::Free;
	}

	constexpr bool is_uncompressed() const noexcept
	{
		return kind == XrefEntryKind::Uncompressed;
	}

	constexpr bool is_compressed() const noexcept
	{
		return kind == XrefEntryKind::Compressed;
	}

	constexpr bool operator==(const XrefEntry&) const noexcept = default;
};

struct CachedObjStream {
	struct HeaderPair {
		uint32_t obj_num{0};
		uint64_t rel_offset{0};
	};

	uint64_t first_offset{0};
	std::vector<HeaderPair> entries{};
	std::vector<uint8_t> decoded_bytes{};
};

namespace detail {

// Tests only: make ObjStmCache::insert's (fail_after)-th allocation throw std::bad_alloc, as the crypto seam does
// (ScopedCryptoAllocFaultInjector); -1 disables it. Thread-local.
void set_objstm_cache_alloc_fail_countdown(int countdown) noexcept;
void check_objstm_cache_alloc();

class ScopedObjStmCacheAllocFaultInjector {
public:
	explicit ScopedObjStmCacheAllocFaultInjector(int fail_after_n_allocations) noexcept
	{
		set_objstm_cache_alloc_fail_countdown(fail_after_n_allocations);
	}
	ScopedObjStmCacheAllocFaultInjector(const ScopedObjStmCacheAllocFaultInjector&) = delete;
	ScopedObjStmCacheAllocFaultInjector& operator=(const ScopedObjStmCacheAllocFaultInjector&) = delete;
	~ScopedObjStmCacheAllocFaultInjector() noexcept
	{
		set_objstm_cache_alloc_fail_countdown(-1);
	}
};

} // namespace detail

// Decoded object streams kept for reuse by one owner (an XrefTable, a SecurityHandler or a Document), bounded by
// count (kMaxCachedObjStreams) and by decoded bytes (kMaxCachedObjStmBytes), oldest entries leaving first, so
// hostile input cannot retain more than the budget however many containers it holds. Not thread-safe: each owner
// is used by one thread (its DocumentActor).
inline constexpr size_t kMaxCachedObjStmBytes = 256ull * 1024ull * 1024ull;

class ObjStmCache {
public:
	[[nodiscard]] const CachedObjStream* find(uint32_t stm_obj_num) const noexcept
	{
		const auto it = by_num_.find(stm_obj_num);
		return it != by_num_.end() ? &it->second : nullptr;
	}

	// Stores `stm` under `stm_obj_num`, evicting the oldest entries to stay within both bounds; returns the stored
	// entry, valid until the next insert or clear. A container larger than the whole byte budget is not kept, and is
	// returned through `overflow` for this one use.
	const CachedObjStream& insert(uint32_t stm_obj_num, CachedObjStream stm, CachedObjStream& overflow);

	void erase(uint32_t stm_obj_num) noexcept
	{
		if (const auto it = by_num_.find(stm_obj_num); it != by_num_.end()) {
			bytes_ -= it->second.decoded_bytes.size();
			by_num_.erase(it);
			order_.erase(std::find(order_.begin(), order_.end(), stm_obj_num));
		}
	}

	void clear() noexcept
	{
		by_num_.clear();
		order_.clear();
		bytes_ = 0;
	}
	[[nodiscard]] size_t size() const noexcept
	{
		return by_num_.size();
	}
	[[nodiscard]] size_t bytes() const noexcept
	{
		return bytes_;
	}

private:
	std::unordered_map<uint32_t, CachedObjStream> by_num_{};
	std::vector<uint32_t> order_{}; // insertion order, oldest first
	size_t bytes_{0};
};

// Whether `stm_dict` is an object stream's dictionary: /Type is /ObjStm, directly or through an indirect reference
// resolved one level by `resolver` (ISO 32000-1 section 7.3.10).
[[nodiscard]] PdfResult<bool> is_object_stream(
	const PdfDict& stm_dict,
	const IndirectObjectResolver* resolver = nullptr) noexcept;

// The one reading of an object stream (ISO 32000-1 section 7.5.7), shared by XrefTable, SecurityHandler and
// Document so their checks cannot drift apart. parse_object_stream reads /N and /First (resolving indirect values
// one level through `resolver`, when given) and the header table from the decoded bytes; stm_obj_num labels errors.
[[nodiscard]] PdfResult<CachedObjStream> parse_object_stream(
	const PdfDict& stm_dict,
	std::vector<uint8_t> decoded_bytes,
	uint32_t stm_obj_num,
	const IndirectObjectResolver* resolver = nullptr) noexcept;

// Member `index` of a parsed object stream, which must be object `ref`: exactly one direct object, never a stream,
// an `N G obj` wrapper, trailing tokens, a bare object reference, or a /Type /ObjStm or /Type /XRef dictionary.
[[nodiscard]] PdfResult<PdfValue> extract_object_stream_member(
	const CachedObjStream& stm,
	uint32_t index,
	IndirectRef ref) noexcept;

class XrefTable {
public:
	using EntryMap = std::unordered_map<uint32_t, XrefEntry>;

	// Not noexcept: MSVC's unordered_map allocates as it is built, so memory running out throws std::bad_alloc, which
	// `Document::open` returns as `OutOfMemory` (found by D01 T01 section 11's allocation tests).
	XrefTable() = default;

	// Scans the first 1,024 bytes of `file_bytes` for `%PDF-<major>.<minor>`
	// and returns its byte offset. Returns `ErrorCode::NotAPdf` when `%PDF-` is
	// absent, or `ErrorCode::DamagedFormat` when the `%PDF-` header is
	// truncated or malformed.
	[[nodiscard]] static PdfResult<uint64_t> locate_header_offset(
		std::span<const uint8_t> file_bytes,
		std::string* out_version = nullptr) noexcept;

	// Scans the trailing 1,024 bytes of `file_bytes` for the last `startxref`
	// keyword and parses its cross-reference byte offset.
	[[nodiscard]] static PdfResult<uint64_t> locate_startxref_offset(
		std::span<const uint8_t> file_bytes) noexcept;

	// Unpacks a decoded `/Type /XRef` stream payload according to `/W [w1 w2 w3]`
	// (`0 <= wi <= 8`, `w1 + w2 + w3 > 0`, default type `1` when `w1 == 0`) and
	// `/Index [first_0 count_0 ...]` (default `[0 /Size]`), inserting first-seen
	// entries into `table` and merging trailer keys from `xref_dict`.
	[[nodiscard]] static PdfResult<void> unpack_xref_stream(
		const PdfDict& xref_dict,
		std::span<const uint8_t> decoded_bytes,
		uint64_t file_size,
		uint64_t header_offset,
		XrefTable& table,
		uint64_t& total_rows_parsed,
		uint64_t max_total_entries = kMaxXrefTotalEntries) noexcept;

	// Linearly scans `file_bytes` for `<N> <G> obj` definitions and surviving
	// `trailer << ... >>` dictionaries (or `/Type /Catalog` indirect objects when
	// no trailer survives) to reconstruct a damaged cross-reference table.
	[[nodiscard]] static PdfResult<XrefTable> recover_damaged_xref(
		std::span<const uint8_t> file_bytes,
		uint64_t max_total_entries = kMaxXrefTotalEntries) noexcept;

private:
	// For each stream with an indirect /Length (by its object's file position), the lengths the parser accepts that
	// are longer than the first pass gave it, longest first.
	using LengthPlan = std::unordered_map<uint64_t, std::vector<int64_t>>;

	// One scan of recover_damaged_xref. The first runs with no `length_oracle` and fills `plan_out`; a rescan sizes
	// each planned stream by `length_oracle` (keyed by the stream object's file position) and lists in
	// `inconsistent_out` each (position, length) its own final table does not define the length object as.
	[[nodiscard]] static PdfResult<XrefTable> recover_damaged_xref_with(
		std::span<const uint8_t> file_bytes,
		uint64_t max_total_entries,
		const std::unordered_map<uint64_t, int64_t>* length_oracle,
		LengthPlan* plan_out,
		std::vector<std::pair<uint64_t, int64_t>>* inconsistent_out,
		bool* ambiguous_out = nullptr) noexcept;

public:

	// Parses the PDF header, `startxref`, classic `xref` subsections and/or
	// PDF 1.5+ `/Type /XRef` streams, `trailer` dictionaries, hybrid `/XRefStm`,
	// and `/Prev` incremental update chain (capped at 256 revisions with cycle
	// detection and cumulative entry budget). When `allow_recovery` is true,
	// falls back to `recover_damaged_xref` if `startxref` or the cross-reference
	// data is damaged.
	[[nodiscard]] static PdfResult<XrefTable> parse(
		std::span<const uint8_t> file_bytes,
		uint64_t max_total_entries = kMaxXrefTotalEntries,
		bool allow_recovery = false) noexcept;

	[[nodiscard]] uint64_t header_offset() const noexcept
	{
		return header_offset_;
	}

	[[nodiscard]] std::string_view pdf_version() const noexcept
	{
		return pdf_version_;
	}

	[[nodiscard]] size_t revision_count() const noexcept
	{
		return revision_count_;
	}

	// What the parse of the newest section saw (D01 T02 section 5): the offset written after the file's last
	// `startxref` (relative to the header, as a `/Prev` names it), the section's kind, its own trailer or stream
	// dictionary (not the merged trailer), and the rows read across every revision, which `parse` caps at its
	// `max_total_entries`. A table rebuilt by recovery has kind `None`, offset 0 and an empty trailer.
	[[nodiscard]] uint64_t startxref_offset() const noexcept
	{
		return startxref_offset_;
	}

	[[nodiscard]] XrefSectionKind newest_section() const noexcept
	{
		return newest_section_;
	}

	[[nodiscard]] const PdfDict& newest_trailer() const noexcept
	{
		return newest_trailer_;
	}

	[[nodiscard]] uint64_t total_rows() const noexcept
	{
		return total_rows_;
	}

	// The lowest number a section lists above the newest /Size, which a reader ignores (ISO 32000-1 Table 15) without
	// reading the row; a revision whose /Size reached it would bring the row back, valid or not (D01 T02 section 5).
	[[nodiscard]] std::optional<uint32_t> lowest_ignored_number() const noexcept
	{
		return lowest_ignored_number_;
	}


	[[nodiscard]] bool recovered() const noexcept
	{
		return recovered_;
	}

	[[nodiscard]] size_t cached_obj_stream_count() const noexcept
	{
		return obj_stm_cache_.size();
	}

	[[nodiscard]] size_t size() const noexcept
	{
		return entries_.size();
	}

	[[nodiscard]] bool empty() const noexcept
	{
		return entries_.empty();
	}

	[[nodiscard]] bool contains(uint32_t obj_num) const noexcept;

	[[nodiscard]] const XrefEntry* find(uint32_t obj_num) const noexcept;

	[[nodiscard]] const EntryMap& entries() const noexcept
	{
		return entries_;
	}

	[[nodiscard]] const PdfDict& trailer() const noexcept
	{
		return trailer_;
	}

	[[nodiscard]] std::optional<IndirectRef> root_ref() const noexcept;
	[[nodiscard]] std::optional<IndirectRef> info_ref() const noexcept;
	[[nodiscard]] std::optional<IndirectRef> encrypt_ref() const noexcept;

	void set_entry(uint32_t obj_num, XrefEntry entry);
	void set_header_offset(uint64_t offset) noexcept
	{
		header_offset_ = offset;
	}
	void set_pdf_version(std::string version) noexcept
	{
		pdf_version_ = std::move(version);
	}
	void set_trailer(PdfDict dict) noexcept
	{
		trailer_ = std::move(dict);
	}
	void clear_obj_stream_cache() const noexcept
	{
		obj_stm_cache_.clear();
	}

	// Reads and parses a single indirect object `N G obj ... endobj` (or extracts
	// a compressed object from its `/Type /ObjStm` stream) without chasing
	// top-level `IndirectRef` bodies.
	[[nodiscard]] PdfResult<IndirectObject> read_indirect_object(
		std::span<const uint8_t> file_bytes,
		IndirectRef ref) const noexcept;

	// Resolves `ref` to its concrete `PdfValue`, chasing indirect reference
	// chains (`1 0 obj 2 0 R endobj`) up to `kMaxIndirectRefDepth = 32` with a
	// per-resolution visited set (`std::vector<IndirectRef>`) that rejects
	// cycles with `ErrorCode::DamagedFormat`.
	[[nodiscard]] PdfResult<PdfValue> resolve_object(
		std::span<const uint8_t> file_bytes,
		IndirectRef ref) const noexcept;

	// If `value` is an `IndirectRef`, resolves it via `resolve_object`;
	// otherwise returns a clone of `value`.
	[[nodiscard]] PdfResult<PdfValue> resolve_value(
		std::span<const uint8_t> file_bytes,
		const PdfValue& value) const noexcept;

private:
	void note_ignored_number(uint32_t number) noexcept
	{
		if (!lowest_ignored_number_.has_value() || number < *lowest_ignored_number_) {
			lowest_ignored_number_ = number;
		}
	}

	[[nodiscard]] PdfResult<IndirectObject> read_indirect_object_with_visited(
		std::span<const uint8_t> file_bytes,
		IndirectRef ref,
		std::vector<IndirectRef>& visited_refs) const;

	[[nodiscard]] PdfResult<IndirectObject> read_compressed_object_with_visited(
		std::span<const uint8_t> file_bytes,
		IndirectRef ref,
		const XrefEntry& entry,
		std::vector<IndirectRef>& visited_refs) const;

	[[nodiscard]] PdfResult<PdfValue> resolve_object_with_visited(
		std::span<const uint8_t> file_bytes,
		IndirectRef ref,
		std::vector<IndirectRef>& visited_refs) const;

	uint64_t header_offset_{0};
	std::string pdf_version_{"1.7"};
	size_t revision_count_{0};
	uint64_t startxref_offset_{0};
	XrefSectionKind newest_section_{XrefSectionKind::None};
	PdfDict newest_trailer_{};
	uint64_t total_rows_{0};
	std::optional<uint32_t> lowest_ignored_number_{};
	bool recovered_{false};
	EntryMap entries_{};
	PdfDict trailer_{};
	mutable ObjStmCache obj_stm_cache_{};
};

} // namespace recto::pdf
