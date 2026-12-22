#ifndef AUTO_REMESHER_CLI_IMAGE_IO_H
#define AUTO_REMESHER_CLI_IMAGE_IO_H

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace cli {

// RGBA8, row 0 at the bottom: the core's UV origin (OBJ and the mathematical
// convention).  A glTF image stores row 0 at the top, so the loader flips once
// here instead of every sampler having to remember which convention it is in.
struct ImageRgba {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;

    bool valid() const { return width > 0 && height > 0 && pixels.size() == static_cast<size_t>(width) * height * 4; }
};

// Decode PNG/JPEG/TGA/BMP bytes (stb_image).  Only the CLI links stb.
bool decodeImageRgba(std::span<const uint8_t> bytes, ImageRgba* out, std::string* error);
// Encode RGBA8 as PNG (stb_image_write).  The caller gets the file bytes, so the
// same result can go to disk or into a GLB bufferView.
bool encodePngRgba(const ImageRgba& image, std::vector<uint8_t>* out, std::string* error);
// Bottom row <-> top row, in place.
void flipImageVertically(ImageRgba* image);
// Write raw bytes (already-encoded PNG) to a file.
bool writeImageFile(const std::string& path, std::span<const uint8_t> bytes, std::string* error);
bool publishNewImage(const std::string& path, std::span<const uint8_t> bytes, std::string* error);

} // namespace cli

#endif
