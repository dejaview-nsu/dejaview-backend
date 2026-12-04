#include "profile_photo.hpp"

#include "auth/crypto.hpp"
#include "auth/session.hpp"
#include "error_response.hpp"
#include "profile_photo_multipart.hpp"
#include "profile_photo_validation.hpp"
#include "storage/image_requests.hpp"
#include "storage/minio.hpp"

#include <drogon/HttpAppFramework.h>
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

HttpResponsePtr photoResponse(MinioObject object, std::shared_ptr<void> permit)
{
    if (object.body.empty() ||
        (object.contentType != kProfilePhotoJpeg && object.contentType != kProfilePhotoPng))
    {
        LOG_WARN << "MinIO вернул пустое фото профиля или неожиданный MIME";
        return privateResponse(internalError());
    }
    return privateResponse(imageResponse(
        std::move(object.body),
        object.contentType == kProfilePhotoJpeg ? CT_IMAGE_JPG : CT_IMAGE_PNG, std::move(permit)));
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

Task<HttpResponsePtr> putProfilePhotoHandler(orm::DbClientPtr db, HttpRequestPtr req,
                                             ProfilePhotoSettings settings)
{
    const auto user = co_await requireSession(db, req);
    if (!user)
    {
        co_return user.error();
    }

    const auto permit = settings.uploadBudget.tryAcquire();
    if (!permit)
    {
        co_return imageBusy();
    }

    const auto file = profilePhotoPart(req->getHeader("content-type"), req->body());
    if (!file)
    {
        co_return file.error() == PhotoMultipartError::TooManyFiles
            ? errorResponse(k400BadRequest, "TOO_MANY_FILES", "Загрузите только один файл",
                            kFileField)
            : validationError(ProfilePhotoError::Required);
    }
    const auto mime = co_await settings.decoder->check(*file);
    if (!mime)
    {
        co_return validationError(mime.error());
    }
    if (!settings.storage)
    {
        LOG_WARN << "Фото профиля: MinIO не настроен";
        co_return internalError();
    }

    const auto key = newToken();
    co_await db->execSqlCoro(
        "INSERT INTO profile_photo_cleanup (bucket, object_key, retry_at, pending_upload) "
        "VALUES ($1, $2, now() + make_interval(mins => $3), true)",
        settings.bucket, key, kUploadReservationMinutes);
    const auto stored = co_await settings.storage->put(settings.bucket, key, std::string(*mime),
                                                       std::string(*file));
    if (!stored)
    {
        if (stored.error() == MinioError::Busy)
        {
            co_return imageBusy();
        }
        co_return internalError();
    }
    if (!co_await setPhotoKey(db, user->userId, settings.bucket, key))
    {
        // Если резервацию уже успели обработать до завершения PUT, удаление могло
        // опередить запись в MinIO. Без публикации ключ безопасно поставить в очередь снова.
        co_await db->execSqlCoro(
            "INSERT INTO profile_photo_cleanup (bucket, object_key) VALUES ($1, $2) "
            "ON CONFLICT (bucket, object_key) DO UPDATE "
            "SET retry_at = clock_timestamp(), pending_upload = false",
            settings.bucket, key);
        LOG_WARN << "Фото профиля: резервация не опубликована для пользователя " << user->userId;
        co_return internalError();
    }

    Json::Value body(Json::objectValue);
    body["avatar_url"] = profilePhotoUrl(settings.apiUrl, key);
    co_return privateResponse(HttpResponse::newHttpJsonResponse(body));
}

Task<HttpResponsePtr> getProfilePhotoHandler(orm::DbClientPtr db, HttpRequestPtr req,
                                             ProfilePhotoSettings settings)
{
    const auto user = co_await requireSession(db, req);
    if (!user)
    {
        co_return privateResponse(user.error());
    }

    auto key = user->avatarKey;
    constexpr int kMaxAttempts = 2;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt)
    {
        if (key.empty() || !settings.storage)
        {
            break;
        }
        auto permit = settings.downloadBudget.tryAcquire();
        if (!permit)
        {
            co_return imageBusy();
        }
        auto object = co_await settings.storage->get(settings.bucket, key, kMaxProfilePhotoBytes);
        if (object)
        {
            co_return photoResponse(std::move(*object), std::move(permit));
        }
        if (object.error() == MinioError::Busy)
        {
            co_return imageBusy();
        }
        if (object.error() != MinioError::NotFound)
        {
            break;
        }
        auto current = co_await currentPhotoKey(db, user->userId);
        if (current == key)
        {
            LOG_WARN << "MinIO не нашёл фото профиля пользователя " << user->userId;
            break;
        }
        key = std::move(current);
    }
    if (key.empty())
    {
        co_return privateResponse(
            errorResponse(k404NotFound, "NOT_FOUND", "Фото профиля не найдено"));
    }
    co_return privateResponse(internalError());
}

