#include "OSGConvert/OSGExtractorBridge.h"

#include <nlohmann/json.hpp>
#include <osg/GL>
#include <osg/Vec3>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <limits>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using json = nlohmann::json;

// Implemented by ExtractorCli's protocol module (main.cpp compiled without its CLI main).
bool writeGroup(const json& request, json& response, std::string& errorMessage);
bool mergeProxy(const json& request, json& response, std::string& errorMessage);
int runWorker();
using namespace scially;
namespace fs = std::filesystem;

namespace {
constexpr std::uintmax_t GROUP_BYTE_BUDGET = 32ULL * 1024ULL * 1024ULL;
// Error assigned to a Tile's coarse root (parent.b3dm).  Every native level
// below it halves this value, so the whole ladder stays monotonically
// decreasing.  The top pyramid uses the same value for its external wrapper
// nodes, which keeps the error continuous across the pyramid/Tile boundary.
constexpr double TILE_ROOT_GEOMETRIC_ERROR = 64.0;
// Historical name of the L19 rung.  Keeping it preserves compatibility with
// published results and with middle-lod-report.json consumers.
constexpr int LEGACY_MIDDLE_LEVEL = 19;
// Bump this whenever the on-disk tile profile changes.  It prevents a resume
// run from accepting files emitted by the accidental full-texture build.
constexpr const char* RUNNER_VERSION = "native-full-proxy-v45-native-lod-ladder";
constexpr int GL_REPEAT_VALUE = 10497;
constexpr int GL_MIRRORED_REPEAT_VALUE = 33648;
constexpr int GL_CLAMP_TO_EDGE_VALUE = 33071;

struct Leaf {
    fs::path path;
    std::string parentKey;
    std::uintmax_t bytes;
};

struct GroupResult {
    std::string name;
    std::string b3dm;
    OSGExtractMetadata metadata;
    std::size_t meshCount = 0;
};

std::string toUtf8Path(const fs::path& path) {
    return path.lexically_normal().generic_u8string();
}

int levelOf(const fs::path& path) {
    static const std::regex level("_L([0-9]+)");
    std::smatch match;
    const std::string name = path.filename().string();
    return std::regex_search(name, match, level) ? std::stoi(match[1].str()) : -1;
}

// Which PagedLOD levels this Tile actually ships.  Source datasets differ in
// depth, so a requested rung that the data does not contain must be skipped
// rather than hard-coded.  A directory scan is enough: no OSGB is parsed.
std::set<int> collectSourceLevels(const fs::path& tileDataDirectory) {
    std::set<int> levels;
    std::error_code scanError;
    if (!fs::is_directory(tileDataDirectory, scanError) || scanError) return levels;
    for (const auto& entry : fs::directory_iterator(tileDataDirectory, scanError)) {
        if (scanError) break;
        if (!entry.is_regular_file() || entry.path().extension() != ".osgb") continue;
        const int level = levelOf(entry.path());
        if (level >= 0) levels.insert(level);
    }
    return levels;
}

std::string ladderFileName(int level) {
    return level == LEGACY_MIDDLE_LEVEL ? std::string("middle.b3dm")
                                        : "L" + std::to_string(level) + ".b3dm";
}

bool isLadderUri(const std::string& uri) {
    static const std::regex ladder("^(middle|L[0-9]+)\\.b3dm$");
    return std::regex_match(uri, ladder);
}

std::vector<std::string> childReferences(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    static const std::regex reference("[A-Za-z0-9_+\\-]+(?:/[A-Za-z0-9_+\\-]+)*\\.osgb");
    std::set<std::string> found;
    std::string token;
    char ch;
    while (input.get(ch)) {
        const unsigned char value = static_cast<unsigned char>(ch);
        if (value >= 0x20 && value <= 0x7e) {
            token.push_back(ch);
            continue;
        }
        if (token.size() >= 4) {
            for (std::sregex_iterator it(token.begin(), token.end(), reference), end; it != end; ++it) found.insert(it->str());
        }
        token.clear();
    }
    if (token.size() >= 4) {
        for (std::sregex_iterator it(token.begin(), token.end(), reference), end; it != end; ++it) found.insert(it->str());
    }
    return {found.begin(), found.end()};
}

void collectLeaves(const fs::path& path, const std::string& parentKey, int maxLevel,
                   std::set<fs::path>& visiting, std::vector<Leaf>& leaves) {
    const fs::path normalized = fs::absolute(path).lexically_normal();
    if (!fs::is_regular_file(normalized) || !visiting.insert(normalized).second) return;
    const int level = levelOf(normalized);
    const auto references = level >= maxLevel ? std::vector<std::string>{} : childReferences(normalized);
    bool hasExistingChild = false;
    for (const auto& reference : references) {
        const fs::path child = normalized.parent_path() / fs::path(reference);
        if (maxLevel != INT_MAX && levelOf(child) > maxLevel) continue;
        if (fs::is_regular_file(child)) {
            hasExistingChild = true;
            collectLeaves(child, normalized.string(), maxLevel, visiting, leaves);
        }
    }
    if (!hasExistingChild) leaves.push_back({normalized, parentKey, fs::file_size(normalized)});
    visiting.erase(normalized);
}

std::vector<std::vector<Leaf>> planGroups(std::vector<Leaf> leaves) {
    std::sort(leaves.begin(), leaves.end(), [](const Leaf& left, const Leaf& right) { return left.path < right.path; });
    std::vector<std::vector<Leaf>> groups;
    std::vector<Leaf> current;
    std::string parent;
    std::uintmax_t bytes = 0;
    for (auto& leaf : leaves) {
        const bool boundary = !current.empty() && (parent != leaf.parentKey || bytes + leaf.bytes > GROUP_BYTE_BUDGET);
        if (boundary) { groups.push_back(std::move(current)); current.clear(); bytes = 0; }
        parent = leaf.parentKey;
        bytes += leaf.bytes;
        current.push_back(std::move(leaf));
    }
    if (!current.empty()) groups.push_back(std::move(current));
    return groups;
}

json metadataJson(const OSGExtractMetadata& metadata) {
    const auto& box = metadata.boundingBox;
    return {{"triangles", metadata.triangleCount}, {"geometricError", metadata.geometricError},
            {"boundingBox", {{"min", {box.xMin(), box.yMin(), box.zMin()}}, {"max", {box.xMax(), box.yMax(), box.zMax()}}}}};
}

json boxJson(const OSGExtractMetadata& metadata, const osg::Vec3d& origin) {
    const auto& box = metadata.boundingBox;
    const double minX = box.xMin() - origin.x(), minY = box.yMin() - origin.y(), minZ = box.zMin() - origin.z();
    const double maxX = box.xMax() - origin.x(), maxY = box.yMax() - origin.y(), maxZ = box.zMax() - origin.z();
    return {(minX + maxX) / 2.0, (minY + maxY) / 2.0, (minZ + maxZ) / 2.0,
            (maxX - minX) / 2.0, 0.0, 0.0, 0.0, (maxY - minY) / 2.0, 0.0, 0.0, 0.0, std::max((maxZ - minZ) / 2.0, 1.0)};
}

bool hasValidBoundingBox(const OSGExtractMetadata& metadata) {
    const auto& box = metadata.boundingBox;
    return std::isfinite(box.xMin()) && std::isfinite(box.yMin()) && std::isfinite(box.zMin())
        && std::isfinite(box.xMax()) && std::isfinite(box.yMax()) && std::isfinite(box.zMax())
        && box.xMin() <= box.xMax() && box.yMin() <= box.yMax() && box.zMin() <= box.zMax();
}

constexpr int TOP_PROXY_TEXTURE_EDGE = 1024;
constexpr int TOP_PROXY_HEIGHT_EDGE = 128;

float clampTextureCoordinate(float value, int wrapMode) {
    if (wrapMode == GL_REPEAT_VALUE) return value - std::floor(value);
    if (wrapMode == GL_MIRRORED_REPEAT_VALUE) {
        const float whole = std::floor(value);
        const float fraction = value - whole;
        return (static_cast<int>(whole) & 1) ? 1.0f - fraction : fraction;
    }
    return std::clamp(value, 0.0f, 1.0f);
}

bool sampleTexture(const CesiumTexture& texture, float u, float v, unsigned char* rgb, unsigned char& alpha) {
    if (texture.width <= 0 || texture.height <= 0
            || texture.data.size() != static_cast<std::size_t>(texture.width * texture.height * 3)) return false;
    u = clampTextureCoordinate(u, texture.wrapS);
    v = clampTextureCoordinate(v, texture.wrapT);
    const int x = std::min(texture.width - 1, std::max(0, static_cast<int>(u * texture.width)));
    const int y = std::min(texture.height - 1, std::max(0, static_cast<int>(v * texture.height)));
    const std::size_t pixel = static_cast<std::size_t>(y) * texture.width + x;
    std::memcpy(rgb, texture.data.data() + pixel * 3, 3);
    alpha = texture.alpha.empty() ? 255 : texture.alpha[pixel];
    return true;
}

// The top tile must be a true raster proxy, not a relabelled aggregate of all
// Full meshes.  Project the decoded leaf surfaces into a top-down z-buffered
// orthophoto and put that image on one ground-aligned quad.
bool buildTopRasterProxy(const std::vector<std::string>& sourcePaths, const OSGExtractMetadata& metadata,
                          const osg::Vec3d& origin, OSGExtractResult& proxy, std::string& error) {
    if (!hasValidBoundingBox(metadata)) { error = "Invalid bounds for top raster proxy"; return false; }
    const double minX = metadata.boundingBox.xMin(), maxX = metadata.boundingBox.xMax();
    const double minY = metadata.boundingBox.yMin(), maxY = metadata.boundingBox.yMax();
    const double width = maxX - minX, height = maxY - minY;
    if (width <= 0.0 || height <= 0.0) { error = "Empty XY extent for top raster proxy"; return false; }
    const std::size_t pixels = static_cast<std::size_t>(TOP_PROXY_TEXTURE_EDGE) * TOP_PROXY_TEXTURE_EDGE;
    std::vector<float> depth(pixels, -std::numeric_limits<float>::infinity());
    CesiumTexture texture;
    texture.width = TOP_PROXY_TEXTURE_EDGE; texture.height = TOP_PROXY_TEXTURE_EDGE;
    texture.wrapS = GL_CLAMP_TO_EDGE_VALUE; texture.wrapT = GL_CLAMP_TO_EDGE_VALUE;
    texture.data.assign(pixels * 3, 0); texture.alpha.assign(pixels, 0);

    // Do not merge every group into one OSGExtractResult here. A production
    // tile can contain gigabytes of groups, and Java runs several native
    // processes in parallel. Reading one group at a time bounds peak memory.
    for (const auto& sourcePath : sourcePaths) {
        OSGExtractResult source;
        if (!ReadExtractBinary(sourcePath, source, nullptr, &error)) return false;
        for (const auto& mesh : source.meshes) {
        if (!mesh.material.baseColorTexture || mesh.indices.size() % 3 != 0
                || mesh.texcoords.size() != mesh.vertex.size()) continue;
        const CesiumTexture& sourceTexture = *mesh.material.baseColorTexture;
        for (std::size_t triangle = 0; triangle < mesh.indices.size(); triangle += 3) {
            const std::uint32_t ia = mesh.indices[triangle], ib = mesh.indices[triangle + 1], ic = mesh.indices[triangle + 2];
            if (ia >= mesh.vertex.size() || ib >= mesh.vertex.size() || ic >= mesh.vertex.size()) continue;
            const osg::Vec3f& a = mesh.vertex[ia]; const osg::Vec3f& b = mesh.vertex[ib]; const osg::Vec3f& c = mesh.vertex[ic];
            const float ax = static_cast<float>((a.x() - minX) * (TOP_PROXY_TEXTURE_EDGE - 1) / width);
            const float ay = static_cast<float>((a.y() - minY) * (TOP_PROXY_TEXTURE_EDGE - 1) / height);
            const float bx = static_cast<float>((b.x() - minX) * (TOP_PROXY_TEXTURE_EDGE - 1) / width);
            const float by = static_cast<float>((b.y() - minY) * (TOP_PROXY_TEXTURE_EDGE - 1) / height);
            const float cx = static_cast<float>((c.x() - minX) * (TOP_PROXY_TEXTURE_EDGE - 1) / width);
            const float cy = static_cast<float>((c.y() - minY) * (TOP_PROXY_TEXTURE_EDGE - 1) / height);
            const float signedArea = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
            if (std::abs(signedArea) < 1e-7f) continue;
            const int x0 = std::max(0, static_cast<int>(std::floor(std::min({ax, bx, cx}))));
            const int x1 = std::min(TOP_PROXY_TEXTURE_EDGE - 1, static_cast<int>(std::ceil(std::max({ax, bx, cx}))));
            const int y0 = std::max(0, static_cast<int>(std::floor(std::min({ay, by, cy}))));
            const int y1 = std::min(TOP_PROXY_TEXTURE_EDGE - 1, static_cast<int>(std::ceil(std::max({ay, by, cy}))));
            for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
                const float px = static_cast<float>(x), py = static_cast<float>(y);
                const float wa = ((bx - px) * (cy - py) - (by - py) * (cx - px)) / signedArea;
                const float wb = ((cx - px) * (ay - py) - (cy - py) * (ax - px)) / signedArea;
                const float wc = 1.0f - wa - wb;
                if (wa < -1e-4f || wb < -1e-4f || wc < -1e-4f) continue;
                const std::size_t pixel = static_cast<std::size_t>(y) * TOP_PROXY_TEXTURE_EDGE + x;
                const float z = wa * a.z() + wb * b.z() + wc * c.z();
                if (z <= depth[pixel]) continue;
                const osg::Vec2f uv = mesh.texcoords[ia] * wa + mesh.texcoords[ib] * wb + mesh.texcoords[ic] * wc;
                unsigned char alpha = 0;
                if (!sampleTexture(sourceTexture, uv.x(), uv.y(), texture.data.data() + pixel * 3, alpha) || alpha == 0) continue;
                texture.alpha[pixel] = alpha; depth[pixel] = z;
            }
        }
        }
    }
    if (std::none_of(texture.alpha.begin(), texture.alpha.end(), [](unsigned char value) { return value != 0; })) {
        error = "Top raster proxy received no textured samples"; return false;
    }
    // Seal no-data pixels before publishing the overview. Color-only filling
    // is not enough: an unfilled depth sample would still fall back to zMin
    // when the 129x129 height grid is built, creating a thin, dark triangle.
    // Propagate the nearest valid raster sample to both the color and depth
    // buffers so the overview remains a continuous surface.
    std::vector<std::size_t> fillQueue;
    fillQueue.reserve(pixels);
    for (std::size_t pixel = 0; pixel < pixels; ++pixel) {
        if (std::isfinite(depth[pixel])) {
            texture.alpha[pixel] = 255;
            fillQueue.push_back(pixel);
        }
    }
    std::size_t queueHead = 0;
    while (queueHead < fillQueue.size()) {
        const std::size_t pixel = fillQueue[queueHead++];
        const int x = static_cast<int>(pixel % TOP_PROXY_TEXTURE_EDGE);
        const int y = static_cast<int>(pixel / TOP_PROXY_TEXTURE_EDGE);
        const std::size_t neighbors[4] = {
            x > 0 ? pixel - 1 : pixel,
            x + 1 < TOP_PROXY_TEXTURE_EDGE ? pixel + 1 : pixel,
            y > 0 ? pixel - TOP_PROXY_TEXTURE_EDGE : pixel,
            y + 1 < TOP_PROXY_TEXTURE_EDGE ? pixel + TOP_PROXY_TEXTURE_EDGE : pixel};
        for (const std::size_t neighbor : neighbors) {
            if (neighbor == pixel || std::isfinite(depth[neighbor])) continue;
            depth[neighbor] = depth[pixel];
            std::memcpy(texture.data.data() + neighbor * 3, texture.data.data() + pixel * 3, 3);
            texture.alpha[neighbor] = 255;
            fillQueue.push_back(neighbor);
        }
    }
    std::fill(texture.alpha.begin(), texture.alpha.end(), static_cast<unsigned char>(255));

