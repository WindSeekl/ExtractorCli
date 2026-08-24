#include <OSGConvert/OSGExtractorBridge.h>
#include <OSGConvert/OSGParseVisitor.h>
#include <osgDB/ReadFile>
#include <osgDB/Registry>
#include <osg/Geometry>
#include <osg/TriangleIndexFunctor>
#include <osg/Group>
#include <osg/CopyOp>
#include <osgUtil/Simplifier>
#include <nlohmann/json.hpp>
#include <tiny_gltf.h>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <numeric>
#include <limits>
#include <type_traits>
#include <algorithm>

using json = nlohmann::json;

namespace scially {

void RegisterOsgbReader() {
    osgDB::Registry::instance()->loadLibrary("osgdb_osg");
    osgDB::Registry::instance()->addFileExtensionAlias("osgb", "osg");
}

namespace {
    constexpr std::uint32_t EXTRACT_BINARY_VERSION = 2;
    constexpr char EXTRACT_BINARY_MAGIC[] = "OSGBPXY1";

    template<typename T>
    bool writeValue(std::ofstream& output, const T& value) {
        output.write(reinterpret_cast<const char*>(&value), sizeof(T));
        return output.good();
    }

    template<typename T>
    bool readValue(std::ifstream& input, T& value) {
        input.read(reinterpret_cast<char*>(&value), sizeof(T));
        return input.good();
    }

    bool writeString(std::ofstream& output, const std::string& value) {
        const std::uint32_t size = static_cast<std::uint32_t>(value.size());
        output.write(reinterpret_cast<const char*>(&size), sizeof(size));
        output.write(value.data(), size);
        return output.good();
    }

    bool readString(std::ifstream& input, std::string& value) {
        std::uint32_t size = 0;
        if (!readValue(input, size) || size > 128 * 1024 * 1024) return false;
        value.resize(size);
        input.read(value.data(), size);
        return input.good();
    }

    template<typename T>
    bool writeVector(std::ofstream& output, const std::vector<T>& values) {
        const std::uint32_t size = static_cast<std::uint32_t>(values.size());
        output.write(reinterpret_cast<const char*>(&size), sizeof(size));
        if (size > 0) output.write(reinterpret_cast<const char*>(values.data()), sizeof(T) * size);
        return output.good();
    }

    template<typename T>
    bool readVector(std::ifstream& input, std::vector<T>& values) {
        std::uint32_t size = 0;
        if (!readValue(input, size) || size > 100000000) return false;
        values.resize(size);
        if (size > 0) input.read(reinterpret_cast<char*>(values.data()), sizeof(T) * size);
        return input.good();
    }

    std::uint32_t readUint32(const std::vector<unsigned char>& bytes, std::size_t offset) {
        if (offset + 4 > bytes.size()) return 0;
        return static_cast<std::uint32_t>(bytes[offset])
            | (static_cast<std::uint32_t>(bytes[offset + 1]) << 8)
            | (static_cast<std::uint32_t>(bytes[offset + 2]) << 16)
            | (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
    }

    bool accessorBytes(const tinygltf::Model& model, int accessorIndex, int componentType, int type,
                       std::size_t elementBytes, const unsigned char*& data, std::size_t& stride,
                       std::size_t& count) {
        if (accessorIndex < 0 || accessorIndex >= static_cast<int>(model.accessors.size())) return false;
        const auto& accessor = model.accessors[accessorIndex];
        if (accessor.componentType != componentType || accessor.type != type
                || accessor.bufferView < 0 || accessor.bufferView >= static_cast<int>(model.bufferViews.size())) return false;
        const auto& view = model.bufferViews[accessor.bufferView];
        if (view.buffer < 0 || view.buffer >= static_cast<int>(model.buffers.size())) return false;
        const auto& buffer = model.buffers[view.buffer];
        stride = view.byteStride > 0 ? static_cast<std::size_t>(view.byteStride) : elementBytes;
        count = accessor.count;
        if (stride < elementBytes || view.byteOffset > buffer.data.size()
                || accessor.byteOffset > buffer.data.size() - view.byteOffset) return false;
        const std::size_t offset = view.byteOffset + accessor.byteOffset;
        if (count > 0 && (elementBytes > buffer.data.size() - offset
                || (count - 1) > (buffer.data.size() - offset - elementBytes) / stride)) return false;
        data = buffer.data.data() + offset;
        return true;
    }

    bool readVec3Accessor(const tinygltf::Model& model, int accessorIndex, std::vector<osg::Vec3f>& target) {
        const unsigned char* data = nullptr; std::size_t stride = 0, count = 0;
        if (!accessorBytes(model, accessorIndex, TINYGLTF_COMPONENT_TYPE_FLOAT, TINYGLTF_TYPE_VEC3,
                           sizeof(float) * 3, data, stride, count)) return false;
        target.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            float values[3]; std::memcpy(values, data + i * stride, sizeof(values));
            target[i].set(values[0], values[1], values[2]);
        }
        return true;
    }

