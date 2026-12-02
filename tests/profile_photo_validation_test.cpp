#include "profile_photo_validation.hpp"

#include "profile_photo_samples.hpp"

#include <gtest/gtest.h>

#include <string>

TEST(ProfilePhotoValidationTest, AcceptsPngAndJpegAtAllowedDimensions)
{
    for (const unsigned side : {200U, 1024U})
    {
        SCOPED_TRACE(side);
        const auto png = checkProfilePhoto(profilePng(side, side));
        ASSERT_TRUE(png);
        EXPECT_EQ(*png, "image/png");
        const auto jpeg = checkProfilePhoto(profileJpeg(static_cast<int>(side)));
        ASSERT_TRUE(jpeg);
        EXPECT_EQ(*jpeg, "image/jpeg");
    }
}

TEST(ProfilePhotoValidationTest, RejectsTooSmallTooLargeOrRectangularImages)
{
    for (const auto &image : {profilePng(199, 199), profilePng(1025, 1025), profilePng(200, 201),
                              profileJpeg(199), profileJpeg(1025)})
    {
        const auto result = checkProfilePhoto(image);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), ProfilePhotoError::InvalidDimensions);
    }
}

TEST(ProfilePhotoValidationTest, AcceptsFiveMebibytesAndRejectsOneByteMore)
{
    constexpr std::size_t kLimit = 5 * 1024 * 1024;
    EXPECT_TRUE(checkProfilePhoto(profilePngWithSize(kLimit - 1)));
    EXPECT_TRUE(checkProfilePhoto(profilePngWithSize(kLimit)));
    const auto tooLarge = checkProfilePhoto(profilePngWithSize(kLimit + 1));
    ASSERT_FALSE(tooLarge);
    EXPECT_EQ(tooLarge.error(), ProfilePhotoError::TooLarge);
}

TEST(ProfilePhotoValidationTest, RejectsTruncatedImageDataWithValidHeaders)
{
    auto png = profilePng(200, 200);
    auto jpeg = profileJpeg(200);
    png.resize(png.size() / 2);
    jpeg.resize(jpeg.size() - 5);
    for (const auto &image : {png, jpeg})
    {
        const auto result = checkProfilePhoto(image);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), ProfilePhotoError::Corrupted);
    }
}

TEST(ProfilePhotoValidationTest, RejectsEmptyUnsupportedAndOversizedUnsupportedContent)
{
    const auto empty = checkProfilePhoto("");
    const auto text = checkProfilePhoto("not an image");
    const auto largeText = checkProfilePhoto(std::string(5 * 1024 * 1024 + 1, 'x'));
    ASSERT_FALSE(empty);
    ASSERT_FALSE(text);
    ASSERT_FALSE(largeText);
    EXPECT_EQ(empty.error(), ProfilePhotoError::Required);
    EXPECT_EQ(text.error(), ProfilePhotoError::UnsupportedFormat);
    EXPECT_EQ(largeText.error(), ProfilePhotoError::TooLarge);
}
