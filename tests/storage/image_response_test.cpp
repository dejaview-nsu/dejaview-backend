#include "storage/image_response.hpp"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <utility>

TEST(ImageResponseTest, HoldsAdmissionUntilLastConsumerDisposesOfBody)
{
    const ImageBudget budget(1);
    auto permit = budget.tryAcquire();
    ASSERT_TRUE(permit);
    auto response = imageResponse("abcd", drogon::CT_IMAGE_PNG, std::move(permit));
    auto pull = response->streamCallback();
    ASSERT_TRUE(pull);
    EXPECT_EQ(response->statusCode(), drogon::k200OK);
    EXPECT_EQ(response->getHeader("content-length"), "4");
    EXPECT_EQ(response->getHeader("x-content-type-options"), "nosniff");
    response.reset();
    EXPECT_FALSE(budget.tryAcquire());
    std::array<char, 2> bytes{};
    EXPECT_EQ(pull(bytes.data(), bytes.size()), 2U);
    EXPECT_EQ(std::string(bytes.data(), bytes.size()), "ab");
    EXPECT_EQ(pull(bytes.data(), bytes.size()), 2U);
    EXPECT_EQ(std::string(bytes.data(), bytes.size()), "cd");
    EXPECT_EQ(pull(bytes.data(), bytes.size()), 0U);
    EXPECT_FALSE(budget.tryAcquire());
    pull(nullptr, 0);
    EXPECT_TRUE(budget.tryAcquire());
}

TEST(ImageResponseTest, ReleasesAdmissionIfTheResponseIsDiscardedBeforeSending)
{
    const ImageBudget budget(1);
    auto response = imageResponse("abc", drogon::CT_IMAGE_PNG, budget.tryAcquire());
    EXPECT_FALSE(budget.tryAcquire());
    response.reset();
    EXPECT_TRUE(budget.tryAcquire());
}
