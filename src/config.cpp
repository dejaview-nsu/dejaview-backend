#include "config.hpp"

#include "movies/media.hpp"
#include "storage/minio.hpp"

#include <curl/curl.h>

#include <charconv>
#include <cstdlib>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace
{
constexpr std::uint16_t kDefaultPort = 8081;
constexpr int kMaxMinioWorkers = 128;
constexpr int kMaxDecodeWorkers = 16;

int readPositiveInt(const char *name, int fallback, int max = std::numeric_limits<int>::max());

std::size_t readWorkers(const char *name, std::size_t fallback, int max)
{
    return static_cast<std::size_t>(readPositiveInt(name, static_cast<int>(fallback), max));
}

// Значение переменной окружения или nullopt, если она не задана
std::optional<std::string_view> env(const char *name)
{
    if (const char *value = std::getenv(name))
    {
        return value;
    }
    return std::nullopt;
}

std::uint16_t readPort()
{
    const auto value = env("PORT");
    if (!value)
    {
        return kDefaultPort;
    }
    std::uint16_t port = 0;
    const char *last = value->data() + value->size();
    const auto [end, error] = std::from_chars(value->data(), last, port);
    if (error != std::errc{} || end != last || port == 0)
    {
        throw std::runtime_error(
            std::format("PORT: ожидается число от 1 до 65535, получено '{}'", *value));
    }
    return port;
}

std::string readDatabaseUrl()
{
    const std::string_view url = env("POSTGRES_URL").value_or("");
    if (!url.starts_with("postgres://") && !url.starts_with("postgresql://"))
    {
        throw std::runtime_error(
            "POSTGRES_URL: не задан или не начинается с postgres:// или postgresql://");
    }
    return std::string(url);
}

// Адрес вида http(s)://host без '/' на конце. name - для текста ошибки.
std::string readUrl(const char *name, std::string_view url)
{
    if (!url.starts_with("http://") && !url.starts_with("https://"))
    {
        throw std::runtime_error(
            std::format("{}: не задан или не начинается с http:// или https://", name));
    }
    while (url.ends_with('/'))
    {
        url.remove_suffix(1);
    }
    return std::string(url);
}

std::string readAppUrl() { return readUrl("APP_URL", env("APP_URL").value_or("")); }

std::string readHttpBaseUrl(const char *name, std::string_view url)
{
    auto baseUrl = readUrl(name, url);
    const auto hostAndPath = url.substr(url.find("://") + 3);
    const auto authority = hostAndPath.substr(0, hostAndPath.find('/'));
    const std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
    if (authority.empty() || authority.starts_with(':') ||
        url.find_first_of("?#\\ \t\r\n\f\v") != std::string_view::npos || !parsed ||
        curl_url_set(parsed.get(), CURLUPART_URL, baseUrl.c_str(), CURLU_DISALLOW_USER) !=
            CURLUE_OK)
    {
        throw std::runtime_error(
            std::format("{}: ожидается корректный HTTP(S)-адрес без учётных данных, пробелов, "
                        "строки запроса и фрагмента",
                        name));
    }
    return baseUrl;
}

std::string readMediaBaseUrl()
{
    const auto url = env("MEDIA_BASE_URL").value_or("");
    return url.empty() ? "https://image.tmdb.org/t/p" : readHttpBaseUrl("MEDIA_BASE_URL", url);
}

std::optional<MinioConfig> readMinio()
{
    MinioConfig config;
    config.workers = readWorkers("MINIO_PROFILE_WORKERS", config.workers, kMaxMinioWorkers);
    const auto endpoint = env("MINIO_ENDPOINT").value_or("");
    const auto accessKey = env("MINIO_ROOT_USER").value_or("");
    const auto secretKey = env("MINIO_ROOT_PASSWORD").value_or("");
    if (endpoint.empty() && accessKey.empty() && secretKey.empty())
    {
        return std::nullopt;
    }
    if (endpoint.empty() || accessKey.empty() || secretKey.empty())
    {
        throw std::runtime_error(
            "MINIO_ENDPOINT, MINIO_ROOT_USER и MINIO_ROOT_PASSWORD задаются вместе");
    }
    const auto url = readHttpBaseUrl("MINIO_ENDPOINT", endpoint.contains("://")
                                                           ? std::string(endpoint)
                                                           : "http://" + std::string(endpoint));
    if (url.find('/', url.find("://") + 3) != std::string::npos)
    {
        throw std::runtime_error("MINIO_ENDPOINT: ожидается адрес хоста без пути");
    }
    config.endpoint = url;
    config.accessKey = accessKey;
    config.secretKey = secretKey;
    return config;
}

std::string readProfilePhotoBucket()
{
    const auto bucket = env("MINIO_PROFILE_BUCKET").value_or("");
    if (bucket.empty())
    {
        return "profile-photos";
    }
    if (!validMinioBucketName(bucket))
    {
        throw std::runtime_error("MINIO_PROFILE_BUCKET: ожидается имя бакета MinIO");
    }
    return std::string(bucket);
}

SmtpConfig readSmtp()
{
    const std::string_view url = env("SMTP_URL").value_or("");
    if (!url.starts_with("smtp://") && !url.starts_with("smtps://"))
    {
        throw std::runtime_error("SMTP_URL: не задан или не начинается с smtp:// или smtps://");
    }
    // Адрес попадает в заголовок письма From: перевод строки в нём дописал бы чужие заголовки
    const std::string_view from = env("SMTP_FROM").value_or("");
    if (!from.contains('@') || from.find_first_of("\r\n <>") != std::string_view::npos)
    {
        throw std::runtime_error("SMTP_FROM: ожидается адрес вида noreply@dejaview.ru");
    }
    // По http полные ссылки с токенами ушли бы сокращателю открытым текстом
    const std::string_view shortener = env("EMAIL_LINK_SHORTENER").value_or("");
    if (!shortener.empty() && !shortener.starts_with("https://"))
    {
        throw std::runtime_error(
            "EMAIL_LINK_SHORTENER: ожидается адрес https://, например "
            "https://clck.ru/--");
    }
    return SmtpConfig{
        .url = std::string(url),
        .from = std::string(from),
        .user = std::string(env("SMTP_USER").value_or("")),
        .password = std::string(env("SMTP_PASSWORD").value_or("")),
        .linkShortener = shortener.empty() ? "" : readUrl("EMAIL_LINK_SHORTENER", shortener),
    };
}

int readPositiveInt(const char *name, int fallback, int max)
{
    const auto value = env(name);
    if (!value)
    {
        return fallback;
    }
    int number = 0;
    const char *last = value->data() + value->size();
    const auto [end, error] = std::from_chars(value->data(), last, number);
    if (error != std::errc{} || end != last || number <= 0 || number > max)
    {
        throw std::runtime_error(
            std::format("{}: ожидается целое число от 1 до {}, получено '{}'", name, max, *value));
    }
    return number;
}

MlConfig readMl()
{
    MlConfig ml;
    ml.url = readUrl("ML_URL", env("ML_URL").value_or(ml.url));
    ml.maxConcurrent = static_cast<std::size_t>(
        readPositiveInt("ML_MAX_CONCURRENT", static_cast<int>(ml.maxConcurrent)));
    ml.imageTimeout = std::chrono::milliseconds(
        readPositiveInt("ML_IMAGE_TIMEOUT_MS", static_cast<int>(ml.imageTimeout.count())));
    ml.videoTimeout = std::chrono::milliseconds(
        readPositiveInt("ML_VIDEO_TIMEOUT_MS", static_cast<int>(ml.videoTimeout.count())));
    ml.audioTimeout = std::chrono::milliseconds(
        readPositiveInt("ML_AUDIO_TIMEOUT_MS", static_cast<int>(ml.audioTimeout.count())));
    ml.textTimeout = std::chrono::milliseconds(
        readPositiveInt("ML_TEXT_TIMEOUT_MS", static_cast<int>(ml.textTimeout.count())));
    ml.failuresToOpen = readPositiveInt("ML_FAILURES_TO_OPEN", ml.failuresToOpen);
    ml.openFor = std::chrono::milliseconds(
        readPositiveInt("ML_OPEN_FOR_MS", static_cast<int>(ml.openFor.count())));
    return ml;
}
}  // namespace

