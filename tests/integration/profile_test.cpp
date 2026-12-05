#include "profile.hpp"

#include "auth/login.hpp"
#include "auth/session.hpp"
#include "integration/db_test.hpp"
#include "reviews.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>

using namespace drogon;

class ProfileTest : public DbTest
{
  protected:
    HttpResponsePtr profile(const std::map<std::string, std::string> &cookies = {})
    {
        return run(userProfileHandler(db, request(Get, "/api/v1/users/me", {}, cookies)));
    }

    HttpResponsePtr changeUsername(const std::string &username,
                                   const std::map<std::string, std::string> &cookies)
    {
        Json::Value payload;
        payload["username"] = username;
        return run(
            changeUsernameHandler(db, request(Put, "/api/v1/users/me/username", payload, cookies)));
    }

    std::int64_t createViewer()
    {
        const auto user = createUser("viewer", "viewer@example.com");
        db->execSqlSync(
            "INSERT INTO sessions (token_hash, user_id, expires_at) "
            "VALUES (sha256('viewer-session'), $1, now() + interval '1 hour')",
            user);
        return user;
    }

    HttpResponsePtr deleteProfile(const std::map<std::string, std::string> &cookies = {})
    {
        return run(deleteUserProfileHandler(db, request(Delete, "/api/v1/users/me", {}, cookies),
                                            "profile-photos"));
    }

    const std::map<std::string, std::string> viewerCookie{{"dv_session", "viewer-session"}};
};

TEST_F(ProfileTest, DeletingProfileEndsAllSessionsAndPreventsLogin)
{
    const auto viewer = createViewer();
    db->execSqlSync(
        "INSERT INTO sessions (token_hash, user_id, expires_at) "
        "VALUES (sha256('second-session'), $1, now() + interval '1 hour')",
        viewer);
    db->execSqlSync(
        "INSERT INTO oidc_accounts (provider, subject, user_id) VALUES ('google', 'subject', $1)",
        viewer);

    const auto response = deleteProfile(viewerCookie);
    ASSERT_EQ(response->statusCode(), k204NoContent);
    EXPECT_TRUE(response->body().empty());
    EXPECT_EQ(response->getCookie("dv_session").maxAge(), 0);
    EXPECT_EQ(response->getCookie("dv_session").path(), "/api/v1");
    EXPECT_EQ(scalar("SELECT count(*) FROM users"), "0");
    EXPECT_EQ(scalar("SELECT count(*) FROM sessions"), "0");
    EXPECT_EQ(scalar("SELECT count(*) FROM oidc_accounts"), "0");
    EXPECT_EQ(scalar("SELECT details->>'reason' FROM security_events "
                     "WHERE event_type = 'logout' AND user_id IS NULL"),
              "profile_deleted");

    const std::map<std::string, std::string> secondCookie{{"dv_session", "second-session"}};
    for (const auto &cookies : {viewerCookie, secondCookie})
    {
        const auto session =
            run(getSessionHandler(db, request(Get, "/api/v1/auth/session", {}, cookies)));
        ASSERT_EQ(session->statusCode(), k401Unauthorized);
        EXPECT_EQ(body(session)["code"], "SESSION_EXPIRED");
    }
    for (const char *name : {"viewer", "viewer@example.com"})
    {
        SCOPED_TRACE(name);
        Json::Value credentials;
        credentials["login"] = name;
        credentials["password"] = kPassword;
        const auto login =
            run(loginHandler(db, {}, request(Post, "/api/v1/auth/login", credentials)));
        ASSERT_EQ(login->statusCode(), k400BadRequest);
        EXPECT_EQ(body(login)["code"], "AUTH_INVALID_CREDENTIALS");
    }
}