    CesiumMesh plane;
    const float x0 = static_cast<float>(minX - origin.x()), x1 = static_cast<float>(maxX - origin.x());
    const float y0 = static_cast<float>(minY - origin.y()), y1 = static_cast<float>(maxY - origin.y());
    const int gridEdge = TOP_PROXY_HEIGHT_EDGE;
    const int gridWidth = gridEdge + 1;
    plane.vertex.reserve(static_cast<std::size_t>(gridWidth) * gridWidth);
    plane.normals.reserve(static_cast<std::size_t>(gridWidth) * gridWidth);
    plane.texcoords.reserve(static_cast<std::size_t>(gridWidth) * gridWidth);
    for (int gy = 0; gy <= gridEdge; ++gy) {
        for (int gx = 0; gx <= gridEdge; ++gx) {
            const int px = std::min(TOP_PROXY_TEXTURE_EDGE - 1,
                static_cast<int>(std::round(static_cast<double>(gx) * (TOP_PROXY_TEXTURE_EDGE - 1) / gridEdge)));
            const int py = std::min(TOP_PROXY_TEXTURE_EDGE - 1,
                static_cast<int>(std::round(static_cast<double>(gy) * (TOP_PROXY_TEXTURE_EDGE - 1) / gridEdge)));
            float sampledZ = depth[static_cast<std::size_t>(py) * TOP_PROXY_TEXTURE_EDGE + px];
            if (!std::isfinite(sampledZ)) sampledZ = static_cast<float>(metadata.boundingBox.zMin());
            const float u = static_cast<float>(gx) / gridEdge;
            const float v = static_cast<float>(gy) / gridEdge;
            plane.vertex.push_back({x0 + (x1 - x0) * u, y0 + (y1 - y0) * v,
                                    sampledZ - static_cast<float>(origin.z())});
            plane.normals.push_back({0.0f, 0.0f, 1.0f});
            plane.texcoords.push_back({u, v});
        }
    }
    for (int gy = 0; gy < gridEdge; ++gy) for (int gx = 0; gx < gridEdge; ++gx) {
        const std::uint32_t a = static_cast<std::uint32_t>(gy * gridWidth + gx);
        const std::uint32_t b = a + 1;
        const std::uint32_t d = static_cast<std::uint32_t>((gy + 1) * gridWidth + gx);
        const std::uint32_t c = d + 1;
        plane.indices.insert(plane.indices.end(), {a, b, c, a, c, d});
    }
    plane.material.baseColorTexture = std::move(texture);
    proxy.meshes = {std::move(plane)};
    return true;
}

bool isCurrentTileOutput(const fs::path& tileset, const fs::path& report, const fs::path& parentB3dm,
                          const osg::Vec3d& origin) {
    if (!fs::is_regular_file(tileset) || fs::file_size(tileset) == 0
            || !fs::is_regular_file(report) || fs::file_size(report) == 0
            || !fs::is_regular_file(parentB3dm) || fs::file_size(parentB3dm) == 0) return false;
    try {
        std::ifstream input(report);
        const json value = json::parse(input);
        const auto savedOrigin = value.value("localOrigin", json::array());
        return value.value("runnerVersion", "") == RUNNER_VERSION && savedOrigin.is_array() && savedOrigin.size() == 3
            && std::abs(savedOrigin[0].get<double>() - origin.x()) < 1e-6
            && std::abs(savedOrigin[1].get<double>() - origin.y()) < 1e-6
            && std::abs(savedOrigin[2].get<double>() - origin.z()) < 1e-6;
    } catch (...) {
        return false;
    }
}

