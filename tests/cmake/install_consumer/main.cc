#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "modern_leveldb/database_stats.h"
#include "modern_leveldb/db.h"

namespace {

std::vector<std::byte> Bytes(std::string_view text) {
    std::vector<std::byte> out(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        out[i] = static_cast<std::byte>(text[i]);
    }
    return out;
}

std::string Text(modern_leveldb::ByteView bytes) {
    std::string out(bytes.size(), '\0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[i] = static_cast<char>(bytes[i]);
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        return 10;
    }
    const std::filesystem::path dir(argv[1]);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    modern_leveldb::Options options;
    options.create_if_missing = true;
    options.allow_weak_namespace_durability = true;
    options.compression = modern_leveldb::Compression::Zstd;

    auto opened = modern_leveldb::Database::Open(options, dir);
    if (!opened.has_value()) {
        return 11;
    }
    auto db = std::move(*opened);

    const auto key = Bytes("installed-key");
    const auto val = Bytes("installed-value-zstd-crc32c");
    if (!db.Put(key, val).has_value()) {
        return 12;
    }
    if (!db.Flush().has_value()) {
        return 13;
    }
    auto got = db.Get(key);
    if (!got.has_value() || !got->has_value() || Text(**got) != "installed-value-zstd-crc32c") {
        return 14;
    }
    if (!db.CompactRange(std::nullopt, std::nullopt).has_value()) {
        return 15;
    }
    const auto stats = db.GetStats();
    if (!stats.has_value() || stats->flushes_completed == 0) {
        return 17;
    }
    if (!db.Close().has_value()) {
        return 16;
    }
    std::filesystem::remove_all(dir, ec);
    return 0;
}