TEST_F(ProfileTest, DeletingProfilePreservesRatingsAndAnonymizesReviews)
{
    const auto viewer = createViewer();
    createUser("other", "other@example.com");
    db->execSqlSync(
        "INSERT INTO movies (movie_id, title, original_title) VALUES (1, 'Film', 'Film')");
    db->execSqlSync("INSERT INTO ratings (user_id, movie_id, score) VALUES ($1, 1, 8)", viewer);
    db->execSqlSync(
        "INSERT INTO reviews (user_id, movie_id, verdict, body) "
        "VALUES ($1, 1, 'positive', repeat('a', 300))",
        viewer);

    ASSERT_EQ(deleteProfile(viewerCookie)->statusCode(), k204NoContent);
    EXPECT_EQ(scalar("SELECT username FROM users"), "other");
    EXPECT_EQ(scalar("SELECT score FROM ratings WHERE movie_id = 1 AND user_id IS NULL"), "8");
    EXPECT_EQ(scalar("SELECT count(*) FROM reviews WHERE movie_id = 1 AND user_id IS NULL"), "1");

    const auto response =
        run(movieReviewsHandler(db, request(Get, "/api/v1/movies/1/reviews"), "1"));
    ASSERT_EQ(response->statusCode(), k200OK);
    const auto reviews = body(response)["reviews"];
    ASSERT_EQ(reviews.size(), 1U);
    EXPECT_TRUE(reviews[0].isMember("username"));
    EXPECT_TRUE(reviews[0]["username"].isNull());
    EXPECT_EQ(reviews[0]["body"].asString(), std::string(300, 'a'));
}

TEST_F(ProfileTest, RequiresValidSessionToDeleteProfile)
{
    createViewer();
    const auto guest = deleteProfile();
    ASSERT_EQ(guest->statusCode(), k401Unauthorized);
    EXPECT_EQ(body(guest)["code"], "SESSION_REQUIRED");

    const auto invalid = deleteProfile({{"dv_session", "missing-session"}});
    ASSERT_EQ(invalid->statusCode(), k401Unauthorized);
    EXPECT_EQ(body(invalid)["code"], "SESSION_EXPIRED");
    EXPECT_EQ(invalid->getCookie("dv_session").maxAge(), 0);
    EXPECT_EQ(profile(viewerCookie)->statusCode(), k200OK);
}

TEST_F(ProfileTest, RejectsProfileDeletionWhenSessionWasRevokedDuringTheRequest)
{
    const auto viewer = createViewer();
    const auto req = request(Delete, "/api/v1/users/me", {}, viewerCookie);
    run(resolveSession(db, req));
    db->execSqlSync("DELETE FROM sessions WHERE user_id = $1", viewer);

    const auto response = run(deleteUserProfileHandler(db, req, "profile-photos"));
    ASSERT_EQ(response->statusCode(), k401Unauthorized);
    EXPECT_EQ(body(response)["code"], "SESSION_EXPIRED");
    EXPECT_EQ(response->getCookie("dv_session").maxAge(), 0);
    EXPECT_EQ(scalar("SELECT username FROM users"), "viewer");
}

TEST_F(ProfileTest, ReturnsRegistrationDataAndZeroStatsForEmptyProfile)
{
    const auto viewer = createViewer();
    db->execSqlSync(
        "UPDATE users SET birth_year = 1998, created_at = '2026-09-28 19:00:00+07' "
        "WHERE user_id = $1",
        viewer);

    const auto response = profile(viewerCookie);
    ASSERT_EQ(response->statusCode(), k200OK);
    EXPECT_EQ(response->getHeader("cache-control"), "no-store");
    const auto json = body(response);
    EXPECT_EQ(json["username"], "viewer");
    EXPECT_EQ(json["birth_year"], 1998);
    EXPECT_EQ(json["registered_at"], "2026-09-28T12:00:00Z");
    const auto &stats = json["stats"];
    ASSERT_TRUE(stats["watched_count"].isIntegral());
    ASSERT_TRUE(stats["ratings_count"].isIntegral());
    ASSERT_TRUE(stats["average_rating"].isNumeric());
    ASSERT_TRUE(stats["reviews_count"].isIntegral());
    EXPECT_EQ(stats["watched_count"].asInt64(), 0);
    EXPECT_EQ(stats["ratings_count"].asInt64(), 0);
    EXPECT_DOUBLE_EQ(stats["average_rating"].asDouble(), 0.0);
    EXPECT_EQ(stats["reviews_count"].asInt64(), 0);
}

