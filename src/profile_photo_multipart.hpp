#pragma once

#include <expected>
#include <string_view>

enum class PhotoMultipartError
{
    FileRequired,
    TooManyFiles
};

// Возвращает представление байтов файла в исходном теле запроса.
std::expected<std::string_view, PhotoMultipartError> profilePhotoPart(std::string_view mediaType,
                                                                      std::string_view body);
