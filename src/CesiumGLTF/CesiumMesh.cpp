#include "CesiumGLTF/CesiumMesh.h"
#include <tiny_gltf.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <sstream>
#include <unordered_set>

namespace scially {

namespace {

class LegacyB3dmWriter {
public:
    LegacyB3dmWriter() {
        model_.asset.generator = "Cesium3DTilesConverter";
        model_.asset.version = "2.0";
    }

    void add(const CesiumMesh& mesh) {
        baseTexture_ = addTexture(mesh.material.baseColorTexture);
        normalTexture_ = addTexture(mesh.material.normalTexture);
        addMaterial(mesh.material);
        addMesh(mesh);
    }

    bool write(std::vector<std::uint8_t>& output) {
        for (const auto& extension : requiredExtensions_) model_.extensionsRequired.push_back(extension);
        for (const auto& extension : usedExtensions_) model_.extensionsUsed.push_back(extension);
        model_.buffers.push_back(buffer_);
        model_.meshes.push_back(mesh_);

        tinygltf::Node node;
        // The root tileset consumes the decoded OSGB ENU basis directly:
        // (east, north, up). Do not rotate here, or northing becomes height.
        node.matrix = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        node.mesh = static_cast<int>(model_.meshes.size() - 1);
        model_.nodes.push_back(node);
        tinygltf::Scene scene;
        for (int index = 0; index < static_cast<int>(model_.nodes.size()); ++index) scene.nodes.push_back(index);
        model_.scenes.push_back(scene);
        model_.defaultScene = 0;

        tinygltf::TinyGLTF gltf;
        std::ostringstream stream(std::ios::binary);
        if (!gltf.WriteGltfSceneToStream(&model_, stream, false, true)) return false;
        const std::string bytes = stream.str();
        output.assign(bytes.begin(), bytes.end());
        return true;
    }

private:
    int addTexture(const std::optional<CesiumTexture>& texture) {
        if (!texture) return -1;
        tinygltf::Image image;
        if (!texture->toGltfImage(image)) return -1;
        writeBuffer(image.image.data(), image.image.size(), 0);
        image.image.clear();
        image.bufferView = static_cast<int>(model_.bufferViews.size() - 1);
        model_.images.push_back(image);
        tinygltf::Sampler sampler;
        const auto toGltfWrap = [](int value) {
            return value == TINYGLTF_TEXTURE_WRAP_CLAMP_TO_EDGE
                || value == TINYGLTF_TEXTURE_WRAP_MIRRORED_REPEAT
                || value == TINYGLTF_TEXTURE_WRAP_REPEAT
                ? value : TINYGLTF_TEXTURE_WRAP_CLAMP_TO_EDGE;
        };
        sampler.wrapS = toGltfWrap(texture->wrapS);
        sampler.wrapT = toGltfWrap(texture->wrapT);
        sampler.magFilter = TINYGLTF_TEXTURE_FILTER_LINEAR;
        sampler.minFilter = TINYGLTF_TEXTURE_FILTER_LINEAR;
        model_.samplers.push_back(sampler);
        tinygltf::Texture gltfTexture;
        gltfTexture.sampler = static_cast<int>(model_.samplers.size() - 1);
        gltfTexture.source = static_cast<int>(model_.images.size() - 1);
        model_.textures.push_back(gltfTexture);
        return static_cast<int>(model_.textures.size() - 1);
    }

    void addMaterial(const CesiumMaterial& source) {
        tinygltf::Material material;
        auto& pbr = material.pbrMetallicRoughness;
        pbr.baseColorFactor = {source.baseColorFactor.r(), source.baseColorFactor.g(),
                               source.baseColorFactor.b(), source.baseColorFactor.a()};
        if (baseTexture_ >= 0) pbr.baseColorTexture.index = baseTexture_;
        if (source.baseColorTexture && source.baseColorTexture->hasAlphaMask()) {
            material.alphaMode = "MASK";
            material.alphaCutoff = source.alphaCutoff;
        }
        pbr.metallicFactor = source.metallicFactor;
        pbr.roughnessFactor = source.roughnessFactor;
        if (normalTexture_ >= 0) material.normalTexture.index = normalTexture_;
        material.doubleSided = source.doubleSided;
        material.extensions["KHR_materials_unlit"] = {};
        requiredExtensions_.insert("KHR_materials_unlit");
        usedExtensions_.insert("KHR_materials_unlit");
        model_.materials.push_back(material);
    }

