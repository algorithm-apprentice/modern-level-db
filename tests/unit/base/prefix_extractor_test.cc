#include "modern_leveldb/base/prefix_extractor.h"

#include <gtest/gtest.h>

#include <type_traits>

#include "modern_leveldb/base/bytes.h"

namespace modern_leveldb {
namespace {

static_assert(!std::is_copy_constructible_v<PrefixExtractor>);
static_assert(!std::is_copy_assignable_v<PrefixExtractor>);
static_assert(!std::is_move_constructible_v<PrefixExtractor>);
static_assert(!std::is_move_assignable_v<PrefixExtractor>);

TEST(PrefixExtractorTest, FixedPrefixExtractorDomainTransformAndName) {
    const auto fixed4 = NewFixedPrefixExtractor(4);
    ASSERT_NE(fixed4, nullptr);
    EXPECT_EQ(fixed4->Name(), "modern_leveldb.FixedPrefix.4");

    EXPECT_FALSE(fixed4->InDomain(AsBytes("")));
    EXPECT_FALSE(fixed4->InDomain(AsBytes("abc")));
    EXPECT_TRUE(fixed4->InDomain(AsBytes("abcd")));
    EXPECT_TRUE(fixed4->InDomain(AsBytes("abcdef")));
    EXPECT_EQ(AsStringView(fixed4->Transform(AsBytes("abcd"))), "abcd");
    const ByteView sample = AsBytes("abcdef");
    const ByteView extracted = fixed4->Transform(sample);
    EXPECT_EQ(AsStringView(extracted), "abcd");
    EXPECT_EQ(extracted.data(), sample.data());

    const auto fixed0 = NewFixedPrefixExtractor(0);
    ASSERT_NE(fixed0, nullptr);
    EXPECT_EQ(fixed0->Name(), "modern_leveldb.FixedPrefix.0");
    EXPECT_TRUE(fixed0->InDomain(AsBytes("")));
    EXPECT_TRUE(fixed0->InDomain(AsBytes("xyz")));
    EXPECT_EQ(AsStringView(fixed0->Transform(AsBytes(""))), "");
    EXPECT_EQ(AsStringView(fixed0->Transform(AsBytes("xyz"))), "");
}

TEST(PrefixExtractorTest, CappedPrefixExtractorDomainTransformAndName) {
    const auto capped4 = NewCappedPrefixExtractor(4);
    ASSERT_NE(capped4, nullptr);
    EXPECT_EQ(capped4->Name(), "modern_leveldb.CappedPrefix.4");

    EXPECT_TRUE(capped4->InDomain(AsBytes("")));
    EXPECT_TRUE(capped4->InDomain(AsBytes("ab")));
    EXPECT_TRUE(capped4->InDomain(AsBytes("abcd")));
    EXPECT_TRUE(capped4->InDomain(AsBytes("abcdef")));
    const ByteView sample = AsBytes("abcdef");
    const ByteView extracted = capped4->Transform(sample);
    EXPECT_EQ(AsStringView(capped4->Transform(AsBytes(""))), "");
    EXPECT_EQ(AsStringView(capped4->Transform(AsBytes("ab"))), "ab");
    EXPECT_EQ(AsStringView(capped4->Transform(AsBytes("abcd"))), "abcd");
    EXPECT_EQ(AsStringView(extracted), "abcd");
    EXPECT_EQ(extracted.data(), sample.data());

    const auto capped0 = NewCappedPrefixExtractor(0);
    ASSERT_NE(capped0, nullptr);
    EXPECT_EQ(capped0->Name(), "modern_leveldb.CappedPrefix.0");
    EXPECT_TRUE(capped0->InDomain(AsBytes("")));
    EXPECT_TRUE(capped0->InDomain(AsBytes("xyz")));
    EXPECT_EQ(AsStringView(capped0->Transform(AsBytes(""))), "");
    EXPECT_EQ(AsStringView(capped0->Transform(AsBytes("xyz"))), "");
}

}  // namespace
}  // namespace modern_leveldb
