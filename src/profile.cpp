#include "profile.hpp"

#include "auth/http_common.hpp"
#include "auth/session.hpp"
#include "auth/validation.hpp"
#include "error_response.hpp"
#include "profile_photo.hpp"

#include <drogon/orm/Exception.h>
#include <json/value.h>
#include <trantor/utils/Logger.h>

#include <string>
#include <string_view>

drogon::Task<drogon::HttpResponsePtr> userProfileHandler(drogon::orm::DbClientPtr db,
                                                         drogon::HttpRequestPtr req,
                                                         std::string apiUrl)
{
    const auto user = co_await requireSession(db, req);
    if (!user)
    {
        co_return user.error();
    }

    const auto result = co_await db->execSqlCoro(
        R"sql(
        SELECT u.username, u.birth_year, u.avatar_key,
               to_char(u.created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS"Z"') AS registered_at,
               (SELECT count(*) FROM user_movie_lists
                WHERE user_id = u.user_id AND list_type = 'watched') AS watched_count,
               r.ratings_count, r.average_rating,
               (SELECT count(*) FROM reviews WHERE user_id = u.user_id) AS reviews_count
        FROM users u
        CROSS JOIN LATERAL (
            SELECT count(*) AS ratings_count, coalesce(avg(score), 0) AS average_rating
            FROM ratings WHERE user_id = u.user_id
        ) r
        WHERE u.user_id = $1
        )sql",
        user->userId);
    if (result.empty())
    {
        LOG_WARN << "профиль владельца сессии не найден: " << user->userId;
        co_return internalError();
    }

    const auto row = result[0];
    Json::Value body(Json::objectValue);
    body["username"] = row["username"].as<std::string>();
    body["birth_year"] = row["birth_year"].as<int>();
    body["registered_at"] = row["registered_at"].as<std::string>();
    if (const auto key = row["avatar_key"].as<std::string>(); !key.empty())
    {
        body["avatar_url"] = profilePhotoUrl(apiUrl, key);
    }
    auto &stats = body["stats"];
    stats["watched_count"] = row["watched_count"].as<Json::Int64>();
    stats["ratings_count"] = row["ratings_count"].as<Json::Int64>();
    stats["average_rating"] = row["average_rating"].as<double>();
    stats["reviews_count"] = row["reviews_count"].as<Json::Int64>();

    auto response = drogon::HttpResponse::newHttpJsonResponse(body);
    response->addHeader("cache-control", "no-store");
    co_return response;
}

drogon::Task<drogon::HttpResponsePtr> changeUsernameHandler(drogon::orm::DbClientPtr db,
                                                            drogon::HttpRequestPtr req)
{
    const auto user = co_await requireSession(db, req);
    if (!user)
    {
        co_return user.error();
    }
    const auto *json = jsonBody(req);
    if (!json)
    {
        co_return malformedBody();
    }
    const auto username = stringField(*json, "username");
    if (const auto error = validateUsername(username))
    {
        co_return fieldErrorResponse(*error);
    }

    try
    {
        const auto result = co_await db->execSqlCoro(
            "UPDATE users SET username = $2 WHERE user_id = $1 AND status = 'active'", user->userId,
            username);
        if (result.affectedRows() == 0)
        {
            LOG_WARN << "Смена имени: отсутствует активный владелец " << user->userId;
            co_return internalError();
        }
    }
    catch (const drogon::orm::DrogonDbException &e)
    {
        if (std::string_view(e.base().what()).contains("\"users_username_key\""))
        {
            co_return errorResponse(drogon::k409Conflict, "AUTH_USERNAME_TAKEN",
                                    "Это имя пользователя уже занято", "username");
        }
        throw;
    }
    co_return drogon::HttpResponse::newHttpResponse(drogon::k204NoContent, drogon::CT_NONE);
}