struct TopNode {
    std::int64_t x = 0;
    std::int64_t y = 0;
    osg::BoundingBoxd bounds;
    std::vector<fs::path> proxies;
    json tree;
};

bool readJsonFile(const fs::path& path, json& value) {
    try {
        std::ifstream input(path);
        if (!input) return false;
        value = json::parse(input);
        return true;
    } catch (...) {
        return false;
    }
}

std::string xmlTagValue(const std::string& xml, const char* tag) {
    const std::string open = std::string("<") + tag + ">";
    const std::string close = std::string("</") + tag + ">";
    const auto begin = xml.find(open);
    if (begin == std::string::npos) return {};
    const auto end = xml.find(close, begin + open.size());
    if (end == std::string::npos || end <= begin + open.size()) return {};
    return xml.substr(begin + open.size(), end - begin - open.size());
}

bool buildDynamicRootTransform(const fs::path& input, const osg::Vec3d& localOrigin,
                               json& transform, std::string& error) {
    std::ifstream metadataStream(input / "metadata.xml");
    if (!metadataStream) {
        error = "Missing geospatial metadata.xml: " + toUtf8Path(input / "metadata.xml");
        return false;
    }
    const std::string metadata((std::istreambuf_iterator<char>(metadataStream)), std::istreambuf_iterator<char>());
    const std::string srs = xmlTagValue(metadata, "SRS");
    const std::string originText = xmlTagValue(metadata, "SRSOrigin");
    std::vector<double> srsOrigin;
    std::stringstream originStream(originText);
    std::string part;
    try {
        while (std::getline(originStream, part, ',')) {
            if (!part.empty()) srsOrigin.push_back(std::stod(part));
        }
    } catch (const std::exception&) {
        srsOrigin.clear();
    }
    if (srsOrigin.size() < 2) {
        error = "Invalid SRSOrigin in metadata.xml";
        return false;
    }

    std::string normalizedSrs;
    for (const unsigned char character : srs) {
        if (!std::isspace(character)) normalizedSrs.push_back(static_cast<char>(std::toupper(character)));
    }
    double centralMeridian = 0.0;
    double falseNorthing = 0.0;
    if (normalizedSrs.find("4546") != std::string::npos) {
        // The producer labels this frame EPSG:4546 but uses the 111E CM.
        centralMeridian = 111.0;
    } else if (normalizedSrs.find("4547") != std::string::npos) {
        centralMeridian = 113.37;
        falseNorthing = 90.0;
    } else {
        error = "Unsupported SRS for dynamic root transform: " + srs;
        return false;
    }

    const double a = 6378137.0;
    const double flattening = 1.0 / 298.257222101;
    const double e2 = 2.0 * flattening - flattening * flattening;
    const double ep2 = e2 / (1.0 - e2);
    constexpr double pi = 3.141592653589793238462643383279502884;
    centralMeridian *= pi / 180.0;
    const double easting = srsOrigin[0] + localOrigin.x();
    const double northing = srsOrigin[1] + localOrigin.y();
    const double height = (srsOrigin.size() > 2 ? srsOrigin[2] : 0.0) + localOrigin.z();
    const double x = easting - 500000.0;
    const double y = northing - falseNorthing;
    const double m = y;
    const double mu = m / (a * (1.0 - e2 / 4.0 - 3.0 * e2 * e2 / 64.0 - 5.0 * e2 * e2 * e2 / 256.0));
    const double e1 = (1.0 - std::sqrt(1.0 - e2)) / (1.0 + std::sqrt(1.0 - e2));
    const double j1 = 3.0 * e1 / 2.0 - 27.0 * std::pow(e1, 3.0) / 32.0;
    const double j2 = 21.0 * e1 * e1 / 16.0 - 55.0 * std::pow(e1, 4.0) / 32.0;
    const double j3 = 151.0 * std::pow(e1, 3.0) / 96.0;
    const double j4 = 1097.0 * std::pow(e1, 4.0) / 512.0;
    const double fp = mu + j1 * std::sin(2.0 * mu) + j2 * std::sin(4.0 * mu)
        + j3 * std::sin(6.0 * mu) + j4 * std::sin(8.0 * mu);
    const double sinFp = std::sin(fp), cosFp = std::cos(fp), tanFp = std::tan(fp);
    const double c1 = ep2 * cosFp * cosFp;
    const double t1 = tanFp * tanFp;
    const double n1 = a / std::sqrt(1.0 - e2 * sinFp * sinFp);
    const double r1 = a * (1.0 - e2) / std::pow(1.0 - e2 * sinFp * sinFp, 1.5);
    const double d = x / n1;
    const double latitude = fp - (n1 * tanFp / r1) * (
        d * d / 2.0
        - (5.0 + 3.0 * t1 + 10.0 * c1 - 4.0 * c1 * c1 - 9.0 * ep2) * std::pow(d, 4.0) / 24.0
        + (61.0 + 90.0 * t1 + 298.0 * c1 + 45.0 * t1 * t1 - 252.0 * ep2 - 3.0 * c1 * c1)
            * std::pow(d, 6.0) / 720.0);
    const double longitude = centralMeridian + (
        d - (1.0 + 2.0 * t1 + c1) * std::pow(d, 3.0) / 6.0
        + (5.0 - 2.0 * c1 + 28.0 * t1 - 3.0 * c1 * c1 + 8.0 * ep2 + 24.0 * t1 * t1)
            * std::pow(d, 5.0) / 120.0) / cosFp;

    // Match JavaOsgbGeoreferencedTilesetWriter's CGCS2000 ECEF conversion.
    const double ecefE2 = 6.69438002290e-3;
    const double sinLat = std::sin(latitude), cosLat = std::cos(latitude);
    const double sinLon = std::sin(longitude), cosLon = std::cos(longitude);
    const double n = a / std::sqrt(1.0 - ecefE2 * sinLat * sinLat);
    const double ecefX = (n + height) * cosLat * cosLon;
    const double ecefY = (n + height) * cosLat * sinLon;
    const double ecefZ = (n * (1.0 - ecefE2) + height) * sinLat;
    transform = {
        -sinLon, cosLon, 0.0, 0.0,
        -sinLat * cosLon, -sinLat * sinLon, cosLat, 0.0,
        cosLat * cosLon, cosLat * sinLon, sinLat, 0.0,
        ecefX, ecefY, ecefZ, 1.0
    };
    return true;
}

json localBoxJson(const osg::BoundingBoxd& box) {
    return {(box.xMin() + box.xMax()) / 2.0, (box.yMin() + box.yMax()) / 2.0,
            (box.zMin() + box.zMax()) / 2.0, (box.xMax() - box.xMin()) / 2.0, 0.0, 0.0,
            0.0, (box.yMax() - box.yMin()) / 2.0, 0.0, 0.0, 0.0,
            std::max((box.zMax() - box.zMin()) / 2.0, 1.0)};
}

bool boxFromJson(const json& value, osg::BoundingBoxd& box) {
    if (!value.is_array() || value.size() != 12) return false;
    try {
        const double cx = value[0].get<double>(), cy = value[1].get<double>(), cz = value[2].get<double>();
        const double hx = std::abs(value[3].get<double>()), hy = std::abs(value[7].get<double>()), hz = std::abs(value[11].get<double>());
        box.set(cx - hx, cy - hy, cz - hz, cx + hx, cy + hy, cz + hz);
        return box.valid();
    } catch (...) {
        return false;
    }
}

bool isExternalTilesetUri(const std::string& uri) {
    return fs::path(uri).extension() == ".json";
}

// Assign a strict halving ladder bottom-up: external wrappers sit at the Tile
// base error and every pyramid level doubles the level below it.  Interpolating
// between two endpoints instead made the ratio depend on dataset extent - a
// small dataset collapsed the whole pyramid onto one error, and a large one
// spent its range on the top levels and then dropped an order of magnitude in
// the last step, so Cesium jumped straight from a merged proxy to Tile detail.
// A ratio fixed by construction cannot do either, and it matches the
// level-per-doubling geometry of the pyramid itself.  Returns the node's error.
double applyTopErrors(json& node, double externalError) {
    node["refine"] = "REPLACE";
    const std::string uri = node.value("content", json::object()).value("uri", "");
    double childError = 0.0;
    bool hasChildren = false;
    if (node.contains("children") && node["children"].is_array()) {
        for (auto& child : node["children"]) {
            childError = std::max(childError, applyTopErrors(child, externalError));
            hasChildren = true;
        }
    }
    const double error = (isExternalTilesetUri(uri) || !hasChildren) ? externalError
                                                                    : childError * 2.0;
    node["geometricError"] = error;
    return error;
}

// Assign a monotonically decreasing ladder to a staged external Tile tileset.
// 3D Tiles requires a child's geometric error to be no larger than its
// parent's; when it is larger, Cesium always refines past that node, so the
// level is built and published but never displayed at any distance.  Halving
// per depth keeps every native rung reachable and continuous with the pyramid.
void applyTileLadderErrors(json& node, double error) {
    node["refine"] = "REPLACE";
    const bool leaf = !node.contains("children") || !node["children"].is_array()
        || node["children"].empty();
    node["geometricError"] = leaf ? 0.0 : error;
    if (leaf) return;
    for (auto& child : node["children"]) applyTileLadderErrors(child, error / 2.0);
}

