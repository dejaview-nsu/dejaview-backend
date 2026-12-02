#pragma once

#include <png.h>
#include <turbojpeg.h>
#include <zlib.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>

inline std::string profilePng(unsigned width, unsigned height)
{
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    image.width = width;
    image.height = height;
    image.format = PNG_FORMAT_GRAY;
    const std::string pixels(width * height, 'x');
    png_alloc_size_t size = 0;
    if (!png_image_write_to_memory(&image, nullptr, &size, 0, pixels.data(), 0, nullptr))
    {
        throw std::runtime_error(image.message);
    }
    std::string result(size, '\0');
    if (!png_image_write_to_memory(&image, result.data(), &size, 0, pixels.data(), 0, nullptr))
    {
        throw std::runtime_error(image.message);
    }
    result.resize(size);
    return result;
}

inline std::string profileJpeg(int side)
{
    const auto destroy = [](void *handle) { tj3Destroy(handle); };
    const std::unique_ptr<void, decltype(destroy)> codec(tj3Init(TJINIT_COMPRESS), destroy);
    if (!codec || tj3Set(codec.get(), TJPARAM_QUALITY, 90) != 0 ||
        tj3Set(codec.get(), TJPARAM_SUBSAMP, TJSAMP_GRAY) != 0)
    {
        throw std::runtime_error("JPEG compressor setup failed");
    }
    const std::string pixels(static_cast<std::size_t>(side) * side, 'x');
    std::size_t size = 0;
    unsigned char *output = nullptr;
    const int status =
        tj3Compress8(codec.get(), reinterpret_cast<const unsigned char *>(pixels.data()), side, 0,
                     side, TJPF_GRAY, &output, &size);
    const std::unique_ptr<unsigned char, decltype(&tj3Free)> buffer(output, tj3Free);
    if (status != 0)
    {
        throw std::runtime_error("JPEG compression failed");
    }
    return std::string(reinterpret_cast<const char *>(buffer.get()), size);
}

inline std::string profilePngWithSize(std::size_t size)
{
    auto image = profilePng(200, 200);
    constexpr std::size_t kChunkOverhead = 12;
    constexpr std::size_t kIendBytes = 12;
    const auto appendU32 = [](std::string &bytes, std::uint32_t value)
    {
        for (const int shift : {24, 16, 8, 0})
        {
            bytes.push_back(static_cast<char>((value >> shift) & 0xff));
        }
    };

    // Вставляем корректный tEXt перед IEND, чтобы проверить лимит на валидном PNG.
    const std::string keyword = "Comment";
    const std::size_t textSize = size - image.size() - kChunkOverhead;
    std::string chunk;
    appendU32(chunk, static_cast<std::uint32_t>(textSize));
    chunk += "tEXt" + keyword;
    chunk.push_back('\0');
    chunk.append(textSize - keyword.size() - 1, 'x');
    const auto *crcBytes = reinterpret_cast<const unsigned char *>(chunk.data() + 4);
    appendU32(chunk, static_cast<std::uint32_t>(crc32_z(0, crcBytes, chunk.size() - 4)));
    image.insert(image.size() - kIendBytes, chunk);
    return image;
}