    bool readVec2Accessor(const tinygltf::Model& model, int accessorIndex, std::vector<osg::Vec2f>& target) {
        const unsigned char* data = nullptr; std::size_t stride = 0, count = 0;
        if (!accessorBytes(model, accessorIndex, TINYGLTF_COMPONENT_TYPE_FLOAT, TINYGLTF_TYPE_VEC2,
                           sizeof(float) * 2, data, stride, count)) return false;
        target.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            float values[2]; std::memcpy(values, data + i * stride, sizeof(values));
            target[i].set(values[0], values[1]);
        }
        return true;
    }

    bool readIndexAccessor(const tinygltf::Model& model, int accessorIndex, std::vector<std::uint32_t>& target) {
        const unsigned char* data = nullptr; std::size_t stride = 0, count = 0;
        if (!accessorBytes(model, accessorIndex, TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT, TINYGLTF_TYPE_SCALAR,
                           sizeof(std::uint32_t), data, stride, count)) return false;
        target.resize(count);
        for (std::size_t i = 0; i < count; ++i) std::memcpy(&target[i], data + i * stride, sizeof(std::uint32_t));
        return true;
    }

    bool readTexture(const tinygltf::Model& model, int textureIndex, std::optional<CesiumTexture>& target) {
        if (textureIndex < 0 || textureIndex >= static_cast<int>(model.textures.size())) return false;
        const auto& gltfTexture = model.textures[textureIndex];
        if (gltfTexture.source < 0 || gltfTexture.source >= static_cast<int>(model.images.size())) return false;
        const auto& image = model.images[gltfTexture.source];
        if (image.width <= 0 || image.height <= 0 || image.component < 1 || image.component > 4) return false;
        const std::size_t pixels = static_cast<std::size_t>(image.width) * image.height;
        if (pixels > std::numeric_limits<std::size_t>::max() / static_cast<std::size_t>(image.component)
                || image.image.size() < pixels * static_cast<std::size_t>(image.component)) return false;
        CesiumTexture texture;
        texture.width = image.width; texture.height = image.height; texture.name = image.name;
        texture.data.resize(pixels * 3);
        if (image.component == 2 || image.component == 4) texture.alpha.resize(pixels);
        for (std::size_t i = 0; i < pixels; ++i) {
            const auto* source = image.image.data() + i * image.component;
            auto* rgb = texture.data.data() + i * 3;
            rgb[0] = source[0]; rgb[1] = image.component > 2 ? source[1] : source[0];
            rgb[2] = image.component > 2 ? source[2] : source[0];
            if (!texture.alpha.empty()) texture.alpha[i] = source[image.component == 2 ? 1 : 3];
        }
        if (!texture.alpha.empty() && std::all_of(texture.alpha.begin(), texture.alpha.end(),
                [](unsigned char value) { return value == 255; })) texture.alpha.clear();
        if (gltfTexture.sampler >= 0 && gltfTexture.sampler < static_cast<int>(model.samplers.size())) {
            texture.wrapS = model.samplers[gltfTexture.sampler].wrapS;
            texture.wrapT = model.samplers[gltfTexture.sampler].wrapT;
        }
        target = std::move(texture);
        return true;
    }

    bool readMaterial(const tinygltf::Model& model, const tinygltf::Primitive& primitive, CesiumMaterial& target) {
        if (primitive.material < 0) return true;
        if (primitive.material >= static_cast<int>(model.materials.size())) return false;
        const auto& material = model.materials[primitive.material];
        const auto& pbr = material.pbrMetallicRoughness;
        if (pbr.baseColorFactor.size() == 4) target.baseColorFactor.set(
                static_cast<float>(pbr.baseColorFactor[0]), static_cast<float>(pbr.baseColorFactor[1]),
                static_cast<float>(pbr.baseColorFactor[2]), static_cast<float>(pbr.baseColorFactor[3]));
        target.metallicFactor = static_cast<float>(pbr.metallicFactor);
        target.roughnessFactor = static_cast<float>(pbr.roughnessFactor);
        target.alphaCutoff = static_cast<float>(material.alphaCutoff);
        target.doubleSided = material.doubleSided;
        if (pbr.baseColorTexture.index >= 0 && !readTexture(model, pbr.baseColorTexture.index, target.baseColorTexture)) return false;
        if (material.normalTexture.index >= 0 && !readTexture(model, material.normalTexture.index, target.normalTexture)) return false;
        return true;
    }

    bool validateTexture(const std::optional<CesiumTexture>& texture, const char* role,
                         std::size_t meshIndex, std::string* errorMessage) {
        if (!texture) return true;
        if (texture->width <= 0 || texture->height <= 0) {
            if (errorMessage) *errorMessage = "Invalid " + std::string(role) + " dimensions in mesh " + std::to_string(meshIndex);
            return false;
        }
        const std::size_t width = static_cast<std::size_t>(texture->width);
        const std::size_t height = static_cast<std::size_t>(texture->height);
        if (width > std::numeric_limits<std::size_t>::max() / height / 3
            || texture->data.size() != width * height * 3) {
            if (errorMessage) *errorMessage = "Invalid " + std::string(role) + " payload in mesh " + std::to_string(meshIndex);
            return false;
        }
        if (!texture->alpha.empty() && texture->alpha.size() != width * height) {
            if (errorMessage) *errorMessage = "Invalid " + std::string(role) + " alpha payload in mesh " + std::to_string(meshIndex);
            return false;
        }
        return true;
    }

