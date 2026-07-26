#include "Commons/OSGSimplify.h"
#include "Commons/TextureRemoveVisitor.h"
#include <osgUtil/Simplifier>
#include <osg/NodeVisitor>
#include <osg/PagedLOD>
#include <iostream>

namespace scially {
    class RemovePagedLod : public osg::NodeVisitor
    {
    public:
        RemovePagedLod(osg::ref_ptr<osg::Group> n) : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN), node(n) {}
        void apply(osg::PagedLOD& lod) override
        {
            for (unsigned int i = 0; i < lod.getNumChildren(); ++i)
            {
                node->addChild(lod.getChild(i));
            }
        }
        osg::ref_ptr<osg::Group> node;
    };

    class OSGImageVisitor : public osg::NodeVisitor
    {
    public:
        OSGImageVisitor(double r) : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN), ratio(r) {}
        void apply(osg::Geode& geode) override
        {
            for (unsigned int i = 0; i < geode.getNumDrawables(); ++i)
            {
                osg::Geometry* geom = geode.getDrawable(i)->asGeometry();
                if (geom)
                {
                    osg::StateSet* ss = geom->getStateSet();
                    if (ss)
                    {
                        for (unsigned int j = 0; j < ss->getNumTextureAttributeLists(); ++j)
                        {
                            osg::Texture2D* tex = dynamic_cast<osg::Texture2D*>(ss->getTextureAttribute(j, osg::StateAttribute::TEXTURE));
                            if (tex)
                            {
                                osg::Image* img = tex->getImage();
                                if (img)
                                {
                                    img->scaleImage(img->s() * ratio, img->t() * ratio, 1);
                                }
                            }
                        }
                    }
                }
            }
            traverse(geode);
        }
        double ratio;
    };

    bool OSGSimplify::simplify(double ratio)
    {
        if (!mSNode) return false;
        
        RemovePagedLod rpl(mSNode);
        mNode.accept(rpl);

        osgUtil::Simplifier simp(ratio);
        mSNode->accept(simp);

        OSGImageVisitor oiv(ratio);
        mSNode->accept(oiv);

        return true;
    }
}
