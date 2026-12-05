#include "profile_photo.hpp"

#include "auth/session.hpp"
#include "integration/db_test.hpp"
#include "integration/image_test_support.hpp"
#include "integration/storage_test_fixture.hpp"
#include "profile.hpp"
#include "profile_photo_samples.hpp"
#include "storage/minio.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <latch>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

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

TEST_F(ProfilePhotoTest, StorageServesTwentyConcurrentReads)
{
    constexpr std::size_t clients = 20;
    fakeReplyAfterBatch("/profile-photos/picture.jpg", clients, "image bytes");
    const auto storage = fakeStorage();
    std::latch start{1};
    std::vector<std::future<std::expected<MinioObject, MinioError>>> results;
    for (std::size_t index = 0; index < clients; ++index)
    {
        results.push_back(std::async(std::launch::async,
                                     [&]
                                     {
                                         start.wait();
                                         return run(
                                             storage->get("profile-photos", "picture.jpg", 64));
                                     }));
    }
    start.count_down();
    for (auto &future : results)
    {
        const auto result = future.get();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->body, "image bytes");
    }
}

TEST_F(ProfilePhotoTest, StorageRejectsOverflowAndDrainsQueuedReads)
{
    constexpr std::size_t clients = 5;
    const std::string path = "/profile-photos/picture.jpg";
    fakeReplyAfterBatch(path, 0, "queued image");
    const auto storage = std::make_shared<Minio>(MinioConfig{
        .endpoint = fakeUrl, .accessKey = "test-access", .secretKey = "test-secret", .workers = 2});
    std::promise<void> saturated;
    std::atomic_flag notified;
    std::latch start{1};
    std::vector<std::future<std::expected<MinioObject, MinioError>>> results;
    for (std::size_t index = 0; index < clients; ++index)
    {
        results.push_back(std::async(
            std::launch::async,
            [&]
            {
                start.wait();
                auto result = run(storage->get("profile-photos", "picture.jpg", 64));
                if (!result && result.error() == MinioError::Busy && !notified.test_and_set())
                {
                    saturated.set_value();
                }
                return result;
            }));
    }
    start.count_down();
    const auto overflow = saturated.get_future().wait_for(std::chrono::seconds(3));
    releaseFakeBatch(path);
    EXPECT_EQ(overflow, std::future_status::ready);
    std::size_t rejected = 0;
    for (auto &future : results)
    {
        const auto result = future.get();
        if (result)
        {
            EXPECT_EQ(result->body, "queued image");
        }
        else
        {
            EXPECT_EQ(result.error(), MinioError::Busy);
            ++rejected;
        }
    }
    EXPECT_EQ(rejected, 1U);
    EXPECT_TRUE(run(storage->get("profile-photos", "picture.jpg", 64)).has_value());
}

