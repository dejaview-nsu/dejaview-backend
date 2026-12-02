#include "profile_photo.hpp"

#include "auth/crypto.hpp"
#include "auth/session.hpp"
#include "error_response.hpp"
#include "profile_photo_multipart.hpp"
#include "profile_photo_validation.hpp"
#include "storage/minio.hpp"

#include <trantor/utils/Logger.h>

#include <cstdint>
#include <format>
#include <optional>
#include <utility>

using namespace drogon;

namespace
{
constexpr std::string_view kFileField = "file";
constexpr int kUploadReservationMinutes = 5;
constexpr int kCleanupRetryMinutes = 1;
constexpr int kCleanupBatchSize = 4;

HttpResponsePtr validationError(ProfilePhotoError error)
{
    switch (error)
    {
        case ProfilePhotoError::Required:
            return errorResponse(k400BadRequest, "FILE_REQUIRED", "Загрузите файл", kFileField);
        case ProfilePhotoError::TooLarge:
            return profilePhotoTooLarge();
        case ProfilePhotoError::UnsupportedFormat:
            return errorResponse(k415UnsupportedMediaType, "UNSUPPORTED_FORMAT",
                                 "Неподдерживаемый формат файла. Пожалуйста, загрузите изображение "
                                 "в формате JPG или PNG.",
                                 kFileField);
        case ProfilePhotoError::InvalidDimensions:
            return errorResponse(k422UnprocessableEntity, "INVALID_IMAGE_DIMENSIONS",
                                 "Неподходящее разрешение. Минимальное разрешение — 200x200 "
                                 "пикселей, максимальное — "
                                 "1024x1024 пикселя.",
                                 kFileField);
        case ProfilePhotoError::Corrupted:
            return errorResponse(k422UnprocessableEntity, "FILE_CORRUPTED",
                                 "Не удалось прочитать изображение. Загрузите другой файл.",
                                 kFileField);
    }
    return internalError();
}

HttpResponsePtr privateResponse(HttpResponsePtr response)
{
    response->addHeader("cache-control", "no-store");
    return response;
}
}  // namespace
