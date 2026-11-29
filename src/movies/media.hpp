#pragma once

#include <string>

// Один файл в каталоге размера, как в выгрузке изображений. PostgreSQL применяет шаблон к
// сохранённым путям, включая каталог, загруженный напрямую в movies.
inline constexpr char kMovieImagePathPattern[] = "^/[a-z0-9_-]+[.](jpg|jpeg|png|webp)$";

struct MovieImageUrls
{
    std::string posterBaseUrl;
    std::string photoBaseUrl;
};
