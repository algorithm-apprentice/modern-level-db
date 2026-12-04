#include "modern_leveldb/base/prefix_extractor.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#include "modern_leveldb/base/bytes.h"

namespace modern_leveldb {
namespace {

class FixedPrefixExtractor final : public PrefixExtractor {
public:
    explicit FixedPrefixExtractor(std::size_t prefix_length)
        : prefix_length_(prefix_length),
          name_("modern_leveldb.FixedPrefix." + std::to_string(prefix_length)) {}

    [[nodiscard]] std::string_view Name() const noexcept override { return name_; }

    [[nodiscard]] bool InDomain(const ByteView& key) const noexcept override {
        return key.size() >= prefix_length_;
    }

    [[nodiscard]] ByteView Transform(const ByteView& key) const noexcept override {
        return key.first(prefix_length_);
    }

private:
    std::size_t prefix_length_;
    std::string name_;
};

class CappedPrefixExtractor final : public PrefixExtractor {
public:
    explicit CappedPrefixExtractor(std::size_t cap_length)
        : cap_length_(cap_length),
          name_("modern_leveldb.CappedPrefix." + std::to_string(cap_length)) {}

    [[nodiscard]] std::string_view Name() const noexcept override { return name_; }

    [[nodiscard]] bool InDomain(const ByteView& key) const noexcept override {
        static_cast<void>(key);
        return true;
    }

    [[nodiscard]] ByteView Transform(const ByteView& key) const noexcept override {
        return key.first(std::min(key.size(), cap_length_));
    }

private:
    std::size_t cap_length_;
    std::string name_;
};

}  // namespace

std::shared_ptr<const PrefixExtractor> NewFixedPrefixExtractor(std::size_t prefix_length) {
    return std::make_shared<FixedPrefixExtractor>(prefix_length);
}

std::shared_ptr<const PrefixExtractor> NewCappedPrefixExtractor(std::size_t cap_length) {
    return std::make_shared<CappedPrefixExtractor>(cap_length);
}

}  // namespace modern_leveldb