TEST_F(ProfileTest, CountsWatchedMoviesAndOnlyTheOwnersRatingsAndReviews)
{
    const auto viewer = createViewer();
    const auto other = createUser("other", "other@example.com");
    db->execSqlSync(
        "INSERT INTO movies (movie_id, title, original_title) "
        "VALUES (1, 'First', 'First'), (2, 'Second', 'Second'), (3, 'Third', 'Third')");
    db->execSqlSync(
        "INSERT INTO user_movie_lists (user_id, list_type, movie_id) "
        "VALUES ($1, 'watched', 1), ($1, 'want_to_watch', 2), ($2, 'watched', 1)",
        viewer, other);
    db->execSqlSync(
        "INSERT INTO ratings (user_id, movie_id, score) "
        "VALUES ($1, 1, 8), ($1, 3, 9), ($2, 1, 2)",
        viewer, other);
    db->execSqlSync(
        "INSERT INTO reviews (user_id, movie_id, verdict, body) "
        "VALUES ($1, 3, 'positive', repeat('a', 300)), "
        "($2, 1, 'negative', repeat('b', 300))",
        viewer, other);

    const auto response = profile(viewerCookie);
    ASSERT_EQ(response->statusCode(), k200OK);
    const auto stats = body(response)["stats"];
    EXPECT_EQ(stats["watched_count"].asInt64(), 1);
    EXPECT_EQ(stats["ratings_count"].asInt64(), 2);
    EXPECT_DOUBLE_EQ(stats["average_rating"].asDouble(), 8.5);
    EXPECT_EQ(stats["reviews_count"].asInt64(), 1);
}

TEST_F(ProfileTest, RequiresSessionForGuest)
{
    const auto response = profile();
    ASSERT_EQ(response->statusCode(), k401Unauthorized);
    EXPECT_EQ(body(response)["code"], "SESSION_REQUIRED");
}

TEST_F(ProfileTest, ClearsInvalidSessionCookie)
{
    const auto response = profile({{"dv_session", "missing-session"}});
    ASSERT_EQ(response->statusCode(), k401Unauthorized);
    EXPECT_EQ(body(response)["code"], "SESSION_EXPIRED");
    EXPECT_EQ(response->getCookie("dv_session").maxAge(), 0);
}

TEST_F(ProfileTest, RejectsExpiredSessionStillStoredInDatabase)
{
    const auto viewer = createViewer();
    db->execSqlSync(
        "UPDATE sessions SET created_at = now() - interval '2 hours', "
        "expires_at = now() - interval '1 hour' WHERE user_id = $1",
        viewer);

    const auto response = profile(viewerCookie);
    ASSERT_EQ(response->statusCode(), k401Unauthorized);
    EXPECT_EQ(body(response)["code"], "SESSION_EXPIRED");
    EXPECT_EQ(response->getCookie("dv_session").maxAge(), 0);
    EXPECT_FALSE(body(response).isMember("username"));
}

TEST_F(ProfileTest, ReturnsGenericErrorIfAccountDisappearsAfterSessionResolution)
{
    const auto viewer = createViewer();
    auto req = request(Get, "/api/v1/users/me", {}, viewerCookie);
    run(resolveSession(db, req));
    db->execSqlSync("DELETE FROM users WHERE user_id = $1", viewer);

    const auto response = run(userProfileHandler(db, req));
    ASSERT_EQ(response->statusCode(), k500InternalServerError);
    const auto json = body(response);
    EXPECT_EQ(json["code"], "INTERNAL_ERROR");
    EXPECT_FALSE(json.isMember("username"));
    EXPECT_FALSE(json.isMember("stats"));
}

TEST_F(ProfileTest, SavesUsernameAndShowsItInProfileAndExistingSessions)
{
    const auto viewer = createViewer();
    db->execSqlSync(
        "INSERT INTO sessions (token_hash, user_id, expires_at) "
        "VALUES (sha256('second-session'), $1, now() + interval '1 hour')",
        viewer);

    const auto response = changeUsername("Viewer_42", viewerCookie);
    ASSERT_EQ(response->statusCode(), k204NoContent);
    EXPECT_TRUE(response->body().empty());

    const auto updated = profile(viewerCookie);
    ASSERT_EQ(updated->statusCode(), k200OK);
    EXPECT_EQ(body(updated)["username"], "Viewer_42");
    const auto session = run(getSessionHandler(
        db, request(Get, "/api/v1/auth/session", {}, {{"dv_session", "second-session"}})));
    ASSERT_EQ(session->statusCode(), k200OK);
    EXPECT_EQ(body(session)["user"]["username"], "Viewer_42");
}

TEST_F(ProfileTest, AcceptsSavingTheSameUsernameAndChangingOnlyItsCase)
{
    createViewer();
    EXPECT_EQ(changeUsername("viewer", viewerCookie)->statusCode(), k204NoContent);
    EXPECT_EQ(changeUsername("VIEWER", viewerCookie)->statusCode(), k204NoContent);
    EXPECT_EQ(body(profile(viewerCookie))["username"], "VIEWER");
}

