#include "cli_image_io.h"

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cli {

bool decodeImageRgba(const uint8_t* bytes, size_t size, ImageRgba* out, std::string* error)
{
    if (nullptr == bytes || 0 == size) {
        *error = "empty image payload";
        return false;
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    stbi_uc* decoded = stbi_load_from_memory(bytes, static_cast<int>(size), &width, &height, &channels, 4);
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

bool writeImageFile(const std::string& path, const std::vector<uint8_t>& bytes, std::string* error)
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
