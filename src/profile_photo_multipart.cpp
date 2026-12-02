#include "profile_photo_multipart.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

namespace
{
constexpr std::size_t kMaxPartHeaderBytes = 8 * 1024;
constexpr std::size_t kMaxBoundaryBytes = 70;
constexpr std::string_view kLineEnd = "\r\n";
constexpr std::string_view kEndOfHeaders = "\r\n\r\n";
constexpr std::string_view kBoundaryDashes = "--";

bool equalsAscii(std::string_view first, std::string_view secondLowerCase)
{
    if (first.size() != secondLowerCase.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < first.size(); ++i)
    {
        const char c = first[i];
        if ((c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != secondLowerCase[i])
        {
            return false;
        }
    }
    return true;
}

std::string_view trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos)
    {
        return {};
    }
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

// Заголовки Content-Type и Content-Disposition используют одинаковый синтаксис параметров.
class Parameters
{
  public:
    explicit Parameters(std::string_view header)
        : type(trim(header.substr(0, header.find(';')))),
          rest_(header.substr(std::min(header.find(';'), header.size())))
    {
    }

    struct Parameter
    {
        std::string_view name;
        std::string value;
    };

    [[nodiscard]] bool empty() const { return trim(rest_).empty(); }

    std::optional<Parameter> next()
    {
        rest_ = trim(rest_);
        if (!rest_.starts_with(';'))
        {
            return std::nullopt;
        }
        rest_.remove_prefix(1);
        const auto equals = rest_.find_first_of("=;");
        if (equals == std::string_view::npos || rest_[equals] != '=')
        {
            return std::nullopt;
        }
        const auto name = trim(rest_.substr(0, equals));
        rest_ = trim(rest_.substr(equals + 1));
        if (name.empty() || rest_.empty())
        {
            return std::nullopt;
        }

        if (!rest_.starts_with('"'))
        {
            const auto value = trim(rest_.substr(0, rest_.find(';')));
            rest_.remove_prefix(std::min(rest_.find(';'), rest_.size()));
            return Parameter{name, std::string(value)};
        }

        std::string value;
        for (std::size_t i = 1; i < rest_.size(); ++i)
        {
            if (rest_[i] == '"')
            {
                rest_.remove_prefix(i + 1);
                return Parameter{name, std::move(value)};
            }
            if (rest_[i] == '\\' && ++i == rest_.size())
            {
                break;
            }
            value += rest_[i];
        }
        return std::nullopt;
    }

    const std::string_view type;

  private:
    std::string_view rest_;
};

std::optional<std::string> boundary(std::string_view mediaType)
{
    Parameters params(mediaType);
    if (!equalsAscii(params.type, "multipart/form-data"))
    {
        return std::nullopt;
    }
    std::optional<std::string> value;
    while (!params.empty())
    {
        auto param = params.next();
        if (!param)
        {
            return std::nullopt;
        }
        if (equalsAscii(param->name, "boundary"))
        {
            if (value)
            {
                return std::nullopt;
            }
            value = std::move(param->value);
        }
    }

    constexpr std::string_view allowed =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789'()+_,-./:=? ";
    if (!value || value->empty() || value->size() > kMaxBoundaryBytes || value->ends_with(' ') ||
        value->find_first_not_of(allowed) != std::string::npos)
    {
        return std::nullopt;
    }
    return value;
}

struct Disposition
{
    std::string name;
    bool hasFilename = false;
};

std::optional<Disposition> disposition(std::string_view value)
{
    Parameters params(value);
    if (!equalsAscii(params.type, "form-data"))
    {
        return std::nullopt;
    }
    Disposition entry;
    bool seenName = false;
    while (!params.empty())
    {
        auto param = params.next();
        if (!param)
        {
            return std::nullopt;
        }
        if (equalsAscii(param->name, "name"))
        {
            if (seenName)
            {
                return std::nullopt;
            }
            seenName = true;
            entry.name = std::move(param->value);
        }
        else if (equalsAscii(param->name, "filename"))
        {
            if (entry.hasFilename)
            {
                return std::nullopt;
            }
            entry.hasFilename = true;
        }
    }
    if (entry.name.empty())
    {
        return std::nullopt;
    }
    return entry;
}

std::optional<Disposition> partDisposition(std::string_view headers)
{
    std::optional<Disposition> result;
    while (!headers.empty())
    {
        const auto end = std::min(headers.find(kLineEnd), headers.size());
        const auto line = headers.substr(0, end);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos)
        {
            return std::nullopt;
        }
        if (equalsAscii(trim(line.substr(0, colon)), "content-disposition"))
        {
            if (result)
            {
                return std::nullopt;
            }
            result = disposition(line.substr(colon + 1));
            if (!result)
            {
                return std::nullopt;
            }
        }
        headers.remove_prefix(std::min(end + kLineEnd.size(), headers.size()));
    }
    return result;
}

struct Delimiter
{
    std::size_t offset;
    std::size_t nextPart;
    bool final;
};

std::optional<Delimiter> findDelimiter(std::string_view body, std::string_view marker,
                                       std::size_t start)
{
    for (auto pos = body.find(marker, start); pos != std::string_view::npos;
         pos = body.find(marker, pos + marker.size()))
    {
        if (pos != 0 && !body.substr(0, pos).ends_with(kLineEnd))
        {
            continue;
        }
        auto after = body.substr(pos + marker.size());
        const bool final = after.starts_with(kBoundaryDashes);
        if (final)
        {
            after.remove_prefix(kBoundaryDashes.size());
        }
        after.remove_prefix(std::min(after.find_first_not_of(" \t"), after.size()));
        if (after.starts_with(kLineEnd) || (final && after.empty()))
        {
            const auto nextPart =
                body.size() - after.size() + (after.empty() ? 0 : kLineEnd.size());
            return Delimiter{pos, nextPart, final};
        }
    }
    return std::nullopt;
}
}  // namespace

std::expected<std::string_view, PhotoMultipartError> profilePhotoPart(std::string_view mediaType,
                                                                      std::string_view body)
{
    const auto boundaryValue = boundary(mediaType);
    if (!boundaryValue)
    {
        return std::unexpected(PhotoMultipartError::FileRequired);
    }

    const std::string marker = std::string(kBoundaryDashes) + *boundaryValue;
    auto current = findDelimiter(body, marker, 0);
    std::optional<std::string_view> file;
    std::size_t fileParts = 0;
    while (current && !current->final)
    {
        const auto next = findDelimiter(body, marker, current->nextPart);
        if (!next || next->offset < current->nextPart + kLineEnd.size())
        {
            return std::unexpected(PhotoMultipartError::FileRequired);
        }
        const auto part =
            body.substr(current->nextPart, next->offset - current->nextPart - kLineEnd.size());
        const auto endHeaders =
            part.substr(0, kMaxPartHeaderBytes + kEndOfHeaders.size()).find(kEndOfHeaders);
        if (endHeaders == std::string_view::npos)
        {
            return std::unexpected(PhotoMultipartError::FileRequired);
        }
        const auto info = partDisposition(part.substr(0, endHeaders));
        if (!info)
        {
            return std::unexpected(PhotoMultipartError::FileRequired);
        }
        if ((info->hasFilename || info->name == "file") && ++fileParts > 1)
        {
            return std::unexpected(PhotoMultipartError::TooManyFiles);
        }
        if (info->name == "file")
        {
            file = part.substr(endHeaders + kEndOfHeaders.size());
        }
        current = next;
    }
    if (!file)
    {
        return std::unexpected(PhotoMultipartError::FileRequired);
    }
    return *file;
}