    bool validateMesh(const CesiumMesh& mesh, std::size_t meshIndex, std::string* errorMessage) {
        if (mesh.vertex.empty() || mesh.indices.empty() || mesh.indices.size() % 3 != 0) {
            if (errorMessage) *errorMessage = "Invalid triangle stream in mesh " + std::to_string(meshIndex);
            return false;
        }
        for (const auto index : mesh.indices) {
            if (index >= mesh.vertex.size()) {
                if (errorMessage) *errorMessage = "Index " + std::to_string(index) + " exceeds vertex count "
                        + std::to_string(mesh.vertex.size()) + " in mesh " + std::to_string(meshIndex);
                return false;
            }
        }
        if ((!mesh.normals.empty() && mesh.normals.size() != mesh.vertex.size())
            || (!mesh.texcoords.empty() && mesh.texcoords.size() != mesh.vertex.size())
            || (!mesh.batchIDs.empty() && mesh.batchIDs.size() != mesh.vertex.size())) {
            if (errorMessage) *errorMessage = "Vertex attribute count mismatch in mesh " + std::to_string(meshIndex);
            return false;
        }
        for (const auto& data : mesh.vertexDatas) {
            if (!data.values.empty() && (mesh.vertex.empty() || data.values.size() % mesh.vertex.size() != 0)) {
                if (errorMessage) *errorMessage = "Custom vertex attribute count mismatch in mesh " + std::to_string(meshIndex);
                return false;
            }
        }
        return validateTexture(mesh.material.baseColorTexture, "base-color texture", meshIndex, errorMessage)
            && validateTexture(mesh.material.normalTexture, "normal texture", meshIndex, errorMessage);
    }

    bool validateResult(const OSGExtractResult& result, std::string* errorMessage) {
        for (std::size_t i = 0; i < result.meshes.size(); ++i) {
            if (!validateMesh(result.meshes[i], i, errorMessage)) return false;
        }
        return true;
    }

    OSGExtractMetadata buildMetadata(const OSGExtractResult& result, double geometricError = 0.0) {
        OSGExtractMetadata metadata;
        metadata.geometricError = geometricError;
        for (const auto& mesh : result.meshes) {
            metadata.boundingBox.expandBy(mesh.boundingBox());
            metadata.triangleCount += mesh.indices.size() / 3;
        }
        return metadata;
    }

    // Simplify an already-normalized Proxy mesh with edge collapses.  The old
    // implementation sampled disconnected triangles to hit the budget; that
    // created visible holes in every upper-level model.  osgUtil::Simplifier
    // keeps a continuous surface and interpolates UVs/normals as vertices move.
    std::size_t reduceMesh(CesiumMesh& mesh, std::size_t targetTriangles) {
        const std::size_t sourceTriangles = mesh.indices.size() / 3;
        if (targetTriangles == 0) {
            mesh.indices.clear();
            return 0;
        }
        if (sourceTriangles <= targetTriangles) return sourceTriangles;
        // Proxy binaries currently contain only the standard vertex streams.
        // If custom attributes are added later, retaining the original mesh is
        // safer than silently dropping attributes the OSG simplifier cannot map.
        if (!mesh.batchIDs.empty() || !mesh.vertexDatas.empty()) return sourceTriangles;
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
        geometry->setVertexArray(new osg::Vec3Array(mesh.vertex.begin(), mesh.vertex.end()));
        if (mesh.normals.size() == mesh.vertex.size()) {
            geometry->setNormalArray(new osg::Vec3Array(mesh.normals.begin(), mesh.normals.end()), osg::Array::BIND_PER_VERTEX);
        }
        if (mesh.texcoords.size() == mesh.vertex.size()) {
            geometry->setTexCoordArray(0, new osg::Vec2Array(mesh.texcoords.begin(), mesh.texcoords.end()), osg::Array::BIND_PER_VERTEX);
        }
        osg::ref_ptr<osg::DrawElementsUInt> triangles = new osg::DrawElementsUInt(GL_TRIANGLES);
        triangles->assign(mesh.indices.begin(), mesh.indices.end());
        geometry->addPrimitiveSet(triangles);

        osgUtil::Simplifier simplifier(static_cast<double>(targetTriangles) / static_cast<double>(sourceTriangles));
        simplifier.setDoTriStrip(false);
        simplifier.setSmoothing(false);
        simplifier.simplify(*geometry);

        const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry->getVertexArray());
        const auto* normals = dynamic_cast<const osg::Vec3Array*>(geometry->getNormalArray());
        const auto* texcoords = dynamic_cast<const osg::Vec2Array*>(geometry->getTexCoordArray(0));
        if (!vertices || vertices->empty()) return sourceTriangles;

