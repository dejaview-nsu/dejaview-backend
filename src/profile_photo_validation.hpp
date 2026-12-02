#pragma once

#include <cstddef>
#include <expected>
#include <string_view>

inline constexpr std::size_t kMaxProfilePhotoBytes = 5 * 1024 * 1024;
inline constexpr std::string_view kProfilePhotoPng = "image/png";
inline constexpr std::string_view kProfilePhotoJpeg = "image/jpeg";

enum class ProfilePhotoError
{
    Required,
    TooLarge,
    UnsupportedFormat,
    InvalidDimensions,
    Corrupted
};

// MIME определяется по содержимому. Геометрия проверяется до декодирования пикселей.
std::expected<std::string_view, ProfilePhotoError> checkProfilePhoto(std::string_view content);
