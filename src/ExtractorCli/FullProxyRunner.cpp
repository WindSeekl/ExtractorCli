#include "OSGConvert/OSGExtractorBridge.h"

#include <nlohmann/json.hpp>
#include <osg/GL>
#include <osg/Vec3>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <limits>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

using json = nlohmann::json;

// Implemented by ExtractorCli's protocol module (main.cpp compiled without its CLI main).
bool writeGroup(const json& request, json& response, std::string& errorMessage);
using namespace scially;
namespace fs = std::filesystem;

namespace {
constexpr std::uintmax_t GROUP_BYTE_BUDGET = 32ULL * 1024ULL * 1024ULL;
// Bump this whenever the on-disk tile profile changes.  It prevents a resume
// run from accepting files emitted by the accidental full-texture build.
constexpr const char* RUNNER_VERSION = "native-full-proxy-v40-compact-publish";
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
    CesiumMesh plane;
    const float z = static_cast<float>(metadata.boundingBox.zMin() - origin.z());
    const float x0 = static_cast<float>(minX - origin.x()), x1 = static_cast<float>(maxX - origin.x());
    const float y0 = static_cast<float>(minY - origin.y()), y1 = static_cast<float>(maxY - origin.y());
    plane.vertex = {{x0, y0, z}, {x1, y0, z}, {x1, y1, z}, {x0, y1, z}};
    plane.normals.assign(4, osg::Vec3f(0.0f, 0.0f, 1.0f));
    plane.texcoords = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
    plane.indices = {0, 1, 2, 0, 2, 3};
    plane.material.baseColorTexture = std::move(texture);
    plane.material.alphaCutoff = 0.01f;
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
    const fs::path parentProxy = proxyDir / "parent.proxybin";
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
    json tileset = {{"asset", {{"version", "1.0"}}}, {"geometricError", 512.0},
            {"root", {{"boundingVolume", {{"box", rootBox}}}, {"geometricError", 512.0}, {"refine", "REPLACE"},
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
    fs::path input, output;
    int threads = std::max(1u, std::thread::hardware_concurrency() / 2);
    int maxLevel = INT_MAX;
    std::string requestedTile;
    fs::path manifestPath;
    osg::Vec3d origin(0.0, 0.0, 0.0);
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--input" && i + 1 < argc) input = argv[++i];
        else if (arg == "--output" && i + 1 < argc) output = argv[++i];
        else if (arg == "--threads" && i + 1 < argc) threads = std::max(1, std::stoi(argv[++i]));
        else if (arg == "--max-level" && i + 1 < argc) maxLevel = std::stoi(argv[++i]);
        else if (arg == "--tile" && i + 1 < argc) requestedTile = argv[++i];
        else if (arg == "--manifest" && i + 1 < argc) manifestPath = argv[++i];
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
        std::cerr << "Usage: FullProxyRunner --input <OSGB root> --output <output root> [--threads N] [--tile Tile_name] [--max-level N] [--local-origin x y z] [--manifest PATH]" << std::endl;
        return 2;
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
    return failed.empty() ? 0 : 1;
}
