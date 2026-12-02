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

// Смена ключа и запись об удалении старого файла видны одновременно. Блокировка строки
// пользователя сериализует только операции БД, пока MinIO отвечает, она не удерживается.
Task<bool> setPhotoKey(orm::DbClientPtr db, std::int64_t userId, std::string bucket,
                       std::optional<std::string> key)
{
    const auto rows = co_await db->execSqlCoro(
        R"sql(
        WITH owner AS (
            SELECT user_id, avatar_key FROM users WHERE user_id = $1 AND status = 'active' FOR UPDATE
        ), reservation AS (
            DELETE FROM profile_photo_cleanup p USING owner
            WHERE p.bucket = $2 AND p.object_key = $3 AND p.pending_upload
                  AND p.retry_at > clock_timestamp()
            RETURNING p.object_key
        ), updated AS (
            UPDATE users u SET avatar_key = $3 FROM owner
            WHERE u.user_id = owner.user_id AND ($3 IS NULL OR EXISTS (SELECT 1 FROM reservation))
            RETURNING owner.avatar_key
        ), queued AS (
            INSERT INTO profile_photo_cleanup (bucket, object_key)
            SELECT $2, avatar_key FROM updated WHERE avatar_key IS NOT NULL
            ON CONFLICT DO NOTHING
        )
        SELECT 1 FROM updated
        )sql",
        userId, bucket, key);
    co_return !rows.empty();
}

Task<std::string> currentPhotoKey(orm::DbClientPtr db, std::int64_t userId)
{
    const auto rows = co_await db->execSqlCoro(
        "SELECT avatar_key FROM users WHERE user_id = $1 AND status = 'active'", userId);
    co_return rows.empty() ? std::string{} : rows[0]["avatar_key"].as<std::string>();
}

HttpResponsePtr photoResponse(MinioObject object)
{
    if (object.body.empty() ||
        (object.contentType != kProfilePhotoJpeg && object.contentType != kProfilePhotoPng))
    {
        LOG_WARN << "MinIO вернул пустое фото профиля или неожиданный MIME";
        return privateResponse(internalError());
    }
    auto response = HttpResponse::newHttpResponse(
        k200OK, object.contentType == kProfilePhotoJpeg ? CT_IMAGE_JPG : CT_IMAGE_PNG);
    response->addHeader("x-content-type-options", "nosniff");
    response->setBody(std::move(object.body));
    return privateResponse(response);
}
}  // namespace

std::string profilePhotoUrl(std::string_view apiUrl, std::string_view key)
{
    return std::format("{}{}?v={}", apiUrl, kProfilePhotoPath, key);
}

HttpResponsePtr profilePhotoTooLarge()
{
    return errorResponse(k413RequestEntityTooLarge, "FILE_TOO_LARGE",
                         "Файл слишком большой. Максимальный размер — 5 МБ.", kFileField);
}