TEST_F(ProfilePhotoTest, StorageTimesOutAndReusesItsWorker)
{
    const std::string path = "/profile-photos/picture.jpg";
    fakeReplyAfterBatch(path, 0, "delayed");
    const auto storage = std::make_shared<Minio>(MinioConfig{
        .endpoint = fakeUrl, .accessKey = "test-access", .secretKey = "test-secret", .workers = 1});
    const auto delayed = run(storage->get("profile-photos", "picture.jpg", 64));
    releaseFakeBatch(path);
    ASSERT_FALSE(delayed);
    EXPECT_EQ(delayed.error(), MinioError::Unavailable);
    EXPECT_TRUE(run(storage->get("profile-photos", "picture.jpg", 64)).has_value());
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

TEST_F(ProfilePhotoTest, DeletesOnlyOwnPhotoAndRetriesPhysicalDeletion)
{
    const auto viewer = signIn("viewer");
    const auto other = signIn("other");
    db->execSqlSync("UPDATE users SET avatar_key = username || '-photo'");

    EXPECT_EQ(get(other)->statusCode(), k500InternalServerError);
    EXPECT_EQ(body(profile(viewer))["avatar_url"], kApiUrl + kPath + "?v=viewer-photo");
    EXPECT_EQ(body(session(viewer))["user"]["avatar_url"], kApiUrl + kPath + "?v=viewer-photo");
    EXPECT_EQ(remove(viewer)->statusCode(), k204NoContent);
    EXPECT_EQ(remove(viewer)->statusCode(), k204NoContent);
    EXPECT_EQ(get(viewer)->statusCode(), k404NotFound);
    EXPECT_FALSE(body(profile(viewer)).isMember("avatar_url"));
    EXPECT_TRUE(body(session(viewer))["user"]["avatar_url"].isNull());
    EXPECT_EQ(scalar("SELECT avatar_key FROM users WHERE username = 'other'"), "other-photo");
    EXPECT_EQ(scalar("SELECT object_key FROM profile_photo_cleanup"), "viewer-photo");

    settings.storage = fakeStorage();
    fakeReply("/profile-photos/viewer-photo", k503ServiceUnavailable, "{}");
    processProfilePhotoCleanup(db, *settings.storage);
    EXPECT_EQ(scalar("SELECT count(*) FROM profile_photo_cleanup WHERE retry_at > now()"), "1");
    const auto attempted = fakeReceived("/profile-photos/viewer-photo");
    ASSERT_TRUE(attempted);
    EXPECT_EQ(attempted->method(), Delete);
}

TEST_F(ProfilePhotoTest, DeletingProfileQueuesOnlyItsCurrentPhoto)
{
    const auto viewer = signIn("viewer");
    signIn("other");
    db->execSqlSync("UPDATE users SET avatar_key = username || '-photo'");

    const auto response = run(deleteUserProfileHandler(
        db, request(Delete, "/api/v1/users/me", {}, viewer), settings.bucket));
    ASSERT_EQ(response->statusCode(), k204NoContent);
    EXPECT_EQ(scalar("SELECT avatar_key FROM users"), "other-photo");
    EXPECT_EQ(
        scalar("SELECT object_key FROM profile_photo_cleanup WHERE bucket = 'profile-photos'"),
        "viewer-photo");

    settings.storage = fakeStorage();
    fakeReply("/profile-photos/viewer-photo", k204NoContent, "");
    processProfilePhotoCleanup(db, *settings.storage);
    const auto attempted = fakeReceived("/profile-photos/viewer-photo");
    ASSERT_TRUE(attempted);
    EXPECT_EQ(attempted->method(), Delete);
    EXPECT_EQ(scalar("SELECT count(*) FROM profile_photo_cleanup"), "0");
}

TEST_F(ProfilePhotoTest, UploadsReadsReplacesAndDeletesAgainstMinio)
{
    if (!useLocalMinio())
    {
        GTEST_SKIP() << "TEST_MINIO_ENDPOINT не задан";
    }
    const auto viewer = signIn("viewer");
    const auto other = signIn("other");

    const auto png = profilePngWithSize(5 * 1024 * 1024);
    const auto uploaded = put(filePart(png), viewer);
    ASSERT_EQ(uploaded->statusCode(), k200OK);
    const auto firstUrl = body(uploaded)["avatar_url"];
    EXPECT_EQ(firstUrl, body(profile(viewer))["avatar_url"]);
    EXPECT_EQ(firstUrl, body(session(viewer))["user"]["avatar_url"]);
    const auto firstKey = scalar("SELECT avatar_key FROM users WHERE username = 'viewer'");
    const auto downloaded = get(viewer);
    EXPECT_EQ(downloaded->statusCode(), k200OK);
    EXPECT_EQ(downloaded->getHeader("cache-control"), "no-store");
    EXPECT_EQ(downloaded->contentType(), CT_IMAGE_PNG);
    EXPECT_EQ(readImage(downloaded), png);
    EXPECT_EQ(get(other)->statusCode(), k404NotFound);

    const auto jpeg = profileJpeg(200);
    const auto replaced = put(filePart(jpeg), viewer);
    ASSERT_EQ(replaced->statusCode(), k200OK);
    EXPECT_NE(body(replaced)["avatar_url"], firstUrl);
    const auto downloadedJpeg = get(viewer);
    EXPECT_EQ(downloadedJpeg->statusCode(), k200OK);
    EXPECT_EQ(downloadedJpeg->contentType(), CT_IMAGE_JPG);
    EXPECT_EQ(readImage(downloadedJpeg), jpeg);
    processProfilePhotoCleanup(db, *settings.storage);
    const auto oldObject = run(settings.storage->get(settings.bucket, firstKey, png.size()));
    ASSERT_FALSE(oldObject);
    EXPECT_EQ(oldObject.error(), MinioError::NotFound);

    const auto secondKey = scalar("SELECT avatar_key FROM users WHERE username = 'viewer'");
    const auto removed = remove(viewer);
    EXPECT_EQ(removed->statusCode(), k204NoContent);
    EXPECT_TRUE(removed->body().empty());
    EXPECT_EQ(get(viewer)->statusCode(), k404NotFound);
    processProfilePhotoCleanup(db, *settings.storage);
    const auto deleted = run(settings.storage->get(settings.bucket, secondKey, jpeg.size()));
    ASSERT_FALSE(deleted);
    EXPECT_EQ(deleted.error(), MinioError::NotFound);
    EXPECT_EQ(scalar("SELECT count(*) FROM profile_photo_cleanup"), "0");
}

TEST_F(ProfilePhotoTest, ConcurrentReplaceAndDeleteNeverScheduleTheActivePhotoForCleanup)
{
    if (!useLocalMinio())
    {
        GTEST_SKIP() << "TEST_MINIO_ENDPOINT не задан";
    }
    const auto viewer = signIn("viewer");
    ASSERT_EQ(put(filePart(profilePng(200, 200)), viewer)->statusCode(), k200OK);
    const auto replacement = profileJpeg(201);
    std::latch start{1};
    auto replace = std::async(std::launch::async,
                              [&]
                              {
                                  start.wait();
                                  return put(filePart(replacement), viewer);
                              });
    auto erase = std::async(std::launch::async,
                            [&]
                            {
                                start.wait();
                                return remove(viewer);
                            });
    start.count_down();
    ASSERT_EQ(replace.get()->statusCode(), k200OK);
    ASSERT_EQ(erase.get()->statusCode(), k204NoContent);

    EXPECT_EQ(scalar("SELECT count(*) FROM profile_photo_cleanup c JOIN users u "
                     "ON c.object_key = u.avatar_key"),
              "0");
    const auto current = get(viewer);
    if (scalar("SELECT avatar_key FROM users").empty())
    {
        EXPECT_EQ(current->statusCode(), k404NotFound);
    }
    else
    {
        EXPECT_EQ(current->statusCode(), k200OK);
        EXPECT_EQ(readImage(current), replacement);
    }
    EXPECT_EQ(remove(viewer)->statusCode(), k204NoContent);
    processProfilePhotoCleanup(db, *settings.storage);
    processProfilePhotoCleanup(db, *settings.storage);
    EXPECT_EQ(scalar("SELECT count(*) FROM profile_photo_cleanup"), "0");
}

TEST_F(ProfilePhotoTest, TwentyUsersCanUploadReadAndReplaceTheirPhotos)
{
    settings.storage = fakeStorage();
    fakeObjectStore(settings.bucket);
    constexpr std::size_t clients = 20;
    std::vector<std::map<std::string, std::string>> sessions;
    std::vector<std::string> initial;
    std::vector<std::string> replacements;
    for (std::size_t index = 0; index < clients; ++index)
    {
        sessions.push_back(signIn("viewer" + std::to_string(index)));
        const auto side = 200 + static_cast<unsigned>(index);
        initial.push_back(profileJpeg(static_cast<int>(side)));
        replacements.push_back(profilePng(side, side));
    }

    const auto parallel = [&](auto operation)
    {
        std::latch start{1};
        std::vector<std::future<bool>> results;
        for (std::size_t index = 0; index < clients; ++index)
        {
            results.push_back(std::async(std::launch::async,
                                         [&, index]
                                         {
                                             start.wait();
                                             return operation(index);
                                         }));
        }
        start.count_down();
        for (std::size_t index = 0; index < clients; ++index)
        {
            SCOPED_TRACE(index);
            EXPECT_TRUE(results[index].get());
        }
    };

    parallel([&](std::size_t index)
             { return put(filePart(initial[index]), sessions[index])->statusCode() == k200OK; });
    parallel([&](std::size_t index) { return readImage(get(sessions[index])) == initial[index]; });
    parallel(
        [&](std::size_t index)
        { return put(filePart(replacements[index]), sessions[index])->statusCode() == k200OK; });
    parallel(
        [&](std::size_t index)
        {
            const auto current = get(sessions[index]);
            return current->statusCode() == k200OK &&
                   current->getHeader("cache-control") == "no-store" &&
                   readImage(current) == replacements[index];
        });
}