    void addMesh(const CesiumMesh& source) {
        if (source.vertex.empty() || source.indices.empty()) return;
        tinygltf::Primitive primitive;
        tinygltf::Accessor positions;
        positions.bufferView = writeBuffer(source.vertex.data(), source.vertex.size() * sizeof(osg::Vec3f), TINYGLTF_TARGET_ARRAY_BUFFER);
        positions.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
        positions.count = source.vertex.size();
        positions.type = TINYGLTF_TYPE_VEC3;
        const osg::BoundingBoxd bounds = source.boundingBox();
        positions.minValues = {bounds.xMin(), bounds.yMin(), bounds.zMin()};
        positions.maxValues = {bounds.xMax(), bounds.yMax(), bounds.zMax()};
        model_.accessors.push_back(positions);
        primitive.attributes["POSITION"] = static_cast<int>(model_.accessors.size() - 1);
        if (source.normals.size() == source.vertex.size()) {
            tinygltf::Accessor normals;
            normals.bufferView = writeBuffer(source.normals.data(), source.normals.size() * sizeof(osg::Vec3f), TINYGLTF_TARGET_ARRAY_BUFFER);
            normals.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
            normals.count = source.normals.size();
            normals.type = TINYGLTF_TYPE_VEC3;
            model_.accessors.push_back(normals);
            primitive.attributes["NORMAL"] = static_cast<int>(model_.accessors.size() - 1);
        }
        if (source.texcoords.size() == source.vertex.size()) {
            tinygltf::Accessor texcoords;
            texcoords.bufferView = writeBuffer(source.texcoords.data(), source.texcoords.size() * sizeof(osg::Vec2f), TINYGLTF_TARGET_ARRAY_BUFFER);
            texcoords.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
            texcoords.count = source.texcoords.size();
            texcoords.type = TINYGLTF_TYPE_VEC2;
            model_.accessors.push_back(texcoords);
            primitive.attributes["TEXCOORD_0"] = static_cast<int>(model_.accessors.size() - 1);
        }
        tinygltf::Accessor indices;
        indices.bufferView = writeBuffer(source.indices.data(), source.indices.size() * sizeof(std::uint32_t), TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER);
        indices.componentType = TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT;
        indices.count = source.indices.size();
        indices.type = TINYGLTF_TYPE_SCALAR;
        model_.accessors.push_back(indices);
        primitive.indices = static_cast<int>(model_.accessors.size() - 1);
        primitive.material = static_cast<int>(model_.materials.size() - 1);
        primitive.mode = TINYGLTF_MODE_TRIANGLES;
        mesh_.primitives.push_back(primitive);
    }

    int writeBuffer(const void* data, std::size_t size, int target) {
        tinygltf::BufferView view;
        view.buffer = 0;
        view.byteOffset = buffer_.data.size();
        view.byteLength = size;
        view.target = target;
        const auto* bytes = static_cast<const unsigned char*>(data);
        buffer_.data.insert(buffer_.data.end(), bytes, bytes + size);
        while (buffer_.data.size() % 4 != 0) buffer_.data.push_back(0);
        model_.bufferViews.push_back(view);
        return static_cast<int>(model_.bufferViews.size() - 1);
    }

