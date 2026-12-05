#include "auth/login.hpp"
#include "auth/oidc.hpp"
#include "auth/password.hpp"
#include "auth/registration.hpp"
#include "auth/session.hpp"
#include "background.hpp"
#include "config.hpp"
#include "error_response.hpp"
#include "health.hpp"
#include "lists.hpp"
#include "movies/card.hpp"
#include "profile.hpp"
#include "profile_photo.hpp"
#include "ratings.hpp"
#include "reviews.hpp"
#include "search/search.hpp"
#include "storage/image_requests.hpp"
#include "storage/minio.hpp"

#include <drogon/drogon.h>

#include <atomic>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <utility>

using namespace drogon;

namespace
{
constexpr double kShutdownPollSeconds = 0.05;
static_assert(std::atomic_bool::is_always_lock_free);
std::atomic_bool shutdownRequested{false};

void requestShutdown() noexcept { shutdownRequested.store(true, std::memory_order_relaxed); }
}  // namespace

int main()
try
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    Config config;
    try
    {
        config = loadConfig();
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "Ошибка конфигурации: " << e.what();
        return 1;
    }

    // Один клиент с пулом соединений на всё приложение. Если БД недоступна, запросы падают с
    // ошибкой, а клиент сам переподключается.
    auto db = orm::DbClient::newPgClient(config.databaseUrl, 4);
    db->setTimeout(2.0);

    if (config.smartCaptchaServerKey.empty())
    {
        LOG_WARN << "SMARTCAPTCHA_SERVER_KEY не задан: CAPTCHA при входе отключена. "
                    "Допустимо только локально";
    }

    const OidcSettings oidc{.appUrl = config.appUrl,
                            .apiUrl = config.apiUrl,
                            .yandex = config.yandex,
                            .google = config.google,
                            .vk = config.vk};
    if (const std::string providers = enabledOidcProviders(oidc); !providers.empty())
    {
        LOG_INFO << "OIDC: подключены " << providers << ", redirect_uri " << config.apiUrl
                 << "/api/v1/auth/oidc/<провайдер>/callback";
    }

    const auto profileWorkers = config.minio ? config.minio->workers : kDefaultMinioWorkers;
    const ProfilePhotoSettings profilePhoto{
        .storage = config.minio ? std::make_shared<Minio>(*config.minio) : nullptr,
        .bucket = config.profilePhotoBucket,
        .apiUrl = config.apiUrl,
        .downloadBudget = ImageBudget(profileWorkers),
        .uploadBudget = ImageBudget(profileWorkers),
        .decoder = std::make_shared<ProfilePhotoDecoder>(config.profilePhotoDecodeWorkers)};
    std::shared_ptr<Minio> catalogStorage;
    if (!config.catalogImageBucket.empty())
    {
        auto catalogConfig = *config.minio;
        catalogConfig.workers = config.catalogMinioWorkers;
        catalogStorage = std::make_shared<Minio>(std::move(catalogConfig));
    }
    const auto catalogImages = std::make_shared<const MovieImageSettings>(
        MovieImageSettings{.storage = std::move(catalogStorage),
                           .bucket = config.catalogImageBucket,
                           .budget = ImageBudget(config.catalogMinioWorkers)});

    // Письма из очереди, удаление фотографий и очистка устаревшего
    const auto backgroundJobs = startBackgroundJobs(db, config.smtp, profilePhoto.storage);

    // Лимит ML и выключатель - на экземпляр, общие для обоих маршрутов поиска
    const auto ml = std::make_shared<MlService>(config.ml);

    if (config.tmdbAccessToken.empty())
    {
        LOG_WARN << "TMDB_ACCESS_TOKEN не задан: фильм, которого нет в movies, получает 503";
    }
    const auto tmdb =
        std::make_shared<TmdbService>(TmdbSettings{.accessToken = config.tmdbAccessToken});
    const MovieImageUrls images{.posterBaseUrl = config.mediaBaseUrl + "/w500",
                                .photoBaseUrl = config.mediaBaseUrl + "/w185"};
    const ImageRequests imageRequests;

    LOG_INFO << "dejaview-backend слушает порт " << config.port;

    registerSessionAdvice(app(), db);
    registerMovieImageRoute(app(), catalogImages, imageRequests);
    registerProfilePhotoRoutes(app(), db, profilePhoto, imageRequests);
    app()
        .setTermSignalHandler(requestShutdown)
        .setIntSignalHandler(requestShutdown)
        .registerBeginningAdvice(
            [imageRequests]
            {
                // Пока операция выполняется, её исходный HTTP loop должен оставаться жив.
                app().getLoop()->runEvery(
                    kShutdownPollSeconds,
                    [imageRequests]
                    {
                        if (shutdownRequested.load(std::memory_order_relaxed) &&
                            imageRequests.stopWhenIdle())
                        {
                            app().quit();
                        }
                    });
            })
        .addListener("0.0.0.0", config.port)
        .setThreadNum(0)
        .enableServerHeader(false)
        // русский текст ошибок в JSON как есть, а не Во...: так его видно в curl и логах
        .setUnicodeEscapingInJson(false)
        // Только API. Иначе Drogon отдаёт файлы из рабочей папки (в контейнере это /), в том числе
        // загруженные пользователями: корень статики, которого нет, даёт 404 на любой другой путь
        .setDocumentRoot("/nonexistent")
        .setUploadPath("/tmp/dejaview-uploads")
        .setClientMaxBodySize(kMaxSearchBodyBytes)
        .setExceptionHandler(exceptionHandler)
        // 404, 405 и другие ошибки фреймворка - JSON Error вместо HTML-страницы с версией Drogon
        .setCustomErrorHandler(
            [](HttpStatusCode status, const HttpRequestPtr &req)
            {
                if (status == k413RequestEntityTooLarge && req && req->method() == Put &&
                    req->path() == kProfilePhotoPath)
                {
                    return profilePhotoTooLarge();
                }
                return frameworkError(status);
            })
        .registerHandler("/health", [db](HttpRequestPtr) { return healthHandler(db); }, {Get})
        .registerHandler("/api/v1/auth/session", [db, apiUrl = config.apiUrl](HttpRequestPtr req)
                         { return getSessionHandler(db, req, apiUrl); }, {Get})
        .registerHandler("/api/v1/auth/register", [db, appUrl = config.appUrl](HttpRequestPtr req)
                         { return registerHandler(db, appUrl, req); }, {Post})
        .registerHandler("/api/v1/auth/confirm-email",
                         [db, apiUrl = config.apiUrl](HttpRequestPtr req)
                         { return confirmEmailHandler(db, req, apiUrl); }, {Post})
        .registerHandler("/api/v1/auth/login",
                         [db, captcha = CaptchaSettings{.serverKey = config.smartCaptchaServerKey},
                          apiUrl = config.apiUrl](HttpRequestPtr req)
                         { return loginHandler(db, captcha, req, apiUrl); },
                         {Post})
        .registerHandler("/api/v1/auth/logout",
                         [db](HttpRequestPtr req) { return logoutHandler(db, req); }, {Post})
        .registerHandler("/api/v1/auth/resend-confirmation",
                         [db, appUrl = config.appUrl](HttpRequestPtr req)
                         { return resendConfirmationHandler(db, appUrl, req); }, {Post})
        .registerHandler("/api/v1/auth/oidc/{provider}/start",
                         [db, oidc](HttpRequestPtr req, std::string provider)
                         { return oidcStartHandler(db, oidc, req, provider); }, {Get})
        .registerHandler("/api/v1/auth/oidc/{provider}/callback",
                         [db, oidc](HttpRequestPtr req, std::string provider)
                         { return oidcCallbackHandler(db, oidc, req, provider); }, {Get})
        .registerHandler("/api/v1/auth/oidc/pending",
                         [db](HttpRequestPtr req) { return oidcPendingHandler(db, req); }, {Get})
        .registerHandler("/api/v1/auth/oidc/complete",
                         [db, apiUrl = config.apiUrl](HttpRequestPtr req)
                         { return oidcCompleteHandler(db, req, apiUrl); }, {Post})
        .registerHandler("/api/v1/auth/password-reset/request",
                         [db, appUrl = config.appUrl](HttpRequestPtr req)
                         { return requestPasswordResetHandler(db, appUrl, req); }, {Post})
        .registerHandler("/api/v1/auth/password-reset/check", [db](HttpRequestPtr req)
                         { return checkPasswordResetHandler(db, req); }, {Post})
        .registerHandler("/api/v1/auth/password-reset/complete",
                         [db, appUrl = config.appUrl, apiUrl = config.apiUrl](HttpRequestPtr req)
                         { return completePasswordResetHandler(db, appUrl, req, apiUrl); }, {Post})
        .registerHandler("/api/v1/users/me", [db, bucket = profilePhoto.bucket](HttpRequestPtr req)
                         { return deleteUserProfileHandler(db, req, bucket); }, {Delete})
        .registerHandler("/api/v1/users/me", [db, apiUrl = config.apiUrl](HttpRequestPtr req)
                         { return userProfileHandler(db, req, apiUrl); }, {Get})
        .registerHandler("/api/v1/users/me/username",
                         [db](HttpRequestPtr req) { return changeUsernameHandler(db, req); }, {Put})
        .registerHandler("/api/v1/users/me/password",
                         [db, appUrl = config.appUrl](HttpRequestPtr req)
                         { return changePasswordHandler(db, appUrl, req); }, {Put})
        .registerHandler(
            "/api/v1/search/image",
            [db, ml, posterBaseUrl = images.posterBaseUrl](HttpRequestPtr req)
            { return mediaSearchHandler(db, ml, MediaKind::Image, req, posterBaseUrl); }, {Post})
        .registerHandler(
            "/api/v1/search/video",
            [db, ml, posterBaseUrl = images.posterBaseUrl](HttpRequestPtr req)
            { return mediaSearchHandler(db, ml, MediaKind::Video, req, posterBaseUrl); }, {Post})
        .registerHandler(
            "/api/v1/search/audio",
            [db, ml, posterBaseUrl = images.posterBaseUrl](HttpRequestPtr req)
            { return mediaSearchHandler(db, ml, MediaKind::Audio, req, posterBaseUrl); }, {Post})
        .registerHandler("/api/v1/search/text",
                         [db, ml, posterBaseUrl = images.posterBaseUrl](HttpRequestPtr req)
                         { return textSearchHandler(db, ml, req, posterBaseUrl); }, {Post})
        .registerHandler("/api/v1/movies/{movie_id}",
                         [db, tmdb, images](HttpRequestPtr, std::string movieId)
                         { return movieCardHandler(db, tmdb, std::move(movieId), images); }, {Get})
        .registerHandler("/api/v1/movies/{movie_id}/rating",
                         [db](HttpRequestPtr req, std::string movieId)
                         { return setRatingHandler(db, req, std::move(movieId)); }, {Put})
        .registerHandler("/api/v1/movies/{movie_id}/rating",
                         [db](HttpRequestPtr req, std::string movieId)
                         { return removeRatingHandler(db, req, std::move(movieId)); }, {Delete})
        .registerHandler("/api/v1/movies/{movie_id}/reviews",
                         [db](HttpRequestPtr req, std::string movieId)
                         { return movieReviewsHandler(db, req, std::move(movieId)); }, {Get})
        .registerHandler("/api/v1/movies/{movie_id}/reviews",
                         [db](HttpRequestPtr req, std::string movieId)
                         { return createMovieReviewHandler(db, req, std::move(movieId)); }, {Post})
        .registerHandler("/api/v1/reviews/{review_id}",
                         [db](HttpRequestPtr req, std::string reviewId)
                         { return updateReviewHandler(db, req, std::move(reviewId)); }, {Patch})
        .registerHandler("/api/v1/reviews/{review_id}",
                         [db](HttpRequestPtr req, std::string reviewId)
                         { return deleteReviewHandler(db, req, std::move(reviewId)); }, {Delete})
        .registerHandler(
            "/api/v1/reviews/{review_id}/reaction", [db](HttpRequestPtr req, std::string reviewId)
            { return reviewReactionHandler(db, req, std::move(reviewId)); }, {Put, Delete})
        .registerHandler("/api/v1/users/me/reviews",
                         [db, posterBaseUrl = images.posterBaseUrl](HttpRequestPtr req)
                         { return myReviewsHandler(db, req, posterBaseUrl); }, {Get})
        .registerHandler("/api/v1/users/me/ratings",
                         [db, posterBaseUrl = images.posterBaseUrl](HttpRequestPtr req)
                         { return listRatingsHandler(db, req, posterBaseUrl); }, {Get})
        .registerHandler(
            "/api/v1/users/me/lists/{list_type}",
            [db, posterBaseUrl = images.posterBaseUrl](HttpRequestPtr req, std::string listType)
            { return listMoviesHandler(db, req, std::move(listType), posterBaseUrl); }, {Get})
        .registerHandler(
            "/api/v1/users/me/lists/{list_type}/{movie_id}",
            [db](HttpRequestPtr req, std::string listType, std::string movieId)
            { return addToListHandler(db, req, std::move(listType), std::move(movieId)); }, {Put})
        .registerHandler(
            "/api/v1/users/me/lists/{list_type}/{movie_id}",
            [db](HttpRequestPtr req, std::string listType, std::string movieId)
            { return removeFromListHandler(db, req, std::move(listType), std::move(movieId)); },
            {Delete})
        .registerHandler("/api/v1/users/me/movies/{movie_id}",
                         [db](HttpRequestPtr req, std::string movieId)
                         { return movieListsStateHandler(db, req, std::move(movieId)); }, {Get})
        .run();
}
catch (const std::exception &)
{
    LOG_ERROR << "Ошибка запуска или остановки backend";
    return 1;
}
