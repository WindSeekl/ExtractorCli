#pragma once

#include "CesiumGLTFWindows.h"
#include "CesiumMaterial.h"
#include "CesiumTexture.h"

#include <osg/BoundingBox>
#include <osg/Matrixd>
#include <osg/Vec2f>
#include <osg/Vec3d>
#include <osg/Vec3f>
#include <osg/Vec4f>

#include <string>
#include <vector>
#include <memory>
#include <cstdint>

namespace scially {
	class CesiumMesh {
	public:
		using Ptr = std::shared_ptr<CesiumMesh>;
		// Writes the same self-contained GLB/B3DM layout used by the legacy
		// converter. Full leaves use this path so their source textures and UVs
		// are not passed through the Java atlas/repack stage.
		static std::vector<std::uint8_t> toB3dmWithNoPack(
			const std::vector<CesiumMesh>& meshes, const osg::Vec3d& center);

		struct VertexData {
			std::string name;
			std::vector<float> values;
		};
	
		// find VertexData by name, if not find, make it and append to datas
        VertexData& findVertexDataByName(const std::string& name);

		void addMesh(const CesiumMesh& mesh);
		bool duplicateVertex(uint32_t idx);

		osg::Vec3d toWorldVertex(const osg::Vec3f& v) const;
		osg::Vec3f toWorldNormal(const osg::Vec3f& v) const;

		osg::BoundingBoxd boundingBox() const;

        std::vector<VertexData> vertexDatas;
		std::vector<osg::Vec3f> vertex;
		std::vector<osg::Vec3f> normals;
		std::vector<osg::Vec2f> texcoords;
		std::vector<float> batchIDs;
		std::vector<uint32_t> indices;
		std::string vertexDataAttribute = "CUSTOM";
        CesiumMaterial material;

		osg::Matrixd tileCoordinateSystemToWorld;

	private:
		void nanToZero();
	};
}
