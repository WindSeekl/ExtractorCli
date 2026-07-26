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

		bool importFromOSGImage(const osg::Image* image, std::string* errorMessage = nullptr);
		bool toGltfImage(tinygltf::Image& image) const;
		void makeFakeTexture(char fill);
	};
}
