#include <OSGConvert/OSGExtractorBridge.h>
#include <iostream>
#include <string>
#include <fstream>
#include <nlohmann/json.hpp>
#include <vector>
#include <chrono>
#include <filesystem>
#include <algorithm>
#include <cmath>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace scially;
using json = nlohmann::json;

std::string utf8ToLocalPath(const std::string& value) {
#ifdef _WIN32
    if (value.empty()) return value;
    int wideLength = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (wideLength <= 0) return value;
    std::wstring widePath(wideLength, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), widePath.data(), wideLength);
    int localLength = WideCharToMultiByte(CP_ACP, 0, widePath.data(), wideLength, nullptr, 0, nullptr, nullptr);
    if (localLength <= 0) return value;
    std::string localPath(localLength, '\0');
    WideCharToMultiByte(CP_ACP, 0, widePath.data(), wideLength, localPath.data(), localLength, nullptr, nullptr);
    return localPath;
#else
    return value;
#endif
}

void printUsage() {
    std::cout << "Usage: ExtractorCli (--input <path> | --inputs-file <path>) --output <path> [--simplify-ratio <0..1>] [--include-texture-data <true|false>]" << std::endl;
    std::cout << "       ExtractorCli --worker" << std::endl;
}

bool extractOne(const std::string& inputPath,
                const std::string& outputPath,
                bool includeTextureData,
                std::size_t& meshCount,
                std::string& errorMessage) {
    OSGExtractorOptions options;
    options.includeTextureData = includeTextureData;
    OSGExtractResult result;
    if (!ExtractOSGB(inputPath, options, result, &errorMessage)) {
        return false;
    }

    std::ofstream outFile(outputPath, std::ios::binary | std::ios::trunc);
    if (!outFile.is_open()) {
        errorMessage = "Failed to open output file for writing: " + outputPath;
        return false;
    }
    outFile << result.toJsonString(includeTextureData, true);
    if (!outFile.good()) {
        errorMessage = "Failed to write output file: " + outputPath;
        return false;
    }
    meshCount = result.meshes.size();
    return true;
}

json metadataJson(const OSGExtractMetadata& metadata) {
    const auto& box = metadata.boundingBox;
    return {
        {"triangles", metadata.triangleCount},
        {"geometricError", metadata.geometricError},
        {"boundingBox", {{"min", {box.xMin(), box.yMin(), box.zMin()}}, {"max", {box.xMax(), box.yMax(), box.zMax()}}}}
    };
}

std::vector<std::string> requestPaths(const json& value) {
    std::vector<std::string> paths;
    if (!value.is_array()) return paths;
    for (const auto& item : value) {
        if (item.is_object() && item.contains("path") && item["path"].is_string()) paths.push_back(utf8ToLocalPath(item["path"]));
        else if (item.is_string()) paths.push_back(utf8ToLocalPath(item));
    }
    return paths;
}

void scaleTexture(CesiumTexture& texture, double scale) {
    if (scale >= 1.0 || scale <= 0.0 || texture.width <= 0 || texture.height <= 0
        || texture.data.size() != static_cast<size_t>(texture.width * texture.height * 3)
        || (!texture.alpha.empty() && texture.alpha.size() != static_cast<size_t>(texture.width * texture.height))) return;
    // Parent proxy construction is iterative. Without a floor, a valid 2K
    // source texture can be reduced to 1x1 after a few pyramid levels, which
    // makes the top-level atlas effectively black. Preserve a small but real
    // image at every Proxy level; Full textures are never passed here.
    constexpr int MIN_PROXY_TEXTURE_EDGE = 64;
    const int width = std::min(texture.width, std::max(MIN_PROXY_TEXTURE_EDGE,
            static_cast<int>(std::round(texture.width * scale))));
    const int height = std::min(texture.height, std::max(MIN_PROXY_TEXTURE_EDGE,
            static_cast<int>(std::round(texture.height * scale))));
    std::vector<unsigned char> pixels(static_cast<size_t>(width * height * 3));
    std::vector<unsigned char> alpha;
    if (!texture.alpha.empty()) alpha.resize(static_cast<size_t>(width * height));
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        // Use the actual target dimensions. The 64px floor can make a requested
        // reduction a no-op, in which case x / scale would incorrectly skip pixels.
        const int sourceX = std::min(texture.width - 1, static_cast<int>(
                (static_cast<long long>(x) * texture.width) / width));
        const int sourceY = std::min(texture.height - 1, static_cast<int>(
                (static_cast<long long>(y) * texture.height) / height));
        for (int channel = 0; channel < 3; ++channel)
            pixels[(y * width + x) * 3 + channel] = texture.data[(sourceY * texture.width + sourceX) * 3 + channel];
        if (!alpha.empty()) alpha[y * width + x] = texture.alpha[sourceY * texture.width + sourceX];
    }
    texture.width = width; texture.height = height; texture.data = std::move(pixels); texture.alpha = std::move(alpha);
}