        CesiumMesh simplified;
        simplified.material = mesh.material;
        simplified.tileCoordinateSystemToWorld = mesh.tileCoordinateSystemToWorld;
        simplified.vertex.assign(vertices->begin(), vertices->end());
        if (normals && normals->size() == vertices->size()) {
            simplified.normals.assign(normals->begin(), normals->end());
        }
        if (texcoords && texcoords->size() == vertices->size()) {
            simplified.texcoords.assign(texcoords->begin(), texcoords->end());
        }
        struct Collector {
            const osg::Vec3Array* vertices;
            CesiumMesh* output;
            void operator()(unsigned int a, unsigned int b, unsigned int c) const {
                if (a >= vertices->size() || b >= vertices->size() || c >= vertices->size()
                        || a == b || b == c || a == c) return;
                output->indices.push_back(a);
                output->indices.push_back(b);
                output->indices.push_back(c);
            }
        } collector{vertices, &simplified};
        osg::TriangleIndexFunctor<Collector> functor;
        static_cast<Collector&>(functor) = collector;
        geometry->accept(functor);
        if (!simplified.indices.empty() && simplified.indices.size() / 3 < sourceTriangles) {
            mesh = std::move(simplified);
            return mesh.indices.size() / 3;
        }
        return sourceTriangles;
    }

    double simplifyToTriangleBudget(OSGExtractResult& result, std::size_t targetTriangles) {
        std::size_t sourceTriangles = 0;
        for (const auto& mesh : result.meshes) sourceTriangles += mesh.indices.size() / 3;
        if (targetTriangles == 0 || sourceTriangles <= targetTriangles) return 0.0;
        const OSGExtractMetadata sourceMetadata = buildMetadata(result);
        // Keep a small connected patch from every non-empty source mesh.  A
        // global budget smaller than the number of materials used to erase the
        // later meshes completely, which turned whole spatial patches into
        // holes at the top level.
        constexpr std::size_t MIN_TRIANGLES_PER_MESH = 4;
        std::size_t minimumRequired = 0;
        for (const auto& mesh : result.meshes) {
            minimumRequired += std::min(MIN_TRIANGLES_PER_MESH, mesh.indices.size() / 3);
        }
        const std::size_t effectiveTarget = std::max(targetTriangles, minimumRequired);
        std::size_t remaining = effectiveTarget;
        std::size_t remainingSource = sourceTriangles;
        std::size_t remainingMinimum = minimumRequired;
        for (std::size_t i = 0; i < result.meshes.size(); ++i) {
            auto& mesh = result.meshes[i];
            const std::size_t triangles = mesh.indices.size() / 3;
            const std::size_t floor = std::min(MIN_TRIANGLES_PER_MESH, triangles);
            remainingMinimum -= std::min(remainingMinimum, floor);
            std::size_t allocation = remainingSource == 0 ? floor : static_cast<std::size_t>(
                (static_cast<long double>(triangles) * remaining) / remainingSource);
            const std::size_t available = remaining > remainingMinimum ? remaining - remainingMinimum : 0;
            allocation = std::max(floor, std::min(allocation, available));
            const std::size_t actual = reduceMesh(mesh, allocation);
            remaining -= std::min(remaining, actual);
            remainingSource -= std::min(remainingSource, triangles);
        }
        result.meshes.erase(std::remove_if(result.meshes.begin(), result.meshes.end(),
                [](const CesiumMesh& mesh) { return mesh.indices.empty(); }), result.meshes.end());
        std::size_t actualTriangles = 0;
        for (const auto& mesh : result.meshes) actualTriangles += mesh.indices.size() / 3;
        const double diagonal = (sourceMetadata.boundingBox._max - sourceMetadata.boundingBox._min).length();
        return diagonal * (1.0 - std::min(1.0,
            static_cast<double>(actualTriangles) / static_cast<double>(sourceTriangles)));
    }

    bool writeTexture(std::ofstream& output, const std::optional<CesiumTexture>& texture) {
        const std::uint8_t present = texture.has_value() ? 1 : 0;
        if (!writeValue(output, present) || !present) return output.good();
        return writeString(output, texture->name)
            && writeValue(output, texture->width)
            && writeValue(output, texture->height)
            && writeValue(output, texture->wrapS)
            && writeValue(output, texture->wrapT)
            && writeVector(output, texture->data)
            && writeVector(output, texture->alpha);
    }

    bool readTexture(std::ifstream& input, std::optional<CesiumTexture>& texture) {
        std::uint8_t present = 0;
        if (!readValue(input, present)) return false;
        if (!present) { texture.reset(); return true; }
        CesiumTexture value;
        if (!readString(input, value.name) || !readValue(input, value.width)
            || !readValue(input, value.height) || !readValue(input, value.wrapS)
            || !readValue(input, value.wrapT) || !readVector(input, value.data)
            || !readVector(input, value.alpha)) return false;
        texture = std::move(value);
        return true;
    }

    bool writeMesh(std::ofstream& output, const CesiumMesh& mesh) {
        const auto color = mesh.material.baseColorFactor;
        return writeVector(output, mesh.vertex) && writeVector(output, mesh.normals)
            && writeVector(output, mesh.texcoords) && writeVector(output, mesh.indices)
            && writeValue(output, color.x()) && writeValue(output, color.y())
            && writeValue(output, color.z()) && writeValue(output, color.w())
            && writeValue(output, mesh.material.doubleSided)
            && writeTexture(output, mesh.material.baseColorTexture)
            && writeTexture(output, mesh.material.normalTexture);
    }

    bool readMesh(std::ifstream& input, CesiumMesh& mesh) {
        float r, g, b, a;
        if (!readVector(input, mesh.vertex) || !readVector(input, mesh.normals)
            || !readVector(input, mesh.texcoords) || !readVector(input, mesh.indices)
            || !readValue(input, r) || !readValue(input, g) || !readValue(input, b) || !readValue(input, a)
            || !readValue(input, mesh.material.doubleSided)
            || !readTexture(input, mesh.material.baseColorTexture)
            || !readTexture(input, mesh.material.normalTexture)) return false;
        mesh.material.baseColorFactor.set(r, g, b, a);
        return true;
    }
    json toVec3Json(const osg::Vec3f& value) {
        return json::array({value.x(), value.y(), value.z()});
    }

    json toVec2Json(const osg::Vec2f& value) {
        return json::array({value.x(), value.y()});
    }

    json toBoundingBoxJson(const osg::BoundingBoxd& box) {
        return {
            {"min", json::array({box.xMin(), box.yMin(), box.zMin()})},
            {"max", json::array({box.xMax(), box.yMax(), box.zMax()})}
        };
    }
}

