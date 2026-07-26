#pragma once

#include <CesiumGLTF/CesiumMesh.h>
#include <CesiumMath/SpatialTransform.h>

#include <osg/Node>
#include <osg/Vec3d>
#include <osg/NodeVisitor>
#include <osg/PagedLOD>
#include <osg/Geode>
#include <osg/MatrixTransform>

#include <string>
#include <vector>
#include <map>
#include <optional>
#include <memory>

namespace scially {

    // Helper functions for external use
    std::vector<CesiumMesh> OSGBtoCesiumMesh(
		const std::string& osgFile,
		const osg::Vec3d& tileCenter,
		const SpatialTransform& transform,
        std::string* errorMessage = nullptr);

	std::vector<CesiumMesh> OSGBtoCesiumMesh(
		osg::Node& osgNode,
		const osg::Vec3d& tileCenter,
		const SpatialTransform& transform,
        std::string* errorMessage = nullptr);

	class OSGParseVisitor: public osg::NodeVisitor {
	public:
		OSGParseVisitor(osg::Vec3d tileCenter
			, const SpatialTransform* transformer
			, bool reverseTriangle = false )
			: osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
			, mTransformer(transformer)
			, mTileCenter(tileCenter)
			, mReverseTriangle(reverseTriangle){
		}

		virtual void apply(osg::Node& node) override;
		virtual void apply(osg::MatrixTransform& transform) override;
		virtual void apply(osg::Geode& geode) override;
		virtual void apply(osg::PagedLOD& lod) override;

        std::vector<CesiumMesh> meshes;
        const std::string& textureImportError() const { return mTextureImportError; }

	private:
        std::optional<CesiumMaterial> createMaterial(const osg::StateSet* ss);
        std::optional<CesiumMesh> createMesh(const osg::Drawable* draw, const osg::StateSet* fallbackStateSet = nullptr);
        const osg::StateSet* effectiveStateSet(const osg::StateSet* localStateSet) const;
        void pushStateSet(const osg::StateSet* stateSet);
        void popStateSet();
        const osg::Matrixd& currentTransform() const;

        // Using std::map and std::vector for framework independence
        std::map<const osg::Image*, CesiumMaterial> mOSGMaterialToCesiumMaterial;
        std::vector<const osg::StateSet*> mStateSetStack;
        std::vector<osg::Matrixd> mTransformStack{osg::Matrixd::identity()};
        std::string mTextureImportError;

		// config
		bool mSkipLOD = false;
		bool mReverseTriangle = false;
		const SpatialTransform* mTransformer;
		bool mNoLight = true;
		osg::Vec3d mTileCenter;
	};
}
