#pragma once

#include "CesiumGLTFWindows.h"
#include <string>
#include <vector>
#include <memory>
#include <osg/Image>
#include <tiny_gltf.h>

namespace scially {

    // always 3 components
    class CesiumTexture {
    public:
		using Ptr = std::shared_ptr<CesiumTexture>;

		int width = 0;
		int height = 0;
		std::string name;
		std::vector<unsigned char> data;
		// Preserve the source OSG sampler edge behavior.  Orthophoto tiles use
		// CLAMP_TO_EDGE; treating them as REPEAT bleeds no-data texels at seams.
		int wrapS = GL_REPEAT;
		int wrapT = GL_REPEAT;
		// Optional source alpha. RGB stays three-component so existing geometry
		// and texture processing do not confuse alpha with color data.
		std::vector<unsigned char> alpha;

		bool importFromOSGImage(const osg::Image* image, std::string* errorMessage = nullptr);
		bool toGltfImage(tinygltf::Image& image) const;
		bool hasAlphaMask() const { return !alpha.empty(); }
		void makeFakeTexture(char fill);
	};
}
