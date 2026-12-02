#include "profile_photo_multipart.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

namespace
{
constexpr std::size_t kMaxPartHeaderBytes = 8 * 1024;
constexpr std::size_t kMaxBoundaryBytes = 70;
constexpr std::string_view kLineEnd = "\r\n";
constexpr std::string_view kEndOfHeaders = "\r\n\r\n";
constexpr std::string_view kBoundaryDashes = "--";

bool equalsAscii(std::string_view first, std::string_view secondLowerCase)
{
    if (first.size() != secondLowerCase.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < first.size(); ++i)
    {
        const char c = first[i];
        if ((c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != secondLowerCase[i])
        {
            return false;
        }
    }
    return true;
}

std::string_view trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos)
    {
        return {};
    }
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}
}  // namespace