bool ExtractOSGB(
    const std::string& osgbPath,
    const OSGExtractorOptions& options,
    OSGExtractResult& result,
    std::string* errorMessage
) {
    RegisterOsgbReader();
    osg::ref_ptr<osg::Node> root = osgDB::readNodeFile(osgbPath);
    if (!root) {
        if (errorMessage) {
            *errorMessage = "Failed to read OSG node file: " + osgbPath;
        }
        return false;
    }

    osg::Vec3d tileCenter(0.0, 0.0, 0.0);
    struct IdentityTransform final : public SpatialTransform {
        osg::Vec3d transform(const osg::Vec3d& v) const override { return v; }
        osg::Vec3f transfromNormal(const osg::Vec3d&, const osg::Vec3f& n) const override { return n; }
    } identityTransform;

    std::string conversionError;
    auto meshes = OSGBtoCesiumMesh(*root, tileCenter, identityTransform, &conversionError);
    if (!conversionError.empty()) {
        if (errorMessage) *errorMessage = "Texture import failed for " + osgbPath + ": " + conversionError;
        return false;
    }
    result.meshes.assign(meshes.begin(), meshes.end());
    return true;
}

bool ExtractOSGBs(
    const std::vector<std::string>& osgbPaths,
    double simplifyRatio,
    const OSGExtractorOptions& options,
    OSGExtractResult& result,
    std::string* errorMessage
) {
    if (osgbPaths.empty()) {
        if (errorMessage) *errorMessage = "No OSGB inputs were provided";
        return false;
    }
    osg::ref_ptr<osg::Group> group = new osg::Group();
    RegisterOsgbReader();
    for (const auto& path : osgbPaths) {
        osg::ref_ptr<osg::Node> node = osgDB::readNodeFile(path);
        if (!node) {
            if (errorMessage) *errorMessage = "Failed to read OSG node file: " + path;
            return false;
        }
        group->addChild(node);
    }
    if (simplifyRatio > 0.0 && simplifyRatio < 1.0) {
        osgUtil::Simplifier simplifier(simplifyRatio);
        group->accept(simplifier);
    }
    osg::Vec3d tileCenter(0.0, 0.0, 0.0);
    struct IdentityTransform final : public SpatialTransform {
        osg::Vec3d transform(const osg::Vec3d& v) const override { return v; }
        osg::Vec3f transfromNormal(const osg::Vec3d&, const osg::Vec3f& n) const override { return n; }
    } identityTransform;
    std::string conversionError;
    auto meshes = OSGBtoCesiumMesh(*group, tileCenter, identityTransform, &conversionError);
    if (!conversionError.empty()) {
        if (errorMessage) *errorMessage = "Texture import failed while extracting OSGB group: " + conversionError;
        return false;
    }
    result.meshes.assign(meshes.begin(), meshes.end());
    return true;
}

bool ExtractOSGBsAsFullAndProxy(
    const std::vector<std::string>& osgbPaths,
    double proxySimplifyRatio,
    std::size_t proxyTargetTriangles,
    const OSGExtractorOptions& options,
    OSGExtractResult& full,
    OSGExtractResult& proxy,
    std::string* errorMessage
) {
    if (osgbPaths.empty()) {
        if (errorMessage) *errorMessage = "No OSGB inputs were provided";
        return false;
    }
    RegisterOsgbReader();
    osg::ref_ptr<osg::Group> group = new osg::Group();
    std::size_t unreadableInputs = 0;
    for (const auto& path : osgbPaths) {
        osg::ref_ptr<osg::Node> node = osgDB::readNodeFile(path);
        if (!node) {
            // A malformed PagedLOD leaf must not discard every readable sibling
            // (and therefore the complete 100 m source tile).  Keep the valid
            // children as a degraded result; fail only when none can be read.
            ++unreadableInputs;
            continue;
        }
        group->addChild(node);
    }
    if (group->getNumChildren() == 0) {
        if (errorMessage) *errorMessage = "Failed to read all OSG node files (" + std::to_string(unreadableInputs) + ")";
        return false;
    }
    osg::Vec3d tileCenter(0.0, 0.0, 0.0);
    struct IdentityTransform final : public SpatialTransform {
        osg::Vec3d transform(const osg::Vec3d& v) const override { return v; }
        osg::Vec3f transfromNormal(const osg::Vec3d&, const osg::Vec3f& n) const override { return n; }
    } identityTransform;
    std::string conversionError;
    const auto fullMeshes = OSGBtoCesiumMesh(*group, tileCenter, identityTransform, &conversionError);
    if (!conversionError.empty()) {
        if (errorMessage) *errorMessage = "Texture import failed while extracting OSGB group: " + conversionError;
        return false;
    }
    full.meshes.assign(fullMeshes.begin(), fullMeshes.end());

    // Do not run osgUtil or index-striding simplification for Proxy data. Both have
    // produced invalid textures or disconnected triangle fragments. Until a
    // topology-preserving simplifier is introduced, parents reuse the verified Full mesh.
    (void)proxySimplifyRatio;
    (void)proxyTargetTriangles;
    proxy = full;
    return true;
}

