#include "profile.hpp"

#include "auth/crypto.hpp"
#include "auth/security_log.hpp"
#include "auth/session.hpp"

#include <json/value.h>

#include <optional>
#include <string>

using namespace drogon;

Task<HttpResponsePtr> deleteUserProfileHandler(orm::DbClientPtr db, HttpRequestPtr req,
                                               std::string photoBucket)
{
    const auto user = co_await requireSession(db, req);
    if (!user)
    {
        co_return user.error();
    }

    // Сессия могла завершиться после проверки запроса. Для удаления проверяем её в том же SQL.
    const auto deleted = co_await db->execSqlCoro(
        R"sql(
        WITH deleted AS (
            DELETE FROM users WHERE user_id = $1 AND status = 'active'
                AND EXISTS (
                    SELECT 1 FROM sessions WHERE token_hash = decode($2, 'hex')
                        AND user_id = $1 AND expires_at > now()
                )
            RETURNING avatar_key
        ), queued AS (
            INSERT INTO profile_photo_cleanup (bucket, object_key)
            SELECT $3, avatar_key FROM deleted WHERE avatar_key <> ''
            ON CONFLICT DO NOTHING
        )
        SELECT 1 FROM deleted
        )sql",
        user->userId, tokenHash(req->getCookie("dv_session")), photoBucket);
    if (deleted.empty())
    {
        co_return sessionExpiredResponse();
    }

    Json::Value details;
    details["reason"] = "profile_deleted";
    co_await logSecurityEvent(db, "logout", std::nullopt, req, details);

    auto response = HttpResponse::newHttpResponse(k204NoContent, CT_NONE);
    response->addCookie(clearSessionCookie());
    co_return response;
}
