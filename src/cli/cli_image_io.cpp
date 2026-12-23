#include "cli_image_io.h"

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#endif

namespace cli {

bool decodeImageRgba(std::span<const uint8_t> bytes, ImageRgba* out, std::string* error)
{
    if (bytes.empty()) {
        *error = "empty image payload";
        return false;
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    stbi_uc* decoded = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, &channels, 4);
    if (nullptr == decoded) {
        *error = std::string("image decode failed: ") + stbi_failure_reason();
        return false;
    }
    out->width = width;
    out->height = height;
    out->pixels.assign(decoded, decoded + static_cast<size_t>(width) * height * 4);
    stbi_image_free(decoded);
    return true;
}

bool encodePngRgba(const ImageRgba& image, std::vector<uint8_t>* out, std::string* error)
{
    if (!image.valid()) {
        *error = "cannot encode an empty image";
        return false;
    }
    int size = 0;
    unsigned char* encoded = stbi_write_png_to_mem(image.pixels.data(), image.width * 4,
        image.width, image.height, 4, &size);
    if (nullptr == encoded || size <= 0) {
        *error = "PNG encode failed";
        return false;
    }
    out->assign(encoded, encoded + size);
    STBIW_FREE(encoded);
    return true;
}

bool writeImageFile(const std::string& path, std::span<const uint8_t> bytes, std::string* error)
{
    FILE* file = fopen(path.c_str(), "wb");
    if (nullptr == file) {
        *error = "failed to write " + path;
        return false;
    }
    const size_t written = fwrite(bytes.data(), 1, bytes.size(), file);
    const bool ok = written == bytes.size() && 0 == ferror(file);
    fclose(file);
    if (!ok) {
        *error = "failed to write " + path;
        remove(path.c_str());
        return false;
    }
    return true;
}

bool publishNewImage(const std::string& path, std::span<const uint8_t> bytes, std::string* error)
{
    namespace fs = std::filesystem;
    const fs::path target(path);
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::error_code ec;
    fs::path stage;
    for (unsigned int i = 0; i < 8; ++i) {
        stage = target.parent_path() / (".ar-image-" + std::to_string(stamp) + "-" + std::to_string(i));
        if (fs::create_directory(stage, ec))
            break;
        stage.clear();
        if (ec && ec != std::errc::file_exists)
            break;
    }
    if (stage.empty()) {
        *error = "cannot stage new image " + path;
        return false;
    }
    const fs::path temporary = stage / "image";
    std::ofstream file(temporary, std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) {
        *error = "cannot finish writing new image " + path;
    } else {
#ifdef _WIN32
        if (!MoveFileW(temporary.c_str(), target.c_str()))
            ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
        fs::create_hard_link(temporary, target, ec);
#endif
        if (ec)
            *error = "cannot publish new image without replacing an existing path: " + path + ": " + ec.message();
    }
    const bool published = static_cast<bool>(file) && !ec;
    fs::remove(temporary, ec);
    fs::remove(stage, ec);
    return published;
}

void flipImageVertically(ImageRgba* image)
{
    if (nullptr == image || !image->valid())
        return;
    const size_t stride = static_cast<size_t>(image->width) * 4;
    for (int row = 0; row < image->height / 2; ++row) {
        uint8_t* first = image->pixels.data() + static_cast<size_t>(row) * stride;
        uint8_t* second = image->pixels.data() + static_cast<size_t>(image->height - 1 - row) * stride;
        for (size_t byte = 0; byte < stride; ++byte)
            std::swap(first[byte], second[byte]);
    }
}

} // namespace cli