bool replaceFileAtomically(const fs::path& staged, const fs::path& target, std::string& error) {
#ifdef _WIN32
    if (!MoveFileExW(staged.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = "Atomic file replacement failed (Win32 " + std::to_string(GetLastError()) + "): " + toUtf8Path(target);
        return false;
    }
#else
    std::error_code renameError;
    fs::rename(staged, target, renameError);
    if (renameError) {
        error = "Atomic file replacement failed: " + toUtf8Path(target) + ": " + renameError.message();
        return false;
    }
#endif
    return true;
}

bool validateProxy(const fs::path& path, std::string& error) {
    if (!fs::is_regular_file(path) || fs::file_size(path) == 0) {
        error = "Proxy is missing or empty: " + toUtf8Path(path);
        return false;
    }
    OSGExtractResult result;
    OSGExtractMetadata metadata;
    if (!ReadExtractBinary(toUtf8Path(path), result, &metadata, &error)) return false;
    // A coarse parent proxy can legitimately be a single quad (2 triangles).
    // Reject only empty/invalid geometry; the bridge already uses the same
    // non-zero triangle rule when deciding whether a proxy can be published.
    if (metadata.triangleCount == 0 || !hasValidBoundingBox(metadata)) {
        error = "Proxy has no usable model geometry: " + toUtf8Path(path);
        return false;
    }
    return true;
}

bool sanitizeProxyBinary(const fs::path& path, std::string& error) {
    if (!fs::is_regular_file(path) || fs::file_size(path) == 0) {
        error = "Proxy is missing or empty: " + toUtf8Path(path);
        return false;
    }
    OSGExtractResult result;
    OSGExtractMetadata metadata;
    if (!ReadExtractBinary(toUtf8Path(path), result, &metadata, &error)) return false;
    if (metadata.triangleCount == 0 || !hasValidBoundingBox(metadata)) {
        error = "Proxy has no usable model geometry: " + toUtf8Path(path);
        return false;
    }

    constexpr unsigned char PROXY_HOLE_THRESHOLD = 8;
    bool changed = false;
    for (auto& mesh : result.meshes) {
        if (!mesh.material.baseColorTexture) continue;
        auto& texture = *mesh.material.baseColorTexture;
        if (texture.width <= 0 || texture.height <= 0
                || texture.data.size() != static_cast<std::size_t>(texture.width * texture.height * 3)) continue;
        const std::size_t pixels = static_cast<std::size_t>(texture.width) * texture.height;
        const auto isHole = [&texture, PROXY_HOLE_THRESHOLD](std::size_t pixel) {
            const std::size_t offset = pixel * 3;
            return texture.data[offset] <= PROXY_HOLE_THRESHOLD
                && texture.data[offset + 1] <= PROXY_HOLE_THRESHOLD
                && texture.data[offset + 2] <= PROXY_HOLE_THRESHOLD
                && (texture.alpha.empty() || texture.alpha[pixel] != 0);
        };
        std::vector<std::size_t> queue;
        queue.reserve(pixels);
        for (std::size_t pixel = 0; pixel < pixels; ++pixel) if (!isHole(pixel)) queue.push_back(pixel);
        std::size_t head = 0;
        while (head < queue.size()) {
            const std::size_t pixel = queue[head++];
            const int x = static_cast<int>(pixel % texture.width);
            const int y = static_cast<int>(pixel / texture.width);
            const std::size_t neighbors[4] = {
                x > 0 ? pixel - 1 : pixel,
                x + 1 < texture.width ? pixel + 1 : pixel,
                y > 0 ? pixel - texture.width : pixel,
                y + 1 < texture.height ? pixel + texture.width : pixel};
            for (const std::size_t neighbor : neighbors) {
                if (neighbor == pixel || !isHole(neighbor)) continue;
                for (int channel = 0; channel < 3; ++channel) {
                    texture.data[neighbor * 3 + channel] = texture.data[pixel * 3 + channel];
                }
                if (!texture.alpha.empty()) texture.alpha[neighbor] = texture.alpha[pixel];
                queue.push_back(neighbor);
                changed = true;
            }
        }
    }
    if (!changed) return true;
    const fs::path staged = path.string() + ".sanitize.tmp";
    if (!WriteExtractBinary(result, toUtf8Path(staged), nullptr, &error)) {
        fs::remove(staged);
        return false;
    }
    return replaceFileAtomically(staged, path, error);
}

bool stageExternalNode(json& node, const fs::path& sourceDirectory,
                       const std::string& uriPrefix, std::string& error) {
    node["refine"] = "REPLACE";
    if (node.contains("content") && node["content"].is_object()) {
        std::string uri = node["content"].value("uri", "");
        if (uri.empty() || uri.find("://") != std::string::npos || fs::path(uri).is_absolute()
                || uri.find("..") != std::string::npos) {
            error = "Unsafe external Tile content URI: " + uri;
            return false;
        }
        if (!fs::is_regular_file(sourceDirectory / fs::path(uri))) {
            error = "External Tile content is missing: " + toUtf8Path(sourceDirectory / fs::path(uri));
            return false;
        }
        node["content"]["uri"] = uriPrefix + fs::path(uri).generic_string();
    }
    if (node.contains("children") && node["children"].is_array()) {
        for (auto& child : node["children"]) {
            if (!stageExternalNode(child, sourceDirectory, uriPrefix, error)) return false;
        }
    }
    return true;
}

// validateTopTree() enforces this for the pyramid, but never descended into the
// staged Tile tilesets, which is how an inverted Tile ladder reached
// production.  Check the external subtree with the same rule before publishing.
bool validateErrorMonotonicity(const json& node, double parentError, const std::string& context,
                               std::string& error) {
    const double nodeError = node.value("geometricError", -1.0);
    if (nodeError < 0.0) {
        error = "Missing geometricError in " + context;
        return false;
    }
    if (nodeError > parentError + 1e-9) {
        error = "Inverted geometric error in " + context + ": child "
            + std::to_string(nodeError) + " exceeds parent " + std::to_string(parentError)
            + " (uri=" + node.value("content", json::object()).value("uri", "<none>") + ")";
        return false;
    }
    if (node.contains("children") && node["children"].is_array()) {
        for (const auto& child : node["children"]) {
            if (!validateErrorMonotonicity(child, nodeError, context, error)) return false;
        }
    }
    return true;
}

// The coarse parent model is allowed to cover less vertical range than its
// detailed groups.  A Tile bounding volume must nevertheless cover every
// descendant, otherwise Cesium can cull valid detail geometry before it has a
// chance to refine.  Expand, never shrink, the authored volumes while staging
// the immutable external tileset.
bool expandNodeBoundsToChildren(json& node, osg::BoundingBoxd& bounds, std::string& error) {
    if (!boxFromJson(node.value("boundingVolume", json::object()).value("box", json::array()), bounds)) {
        error = "Invalid external Tile bounding volume";
        return false;
    }
    if (node.contains("children") && node["children"].is_array()) {
        for (auto& child : node["children"]) {
            osg::BoundingBoxd childBounds;
            if (!expandNodeBoundsToChildren(child, childBounds, error)) return false;
            bounds.expandBy(childBounds);
        }
    }
    node["boundingVolume"]["box"] = localBoxJson(bounds);
    return true;
}

bool validateTopTree(const json& node, const fs::path& output, std::string& error) {
    const auto volume = node.value("boundingVolume", json::object()).value("box", json::array());
    osg::BoundingBoxd parent;
    if (!boxFromJson(volume, parent)) { error = "Invalid top-model bounding volume"; return false; }
    const double parentError = node.value("geometricError", -1.0);
    if (!std::isfinite(parentError) || parentError < 0.0 || node.value("refine", "") != "REPLACE") {
        error = "Invalid top-model geometric error or refine mode"; return false;
    }
    const std::string uri = node.value("content", json::object()).value("uri", "");
    if (!uri.empty()) {
        const fs::path content = output / fs::path(uri);
        if (!fs::is_regular_file(content) || fs::file_size(content) == 0) {
            error = "Missing top-model content: " + uri; return false;
        }
        if (content.extension() == ".b3dm") {
            std::ifstream input(content, std::ios::binary);
            char magic[4]{}; std::uint32_t version = 0, byteLength = 0;
            input.read(magic, 4); input.read(reinterpret_cast<char*>(&version), 4);
            input.read(reinterpret_cast<char*>(&byteLength), 4);
            if (!input || std::string(magic, 4) != "b3dm" || version != 1
                    || byteLength != fs::file_size(content) || byteLength % 8 != 0) {
                error = "Invalid top-model B3DM: " + uri; return false;
            }
        }
    }
    if (node.contains("children") && node["children"].is_array()) {
        for (const auto& child : node["children"]) {
            osg::BoundingBoxd childBox;
            if (!boxFromJson(child.value("boundingVolume", json::object()).value("box", json::array()), childBox)
                    || child.value("geometricError", -1.0) > parentError + 1e-9
                    || childBox.xMin() < parent.xMin() - 1e-6 || childBox.yMin() < parent.yMin() - 1e-6
                    || childBox.zMin() < parent.zMin() - 1e-6 || childBox.xMax() > parent.xMax() + 1e-6
                    || childBox.yMax() > parent.yMax() + 1e-6 || childBox.zMax() > parent.zMax() + 1e-6) {
                error = "Top-model parent does not contain child"; return false;
            }
            if (!validateTopTree(child, output, error)) return false;
        }
    }
    return true;
}

bool buildTopModelPyramid(const fs::path& input, const fs::path& output, const fs::path& profilePath,
                          std::size_t targetTriangles, double textureScale, std::string& error) {
    json profile = {
        // Root georeference is derived from metadata.xml and the output's
        // shared local origin below. A profile transform remains an explicit
        // escape hatch for callers that intentionally override the dataset.
        {"gltfUpAxis", "Z"}, {"rootGeometricError", 28.0},
        {"externalGeometricError", TILE_ROOT_GEOMETRIC_ERROR},
        // Merge budgets per pyramid level (index 0 is L1).  The low levels are
        // what the camera actually sees between roughly 2 and 5 km, so they
        // keep their texture; only the wide-area levels are tightened.  The
        // last entry applies to every deeper level.
        {"topTextureScaleByLevel", {1.0, 0.75, 0.5, 0.5, 0.5, 0.5}},
        {"topTargetTrianglesByLevel", {500000, 400000, 300000, 250000, 250000, 250000}}
    };
    bool explicitTransform = false;
    if (!profilePath.empty()) {
        json overrideProfile;
        if (!readJsonFile(profilePath, overrideProfile) || !overrideProfile.is_object()) {
            error = "Invalid model-pyramid profile: " + toUtf8Path(profilePath); return false;
        }
        explicitTransform = overrideProfile.contains("transform");
        profile.update(overrideProfile);
    }
    const double externalError = profile.value("externalGeometricError", TILE_ROOT_GEOMETRIC_ERROR);

    // Per-level merge budgets.  The CLI values remain the fallback so an
    // explicit --top-target-triangles / --top-texture-scale still wins for
    // callers that want the old uniform behaviour.  The last curve entry
    // applies to every level beyond its length.
    const auto readCurve = [&profile](const char* key, double fallback) {
        std::vector<double> curve;
        const auto entry = profile.find(key);
        if (entry != profile.end() && entry->is_array()) {
            for (const auto& value : *entry) {
                if (value.is_number()) curve.push_back(value.get<double>());
            }
        }
        if (curve.empty()) curve.push_back(fallback);
        return curve;
    };
    const std::vector<double> textureScaleCurve = readCurve("topTextureScaleByLevel", textureScale);
    const std::vector<double> targetTriangleCurve =
        readCurve("topTargetTrianglesByLevel", static_cast<double>(targetTriangles));
    const auto curveValue = [](const std::vector<double>& curve, int level) {
        const std::size_t index = std::min(static_cast<std::size_t>(std::max(level - 1, 0)),
                                           curve.size() - 1);
        return curve[index];
    };

    const auto buildTicks = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string buildId = "build-" + std::to_string(buildTicks);
    const fs::path topBuildDir = output / "TopModels" / buildId;
    const fs::path externalBuildDir = topBuildDir / "External";
    const fs::path nodeBuildDir = output / "Work" / "top" / "builds" / buildId;
    fs::create_directories(externalBuildDir);
    fs::create_directories(nodeBuildDir);

    std::set<std::string> expectedTiles;
    if (fs::is_directory(input / "Data")) {
        for (const auto& entry : fs::directory_iterator(input / "Data")) {
            if (!entry.is_directory()) continue;
            const std::string name = entry.path().filename().string();
            static const std::regex expectedPattern("^Tile_([+-][0-9]+)_([+-][0-9]+)$");
            if (std::regex_match(name, expectedPattern)
                    && fs::is_regular_file(entry.path() / (name + ".osgb"))) expectedTiles.insert(name);
        }
    }

    std::vector<TopNode> nodes;
    std::vector<std::string> overviewSources;
    std::set<std::string> successfulTiles;
    json failures = json::array();
    std::size_t sourceTileCount = 0;
    std::int64_t minimumX = std::numeric_limits<std::int64_t>::max();
    std::int64_t minimumY = std::numeric_limits<std::int64_t>::max();
    osg::Vec3d origin;
    bool hasOrigin = false;
    static const std::regex tilePattern("^Tile_([+-][0-9]+)_([+-][0-9]+)$");
    const fs::path leavesDir = output / "Work" / "top" / "leaves";
    const fs::path rehydrateDir = output / "Work" / "top" / "rehydrate";
    fs::create_directories(leavesDir);
    for (const auto& entry : fs::directory_iterator(output / "Tiles")) {
        if (!entry.is_directory()) continue;
        const std::string name = entry.path().filename().string();
        std::smatch match;
        if (!std::regex_match(name, match, tilePattern)) continue;
        json report;
        if (!readJsonFile(entry.path() / "content-report.json", report)
                || !fs::is_regular_file(entry.path() / "tileset.json")
                || !fs::is_regular_file(entry.path() / "parent.b3dm")) continue;
        osg::BoundingBoxd bounds;
        if (!boxFromJson(report.value("box", json::array()), bounds)) continue;
        const auto savedOrigin = report.value("localOrigin", json::array());
        if (!savedOrigin.is_array() || savedOrigin.size() != 3) continue;
        osg::Vec3d tileOrigin(savedOrigin[0].get<double>(), savedOrigin[1].get<double>(), savedOrigin[2].get<double>());
        if (!hasOrigin) { origin = tileOrigin; hasOrigin = true; }
        else if ((origin - tileOrigin).length() > 1e-6) { error = "Successful tiles use different local origins"; return false; }
        const std::int64_t gridX = std::stoll(match[1].str()), gridY = std::stoll(match[2].str());
        minimumX = std::min(minimumX, gridX); minimumY = std::min(minimumY, gridY);
        const fs::path leafProxy = leavesDir / (name + ".proxybin");
        std::string proxyError;
        if (!sanitizeProxyBinary(leafProxy, proxyError)) {
            const fs::path source = input / "Data" / name / (name + ".osgb");
            const fs::path temporary = rehydrateDir / name;
            const fs::path stagedProxy = temporary / "parent.proxybin";
            fs::create_directories(temporary);
            json response;
            std::string leafError;
            const json request = {{"inputs", {toUtf8Path(source)}},
                {"full", {{"output", toUtf8Path(temporary / "parent.fullbin")},
                          {"b3dm", toUtf8Path(temporary / "parent.b3dm")},
                          {"localOrigin", {origin.x(), origin.y(), origin.z()}}}},
                {"proxy", {{"output", toUtf8Path(stagedProxy)}, {"simplifyRatio", 1.0},
                           {"targetTriangles", 0}, {"textureScale", 1.0}}}};
            if (!fs::is_regular_file(source) || !writeGroup(request, response, leafError)
                    || !validateProxy(stagedProxy, leafError)
                    || !replaceFileAtomically(stagedProxy, leafProxy, leafError)) {
                fs::remove_all(temporary);
                error = "Failed to build complete top proxy for " + name + ": "
                    + (leafError.empty() ? "source root missing" : leafError);
                return false;
            }
            fs::remove_all(temporary);
        }

        json external;
        if (!readJsonFile(entry.path() / "tileset.json", external) || !external.contains("root")) {
            error = "Invalid external tileset: " + toUtf8Path(entry.path() / "tileset.json");
            return false;
        }
        external["geometricError"] = externalError;
        external["asset"]["gltfUpAxis"] = profile.value("gltfUpAxis", "Z");
        external["asset"]["tilesetVersion"] = "full-proxy-native-lod-ladder-v1";
        const std::string externalPrefix = "../../../Tiles/" + name + "/";
        if (!stageExternalNode(external["root"], entry.path(), externalPrefix, error)) return false;
        // Re-derive the whole Tile ladder here so the pyramid and the Tile it
        // wraps always agree on the base error, whatever the profile sets.
        applyTileLadderErrors(external["root"], externalError);
        if (!validateErrorMonotonicity(external["root"], externalError,
                                       "external Tile " + name, error)) return false;
        if (!expandNodeBoundsToChildren(external["root"], bounds, error)) return false;
        const fs::path stagedExternal = externalBuildDir / (name + ".json");
        {
            std::ofstream stream(stagedExternal);
            stream << external.dump(2);
            if (!stream) { error = "Failed to stage external tileset: " + toUtf8Path(stagedExternal); return false; }
        }
        std::vector<fs::path> proxies{leafProxy};
        overviewSources.push_back(toUtf8Path(leafProxy));
        const std::string externalUri = "TopModels/" + buildId + "/External/" + name + ".json";
        json tree = {{"boundingVolume", {{"box", localBoxJson(bounds)}}}, {"geometricError", 0.0},
                     {"refine", "REPLACE"}, {"content", {{"uri", externalUri}}}};
        nodes.push_back({gridX, gridY, bounds, std::move(proxies), std::move(tree)});
        successfulTiles.insert(name);
        ++sourceTileCount;
    }
    for (const auto& expected : expectedTiles) {
        if (!successfulTiles.count(expected)) {
            failures.push_back({{"tile", expected}, {"phase", "source-tile"}, {"message", "no successful Tile output"}});
        }
    }
    if (nodes.empty()) { error = "No successful Tile outputs were found"; return false; }
    json transform = profile.value("transform", json::array());
    if (!explicitTransform) {
        if (!hasOrigin) {
            error = "No shared local origin found for dynamic root transform";
            return false;
        }
        if (!buildDynamicRootTransform(input, origin, transform, error)) return false;
    }
    if (!transform.is_array() || transform.size() != 16) {
        error = "Profile transform must contain 16 values";
        return false;
    }
    for (auto& node : nodes) { node.x -= minimumX; node.y -= minimumY; }
    std::size_t modelCount = 0;
    int level = 0;
    while (nodes.size() > 1) {
        if (++level > 63) { error = "Model pyramid did not converge"; return false; }
        std::map<std::pair<std::int64_t, std::int64_t>, std::vector<TopNode>> buckets;
        for (auto& node : nodes) buckets[{node.x / 2, node.y / 2}].push_back(std::move(node));
        std::vector<TopNode> next;
        for (auto& [key, children] : buckets) {
            if (children.size() == 1) {
                children[0].x = key.first; children[0].y = key.second;
                next.push_back(std::move(children[0]));
                continue;
            }
            osg::BoundingBoxd bounds;
            std::vector<fs::path> inputs;
            json childTrees = json::array();
            for (auto& child : children) {
                bounds.expandBy(child.bounds);
                inputs.insert(inputs.end(), child.proxies.begin(), child.proxies.end());
                childTrees.push_back(std::move(child.tree));
            }
            const std::string stem = "L" + std::to_string(level) + "_" + std::to_string(key.first) + "_" + std::to_string(key.second);
            const fs::path proxy = nodeBuildDir / (stem + ".proxybin");
            const fs::path b3dm = topBuildDir / (stem + ".b3dm");
            json tree = {{"boundingVolume", {{"box", localBoxJson(bounds)}}}, {"geometricError", 0.0},
                         {"refine", "REPLACE"}, {"children", std::move(childTrees)}};
            std::vector<fs::path> parentProxies = inputs;
            if (!inputs.empty()) {
                json response;
                std::string mergeError;
                json inputPaths = json::array();
                for (const auto& path : inputs) inputPaths.push_back(toUtf8Path(path));
                const json request = {{"children", std::move(inputPaths)},
                    {"output", {{"proxy", toUtf8Path(proxy)}, {"b3dm", toUtf8Path(b3dm)}}},
                    {"targetTriangles", static_cast<std::size_t>(
                        std::max(1.0, curveValue(targetTriangleCurve, level)))},
                    {"textureScale", curveValue(textureScaleCurve, level)},
                    {"localOrigin", {origin.x(), origin.y(), origin.z()}}};
                if (mergeProxy(request, response, mergeError)
                        && fs::is_regular_file(proxy) && fs::is_regular_file(b3dm)
                        && response.value("proxy", json::object()).value("triangles", 0ULL) > 2) {
                    tree["content"] = {{"uri", "TopModels/" + buildId + "/" + b3dm.filename().string()}};
                    parentProxies = {proxy};
                    ++modelCount;
                } else {
                    failures.push_back({{"level", level}, {"x", key.first}, {"y", key.second},
                                        {"phase", "merge"}, {"message", mergeError.empty() ? "invalid model output" : mergeError}});
                }
            }
            next.push_back({key.first, key.second, bounds, std::move(parentProxies), std::move(tree)});
        }
        nodes = std::move(next);
    }
    json root = std::move(nodes[0].tree);
    osg::BoundingBoxd rootBounds;
    if (!boxFromJson(root.value("boundingVolume", json::object()).value("box", json::array()), rootBounds)) {
        error = "Invalid model-pyramid root bounds"; return false;
    }
    // The ladder shape is fixed by construction; the profile value only acts as
    // a floor on the root, which can never break monotonicity.
    double rootError = applyTopErrors(root, externalError);
    const double rootErrorFloor = profile.value("rootGeometricError", 0.0);
    if (rootErrorFloor > rootError) {
        rootError = rootErrorFloor;
        root["geometricError"] = rootError;
    }
    root["transform"] = transform;
    bool hasRootOverview = false;
    std::string previousRootContent;
    fs::path rootProxyForCleanup;
    if (sourceTileCount > 1 && !nodes[0].proxies.empty() && !overviewSources.empty()) {
        const fs::path rootProxy = nodes[0].proxies.front();
        rootProxyForCleanup = rootProxy;
        previousRootContent = root.value("content", json::object()).value("uri", "");
        OSGExtractMetadata overviewMetadata;
        overviewMetadata.boundingBox.set(rootBounds.xMin() + origin.x(), rootBounds.yMin() + origin.y(),
                                        rootBounds.zMin() + origin.z(), rootBounds.xMax() + origin.x(),
                                        rootBounds.yMax() + origin.y(), rootBounds.zMax() + origin.z());
        OSGExtractResult overview;
        if (!buildTopRasterProxy({toUtf8Path(rootProxy)}, overviewMetadata, origin, overview, error)) return false;
        const fs::path overviewB3dm = topBuildDir / "RootProxyGrid.b3dm";
        if (!WriteExtractB3dm(overview, toUtf8Path(overviewB3dm), nullptr, &error)) return false;
        root["content"] = {{"uri", "TopModels/" + buildId + "/RootProxyGrid.b3dm"}};
        hasRootOverview = true;
        ++modelCount;
    }
    const std::string rootContent = root.value("content", json::object()).value("uri", "");
    if (sourceTileCount > 1 && (rootContent.rfind("TopModels/" + buildId + "/", 0) != 0
            || fs::path(rootContent).extension() != ".b3dm")) {
        error = "Top model does not completely cover every successful Tile";
        return false;
    }
    std::string validationError;
    if (!validateTopTree(root, output, validationError)) { error = validationError; return false; }
    if (hasRootOverview) {
        if (previousRootContent.rfind("TopModels/" + buildId + "/", 0) == 0) {
            fs::remove(output / fs::path(previousRootContent));
        }
        if (!rootProxyForCleanup.empty()) fs::remove(rootProxyForCleanup);
    }
    const json tileset = {{"asset", {{"version", "1.0"}, {"gltfUpAxis", profile.value("gltfUpAxis", "Z")},
                                      {"tilesetVersion", "full-proxy-model-pyramid-v1"}}},
                          {"geometricError", rootError}, {"root", root}};
    const fs::path temporaryTileset = output / ("tileset.json.model-pyramid." + buildId + ".tmp");
    std::ofstream(temporaryTileset) << tileset.dump(2);
    if (!fs::is_regular_file(temporaryTileset) || fs::file_size(temporaryTileset) == 0) {
        error = "Failed to write model-pyramid tileset"; return false;
    }
    const fs::path targetTileset = output / "tileset.json";
    const fs::path backupTileset = output / "tileset.json.before-model-pyramid";
    std::error_code fileError;
    if (fs::is_regular_file(targetTileset)) {
        fs::copy_file(targetTileset, backupTileset, fs::copy_options::overwrite_existing, fileError);
        if (fileError) {
            error = "Failed to back up current tileset before publication: " + fileError.message();
            return false;
        }
    }
    if (!replaceFileAtomically(temporaryTileset, targetTileset, error)) return false;
    const json report = {{"sourceTiles", sourceTileCount}, {"modelCount", modelCount},
                         {"expectedSourceTiles", expectedTiles.size()}, {"buildId", buildId},
                         {"partial", !failures.empty()}, {"failures", failures},
                         {"entry", toUtf8Path(targetTileset)}};
    std::ofstream(output / "model-pyramid-report.json") << report.dump(2);
    std::ofstream(output / "publication-validation.json") << json{{"valid", true}, {"modelCount", modelCount},
        {"partial", !failures.empty()}, {"rootRefine", "REPLACE"}, {"usesOverview", hasRootOverview},
        {"buildId", buildId}, {"rootGeometricError", rootError}}.dump(2);
    std::cout << "modelPyramidModels=" << modelCount << " partial=" << (!failures.empty()) << std::endl;
    return true;
}

// Build the native intermediate LOD ladder for every Tile.
//
// exportTile() emits only the source PagedLOD root and the deepest leaves, so a
// dataset whose root node is small (OSGB-01 ships a 13.7 KB root against
// OSGB-06's 106 KB) has nothing usable between the coarse root and full detail.
// The source already contains those rungs; this stage merges each requested
// level natively - no decimation, no texture scaling - and chains them between
// the Tile root and its detail groups.
bool buildLodLadder(const fs::path& input, const fs::path& output, const std::string& requestedTile,
                    const std::vector<int>& requestedLevels, json& report, std::string& error) {
    const fs::path tilesDirectory = output / "Tiles";
    if (!fs::is_directory(tilesDirectory)) { error = "Tile output directory is missing"; return false; }
    if (requestedLevels.empty()) { error = "No LOD ladder levels were requested"; return false; }
    json completed = json::array(), failed = json::array(), skipped = json::array();
    for (const auto& entry : fs::directory_iterator(tilesDirectory)) {
        if (!entry.is_directory()) continue;
        if (!requestedTile.empty() && entry.path().filename().string() != requestedTile) continue;
        const std::string tileName = entry.path().filename().string();
        const fs::path tilesetPath = entry.path() / "tileset.json";
        json tileset;
        if (!readJsonFile(tilesetPath, tileset) || !tileset.contains("root")) {
            failed.push_back({{"tile", tileName}, {"reason", "Invalid Tile tileset"}});
            continue;
        }
        // Peel a ladder left by an earlier run so the chain is rebuilt from the
        // original detail groups instead of nesting on top of itself.
        json detailChildren = tileset["root"].value("children", json::array());
        while (detailChildren.size() == 1
                && isLadderUri(detailChildren[0].value("content", json::object()).value("uri", ""))) {
            detailChildren = detailChildren[0].value("children", json::array());
        }
        // Only rungs the data actually ships are built.  A requested level this
        // Tile does not contain is reported, never fabricated.
        const std::set<int> available = collectSourceLevels(input / "Data" / tileName);
        std::vector<int> levels;
        json missing = json::array();
        for (const int level : requestedLevels) {
            if (available.count(level)) levels.push_back(level);
            else missing.push_back(level);
        }
        std::sort(levels.begin(), levels.end());
        if (levels.empty()) {
            skipped.push_back({{"tile", tileName}, {"reason", "No requested level exists in source"},
                    {"availableLevels", json(available)}});
            continue;
        }
        json sourceReport;
        if (!readJsonFile(entry.path() / "content-report.json", sourceReport)) {
            failed.push_back({{"tile", tileName}, {"reason", "Invalid Tile content report"}});
            continue;
        }
        const auto localOrigin = sourceReport.value("localOrigin", json::array());
        if (!localOrigin.is_array() || localOrigin.size() != 3) {
            failed.push_back({{"tile", tileName}, {"reason", "Missing Tile local origin"}});
            continue;
        }
        const fs::path sourceRoot = input / "Data" / tileName / (tileName + ".osgb");
        const fs::path work = output / "Work" / "lod" / tileName;
        json rungs = json::array(), builtLevels = json::array();
        std::string tileError;
        bool tileFailed = false;
        for (const int level : levels) {
            const fs::path b3dm = entry.path() / ladderFileName(level);
            std::error_code fileError;
            // A rung is resumable only when its content is present and
            // non-empty; a truncated file from an interrupted run is rebuilt.
            const bool published = fs::is_regular_file(b3dm, fileError) && !fileError
                    && fs::file_size(b3dm, fileError) > 0 && !fileError;
            if (!published) {
                std::set<fs::path> visiting;
                std::vector<Leaf> levelLeaves;
                collectLeaves(sourceRoot, "lod:" + tileName + ":" + std::to_string(level),
                              level, visiting, levelLeaves);
                if (levelLeaves.empty()) { missing.push_back(level); continue; }
                std::vector<std::string> inputs;
                for (const auto& leaf : levelLeaves) inputs.push_back(toUtf8Path(leaf.path));
                std::sort(inputs.begin(), inputs.end());
                fs::create_directories(work);
                const fs::path levelFull = work / ("L" + std::to_string(level) + ".fullbin");
                const fs::path levelProxy = work / ("L" + std::to_string(level) + ".proxybin");
                // Native quality: a faithful merge of the source nodes at this
                // level, never a decimation of the level below it.
                const json request = {{"inputs", inputs},
                        {"full", {{"output", toUtf8Path(levelFull)}, {"b3dm", toUtf8Path(b3dm)},
                                  {"localOrigin", localOrigin}}},
                        {"proxy", {{"output", toUtf8Path(levelProxy)}, {"simplifyRatio", 1.0},
                                   {"targetTriangles", 0}, {"textureScale", 1.0}}}};
                std::cerr << "phase=lod-decode tile=" << tileName << " level=" << level
                          << " inputs=" << inputs.size() << std::endl;
                json response;
                OSGExtractResult ignored;
                OSGExtractMetadata metadata;
                if (!writeGroup(request, response, tileError)
                        || !ReadExtractBinary(toUtf8Path(levelFull), ignored, &metadata, &tileError)
                        || metadata.triangleCount == 0 || !hasValidBoundingBox(metadata)) {
                    fs::remove(b3dm);
                    failed.push_back({{"tile", tileName}, {"level", level},
                            {"reason", tileError.empty() ? "Invalid LOD output" : tileError}});
                    tileFailed = true;
                    break;
                }
            }
            rungs.push_back(json{{"boundingVolume", tileset["root"].value("boundingVolume", json::object())},
                    {"refine", "REPLACE"}, {"content", {{"uri", ladderFileName(level)}}}});
            builtLevels.push_back(level);
        }
        fs::remove_all(work);
        if (tileFailed) continue;
        if (rungs.empty()) {
            skipped.push_back({{"tile", tileName}, {"reason", "No readable source node at any requested level"}});
            continue;
        }
        // Chain the rungs coarse-to-fine between the Tile root and its groups.
        // Geometric errors are assigned at publication by applyTileLadderErrors,
        // the single place that knows the dataset-wide base error.
        json chain = std::move(detailChildren);
        for (auto rung = rungs.rbegin(); rung != rungs.rend(); ++rung) {
            (*rung)["children"] = std::move(chain);
            chain = json::array({std::move(*rung)});
        }
        tileset["root"]["children"] = std::move(chain);
        // Keep the standalone Tile tileset valid on its own.  The publisher
        // re-runs this with the dataset's base error, but a file that ships
        // nodes without a geometricError is invalid 3D Tiles in the meantime.
        applyTileLadderErrors(tileset["root"], TILE_ROOT_GEOMETRIC_ERROR);
        tileset["geometricError"] = TILE_ROOT_GEOMETRIC_ERROR;
        const fs::path staged = tilesetPath.string() + ".ladder.tmp";
        {
            std::ofstream stream(staged);
            stream << tileset.dump(2);
            if (!stream) {
                fs::remove(staged);
                failed.push_back({{"tile", tileName}, {"reason", "Failed to stage Tile tileset"}});
                continue;
            }
        }
        if (!replaceFileAtomically(staged, tilesetPath, tileError)) {
            fs::remove(staged);
            failed.push_back({{"tile", tileName}, {"reason", tileError}});
            continue;
        }
        completed.push_back({{"tile", tileName}, {"levels", builtLevels}, {"missingLevels", missing}});
    }
    json requested = json::array();
    for (const int level : requestedLevels) requested.push_back(level);
    report = {{"completed", completed}, {"failed", failed}, {"skipped", skipped},
              {"requestedLevels", requested}};
    const fs::path reportPath = output / "middle-lod-report.json";
    const fs::path stagedReport = reportPath.string() + ".tmp";
    std::ofstream(stagedReport) << report.dump(2);
    std::string publishError;
    if (!replaceFileAtomically(stagedReport, reportPath, publishError)) {
        fs::remove(stagedReport); error = publishError; return false;
    }
    std::cout << "lodLadderCompleted=" << completed.size() << " failed=" << failed.size()
              << " skipped=" << skipped.size() << std::endl;
    return true;
}

bool exportTile(const fs::path& output, const fs::path& tileRoot, int maxLevel,
                const osg::Vec3d& origin, json& result, std::string& error) {
    std::cerr << "phase=export-start tile=" << tileRoot.stem().string() << std::endl;
    std::set<fs::path> visiting;
    std::vector<Leaf> leaves;
    collectLeaves(tileRoot, "root:" + tileRoot.stem().string(), maxLevel, visiting, leaves);
    if (leaves.empty()) { error = "No reachable OSGB leaf found"; return false; }
    std::cerr << "phase=leaves-collected tile=" << tileRoot.stem().string()
              << " count=" << leaves.size() << std::endl;
    const std::string tileName = tileRoot.stem().string();
    const fs::path tileDir = output / "Tiles" / tileName;
    const fs::path proxyDir = output / "Work" / "proxy" / tileName;
    const fs::path topProxyDir = output / "Work" / "top" / "leaves";
    const fs::path fullDir = output / "Work" / "full" / tileName;
    const fs::path parentB3dm = tileDir / "parent.b3dm";
    if (isCurrentTileOutput(tileDir / "tileset.json", tileDir / "content-report.json", parentB3dm, origin)) {
        result = {{"tileName", tileName}, {"tileset", toUtf8Path(tileDir / "tileset.json")}, {"reused", true}};
        return true;
    }
    // A changed runner version must not retain groups emitted by an older run:
    // they can no longer be referenced by the regenerated tileset.
    fs::remove_all(tileDir);
    fs::remove_all(proxyDir);
    fs::remove_all(fullDir);
    fs::create_directories(tileDir);
    fs::create_directories(proxyDir);
    // Preserve the source PagedLOD root as coarse fallback.  Leaf-only output
    // drops this valid parent representation and exposes incomplete child imagery.
    const fs::path parentFull = fullDir / "parent.fullbin";
    fs::create_directories(topProxyDir);
    const fs::path parentProxy = topProxyDir / (tileName + ".proxybin");
    json parentResponse;
    const json parentRequest = {{"inputs", {toUtf8Path(tileRoot)}},
            {"full", {{"output", toUtf8Path(parentFull)}, {"b3dm", toUtf8Path(parentB3dm)},
                    {"localOrigin", {origin.x(), origin.y(), origin.z()}}}},
            {"proxy", {{"output", toUtf8Path(parentProxy)}, {"simplifyRatio", 1.0},
                    {"targetTriangles", 0}, {"textureScale", 1.0}}}};
    std::cerr << "phase=parent-decode tile=" << tileName << std::endl;
    if (!writeGroup(parentRequest, parentResponse, error)) return false;
    OSGExtractResult ignoredParent;
    OSGExtractMetadata parentMetadata;
    if (!ReadExtractBinary(toUtf8Path(parentFull), ignoredParent, &parentMetadata, &error)) return false;
    if (parentMetadata.triangleCount == 0 || !hasValidBoundingBox(parentMetadata)) {
        error = "Source PagedLOD root produced no valid fallback geometry";
        return false;
    }
    json children = json::array();
    std::vector<std::string> proxies;
    json skippedGroups = json::array();
    std::size_t groupNumber = 0;
    const std::size_t leafCount = leaves.size();
    double minX = parentMetadata.boundingBox.xMin() - origin.x();
    double minY = parentMetadata.boundingBox.yMin() - origin.y();
    double minZ = parentMetadata.boundingBox.zMin() - origin.z();
    double maxX = parentMetadata.boundingBox.xMax() - origin.x();
    double maxY = parentMetadata.boundingBox.yMax() - origin.y();
    double maxZ = parentMetadata.boundingBox.zMax() - origin.z();
    for (const auto& group : planGroups(std::move(leaves))) {
        const std::string groupName = "group-" + std::to_string(++groupNumber);
        std::vector<std::string> inputs;
        for (const auto& leaf : group) inputs.push_back(toUtf8Path(leaf.path));
        const fs::path b3dm = tileDir / (groupName + ".b3dm");
        const fs::path proxyPath = proxyDir / (groupName + ".proxybin");
        const fs::path fullPath = fullDir / (groupName + ".fullbin");
        json response;
        const json request = {{"inputs", inputs},
                {"full", {{"output", toUtf8Path(fullPath)}, {"b3dm", toUtf8Path(b3dm)},
                        {"localOrigin", {origin.x(), origin.y(), origin.z()}}}},
                {"proxy", {{"output", toUtf8Path(proxyPath)}, {"simplifyRatio", 0.5},
                        {"targetTriangles", 200000}, {"textureScale", 0.5}}}};
        std::cerr << "phase=group-decode tile=" << tileName << " group=" << groupName
                  << " inputs=" << inputs.size() << std::endl;
        if (!writeGroup(request, response, error)) {
            // Invalid/corrupt source leaves are expected in repaired OSGB data.
            // A group whose every leaf is unreadable has no safe child content,
            // but the parent fallback remains valid; omit only this child rather
            // than discarding the complete 100 m Tile.
            if (error.find("Failed to read all OSG node files") != std::string::npos) {
                skippedGroups.push_back({{"group", groupName}, {"reason", error}, {"inputCount", inputs.size()}});
                error.clear();
                continue;
            }
            return false;
        }
        OSGExtractResult ignoredFull;
        OSGExtractMetadata proxyMetadata;
        if (!ReadExtractBinary(toUtf8Path(proxyPath), ignoredFull, &proxyMetadata, &error)) return false;
        if (proxyMetadata.triangleCount == 0 || !hasValidBoundingBox(proxyMetadata)) {
            fs::remove(b3dm);
            fs::remove(proxyPath);
            fs::remove(fullPath);
            continue;
        }
        // Proxy currently preserves the verified Full mesh, so its metadata is the Full metadata.
        const auto& box = proxyMetadata.boundingBox;
        minX = std::min(minX, box.xMin() - origin.x()); minY = std::min(minY, box.yMin() - origin.y()); minZ = std::min(minZ, box.zMin() - origin.z());
        maxX = std::max(maxX, box.xMax() - origin.x()); maxY = std::max(maxY, box.yMax() - origin.y()); maxZ = std::max(maxZ, box.zMax() - origin.z());
        children.push_back({{"boundingVolume", {{"box", boxJson(proxyMetadata, origin)}}}, {"geometricError", 0.0},
                {"content", {{"uri", groupName + ".b3dm"}}}, {"refine", "REPLACE"}});
        proxies.push_back(toUtf8Path(proxyPath));
    }
    // A repaired source tile can legitimately have only unreadable detail leaves.
    // Its verified PagedLOD root is still a valid coarse fallback, so publish a
    // parent-only tile instead of converting the skipped detail into a tile-wide
    // failure.
    const json rootBox = {(minX + maxX) / 2.0, (minY + maxY) / 2.0, (minZ + maxZ) / 2.0,
            (maxX - minX) / 2.0, 0.0, 0.0, 0.0, (maxY - minY) / 2.0, 0.0, 0.0, 0.0, std::max((maxZ - minZ) / 2.0, 1.0)};
    // The source PagedLOD root is the authoritative coarse representation.
    // parent.b3dm was produced directly from its model and texture above; do not
    // synthesize a replacement by rasterizing all detailed children.
    const fs::path rootB3dm = parentB3dm;
    // Placeholder ladder: the group children are terminal, the root carries the
    // dataset base error.  buildLodLadder() inserts the native rungs and
    // applyTileLadderErrors() assigns the final halving ladder at publication.
    json tileset = {{"asset", {{"version", "1.0"}}}, {"geometricError", TILE_ROOT_GEOMETRIC_ERROR},
            {"root", {{"boundingVolume", {{"box", rootBox}}}, {"geometricError", TILE_ROOT_GEOMETRIC_ERROR},
                    {"refine", "REPLACE"},
                    {"content", {{"uri", rootB3dm.filename().string()}}}, {"children", children}}}};
    std::ofstream(tileDir / "tileset.json") << tileset.dump(2);
    std::ofstream(tileDir / "content-report.json") << json{{"runnerVersion", RUNNER_VERSION}, {"tileName", tileName},
            {"localOrigin", {origin.x(), origin.y(), origin.z()}}, {"hasRealGeometry", true},
            {"meshCount", leafCount}, {"parentTriangleCount", parentMetadata.triangleCount}, {"skippedGroups", skippedGroups},
            {"box", rootBox}, {"tileset", toUtf8Path(tileDir / "tileset.json")}, {"b3dm", nullptr}}.dump(2);
    fs::remove_all(proxyDir);
    fs::remove_all(fullDir);

    result = {{"tileName", tileName}, {"tileset", toUtf8Path(tileDir / "tileset.json")}, {"groupCount", children.size()}, {"leafCount", leafCount}};
    return true;
}
}

