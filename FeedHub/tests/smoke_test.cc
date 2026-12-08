#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>

#include "feedhub/project.h"

static_assert(__cplusplus >= 202002L);
static_assert(std::ranges::sized_range<std::array<int, 3>>);

TEST(SmokeTest, ProjectMetadataIsAvailable) {
  EXPECT_EQ(feedhub::kProjectName, std::string_view{"FeedHub"});
  EXPECT_EQ(feedhub::kProjectVersion, std::string_view{"0.1.0"});
}

TEST(SmokeTest, Cxx20RangesAndSpanAreUsable) {
  std::array values{3, 1, 2};
  std::ranges::sort(values);
  std::span<const int> view{values};

  EXPECT_TRUE(std::ranges::equal(view, std::array{1, 2, 3}));
}