Task<HttpResponsePtr> deleteProfilePhotoHandler(orm::DbClientPtr db, HttpRequestPtr req,
                                                ProfilePhotoSettings settings)
{
    const auto user = co_await requireSession(db, req);
    if (!user)
    {
        co_return user.error();
    }
    if (!co_await setPhotoKey(db, user->userId, settings.bucket, std::nullopt))
    {
        LOG_WARN << "Фото профиля: отсутствует активный владелец " << user->userId;
        co_return internalError();
    }
    co_return HttpResponse::newHttpResponse(k204NoContent, CT_NONE);
}

void registerProfilePhotoRoutes(HttpAppFramework &framework, orm::DbClientPtr db,
                                ProfilePhotoSettings settings, ImageRequests requests)
{
    framework
        .registerHandler(
            std::string(kProfilePhotoPath), [db, settings, requests](HttpRequestPtr req)
            { return finishImageRequest(requests, putProfilePhotoHandler(db, req, settings)); },
            {Put})
        .registerHandler(
            std::string(kProfilePhotoPath), [db, settings, requests](HttpRequestPtr req)
            { return finishImageRequest(requests, getProfilePhotoHandler(db, req, settings)); },
            {Get})
        .registerHandler(
            std::string(kProfilePhotoPath), [db, settings, requests](HttpRequestPtr req)
            { return finishImageRequest(requests, deleteProfilePhotoHandler(db, req, settings)); },
            {Delete});
}

void processProfilePhotoCleanup(const orm::DbClientPtr &db, Minio &storage)
{
    for (int i = 0; i < kCleanupBatchSize; ++i)
    {
        // Продлённый таймер - аренда удаления, а не резервация PUT. Одна строка
        // одновременно обрабатывается одним экземпляром backend.
        const auto jobs = db->execSqlSync(R"sql(
            WITH next_job AS (
                SELECT bucket, object_key FROM profile_photo_cleanup
                WHERE retry_at <= now()
                ORDER BY retry_at LIMIT 1 FOR UPDATE SKIP LOCKED
            )
            UPDATE profile_photo_cleanup c
            SET retry_at = clock_timestamp() + make_interval(mins => $1), pending_upload = false
            FROM next_job n WHERE c.bucket = n.bucket AND c.object_key = n.object_key
            RETURNING c.bucket, c.object_key, c.retry_at
            )sql",
                                          kCleanupRetryMinutes);
        if (jobs.empty())
        {
            return;
        }
        const auto bucket = jobs[0]["bucket"].as<std::string>();
        const auto key = jobs[0]["object_key"].as<std::string>();
        if (!sync_wait(storage.erase(bucket, key)))
        {
            return;
        }
        // Если PUT успел дописать объект после этой попытки удаления, новая задача уже
        // получила другой retry_at. Убираем только запись, которая принадлежит этой попытке.
        db->execSqlSync(
            "DELETE FROM profile_photo_cleanup "
            "WHERE bucket = $1 AND object_key = $2 AND retry_at = $3",
            bucket, key, jobs[0]["retry_at"].as<std::string>());
    }
}
