#include "profile_photo.hpp"

#include "auth/session.hpp"
#include "integration/db_test.hpp"
#include "profile.hpp"
#include "profile_photo_samples.hpp"
#include "storage/minio.hpp"

#include <cstdint>
#include <cstdlib>
#include <future>
#include <latch>
#include <map>
#include <memory>
#include <string>
#include <string_view>

using namespace drogon;

namespace
{
const std::string kPath = "/api/v1/users/me/avatar";
const std::string kApiUrl = "https://api.example.test";
constexpr std::string_view kBoundary = "----dv-profile-boundary";

class ProfilePhotoTest : public DbTest
{
  protected:
    void SetUp() override
    {
        DbTest::SetUp();
        if (IsSkipped())
        {
            return;
        }
        db->execSqlSync("TRUNCATE profile_photo_cleanup");
        settings.bucket = "profile-photos";
        settings.apiUrl = kApiUrl;
    }

    std::map<std::string, std::string> signIn(const std::string &name)
    {
        const auto id = createUser(name, name + "@example.test");
        const auto session = run(createSession(db, request(Post, "/"), id));
        return {{"dv_session", session.token}};
    }

    static std::string filePart(std::string_view bytes, std::string_view field = "file")
    {
        std::string part = "--" + std::string(kBoundary);
        part += "\r\nContent-Disposition: form-data; name=\"";
        part += field;
        part += "\"; filename=\"upload.dat\"\r\nContent-Type: application/octet-stream\r\n\r\n";
        part += bytes;
        part += "\r\n";
        return part;
    }

    HttpResponsePtr put(std::string multipart, const std::map<std::string, std::string> &cookies)
    {
        auto req = request(Put, kPath, {}, cookies);
        req->addHeader("Content-Type", "multipart/form-data; boundary=" + std::string(kBoundary));
        req->setBody(multipart + "--" + std::string(kBoundary) + "--\r\n");
        return run(putProfilePhotoHandler(db, req, settings));
    }

    HttpResponsePtr get(const std::map<std::string, std::string> &cookies)
    {
        return run(getProfilePhotoHandler(db, request(Get, kPath, {}, cookies), settings));
    }

    HttpResponsePtr remove(const std::map<std::string, std::string> &cookies)
    {
        return run(deleteProfilePhotoHandler(db, request(Delete, kPath, {}, cookies), settings));
    }

    HttpResponsePtr profile(const std::map<std::string, std::string> &cookies)
    {
        return run(userProfileHandler(db, request(Get, "/api/v1/users/me", {}, cookies), kApiUrl));
    }

    HttpResponsePtr session(const std::map<std::string, std::string> &cookies)
    {
        return run(
            getSessionHandler(db, request(Get, "/api/v1/auth/session", {}, cookies), kApiUrl));
    }

    std::shared_ptr<Minio> fakeStorage()
    {
        return std::make_shared<Minio>(MinioConfig{fakeUrl, "test-access", "test-secret"});
    }

    bool useLocalMinio()
    {
        const char *endpoint = std::getenv("TEST_MINIO_ENDPOINT");
        if (!endpoint)
        {
            return false;
        }
        settings.storage =
            std::make_shared<Minio>(MinioConfig{endpoint, "profile-test", "profile-test-local"});
        return true;
    }

    ProfilePhotoSettings settings;
};
}  // namespace

TEST_F(ProfilePhotoTest, RequiresSessionBeforeReadingOrMutatingPhoto)
{
    const auto expired = signIn("visitor");
    db->execSqlSync(
        "UPDATE sessions SET created_at = now() - interval '2 hours', "
        "expires_at = now() - interval '1 hour'");

    for (const auto &response : {put("", {}), get({}), remove({})})
    {
        EXPECT_EQ(response->statusCode(), k401Unauthorized);
        EXPECT_EQ(body(response)["code"], "SESSION_REQUIRED");
    }
    for (const auto &response : {put("", expired), get(expired), remove(expired)})
    {
        EXPECT_EQ(response->statusCode(), k401Unauthorized);
        EXPECT_EQ(body(response)["code"], "SESSION_EXPIRED");
    }
}

