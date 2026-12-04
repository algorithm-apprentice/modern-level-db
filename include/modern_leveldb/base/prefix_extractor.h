#ifndef MODERN_LEVELDB_BASE_PREFIX_EXTRACTOR_H_
#define MODERN_LEVELDB_BASE_PREFIX_EXTRACTOR_H_

#include <cstddef>
#include <memory>
#include <string_view>

#include "modern_leveldb/base/bytes.h"

namespace modern_leveldb {

// Extracts a logical key prefix used to build SSTable prefix Bloom filters and
// bound prefix-mode iterator scans. All methods must support concurrent calls.
//
// Contract with the database comparator:
//   - Name() must be non-empty and uniquely identify the InDomain/Transform
//     semantics persisted in SSTable metadata.
//   - For any in-domain keys a and b with Transform(a) == Transform(b), every
//     key c ordered between them (a <= c <= b) must also be in domain with
//     Transform(c) == Transform(a).
//   - Comparator-equal keys must produce identical prefix bytes so bytewise
//     Bloom hashing never yields false negatives.
//   - Transform(key) is called only when InDomain(key) is true and must return
//     a view whose bytes stay valid for the lifetime of key (typically a
//     subspan of key).
class PrefixExtractor {
public:
    PrefixExtractor() = default;
    PrefixExtractor(const PrefixExtractor&) = delete;
    PrefixExtractor& operator=(const PrefixExtractor&) = delete;
    PrefixExtractor(PrefixExtractor&&) = delete;
    PrefixExtractor& operator=(PrefixExtractor&&) = delete;
    virtual ~PrefixExtractor() = default;

    [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
    [[nodiscard]] virtual bool InDomain(const ByteView& key) const noexcept = 0;
    [[nodiscard]] virtual ByteView Transform(const ByteView& key) const noexcept = 0;
};

// Extracts the first `prefix_length` bytes of keys with size >= prefix_length.
// Shorter keys are out of domain.
[[nodiscard]] std::shared_ptr<const PrefixExtractor> NewFixedPrefixExtractor(
    std::size_t prefix_length);

// Extracts the leading min(key.size(), cap_length) bytes for every key; all
// keys are in domain.
[[nodiscard]] std::shared_ptr<const PrefixExtractor> NewCappedPrefixExtractor(
    std::size_t cap_length);

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_BASE_PREFIX_EXTRACTOR_H_
