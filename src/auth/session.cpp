#include "auth/session.hpp"

#include "auth/crypto.hpp"
#include "auth/security_log.hpp"
#include "error_response.hpp"
#include "movies/media.hpp"
#include "profile_photo.hpp"

#include <drogon/drogon.h>

#include <exception>
#include <utility>

using namespace drogon;

namespace
{
constexpr int kSessionSeconds = 24 * 60 * 60;  // #17094 п. 1.3

// Время окончания в формате SessionInfo.expires_at: '2026-09-28T12:00:00Z'.
constexpr const char *kExpiresAtSql =
    "to_char(s.expires_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"') AS expires_at";

SessionUser toSessionUser(const orm::Row &row)
{
    return {.userId = row["user_id"].as<std::int64_t>(),
            .username = row["username"].as<std::string>(),
            .hasPassword = row["has_password"].as<bool>(),
            .expiresAt = row["expires_at"].as<std::string>(),
            .avatarKey = row["avatar_key"].as<std::string>()};
}

Json::Value sessionInfo(const SessionUser &user, std::string_view apiUrl)
{
    Json::Value body;
    body["user"]["username"] = user.username;
    body["user"]["avatar_url"] = user.avatarKey.empty()
                                     ? Json::Value()
                                     : Json::Value(profilePhotoUrl(apiUrl, user.avatarKey));
    body["user"]["has_password"] = user.hasPassword;
    body["expires_at"] = user.expiresAt;
    return body;
}

// Атрибуты запроса, которые заполняет resolveSession
constexpr const char *kResolved = "dv.session.resolved";
constexpr const char *kUser = "dv.session.user";

bool hasValidSession(const HttpRequestPtr &req) { return req->attributes()->find(kUser); }

// Сессия по cookie без побочных эффектов: пользователь или ответ 401, журнал не пишется.
Task<std::expected<SessionUser, HttpResponsePtr>> checkSession(orm::DbClientPtr db,
                                                               HttpRequestPtr req)
{
    if (req->getCookie("dv_session").empty())
    {
        co_return std::unexpected(
            errorResponse(k401Unauthorized, "SESSION_REQUIRED", "Войдите, чтобы продолжить"));
    }
    const auto user = co_await currentUser(db, req);
    if (!user)
    {
        co_return std::unexpected(sessionExpiredResponse());
    }
    co_return *user;
}
}  // namespace

Task<std::optional<SessionUser>> currentUser(orm::DbClientPtr db, HttpRequestPtr req)
{
    // В приложении сессию уже нашёл advice до обработчика; без него (тесты) - ищем сейчас
    co_await resolveSession(db, req);
    if (!hasValidSession(req))
    {
        co_return std::nullopt;
    }
    co_return req->attributes()->get<SessionUser>(kUser);
}

Cookie sessionCookie(const std::string &token)
{
    Cookie cookie("dv_session", token);
    cookie.setHttpOnly(true);
    cookie.setSecure(true);
    cookie.setSameSite(Cookie::SameSite::kLax);
    cookie.setPath("/api/v1");
    cookie.setMaxAge(kSessionSeconds);
    return cookie;
}

Cookie clearSessionCookie()
{
    Cookie cookie("dv_session", "");
    cookie.setPath("/api/v1");
    cookie.setMaxAge(0);
    return cookie;
}

HttpResponsePtr sessionExpiredResponse()
{
    auto response =
        errorResponse(k401Unauthorized, "SESSION_EXPIRED", "Сессия истекла. Войдите снова");
    response->addCookie(clearSessionCookie());
    return response;
}

Task<NewSession> createSession(orm::DbClientPtr db, HttpRequestPtr req, std::int64_t userId)
{
    // Идентификатор каждый раз новый, прежняя сессия из cookie удаляется (тег Auth)
    if (const std::string &oldToken = req->getCookie("dv_session"); !oldToken.empty())
    {
        co_await db->execSqlCoro("DELETE FROM sessions WHERE token_hash = decode($1, 'hex')",
                                 tokenHash(oldToken));
    }

    // Срок считает БД, а не часы backend: created_at тоже из часов БД, и расхождение даже на
    // секунду нарушило бы CHECK «не больше 24 ч» (contracts/db-schema.md)
    const std::string token = newToken();
    const auto result = co_await db->execSqlCoro(
        std::string("WITH s AS (INSERT INTO sessions (token_hash, user_id, expires_at)"
                    " VALUES (decode($1, 'hex'), $2, now() + interval '24 hours')"
                    " RETURNING user_id, expires_at)"
                    " SELECT u.user_id, u.username, u.avatar_key, u.password_hash IS NOT NULL AS "
                    "has_password, ") +
            kExpiresAtSql + " FROM s JOIN users u USING (user_id)",
        tokenHash(token), userId);

    co_return NewSession{.token = token, .user = toSessionUser(result[0])};
}