TEST_F(ProfilePhotoTest, RejectsInvalidMultipartAndWrongFileField)
{
    const auto cookies = signIn("viewer");
    const auto invalid = run(putProfilePhotoHandler(
        db, request(Put, kPath, Json::Value(Json::objectValue), cookies), settings));
    auto emptyBoundary = request(Put, kPath, {}, cookies);
    emptyBoundary->addHeader("Content-Type", "multipart/form-data; boundary=");
    emptyBoundary->setBody("malformed");
    const auto invalidBoundary = run(putProfilePhotoHandler(db, emptyBoundary, settings));
    for (const auto &response :
         {invalid, invalidBoundary, put("", cookies), put(filePart("", "file"), cookies),
          put(filePart("data", "other"), cookies)})
    {
        EXPECT_EQ(response->statusCode(), k400BadRequest);
        EXPECT_EQ(body(response)["code"], "FILE_REQUIRED");
        EXPECT_EQ(body(response)["field"], "file");
    }
    const auto response = put(filePart("first") + filePart("second"), cookies);
    EXPECT_EQ(response->statusCode(), k400BadRequest);
    EXPECT_EQ(body(response)["code"], "TOO_MANY_FILES");
}

TEST_F(ProfilePhotoTest, ReportsUnsupportedFormatFromBytes)
{
    const auto cookies = signIn("viewer");
    const auto response = put(filePart("plain text"), cookies);
    EXPECT_EQ(response->statusCode(), k415UnsupportedMediaType);
    EXPECT_EQ(body(response)["code"], "UNSUPPORTED_FORMAT");
    EXPECT_EQ(
        body(response)["message"],
        "Неподдерживаемый формат файла. Пожалуйста, загрузите изображение в формате JPG или PNG.");
}

TEST_F(ProfilePhotoTest, ReportsOversizedFileBeforeFormat)
{
    const auto cookies = signIn("viewer");
    const auto response = put(filePart(std::string(5 * 1024 * 1024 + 1, 'x')), cookies);
    EXPECT_EQ(response->statusCode(), k413RequestEntityTooLarge);
    EXPECT_EQ(body(response)["code"], "FILE_TOO_LARGE");
    EXPECT_EQ(body(response)["message"], "Файл слишком большой. Максимальный размер — 5 МБ.");
}

TEST_F(ProfilePhotoTest, ReportsInvalidDimensionsAndCorruption)
{
    const auto cookies = signIn("viewer");
    const auto rectangular = put(filePart(profilePng(200, 201)), cookies);
    EXPECT_EQ(static_cast<int>(rectangular->statusCode()), 422);
    EXPECT_EQ(body(rectangular)["code"], "INVALID_IMAGE_DIMENSIONS");
    EXPECT_EQ(body(rectangular)["message"],
              "Неподходящее разрешение. Минимальное разрешение — 200x200 пикселей, максимальное — "
              "1024x1024 пикселя.");

    auto image = profilePng(200, 200);
    image.resize(image.size() / 2);
    const auto corrupted = put(filePart(image), cookies);
    EXPECT_EQ(static_cast<int>(corrupted->statusCode()), 422);
    EXPECT_EQ(body(corrupted)["code"], "FILE_CORRUPTED");
}

TEST_F(ProfilePhotoTest, FailedUploadPreservesExistingPhotoAndSchedulesCleanup)
{
    const auto cookies = signIn("viewer");
    db->execSqlSync("UPDATE users SET avatar_key = 'previous'");
    settings.storage = fakeStorage();

    const auto response = put(filePart(profilePng(200, 200)), cookies);
    EXPECT_EQ(response->statusCode(), k500InternalServerError);
    EXPECT_EQ(body(response)["code"], "INTERNAL_ERROR");
    EXPECT_EQ(scalar("SELECT avatar_key FROM users"), "previous");
    EXPECT_EQ(scalar("SELECT count(*) FROM profile_photo_cleanup WHERE object_key <> 'previous'"),
              "1");
}