TEST_F(ProfileTest, RejectsShortLongAndInvalidUsernames)
{
    createViewer();
    const std::pair<std::string, std::string_view> cases[]{
        {"ab", "Имя пользователя должно содержать не менее 3 символов"},
        {std::string(31, 'a'), "Имя пользователя должно содержать не более 30 символов"},
        {"new-name",
         "Имя пользователя может содержать только латинские буквы, цифры и "
         "нижнее подчёркивание"},
    };
    for (const auto &[username, message] : cases)
    {
        SCOPED_TRACE(username);
        const auto response = changeUsername(username, viewerCookie);
        ASSERT_EQ(response->statusCode(), k400BadRequest);
        const auto json = body(response);
        EXPECT_EQ(json["code"], "AUTH_VALIDATION_ERROR");
        EXPECT_EQ(json["field"], "username");
        EXPECT_EQ(json["message"].asString(), message);
    }
    EXPECT_EQ(body(profile(viewerCookie))["username"], "viewer");
}

TEST_F(ProfileTest, RejectsUsernameTakenByAnotherUserRegardlessOfCase)
{
    createViewer();
    createUser("Already_Taken", "other@example.com");

    const auto response = changeUsername("already_taken", viewerCookie);
    ASSERT_EQ(response->statusCode(), k409Conflict);
    const auto json = body(response);
    EXPECT_EQ(json["code"], "AUTH_USERNAME_TAKEN");
    EXPECT_EQ(json["message"], "Это имя пользователя уже занято");
    EXPECT_EQ(json["field"], "username");
    EXPECT_EQ(body(profile(viewerCookie))["username"], "viewer");
    EXPECT_EQ(scalar("SELECT username FROM users WHERE email = 'other@example.com'"),
              "Already_Taken");
}

TEST_F(ProfileTest, RejectsUsernameChangeWithoutAValidSession)
{
    createViewer();
    const auto guest = changeUsername("Viewer_42", {});
    ASSERT_EQ(guest->statusCode(), k401Unauthorized);
    EXPECT_EQ(body(guest)["code"], "SESSION_REQUIRED");

    const auto invalid = changeUsername("Viewer_42", {{"dv_session", "missing-session"}});
    ASSERT_EQ(invalid->statusCode(), k401Unauthorized);
    EXPECT_EQ(body(invalid)["code"], "SESSION_EXPIRED");
    EXPECT_EQ(invalid->getCookie("dv_session").maxAge(), 0);
    EXPECT_EQ(body(profile(viewerCookie))["username"], "viewer");
}

TEST_F(ProfileTest, RejectsUsernameChangeWithAnInvalidBody)
{
    createViewer();
    const auto notAnObject = run(changeUsernameHandler(
        db, request(Put, "/api/v1/users/me/username", Json::arrayValue, viewerCookie)));
    ASSERT_EQ(notAnObject->statusCode(), k400BadRequest);
    EXPECT_EQ(body(notAnObject)["code"], "AUTH_VALIDATION_ERROR");
    EXPECT_TRUE(body(notAnObject)["field"].isNull());

    Json::Value payload;
    payload["username"] = 123;
    const auto notAString = run(changeUsernameHandler(
        db, request(Put, "/api/v1/users/me/username", payload, viewerCookie)));
    ASSERT_EQ(notAString->statusCode(), k400BadRequest);
    EXPECT_EQ(body(notAString)["code"], "AUTH_VALIDATION_ERROR");
    EXPECT_EQ(body(notAString)["field"], "username");
    EXPECT_EQ(body(profile(viewerCookie))["username"], "viewer");
}

TEST_F(ProfileTest, RejectsUsernameChangeIfTheAccountWasBlockedDuringTheRequest)
{
    const auto viewer = createViewer();
    Json::Value payload;
    payload["username"] = "Viewer_42";
    auto req = request(Put, "/api/v1/users/me/username", payload, viewerCookie);
    run(resolveSession(db, req));
    db->execSqlSync("UPDATE users SET status = 'blocked' WHERE user_id = $1", viewer);

    const auto response = run(changeUsernameHandler(db, req));
    ASSERT_EQ(response->statusCode(), k500InternalServerError);
    EXPECT_EQ(body(response)["code"], "INTERNAL_ERROR");
    EXPECT_EQ(scalar("SELECT username FROM users WHERE email = 'viewer@example.com'"), "viewer");
}