void scaleProxyTextures(OSGExtractResult& result, double scale) {
    for (auto& mesh : result.meshes) {
        if (mesh.material.baseColorTexture) scaleTexture(*mesh.material.baseColorTexture, scale);
        if (mesh.material.normalTexture) scaleTexture(*mesh.material.normalTexture, scale);
    }
}

void fillProxyTextureHoles(CesiumTexture& texture) {
    if (texture.width <= 0 || texture.height <= 0
            || texture.data.size() != static_cast<std::size_t>(texture.width * texture.height * 3)) return;
    const std::size_t pixels = static_cast<std::size_t>(texture.width) * texture.height;
    const auto isBlackHole = [&texture](std::size_t pixel) {
        const std::size_t offset = pixel * 3;
        constexpr unsigned char PROXY_HOLE_THRESHOLD = 8;
        if (texture.data[offset] > PROXY_HOLE_THRESHOLD
                || texture.data[offset + 1] > PROXY_HOLE_THRESHOLD
                || texture.data[offset + 2] > PROXY_HOLE_THRESHOLD) return false;
        return texture.alpha.empty() || texture.alpha[pixel] != 0;
    };
    std::vector<std::size_t> queue;
    queue.reserve(pixels);
    for (std::size_t pixel = 0; pixel < pixels; ++pixel) {
        if (!isBlackHole(pixel)) queue.push_back(pixel);
    }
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
            if (neighbor == pixel || !isBlackHole(neighbor)) continue;
            for (int channel = 0; channel < 3; ++channel) {
                texture.data[neighbor * 3 + channel] = texture.data[pixel * 3 + channel];
            }
            if (!texture.alpha.empty()) texture.alpha[neighbor] = texture.alpha[pixel];
            queue.push_back(neighbor);
        }
    }
}

void fillProxyTextureHoles(OSGExtractResult& result) {
    for (auto& mesh : result.meshes) {
        if (mesh.material.baseColorTexture) fillProxyTextureHoles(*mesh.material.baseColorTexture);
    }
}