int main(int argc, char** argv) {
    std::cerr << "FullProxyRunner start version=" << RUNNER_VERSION << std::endl;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--worker") return runWorker();
    }
    fs::path input, output;
    int threads = std::max(1u, std::thread::hardware_concurrency() / 2);
    int maxLevel = INT_MAX;
    std::string requestedTile;
    fs::path manifestPath;
    fs::path profilePath;
    bool buildTopPyramid = false;
    bool buildLadderOnly = false;
    // Native rungs inserted between the Tile root and its detail groups.  The
    // source is scanned per Tile, so a level absent from a dataset is skipped
    // rather than failing the run.
    std::vector<int> lodLevels = {16, 17, 18, LEGACY_MIDDLE_LEVEL};
    std::size_t topTargetTriangles = 250000;
    double topTextureScale = 0.5;
    osg::Vec3d origin(0.0, 0.0, 0.0);
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--input" && i + 1 < argc) input = argv[++i];
        else if (arg == "--output" && i + 1 < argc) output = argv[++i];
        else if (arg == "--threads" && i + 1 < argc) threads = std::max(1, std::stoi(argv[++i]));
        else if (arg == "--max-level" && i + 1 < argc) maxLevel = std::stoi(argv[++i]);
        else if (arg == "--tile" && i + 1 < argc) requestedTile = argv[++i];
        else if (arg == "--manifest" && i + 1 < argc) manifestPath = argv[++i];
        else if (arg == "--profile" && i + 1 < argc) profilePath = argv[++i];
        else if (arg == "--build-top-pyramid") buildTopPyramid = true;
        else if (arg == "--build-lod-ladder") buildLadderOnly = true;
        else if (arg == "--lod-levels" && i + 1 < argc) {
            lodLevels.clear();
            std::stringstream levelStream(argv[++i]);
            std::string token;
            while (std::getline(levelStream, token, ',')) {
                try {
                    const int level = std::stoi(token);
                    if (level >= 0) lodLevels.push_back(level);
                } catch (const std::exception&) {
                    std::cerr << "Invalid --lod-levels entry: " << token << std::endl;
                    return 2;
                }
            }
        }
        // Legacy spelling: a single-rung ladder at the requested level.
        else if (arg == "--build-middle-lods") buildLadderOnly = true;
        else if (arg == "--middle-max-level" && i + 1 < argc) lodLevels = {std::stoi(argv[++i])};
        else if (arg == "--top-target-triangles" && i + 1 < argc) topTargetTriangles = std::stoull(argv[++i]);
        else if (arg == "--top-texture-scale" && i + 1 < argc) topTextureScale = std::stod(argv[++i]);
        else if (arg == "--local-origin" && i + 3 < argc) {
            // Do not combine increments in one call: C++ does not guarantee
            // argument evaluation order, which can permute X/Y/Z.
            const double x = std::stod(argv[++i]);
            const double y = std::stod(argv[++i]);
            const double z = std::stod(argv[++i]);
            origin.set(x, y, z);
        }
    }
    const fs::path data = input / "Data";
    if (input.empty() || output.empty() || !fs::is_directory(data)) {
        std::cerr << "Usage: FullProxyRunner --input <OSGB root> --output <output root> [--threads N] [--tile Tile_name] [--max-level N] [--local-origin x y z] [--manifest PATH] [--build-lod-ladder] [--lod-levels 16,17,18,19] [--build-top-pyramid] [--profile PATH]" << std::endl;
        return 2;
    }
    if (buildLadderOnly) {
        json ladderReport;
        std::string ladderError;
        if (!buildLodLadder(input, output, requestedTile, lodLevels, ladderReport, ladderError)) {
            std::cerr << "lodLadderFailed=" << ladderError << std::endl;
            return 1;
        }
        return 0;
    }
    if (buildTopPyramid) {
        if (!fs::is_directory(output / "Tiles") || topTargetTriangles == 0
                || !(topTextureScale > 0.0 && topTextureScale <= 1.0)) {
            std::cerr << "Invalid model-pyramid output or budget" << std::endl;
            return 2;
        }
        std::string topError;
        if (!buildTopModelPyramid(input, output, profilePath, topTargetTriangles, topTextureScale, topError)) {
            std::cerr << "modelPyramidFailed=" << topError << std::endl;
            return 1;
        }
        return 0;
    }
    std::cerr << "phase=arguments-valid input=" << toUtf8Path(input)
              << " output=" << toUtf8Path(output) << std::endl;
    std::vector<fs::path> roots;
    for (const auto& entry : fs::directory_iterator(data)) {
        if (!entry.is_directory()) continue;
        const fs::path root = entry.path() / (entry.path().filename().string() + ".osgb");
        if (fs::is_regular_file(root) && (requestedTile.empty() || entry.path().filename().string() == requestedTile)) roots.push_back(root);
    }
    std::sort(roots.begin(), roots.end());
    std::cerr << "phase=roots-discovered count=" << roots.size() << std::endl;
    fs::create_directories(output);
    std::atomic_size_t next{0};
    std::mutex resultsMutex;
    json completed = json::array(), failed = json::array();
    auto worker = [&] {
        while (true) {
            const std::size_t index = next.fetch_add(1);
            if (index >= roots.size()) return;
            json result;
            std::string error;
            if (exportTile(output, roots[index], maxLevel, origin, result, error)) {
                std::lock_guard lock(resultsMutex);
                completed.push_back(std::move(result));
                if (completed.size() == roots.size() || completed.size() % 10 == 0) {
                    std::cout << "completedTiles=" << completed.size() << "/" << roots.size()
                              << " failedTiles=" << failed.size() << std::endl;
                }
            } else {
                std::lock_guard lock(resultsMutex);
                failed.push_back({{"tile", roots[index].string()}, {"message", error}});
                std::cerr << "failedTile=" << roots[index].string() << " message=" << error << std::endl;
            }
        }
    };
    std::vector<std::thread> workers;
    for (int i = 0; i < std::min<int>(threads, static_cast<int>(roots.size())); ++i) workers.emplace_back(worker);
    for (auto& workerThread : workers) workerThread.join();
    if (manifestPath.empty()) manifestPath = output / "native-full-proxy-manifest.json";
    if (!manifestPath.parent_path().empty()) fs::create_directories(manifestPath.parent_path());
    std::ofstream(manifestPath) << json{{"completed", completed}, {"failed", failed}}.dump(2);
    std::cout << "completed=" << completed.size() << " failed=" << failed.size() << std::endl;
    // A mixed source is a usable partial result: keep the pipeline moving when
    // at least one tile completed. Only an all-failed batch is a failed run.
    return completed.empty() ? 1 : 0;
}