bool WriteExtractBinary(const OSGExtractResult& result, const std::string& outputPath,
                        OSGExtractMetadata* metadata, std::string* errorMessage) {
    if (!validateResult(result, errorMessage)) return false;
    const std::filesystem::path target(outputPath);
    const std::filesystem::path temporary = target.string() + ".tmp";
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) { if (errorMessage) *errorMessage = "Failed to open output: " + outputPath; return false; }
    const std::uint32_t meshCount = static_cast<std::uint32_t>(result.meshes.size());
    output.write(EXTRACT_BINARY_MAGIC, sizeof(EXTRACT_BINARY_MAGIC) - 1);
    if (!writeValue(output, EXTRACT_BINARY_VERSION) || !writeValue(output, meshCount)) return false;
    for (const auto& mesh : result.meshes) if (!writeMesh(output, mesh)) return false;
    if (!output.good()) { if (errorMessage) *errorMessage = "Failed to write output: " + outputPath; return false; }
    output.close();
    std::error_code moveError;
    std::filesystem::rename(temporary, target, moveError);
    if (moveError) {
        std::filesystem::remove(target, moveError);
        moveError.clear();
        std::filesystem::rename(temporary, target, moveError);
    }
    if (moveError) {
        std::filesystem::remove(temporary);
        if (errorMessage) *errorMessage = "Failed to atomically publish output: " + outputPath;
        return false;
    }
    if (metadata) *metadata = buildMetadata(result);
    return true;
}

bool WriteExtractB3dm(const OSGExtractResult& result, const std::string& outputPath,
                      OSGExtractMetadata* metadata, std::string* errorMessage) {
    if (!validateResult(result, errorMessage)) return false;
    const std::vector<std::uint8_t> content = CesiumMesh::toB3dmWithNoPack(result.meshes, osg::Vec3d());
    if (content.empty()) {
        if (errorMessage) *errorMessage = "Failed to encode native B3DM: " + outputPath;
        return false;
    }
    const std::filesystem::path target(outputPath);
    const std::filesystem::path temporary = target.string() + ".tmp";
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        if (errorMessage) *errorMessage = "Failed to open B3DM output: " + outputPath;
        return false;
    }
    output.write(reinterpret_cast<const char*>(content.data()), static_cast<std::streamsize>(content.size()));
    output.close();
    if (!output.good()) {
        if (errorMessage) *errorMessage = "Failed to write B3DM output: " + outputPath;
        return false;
    }
    std::error_code moveError;
    std::filesystem::rename(temporary, target, moveError);
    if (moveError) {
        std::filesystem::remove(target, moveError);
        moveError.clear();
        std::filesystem::rename(temporary, target, moveError);
    }
    if (moveError) {
        std::filesystem::remove(temporary);
        if (errorMessage) *errorMessage = "Failed to atomically publish B3DM: " + outputPath;
        return false;
    }
    if (metadata) *metadata = buildMetadata(result);
    return true;
}

bool ReadExtractBinary(const std::string& inputPath, OSGExtractResult& result,
                       OSGExtractMetadata* metadata, std::string* errorMessage) {
    std::ifstream input(inputPath, std::ios::binary);
    char magic[sizeof(EXTRACT_BINARY_MAGIC) - 1]{};
    std::uint32_t version = 0, meshCount = 0;
    if (!input.is_open() || !input.read(magic, sizeof(magic))
        || std::string(magic, sizeof(magic)) != EXTRACT_BINARY_MAGIC
        || !readValue(input, version) || version != EXTRACT_BINARY_VERSION
        || !readValue(input, meshCount) || meshCount > 1000000) {
        if (errorMessage) *errorMessage = "Invalid extract binary: " + inputPath;
        return false;
    }
    result.meshes.clear(); result.meshes.resize(meshCount);
    for (auto& mesh : result.meshes) if (!readMesh(input, mesh)) { if (errorMessage) *errorMessage = "Corrupt extract binary: " + inputPath; return false; }
    if (!validateResult(result, errorMessage)) {
        if (errorMessage) *errorMessage = "Invalid extract binary " + inputPath + ": " + *errorMessage;
        return false;
    }
    if (metadata) *metadata = buildMetadata(result);
    return true;
}

