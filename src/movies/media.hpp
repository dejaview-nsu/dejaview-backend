#pragma once

#include "storage/image_response.hpp"

#include <drogon/utils/coroutine.h>

#include <memory>
#include <string>

class Minio;
class ImageRequests;

namespace drogon
{
class HttpAppFramework;
}

inline constexpr char kMovieImagePath[] = "/api/v1/media";

// Один файл в каталоге размера, как в выгрузке изображений. PostgreSQL применяет шаблон к
// сохранённым путям, включая каталог, загруженный напрямую в movies.
inline constexpr char kMovieImagePathPattern[] = "^/[a-z0-9_-]+[.](jpg|jpeg|png|webp)$";

struct MovieImageUrls
{
    std::string posterBaseUrl;
    std::string photoBaseUrl;
};

struct MovieImageSettings
{
    std::shared_ptr<Minio> storage;
    std::string bucket;
    ImageBudget budget{24};
};

drogon::Task<drogon::HttpResponsePtr> movieImageHandler(MovieImageSettings settings,
                                                        std::string size, std::string name);
void registerMovieImageRoute(drogon::HttpAppFramework &framework,
                             std::shared_ptr<const MovieImageSettings> settings,
                             ImageRequests requests);
