#include <Commons/OSGSimplify.h>

#include <osgUtil/Simplifier>
#include <osg/NodeVisitor>
#include <osg/PagedLOD>
#include <osg/Geode>
#include <osg/Image>
#include <osg/Texture2D>
#include <QDebug>
#include <iostream> // 导入iostream头文件
#include <string>   // 可能需要string来处理文件名，以防万一

namespace scially
{
    class RemovePagedLod : public osg::NodeVisitor
    {
    public:
        RemovePagedLod(osg::ref_ptr<osg::Group> node) : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        {
            this->node = node;
        }

        virtual void apply(osg::Node& node) override
        {
            traverse(node);
        }

        virtual void apply(osg::PagedLOD& node) override
        {
            apply(static_cast<osg::Node&>(node));
        }

        virtual void apply(osg::Geode& geode) override
        {
            node->addChild(&geode);
        }

        osg::ref_ptr<osg::Group> node;
    };


    class OSGImageVisitor : public osg::NodeVisitor
    {
    public:
        OSGImageVisitor(double ratio)
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
              , ratio(ratio)
        {
        }

        virtual void apply(osg::Node& node) override
        {
            traverse(node);
        }


        virtual void apply(osg::Geode& geode) override
        {
            // 打印信息，确认程序是否进入了Geode处理方法
            std::cout << "进入Geode节点处理，当前Geode有" << geode.getNumDrawables() << "个可绘制对象。" << std::endl;

            for (size_t i = 0; i < geode.getNumDrawables(); i++)
            {
                osg::StateSet* ss = geode.getDrawable(i)->getStateSet();
                if (ss == nullptr)
                {
                    std::cout << "第" << i << "个Drawable没有StateSet，跳过。" << std::endl;
                    continue;
                }

                auto tt = dynamic_cast<osg::Texture2D*>(ss->getTextureAttribute(0, osg::StateAttribute::TEXTURE));
                if (tt == nullptr)
                {
                    std::cout << "第" << i << "个Drawable没有Texture2D，跳过。" << std::endl;
                    continue;
                }

                osg::Image* img = tt->getImage(0);
                if (img == nullptr)
                {
                    std::cout << "第" << i << "个Texture2D没有Image，跳过。" << std::endl;
                    continue;
                }

                // 以下是实际执行和打印的代码，只有在找到有效图像时才会执行
                std::cout << "成功找到图像，开始打印尺寸..." << std::endl;
                std::cout << "原始图像尺寸 - 宽度(s):" << img->s()
                    << " 高度(t):" << img->t()
                    << " 深度(r):" << img->r() << std::endl;

                std::cout << "缩放比例 (ratio):" << ratio << std::endl;

                std::cout << "目标图像尺寸 - 宽度(s):" << img->s() * ratio
                    << " 高度(t):" << img->t() * ratio
                    << " 深度(r):" << img->r() * ratio << std::endl;

                // 实际执行缩放的函数
                // img->scaleImage(img->s() * ratio, img->t() * ratio, img->r() * ratio);
                img->scaleImage(img->s() * ratio, img->t() * ratio, 1);
            }
        }


        double ratio;
    };

    bool OSGSimplify::simplify(double ratio)
    {
        RemovePagedLod rpl(mSNode);
        mNode.accept(rpl);
        mSNode = rpl.node;

        if (mSNode == nullptr || mSNode->getNumChildren() == 0)
            return false;

        osgUtil::Simplifier simp(ratio);
        mSNode->accept(simp);

        OSGImageVisitor oiv(ratio);
        mSNode->accept(oiv);

        return true;
    }
}