bool ReadExtractB3dm(const std::string& inputPath, OSGExtractResult& result,
                     OSGExtractMetadata* metadata, std::string* errorMessage) {
    std::ifstream input(inputPath, std::ios::binary);
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (bytes.size() < 28 || std::memcmp(bytes.data(), "b3dm", 4) != 0 || readUint32(bytes, 4) != 1
            || readUint32(bytes, 8) != bytes.size()) {
        if (errorMessage) *errorMessage = "Invalid native B3DM: " + inputPath;
        return false;
    }
    const std::size_t featureJson = readUint32(bytes, 12), featureBinary = readUint32(bytes, 16);
    const std::size_t batchJson = readUint32(bytes, 20), batchBinary = readUint32(bytes, 24);
    const std::size_t glbOffset = 28 + featureJson + featureBinary + batchJson + batchBinary;
    if (glbOffset >= bytes.size() || bytes.size() - glbOffset > std::numeric_limits<unsigned int>::max()) {
        if (errorMessage) *errorMessage = "Invalid native B3DM payload: " + inputPath;
        return false;
    }
    tinygltf::Model model;
    tinygltf::TinyGLTF loader;
    std::string warning, parseError;
    if (!loader.LoadBinaryFromMemory(&model, &parseError, &warning, bytes.data() + glbOffset,
            static_cast<unsigned int>(bytes.size() - glbOffset), std::filesystem::path(inputPath).parent_path().string())) {
        if (errorMessage) *errorMessage = "Cannot read native B3DM GLB: " + parseError;
        return false;
    }
    result.meshes.clear();
    for (const auto& gltfMesh : model.meshes) for (const auto& primitive : gltfMesh.primitives) {
        if (primitive.mode != TINYGLTF_MODE_TRIANGLES || primitive.indices < 0) {
            if (errorMessage) *errorMessage = "Unsupported native B3DM primitive: " + inputPath;
            return false;
        }
        const auto position = primitive.attributes.find("POSITION");
        if (position == primitive.attributes.end()) {
            if (errorMessage) *errorMessage = "Native B3DM primitive has no POSITION: " + inputPath;
            return false;
        }
        CesiumMesh mesh;
        if (!readVec3Accessor(model, position->second, mesh.vertex)
                || !readIndexAccessor(model, primitive.indices, mesh.indices)
                || !readMaterial(model, primitive, mesh.material)) {
            if (errorMessage) *errorMessage = "Unsupported native B3DM attribute or material: " + inputPath;
            return false;
        }
        const auto normal = primitive.attributes.find("NORMAL");
        if (normal != primitive.attributes.end() && !readVec3Accessor(model, normal->second, mesh.normals)) return false;
        const auto texcoord = primitive.attributes.find("TEXCOORD_0");
        if (texcoord != primitive.attributes.end() && !readVec2Accessor(model, texcoord->second, mesh.texcoords)) return false;
        result.meshes.push_back(std::move(mesh));
    }
    if (!validateResult(result, errorMessage)) {
        if (errorMessage) *errorMessage = "Invalid native B3DM " + inputPath + ": " + *errorMessage;
        return false;
    }
    if (metadata) *metadata = buildMetadata(result);
    return true;
}

bool MergeExtractBinaries(const std::vector<std::string>& inputPaths, const std::string& outputPath,
                          std::size_t targetTriangles, double textureScale,
                          OSGExtractMetadata* metadata, std::string* errorMessage) {
    OSGExtractResult merged;
    for (const auto& inputPath : inputPaths) {
        OSGExtractResult child;
        if (!ReadExtractBinary(inputPath, child, nullptr, errorMessage)) return false;
        merged.meshes.insert(merged.meshes.end(), child.meshes.begin(), child.meshes.end());
    }
    const double geometricError = simplifyToTriangleBudget(merged, targetTriangles);
    // Parent texture reduction is confined to Proxies; Full binaries never enter
    // this method.
    if (textureScale > 0.0 && textureScale < 1.0) {
        for (auto& mesh : merged.meshes) {
            auto scale = [textureScale](std::optional<CesiumTexture>& texture) {
                if (!texture || texture->width <= 0 || texture->height <= 0
                    || texture->data.size() != static_cast<size_t>(texture->width * texture->height * 3)) return;
                constexpr int MIN_PROXY_TEXTURE_EDGE = 64;
                const int width = std::min(texture->width, std::max(MIN_PROXY_TEXTURE_EDGE,
                        static_cast<int>(std::round(texture->width * textureScale))));
                const int height = std::min(texture->height, std::max(MIN_PROXY_TEXTURE_EDGE,
                        static_cast<int>(std::round(texture->height * textureScale))));
                    std::vector<unsigned char> scaled(static_cast<size_t>(width * height * 3));
                    std::vector<unsigned char> scaledAlpha;
                    if (!texture->alpha.empty()) scaledAlpha.resize(static_cast<size_t>(width * height));
                for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
                    // The 64px floor can make target dimensions equal to source dimensions.
                    // Sampling must therefore be derived from the actual dimensions, not the
                    // requested scale; otherwise a 64px texture with scale=0.125 reads only
                    // every eighth source pixel and collapses to its edge texels.
                    const int sx = std::min(texture->width - 1, static_cast<int>(
                            (static_cast<long long>(x) * texture->width) / width));
                    const int sy = std::min(texture->height - 1, static_cast<int>(
                            (static_cast<long long>(y) * texture->height) / height));
                    for (int c = 0; c < 3; ++c) scaled[(y * width + x) * 3 + c] = texture->data[(sy * texture->width + sx) * 3 + c];
                    if (!scaledAlpha.empty()) scaledAlpha[y * width + x] = texture->alpha[sy * texture->width + sx];
                }
                texture->width = width; texture->height = height; texture->data = std::move(scaled); texture->alpha = std::move(scaledAlpha);
            };
            scale(mesh.material.baseColorTexture); scale(mesh.material.normalTexture);
        }
    }
    if (!WriteExtractBinary(merged, outputPath, metadata, errorMessage)) return false;
    if (metadata) metadata->geometricError = geometricError;
    return true;
}

