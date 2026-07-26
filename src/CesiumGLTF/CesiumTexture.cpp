#include "CesiumGLTF/CesiumTexture.h"
#include <stb_image_write.h>

#include <algorithm>
#include <cstring>

namespace scially {

bool CesiumTexture::importFromOSGImage(const osg::Image* image, std::string* errorMessage) {
    auto fail = [this, errorMessage](const std::string& message) {
        width = 0;
        height = 0;
        data.clear();
        if (errorMessage) *errorMessage = message;
        return false;
    };

    if (!image) return fail("OSG image is null");
    width = image->s();
    height = image->t();
    if (width <= 0 || height <= 0 || !image->data()) {
        return fail("OSG image has no readable pixels");
    }
    if (image->getDataType() != GL_UNSIGNED_BYTE) {
        return fail("Unsupported OSG image data type " + std::to_string(image->getDataType()));
    }

    const GLenum format = image->getPixelFormat();
    int sourceComponents = 0;
    enum class ChannelOrder { RGB, RGBA, BGR, BGRA, LUMINANCE, LUMINANCE_ALPHA } order;
    switch (format) {
    case GL_RGB: sourceComponents = 3; order = ChannelOrder::RGB; break;
    case GL_RGBA: sourceComponents = 4; order = ChannelOrder::RGBA; break;
    case GL_BGR: sourceComponents = 3; order = ChannelOrder::BGR; break;
    case GL_BGRA: sourceComponents = 4; order = ChannelOrder::BGRA; break;
    case GL_LUMINANCE: sourceComponents = 1; order = ChannelOrder::LUMINANCE; break;
    case GL_LUMINANCE_ALPHA: sourceComponents = 2; order = ChannelOrder::LUMINANCE_ALPHA; break;
    default:
        return fail("Unsupported OSG pixel format " + std::to_string(format));
    }

    const std::size_t sourceRowBytes = static_cast<std::size_t>(width) * sourceComponents;
    const std::size_t rowStep = image->getRowStepInBytes();
    const std::size_t rowSize = image->getRowSizeInBytes();
    if (rowSize < sourceRowBytes || rowStep < sourceRowBytes) {
        return fail("Invalid OSG image row layout");
    }

    const unsigned char* pixels = image->data();
    data.resize(static_cast<std::size_t>(width) * height * 3);
    for (int row = 0; row < height; ++row) {
        const unsigned char* source = pixels + rowStep * row;
        for (int column = 0; column < width; ++column) {
            const std::size_t sourceOffset = static_cast<std::size_t>(column) * sourceComponents;
            const std::size_t targetOffset = (static_cast<std::size_t>(row) * width + column) * 3;
            switch (order) {
            case ChannelOrder::RGB:
            case ChannelOrder::RGBA:
                data[targetOffset] = source[sourceOffset];
                data[targetOffset + 1] = source[sourceOffset + 1];
                data[targetOffset + 2] = source[sourceOffset + 2];
                break;
            case ChannelOrder::BGR:
            case ChannelOrder::BGRA:
                data[targetOffset] = source[sourceOffset + 2];
                data[targetOffset + 1] = source[sourceOffset + 1];
                data[targetOffset + 2] = source[sourceOffset];
                break;
            case ChannelOrder::LUMINANCE:
            case ChannelOrder::LUMINANCE_ALPHA:
                data[targetOffset] = source[sourceOffset];
                data[targetOffset + 1] = source[sourceOffset];
                data[targetOffset + 2] = source[sourceOffset];
                break;
            }
        }
    }

    if (std::all_of(data.begin(), data.end(), [](unsigned char value) { return value == 0; })) {
        return fail("OSG image decoded to an all-zero RGB payload");
    }
    return true;
}

bool CesiumTexture::toGltfImage(tinygltf::Image& image) const {
    if (width <= 0 || height <= 0 || data.size() != static_cast<std::size_t>(width) * height * 3) return false;
    image.image.clear();
    // Full leaves must preserve every decoded source texel. JPEG quality 90
    // keeps the image dimensions but still introduces visible near-field loss.
    // Proxies are downscaled in their own pipeline; this native Full writer is
    // intentionally lossless.
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 3;
    std::vector<unsigned char> topDown(data.size());
    for (int row = 0; row < height; ++row) {
        std::memcpy(topDown.data() + static_cast<std::size_t>(row) * rowBytes,
                    data.data() + static_cast<std::size_t>(height - 1 - row) * rowBytes,
                    rowBytes);
    }
    const int written = stbi_write_png_to_func(
        [](void* context, void* bytes, int size) {
            auto& target = *static_cast<tinygltf::Image*>(context);
            const auto* first = static_cast<unsigned char*>(bytes);
            target.image.insert(target.image.end(), first, first + size);
        },
        &image, width, height, 3, topDown.data(), width * 3);
    if (written <= 0) return false;
    image.mimeType = "image/png";
    return true;
}

void CesiumTexture::makeFakeTexture(char fill) {
    width = 1;
    height = 1;
    data.assign(3, static_cast<unsigned char>(fill));
}

} // namespace scially