Config loadConfig()
{
    // Элементы в фигурных скобках вычисляются слева направо: переменные проверяются по порядку.
    auto config = Config{
        .port = readPort(),
        .databaseUrl = readDatabaseUrl(),
        .appUrl = readAppUrl(),
        .smartCaptchaServerKey = std::string(env("SMARTCAPTCHA_SERVER_KEY").value_or("")),
        .smtp = readSmtp(),
        .apiUrl = readUrl("API_URL", env("API_URL").value_or(env("APP_URL").value_or(""))),
        .yandex = {.clientId = std::string(env("OIDC_YANDEX_CLIENT_ID").value_or("")),
                   .clientSecret = std::string(env("OIDC_YANDEX_CLIENT_SECRET").value_or(""))},
        .google = {.clientId = std::string(env("OIDC_GOOGLE_CLIENT_ID").value_or("")),
                   .clientSecret = std::string(env("OIDC_GOOGLE_CLIENT_SECRET").value_or(""))},
        .vk = {.clientId = std::string(env("OIDC_VK_CLIENT_ID").value_or(""))},
        .ml = readMl(),
        .tmdbAccessToken = std::string(env("TMDB_ACCESS_TOKEN").value_or("")),
        .mediaBaseUrl = {},
        .minio = readMinio(),
        .profilePhotoBucket = readProfilePhotoBucket(),
        .catalogImageBucket = std::string(env("MINIO_CATALOG_BUCKET").value_or("")),
    };
    config.catalogMinioWorkers =
        readWorkers("MINIO_CATALOG_WORKERS", config.catalogMinioWorkers, kMaxMinioWorkers);
    config.profilePhotoDecodeWorkers = readWorkers(
        "PROFILE_PHOTO_DECODE_WORKERS", config.profilePhotoDecodeWorkers, kMaxDecodeWorkers);
    if (config.catalogImageBucket.empty())
    {
        config.mediaBaseUrl = readMediaBaseUrl();
        return config;
    }
    if (!config.minio)
    {
        throw std::runtime_error("MINIO_CATALOG_BUCKET: требуется подключение к MinIO");
    }
    if (!validMinioBucketName(config.catalogImageBucket) ||
        config.catalogImageBucket == config.profilePhotoBucket)
    {
        throw std::runtime_error("MINIO_CATALOG_BUCKET: требуется отдельный бакет каталога");
    }
    config.mediaBaseUrl = readHttpBaseUrl("API_URL", config.apiUrl) + kMovieImagePath;
    return config;
}