bool MergeExtractB3dms(const std::vector<std::string>& inputPaths, const std::string& outputPath,
                       std::size_t targetTriangles, double textureScale,
                       OSGExtractMetadata* metadata, std::string* errorMessage) {
    OSGExtractResult merged;
    for (const auto& inputPath : inputPaths) {
        OSGExtractResult child;
        if (!ReadExtractB3dm(inputPath, child, nullptr, errorMessage)) return false;
        merged.meshes.insert(merged.meshes.end(), child.meshes.begin(), child.meshes.end());
    }
    const double geometricError = simplifyToTriangleBudget(merged, targetTriangles);
    if (textureScale > 0.0 && textureScale < 1.0) {
        for (auto& mesh : merged.meshes) for (auto* texture : {&mesh.material.baseColorTexture, &mesh.material.normalTexture}) {
            if (!*texture || (*texture)->width <= 0 || (*texture)->height <= 0) continue;
            auto& source = **texture;
            const int width = std::min(source.width, std::max(64, static_cast<int>(std::round(source.width * textureScale))));
            const int height = std::min(source.height, std::max(64, static_cast<int>(std::round(source.height * textureScale))));
            std::vector<unsigned char> scaled(static_cast<std::size_t>(width) * height * 3);
            std::vector<unsigned char> scaledAlpha(source.alpha.empty() ? 0 : static_cast<std::size_t>(width) * height);
            for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
                const int sx = std::min(source.width - 1, static_cast<int>(static_cast<long long>(x) * source.width / width));
                const int sy = std::min(source.height - 1, static_cast<int>(static_cast<long long>(y) * source.height / height));
                for (int c = 0; c < 3; ++c) scaled[(y * width + x) * 3 + c] = source.data[(sy * source.width + sx) * 3 + c];
                if (!scaledAlpha.empty()) scaledAlpha[y * width + x] = source.alpha[sy * source.width + sx];
            }
            source.width = width; source.height = height; source.data = std::move(scaled); source.alpha = std::move(scaledAlpha);
        }
    }
    if (!WriteExtractB3dm(merged, outputPath, metadata, errorMessage)) return false;
    if (metadata) metadata->geometricError = geometricError;
    return true;
}

std::string OSGExtractResult::toJsonString(bool includeTextureData, bool indented) {
    json root;
    root["formatVersion"] = 2;
    root["meshCount"] = meshes.size();

    json meshesJson = json::array();
    for (const auto& mesh : meshes) {
        json mj;
        mj["vertexCount"] = mesh.vertex.size();
        mj["normalCount"] = mesh.normals.size();
        mj["texcoordCount"] = mesh.texcoords.size();
        mj["indexCount"] = mesh.indices.size();
        mj["boundingBox"] = toBoundingBoxJson(mesh.boundingBox());

        json vertices = json::array();
        for (const auto& v : mesh.vertex) {
            vertices.push_back(toVec3Json(v));
        }
        mj["vertices"] = vertices;

        json normals = json::array();
        for (const auto& n : mesh.normals) {
            normals.push_back(toVec3Json(n));
        }
        mj["normals"] = normals;

        json texcoords = json::array();
        for (const auto& uv : mesh.texcoords) {
            texcoords.push_back(toVec2Json(uv));
        }
        mj["texcoords"] = texcoords;

        mj["indices"] = mesh.indices;

        json material;
        material["doubleSided"] = mesh.material.doubleSided;
        material["baseColorFactor"] = json::array({
            mesh.material.baseColorFactor.r(),
            mesh.material.baseColorFactor.g(),
            mesh.material.baseColorFactor.b(),
            mesh.material.baseColorFactor.a()
        });

        if (mesh.material.baseColorTexture.has_value()) {
            const auto& texture = mesh.material.baseColorTexture.value();
            json textureJson;
            textureJson["name"] = texture.name;
            textureJson["width"] = texture.width;
            textureJson["height"] = texture.height;
            textureJson["byteLength"] = texture.data.size();
            if (includeTextureData) {
                textureJson["data"] = texture.data;
            }
            material["baseColorTexture"] = textureJson;
        }

        if (mesh.material.normalTexture.has_value()) {
            const auto& texture = mesh.material.normalTexture.value();
            json textureJson;
            textureJson["name"] = texture.name;
            textureJson["width"] = texture.width;
            textureJson["height"] = texture.height;
            textureJson["byteLength"] = texture.data.size();
            if (includeTextureData) {
                textureJson["data"] = texture.data;
            }
            material["normalTexture"] = textureJson;
        }

        mj["material"] = material;
        meshesJson.push_back(mj);
    }

    root["meshes"] = meshesJson;
    return indented ? root.dump(4) : root.dump();
}

} // namespace scially
