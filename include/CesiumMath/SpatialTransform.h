#pragma once

#include "SpatialReference.h"
#include <osg/Matrixd>
#include <memory>

namespace scially {
	class SpatialTransform
	{
	public:
		using Ptr = std::shared_ptr<SpatialTransform>;

		static SpatialTransform::Ptr create(
            const SpatialReference& in,
            const SpatialReference& out);

		virtual	osg::Vec3d transform(const osg::Vec3d& v) const = 0 ;
		virtual osg::Vec3f transfromNormal(const osg::Vec3d& v, const osg::Vec3f& n) const = 0;
	};

	class SpatialTransformEnuEnu : public SpatialTransform
	{
	public:
		SpatialTransformEnuEnu(const osg::Matrixd& mat) : mMat(mat) {}

		virtual osg::Vec3d transform(const osg::Vec3d& v) const override { return v * mMat; }
		virtual osg::Vec3f transfromNormal(const osg::Vec3d& v, const osg::Vec3f& n) const override {
            // Transform normal using the 3x3 rotation part
            return osg::Matrixd::transform3x3(n, mMat);
        }

	private:
		osg::Matrixd mMat;
	};
}
