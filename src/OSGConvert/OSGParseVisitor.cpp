#include "OSGConvert/OSGParseVisitor.h"
#include <osgDB/ReadFile>
#include <osg/Geometry>
#include <osg/Texture2D>
#include <osg/Material>
#include <osg/TriangleIndexFunctor>
#include <osgUtil/MeshOptimizers>
#include <iostream>
#include <unordered_map>

namespace scially {

namespace {
    osg::Vec3f readNormal(const osg::Vec3Array* normals, unsigned int index) {
        if (!normals || index >= normals->size()) {
            return osg::Vec3f(0.0f, 0.0f, 1.0f);
        }
        return (*normals)[index];
    }

    osg::Vec3f readVertex(const osg::Array* vertices, unsigned int index) {
        if (const auto* values = dynamic_cast<const osg::Vec3Array*>(vertices)) {
            if (index < values->size()) {
                return (*values)[index];
            }
        }
        if (const auto* values = dynamic_cast<const osg::Vec3dArray*>(vertices)) {
            if (index < values->size()) {
                const osg::Vec3d& value = (*values)[index];
                return osg::Vec3f(static_cast<float>(value.x()), static_cast<float>(value.y()), static_cast<float>(value.z()));
            }
        }
        return osg::Vec3f();
    }

    bool hasVertex(const osg::Array* vertices, unsigned int index) {
        if (const auto* values = dynamic_cast<const osg::Vec3Array*>(vertices)) {
            return index < values->size();
        }
        if (const auto* values = dynamic_cast<const osg::Vec3dArray*>(vertices)) {
            return index < values->size();
        }
        return false;
    }

    bool emptyVertices(const osg::Array* vertices) {
        if (const auto* values = dynamic_cast<const osg::Vec3Array*>(vertices)) {
            return values->empty();
        }
        if (const auto* values = dynamic_cast<const osg::Vec3dArray*>(vertices)) {
            return values->empty();
        }
        return true;
    }