bool writeGroup(const json& request, json& response, std::string& errorMessage) {
    const auto inputs = requestPaths(request.value("inputs", json::array()));
    const auto full = request.value("full", json::object());
    const auto proxy = request.value("proxy", json::object());
    const std::string fullOutput = utf8ToLocalPath(full.value("output", ""));
    const std::string fullB3dmOutput = utf8ToLocalPath(full.value("b3dm", ""));
    const std::string proxyOutput = utf8ToLocalPath(proxy.value("output", ""));
    const double simplifyRatio = proxy.value("simplifyRatio", proxy.value("targetTriangles", 0) > 0 ? 0.5 : 1.0);
    const double textureScale = proxy.value("textureScale", 1.0);
    if (inputs.empty() || fullOutput.empty() || fullB3dmOutput.empty() || proxyOutput.empty()) {
        errorMessage = "extract-group requires inputs, full.output, full.b3dm and proxy.output";
        return false;
    }
    const auto fullParent = std::filesystem::path(fullOutput).parent_path();
    const auto fullB3dmParent = std::filesystem::path(fullB3dmOutput).parent_path();
    const auto proxyParent = std::filesystem::path(proxyOutput).parent_path();
    if (!fullParent.empty()) std::filesystem::create_directories(fullParent);
    if (!fullB3dmParent.empty()) std::filesystem::create_directories(fullB3dmParent);
    if (!proxyParent.empty()) std::filesystem::create_directories(proxyParent);
    OSGExtractorOptions options;
    OSGExtractResult fullResult, proxyResult;
    const auto decodeStarted = std::chrono::steady_clock::now();
    const std::size_t targetTriangles = proxy.value("targetTriangles", 0ULL);
    if (!ExtractOSGBsAsFullAndProxy(inputs, simplifyRatio, targetTriangles, options, fullResult, proxyResult, &errorMessage)) return false;
    scaleProxyTextures(proxyResult, textureScale);
    fillProxyTextureHoles(proxyResult);
    const auto decodedAt = std::chrono::steady_clock::now();
    // Java's georeferenced tileset applies a single root ENU transform whose
    // origin is the union center of the source tile. Keep MeshBin coordinates
    // untouched for metadata/proxy scheduling, but make native Full content
    // relative to that same origin before it enters the B3DM.
    osg::Vec3d localOrigin(0.0, 0.0, 0.0);
    const auto originValue = full.value("localOrigin", json::array());
    if (originValue.is_array() && originValue.size() >= 3
        && originValue[0].is_number() && originValue[1].is_number() && originValue[2].is_number()) {
        localOrigin.set(originValue[0].get<double>(), originValue[1].get<double>(), originValue[2].get<double>());
    }
    // B3DM is the published detail representation.  It must use the already
    // scaled proxy texture profile, while fullResult remains the lossless
    // transient used for metadata and proxy-binary generation.
    OSGExtractResult b3dmProxyResult = proxyResult;
    for (auto& mesh : b3dmProxyResult.meshes) {
        for (auto& vertex : mesh.vertex) {
            vertex -= osg::Vec3f(static_cast<float>(localOrigin.x()),
                                 static_cast<float>(localOrigin.y()),
                                 static_cast<float>(localOrigin.z()));
        }
    }
    OSGExtractMetadata fullMetadata, proxyMetadata;
    if (!WriteExtractBinary(fullResult, fullOutput, &fullMetadata, &errorMessage)
        ) return false;
    if (!WriteExtractBinary(proxyResult, proxyOutput, &proxyMetadata, &errorMessage)) return false;
    // A source group can decode but still collapse to an empty/invalid proxy.
    // FullProxyRunner deliberately skips those groups.  Do that validation
    // before B3DM serialization: some empty proxy meshes cannot produce a
    // valid GLB padding layout, and treating that expected skip as a tile-wide
    // B3DM error aborts the entire Tile.
    const auto& proxyBox = proxyMetadata.boundingBox;
    const bool proxyValid = proxyMetadata.triangleCount != 0
        && std::isfinite(proxyBox.xMin()) && std::isfinite(proxyBox.yMin()) && std::isfinite(proxyBox.zMin())
        && std::isfinite(proxyBox.xMax()) && std::isfinite(proxyBox.yMax()) && std::isfinite(proxyBox.zMax())
        && proxyBox.xMin() <= proxyBox.xMax() && proxyBox.yMin() <= proxyBox.yMax() && proxyBox.zMin() <= proxyBox.zMax();
    if (!proxyValid) {
        response["skipB3dm"] = true;
        response["full"] = metadataJson(fullMetadata);
        response["full"]["meshCount"] = fullResult.meshes.size();
        response["proxyMesh"] = proxy.value("output", "");
        response["sourceDecodeMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(decodedAt - decodeStarted).count();
        response["writeMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - decodedAt).count();
        return true;
    }
    if (!WriteExtractB3dm(b3dmProxyResult, fullB3dmOutput, nullptr, &errorMessage)
        ) return false;
    const auto finishedAt = std::chrono::steady_clock::now();
    response["full"] = metadataJson(fullMetadata);
    response["full"]["meshCount"] = fullResult.meshes.size();
    response["proxyMesh"] = proxy.value("output", "");
    response["sourceDecodeMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(decodedAt - decodeStarted).count();
    response["writeMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(finishedAt - decodedAt).count();
    return true;
}

bool mergeProxy(const json& request, json& response, std::string& errorMessage) {
    const auto children = requestPaths(request.value("children", json::array()));
    const auto output = request.value("output", json::object());
    const std::string proxyOutput = utf8ToLocalPath(output.value("proxy", ""));
    const std::string b3dmOutput = utf8ToLocalPath(output.value("b3dm", ""));
    const std::size_t targetTriangles = request.value("targetTriangles", 0ULL);
    const double textureScale = request.value("textureScale", 1.0);
    if (children.empty() || proxyOutput.empty()) {
        errorMessage = "merge-proxy requires children and output.proxy";
        return false;
    }
    const auto proxyParent = std::filesystem::path(proxyOutput).parent_path();
    if (!proxyParent.empty()) std::filesystem::create_directories(proxyParent);
    const auto startedAt = std::chrono::steady_clock::now();
    OSGExtractMetadata metadata;
    if (!MergeExtractBinaries(children, proxyOutput, targetTriangles, textureScale, &metadata, &errorMessage)) return false;
    if (!b3dmOutput.empty()) {
        const auto b3dmParent = std::filesystem::path(b3dmOutput).parent_path();
        if (!b3dmParent.empty()) std::filesystem::create_directories(b3dmParent);
        OSGExtractResult b3dmResult;
        if (!ReadExtractBinary(proxyOutput, b3dmResult, nullptr, &errorMessage)) return false;
        osg::Vec3d localOrigin(0.0, 0.0, 0.0);
        const auto originValue = request.value("localOrigin", json::array());
        if (originValue.is_array() && originValue.size() >= 3
            && originValue[0].is_number() && originValue[1].is_number() && originValue[2].is_number()) {
            localOrigin.set(originValue[0].get<double>(), originValue[1].get<double>(), originValue[2].get<double>());
        }
        const osg::Vec3f shift(static_cast<float>(localOrigin.x()),
                               static_cast<float>(localOrigin.y()),
                               static_cast<float>(localOrigin.z()));
        for (auto& mesh : b3dmResult.meshes) for (auto& vertex : mesh.vertex) vertex -= shift;
        if (!WriteExtractB3dm(b3dmResult, b3dmOutput, nullptr, &errorMessage)) return false;
        response["b3dm"] = output.value("b3dm", "");
    }
    response["proxy"] = metadataJson(metadata);
    response["proxyMesh"] = output.value("proxy", "");
    response["proxyMergeMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startedAt).count();
    return true;
}

int runWorker() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) {
            continue;
        }
        json response;
        try {
            json request = json::parse(line);
            const std::string id = request.value("id", "");
            const std::string type = request.value("type", "extract");
            const bool includeTextureData = request.value("includeTextureData", true);
            response["id"] = id;
            if (id.empty()) {
                response["status"] = "FAILED";
                response["message"] = "id is required";
            } else if (type == "extract-group") {
                std::string errorMessage;
                if (writeGroup(request, response, errorMessage)) {
                    response["status"] = "COMPLETED";
                } else {
                    response["status"] = "FAILED";
                    response["message"] = errorMessage;
                }
            } else if (type == "merge-proxy") {
                std::string errorMessage;
                if (mergeProxy(request, response, errorMessage)) {
                    response["status"] = "COMPLETED";
                } else {
                    response["status"] = "FAILED";
                    response["message"] = errorMessage;
                }
            } else {
                const std::string inputPath = request.value("input", "");
                const std::string outputPath = request.value("output", "");
                if (inputPath.empty() || outputPath.empty()) {
                    response["status"] = "FAILED";
                    response["message"] = "input and output are required for extract";
                } else {
                    std::size_t meshCount = 0;
                    std::string errorMessage;
                    if (extractOne(utf8ToLocalPath(inputPath), utf8ToLocalPath(outputPath),
                                   includeTextureData, meshCount, errorMessage)) {
                        response["status"] = "COMPLETED";
                        response["output"] = outputPath;
                        response["meshCount"] = meshCount;
                    } else {
                        response["status"] = "FAILED";
                        response["message"] = errorMessage;
                    }
                }
            }
        } catch (const std::exception& ex) {
            response["id"] = "";
            response["status"] = "FAILED";
            response["message"] = ex.what();
        }
        std::cout << response.dump() << std::endl;
    }
    return 0;
}

#ifndef EXTRACTOR_PROTOCOL_LIBRARY
int main(int argc, char *argv[]) {
    std::string inputPath;
    std::string outputPath;
    std::string inputsFile;
    bool includeTextureData = true;
    double simplifyRatio = 1.0;
    bool workerMode = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--worker") {
            workerMode = true;
        } else if ((arg == "--input" || arg == "-i") && i + 1 < argc) {
            inputPath = argv[++i];
        } else if ((arg == "--output" || arg == "-o") && i + 1 < argc) {
            outputPath = argv[++i];
        } else if (arg == "--inputs-file" && i + 1 < argc) {
            inputsFile = argv[++i];
        } else if (arg == "--simplify-ratio" && i + 1 < argc) {
            simplifyRatio = std::stod(argv[++i]);
        } else if (arg == "--include-texture-data" && i + 1 < argc) {
            std::string val = argv[++i];
            includeTextureData = (val == "true");
        } else if (arg == "--help" || arg == "-h") {
            printUsage();
            return 0;
        }
    }

    if (workerMode) {
        return runWorker();
    }

    if ((inputPath.empty() && inputsFile.empty()) || outputPath.empty()) {
        std::cerr << "Error: Input and output paths are required." << std::endl;
        printUsage();
        return 1;
    }

    OSGExtractorOptions options;
    options.includeTextureData = includeTextureData;
    OSGExtractResult result;
    std::string errorMessage;
    bool extracted;
    if (!inputsFile.empty()) {
        std::ifstream inputs(inputsFile);
        std::vector<std::string> paths;
        std::string line;
        while (std::getline(inputs, line)) if (!line.empty()) paths.push_back(line);
        extracted = ExtractOSGBs(paths, simplifyRatio, options, result, &errorMessage);
    } else {
        extracted = ExtractOSGB(inputPath, options, result, &errorMessage);
    }
    if (!extracted) {
        std::cerr << "Extraction failed: " << errorMessage << std::endl;
        return 1;
    }

    std::ofstream outFile(outputPath, std::ios::binary | std::ios::trunc);
    if (!outFile.is_open()) {
        std::cerr << "Failed to open output file for writing: " << outputPath << std::endl;
        return 1;
    }
    outFile << result.toJsonString(includeTextureData, true);
    outFile.close();

    std::cout << "Successfully extracted " << result.meshes.size() << " meshes to " << outputPath << std::endl;

    return 0;
}
#endif
