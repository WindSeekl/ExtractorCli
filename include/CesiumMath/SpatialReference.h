#pragma once

#include <osg/Vec3d>
#include <string>
#include <memory>

namespace scially {
	class SpatialReference {
	public:
		using Ptr = std::shared_ptr<SpatialReference>;

		static SpatialReference::Ptr create(const std::string& wkt);

		SpatialReference(const std::string& wkt) : mWkt(wkt) {}
		virtual ~SpatialReference() {}

		virtual osg::Vec3d toWGS84(const osg::Vec3d& point) const = 0;
		virtual osg::Vec3d fromWGS84(const osg::Vec3d& point) const = 0;

		const std::string& wkt() const { return mWkt; }

	protected:
		std::string mWkt;
	};
}