    osg::Vec2f readTexcoord(const osg::Vec2Array* texcoords, unsigned int index) {
        if (!texcoords || index >= texcoords->size()) {
            return osg::Vec2f(0.0f, 0.0f);
        }
        return (*texcoords)[index];
    }
}

std::vector<CesiumMesh> OSGBtoCesiumMesh(
    const std::string& osgFile,
    const osg::Vec3d& tileCenter,
    const SpatialTransform& transform,
    std::string* errorMessage) {
    osg::ref_ptr<osg::Node> root = osgDB::readNodeFile(osgFile);
    if (!root) return {};
    return OSGBtoCesiumMesh(*root, tileCenter, transform, errorMessage);
}

std::vector<CesiumMesh> OSGBtoCesiumMesh(
    osg::Node& osgNode,
    const osg::Vec3d& tileCenter,
    const SpatialTransform& transform,
    std::string* errorMessage) {
    OSGParseVisitor visitor(tileCenter, &transform);
    osgNode.accept(visitor);
    if (!visitor.textureImportError().empty()) {
        if (errorMessage) *errorMessage = visitor.textureImportError();
        return {};
    }
    return visitor.meshes;
}

void OSGParseVisitor::apply(osg::Node& node) {
    pushStateSet(node.getStateSet());
    traverse(node);
    popStateSet();
}

void OSGParseVisitor::apply(osg::MatrixTransform& transform) {
    pushStateSet(transform.getStateSet());
    // OSG vertices are often stored in a child-local frame.  Omitting this
    // transform places each drawable at its local origin and tears the scene
    // into disconnected triangles after export.
    mTransformStack.push_back(currentTransform() * transform.getMatrix());
    traverse(transform);
    mTransformStack.pop_back();
    popStateSet();
}

void OSGParseVisitor::apply(osg::Geode& geode) {
    pushStateSet(geode.getStateSet());
    for (unsigned int i = 0; i < geode.getNumDrawables(); ++i) {
        const osg::Drawable* drawable = geode.getDrawable(i);
        auto mesh = createMesh(drawable, effectiveStateSet(drawable ? drawable->getStateSet() : nullptr));
        if (mesh) {
            meshes.push_back(*mesh);
        }
    }
    traverse(geode);
    popStateSet();
}

void OSGParseVisitor::apply(osg::PagedLOD& lod) {
    // PagedLOD is also a StateSet owner.  Its texture state is inherited by
    // the loaded child geometry, so bypassing it loses the LOD's material.
    pushStateSet(lod.getStateSet());
    traverse(lod);
    popStateSet();
}

void OSGParseVisitor::pushStateSet(const osg::StateSet* ss) {
    if (ss) mStateSetStack.push_back(ss);
}

void OSGParseVisitor::popStateSet() {
    if (!mStateSetStack.empty()) mStateSetStack.pop_back();
}

const osg::Matrixd& OSGParseVisitor::currentTransform() const {
    return mTransformStack.back();
}

const osg::StateSet* OSGParseVisitor::effectiveStateSet(const osg::StateSet* local) const {
    if (local) return local;
    if (!mStateSetStack.empty()) return mStateSetStack.back();
    return nullptr;
}

std::optional<CesiumMaterial> OSGParseVisitor::createMaterial(const osg::StateSet* ss) {
    if (!ss) return std::nullopt;
    CesiumMaterial mat;
    const osg::StateAttribute* attr = ss->getTextureAttribute(0, osg::StateAttribute::TEXTURE);
    const osg::Texture2D* tex2d = dynamic_cast<const osg::Texture2D*>(attr);

    if (tex2d && tex2d->getImage()) {
        CesiumTexture ct;
        std::string textureError;
        if (!ct.importFromOSGImage(tex2d->getImage(), &textureError)) {
            if (textureError == "OSG image decoded to an all-zero RGB payload") {
                return mat;
            }
            if (mTextureImportError.empty()) mTextureImportError = textureError;
            return std::nullopt;
        }
        ct.wrapS = static_cast<int>(tex2d->getWrap(osg::Texture::WRAP_S));
        ct.wrapT = static_cast<int>(tex2d->getWrap(osg::Texture::WRAP_T));
        mat.baseColorTexture = ct;
    }
    return mat;
}

std::optional<CesiumMesh> OSGParseVisitor::createMesh(const osg::Drawable* draw, const osg::StateSet* ss) {
    const osg::Geometry* geom = draw ? draw->asGeometry() : nullptr;
    if (!geom) return std::nullopt;

    CesiumMesh mesh;
    const osg::Array* vertices = geom->getVertexArray();
    const osg::Vec3Array* normals = dynamic_cast<const osg::Vec3Array*>(geom->getNormalArray());
    const osg::Vec2Array* texcoords = dynamic_cast<const osg::Vec2Array*>(geom->getTexCoordArray(0));
    if (!vertices || emptyVertices(vertices)) {
        return std::nullopt;
    }

    // Material
    auto mat = createMaterial(ss);
    if (!mat && ss && ss->getTextureAttribute(0, osg::StateAttribute::TEXTURE)) {
        return std::nullopt;
    }
    if (mat) mesh.material = *mat;

    struct TriangleCollector {
        const osg::Array* vertices = nullptr;
        const osg::Vec3Array* normals = nullptr;
        const osg::Vec2Array* texcoords = nullptr;
        CesiumMesh* mesh = nullptr;
        const osg::Matrixd* transform = nullptr;
        mutable std::unordered_map<unsigned int, std::uint32_t> outputIndices;

        void appendVertex(unsigned int sourceIndex) const {
            if (!vertices || !hasVertex(vertices, sourceIndex)) {
                return;
            }

            const auto existing = outputIndices.find(sourceIndex);
            if (existing != outputIndices.end()) {
                mesh->indices.push_back(existing->second);
                return;
            }

            const osg::Vec3f sourceVertex = readVertex(vertices, sourceIndex);
            const osg::Vec3d transformedVertex = osg::Vec3d(sourceVertex.x(), sourceVertex.y(), sourceVertex.z()) * *transform;
            mesh->vertex.push_back(osg::Vec3f(static_cast<float>(transformedVertex.x()),
                                               static_cast<float>(transformedVertex.y()),
                                               static_cast<float>(transformedVertex.z())));
            mesh->texcoords.push_back(readTexcoord(texcoords, sourceIndex));
            const auto outputIndex = static_cast<std::uint32_t>(mesh->vertex.size() - 1);
            outputIndices.emplace(sourceIndex, outputIndex);
            mesh->indices.push_back(outputIndex);
        }

        void operator()(unsigned int a, unsigned int b, unsigned int c) const {
            appendVertex(a);
            appendVertex(b);
            appendVertex(c);
        }
    };

    TriangleCollector collector;
    collector.vertices = vertices;
    collector.normals = normals;
    collector.texcoords = texcoords;
    collector.mesh = &mesh;
    collector.transform = &currentTransform();
    osg::TriangleIndexFunctor<TriangleCollector> functor;
    static_cast<TriangleCollector&>(functor) = collector;
    geom->accept(functor);

    if (mesh.vertex.empty() || mesh.indices.empty()) {
        return std::nullopt;
    }

    return mesh;
}

} // namespace scially
