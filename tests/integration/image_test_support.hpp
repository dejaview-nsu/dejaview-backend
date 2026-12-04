#pragma once

#include <drogon/HttpResponse.h>

#include <array>
#include <string>

inline std::string readImage(const drogon::HttpResponsePtr &response)
{
    auto pull = response->streamCallback();
    if (!pull)
    {
        return std::string(response->body());
    }

    std::array<char, 4096> chunk{};
    std::string image;
    for (auto size = pull(chunk.data(), chunk.size()); size != 0;
         size = pull(chunk.data(), chunk.size()))
    {
        image.append(chunk.data(), size);
    }
    pull(nullptr, 0);
    return image;
}