Task<HttpResponsePtr> startSession(orm::DbClientPtr db, HttpRequestPtr req, std::int64_t userId,
                                   HttpStatusCode status, std::string apiUrl)
{
    const NewSession session = co_await createSession(db, req, userId);
    auto response = HttpResponse::newHttpJsonResponse(sessionInfo(session.user, apiUrl));
    response->setStatusCode(status);
    response->addCookie(sessionCookie(session.token));
    co_return response;
}

Task<> resolveSession(orm::DbClientPtr db, HttpRequestPtr req)
{
    const std::string &token = req->getCookie("dv_session");
    if (token.empty() || req->attributes()->find(kResolved))
    {
        co_return;
    }
    // Заблокированный пользователь теряет доступ сразу, не дожидаясь конца сессии
    const auto result = co_await db->execSqlCoro(
        std::string("SELECT u.user_id, u.username, u.avatar_key, "
                    "u.password_hash IS NOT NULL AS has_password, ") +
            kExpiresAtSql +
            " FROM sessions s JOIN users u USING (user_id)"
            " WHERE s.token_hash = decode($1, 'hex') AND s.expires_at > now()"
            " AND u.status = 'active'",
        tokenHash(token));
    req->attributes()->insert(kResolved, true);
    if (!result.empty())
    {
        req->attributes()->insert(kUser, toSessionUser(result[0]));
    }
}

void clearStaleSessionCookie(const HttpRequestPtr &req, const HttpResponsePtr &response)
{
    // Сессию искали, cookie есть, но недействительна, а ответ свою cookie не выдал (вход выдаёт)
    if (req->attributes()->find(kResolved) && !hasValidSession(req) &&
        !response->getCookies().contains("dv_session"))
    {
        response->addCookie(clearSessionCookie());
    }
}

void registerSessionAdvice(HttpAppFramework &framework, orm::DbClientPtr db)
{
    const auto catalogPrefix = std::string(kMovieImagePath) + '/';
    framework
        .registerPreHandlingAdvice(
            [db = std::move(db), catalogPrefix](const HttpRequestPtr &req, AdviceCallback &&,
                                                AdviceChainCallback &&next)
            {
                const auto route = req->matchedPathPattern();
                // Каталог публичный, аватар проверяет сессию внутри зарегистрированного запроса.
                if (route.starts_with(catalogPrefix) || route == kProfilePhotoPath ||
                    req->getCookie("dv_session").empty())
                {
                    next();
                    return;
                }
                async_run(
                    [db, req, next = std::move(next)]() -> Task<>
                    {
                        try
                        {
                            co_await resolveSession(db, req);
                        }
                        catch (const std::exception &e)
                        {
                            LOG_WARN << "сессия не определена: " << e.what();
                        }
                        next();
                    });
            })
        .registerPostHandlingAdvice(clearStaleSessionCookie);
}

Task<std::expected<SessionUser, HttpResponsePtr>> requireSession(orm::DbClientPtr db,
                                                                 HttpRequestPtr req)
{
    auto user = co_await checkSession(db, req);
    if (!user)
    {
        Json::Value details;
        details["method"] = req->getMethodString();
        details["path"] = req->path();
        co_await logSecurityEvent(db, "access_denied", std::nullopt, req, details);
    }
    co_return user;
}

Task<HttpResponsePtr> getSessionHandler(orm::DbClientPtr db, HttpRequestPtr req, std::string apiUrl)
{
    // Без журнала: SPA спрашивает сессию при каждой загрузке, у гостя это не попытка доступа
    const auto user = co_await checkSession(db, req);
    co_return user ? HttpResponse::newHttpJsonResponse(sessionInfo(*user, apiUrl)) : user.error();
}

Task<HttpResponsePtr> logoutHandler(orm::DbClientPtr db, HttpRequestPtr req)
{
    const auto user = co_await requireSession(db, req);
    if (!user)
    {
        co_return user.error();
    }
    co_await db->execSqlCoro("DELETE FROM sessions WHERE token_hash = decode($1, 'hex')",
                             tokenHash(req->getCookie("dv_session")));
    co_await logSecurityEvent(db, "logout", user->userId, req, Json::Value(Json::objectValue));

    auto response = HttpResponse::newHttpResponse(k204NoContent, CT_NONE);
    response->addCookie(clearSessionCookie());
    co_return response;
}