    tinygltf::Model model_;
    tinygltf::Mesh mesh_;
    tinygltf::Buffer buffer_;
    int baseTexture_ = -1;
    int normalTexture_ = -1;
    std::unordered_set<std::string> requiredExtensions_;
    std::unordered_set<std::string> usedExtensions_;
};

void appendUint32(std::vector<std::uint8_t>& target, std::uint32_t value) {
    for (int byte = 0; byte < 4; ++byte) target.push_back(static_cast<std::uint8_t>((value >> (byte * 8)) & 0xff));
}

std::uint32_t readUint32(const std::vector<std::uint8_t>& source, std::size_t offset) {
    if (offset + 4 > source.size()) return 0;
    return static_cast<std::uint32_t>(source[offset])
        | (static_cast<std::uint32_t>(source[offset + 1]) << 8)
        | (static_cast<std::uint32_t>(source[offset + 2]) << 16)
        | (static_cast<std::uint32_t>(source[offset + 3]) << 24);
}

void writeUint32(std::vector<std::uint8_t>& target, std::size_t offset, std::uint32_t value) {
    for (int byte = 0; byte < 4; ++byte) target[offset + byte] = static_cast<std::uint8_t>((value >> (byte * 8)) & 0xff);
}

// B3DM's header plus its feature table is 4 (mod 8) here.  Make the embedded
// GLB 4 (mod 8) as well, so the complete tile is eight-byte aligned.  The
// padding belongs to the final BIN chunk and both GLB lengths are updated;
// this avoids the old manual "append bytes after GLB" repair.
bool alignGlbForB3dm(std::vector<std::uint8_t>& glb) {
    if (glb.size() < 20 || std::memcmp(glb.data(), "glTF", 4) != 0
            || readUint32(glb, 8) != glb.size()) return false;
    std::size_t offset = 12;
    std::size_t finalChunk = 0;
    while (offset + 8 <= glb.size()) {
        const std::uint32_t length = readUint32(glb, offset);
        if (length > glb.size() - offset - 8 || length % 4 != 0) return false;
        finalChunk = offset;
        offset += 8 + length;
    }
    if (offset != glb.size() || finalChunk == 0 || std::memcmp(glb.data() + finalChunk + 4, "BIN\0", 4) != 0) return false;
    const std::size_t padding = (4 + 8 - glb.size() % 8) % 8;
    if (padding == 0) return true;
    const std::uint32_t chunkLength = readUint32(glb, finalChunk);
    if (chunkLength > std::numeric_limits<std::uint32_t>::max() - padding
            || glb.size() > std::numeric_limits<std::uint32_t>::max() - padding) return false;
    glb.insert(glb.end(), padding, 0);
    writeUint32(glb, finalChunk, chunkLength + static_cast<std::uint32_t>(padding));
    writeUint32(glb, 8, static_cast<std::uint32_t>(glb.size()));
    return glb.size() % 8 == 4;
}

} // namespace

std::vector<std::uint8_t> CesiumMesh::toB3dmWithNoPack(const std::vector<CesiumMesh>& meshes,
                                                        const osg::Vec3d& center) {
    LegacyB3dmWriter writer;
    for (const auto& mesh : meshes) writer.add(mesh);
    std::vector<std::uint8_t> glb;
    if (!writer.write(glb)) return {};
    if (!alignGlbForB3dm(glb)) return {};
    std::string featureTable = "{\"BATCH_LENGTH\":0";
    if (center != osg::Vec3d()) {
        featureTable += ",\"RTC_CENTER\":[" + std::to_string(center.x()) + "," + std::to_string(center.y()) + "," + std::to_string(center.z()) + "]";
    }
    featureTable += "}";
    while (featureTable.size() % 8 != 0) featureTable.push_back(' ');
    std::vector<std::uint8_t> b3dm;
    b3dm.reserve(28 + featureTable.size() + glb.size());
    b3dm.insert(b3dm.end(), {'b', '3', 'd', 'm'});
    appendUint32(b3dm, 1);
    appendUint32(b3dm, static_cast<std::uint32_t>(28 + featureTable.size() + glb.size()));
    appendUint32(b3dm, static_cast<std::uint32_t>(featureTable.size()));
    appendUint32(b3dm, 0);
    appendUint32(b3dm, 0);
    appendUint32(b3dm, 0);
    b3dm.insert(b3dm.end(), featureTable.begin(), featureTable.end());
    b3dm.insert(b3dm.end(), glb.begin(), glb.end());
    return b3dm;
}

CesiumMesh::VertexData& CesiumMesh::findVertexDataByName(const std::string& name) {
    for (auto& data : vertexDatas) {
        if (data.name == name) {
            return data;
        }
    }
    VertexData newData;
    newData.name = name;
    vertexDatas.push_back(newData);
    return vertexDatas.back();
}

void CesiumMesh::addMesh(const CesiumMesh& mesh) {
    // Standard vector insertion
    size_t offset = vertex.size();
    vertex.insert(vertex.end(), mesh.vertex.begin(), mesh.vertex.end());
    normals.insert(normals.end(), mesh.normals.begin(), mesh.normals.end());
    texcoords.insert(texcoords.end(), mesh.texcoords.begin(), mesh.texcoords.end());
    
    for (auto idx : mesh.indices) {
        indices.push_back(static_cast<uint32_t>(idx + offset));
    }
}

osg::BoundingBoxd CesiumMesh::boundingBox() const {
    osg::BoundingBoxd bbox;
    for (const auto& v : vertex) {
        bbox.expandBy(v);
    }
    return bbox;
}

osg::Vec3d CesiumMesh::toWorldVertex(const osg::Vec3f& v) const {
    return osg::Vec3d(v) * tileCoordinateSystemToWorld;
}

osg::Vec3f CesiumMesh::toWorldNormal(const osg::Vec3f& v) const {
    return osg::Matrixd::transform3x3(v, tileCoordinateSystemToWorld);
}

void CesiumMesh::nanToZero() {
    for (auto& v : vertex) {
        if (std::isnan(v.x())) v.x() = 0;
        if (std::isnan(v.y())) v.y() = 0;
        if (std::isnan(v.z())) v.z() = 0;
    }
}

} // namespace scially
