// 文件名: TextureRemoveVisitor.h (修正版)

#pragma once

#include <osg/NodeVisitor>
#include <osg/StateSet>
#include <osg/Geode>
#include <osg/Node>
#include <osg/Texture2D>
#include <osg/Drawable>

namespace scially
{
    class TextureRemoveVisitor : public osg::NodeVisitor
    {
    public:
        TextureRemoveVisitor() : osg::NodeVisitor(osg::NodeVisitor::TRAVERSE_ALL_CHILDREN)
        {
        }

        // 访问 Geode 时，处理其上的 StateSet 和 Drawables 的 StateSet
        void apply(osg::Geode& geode) override
        {
            // 处理 Geode 自身的 StateSet
            processStateSet(geode.getStateSet());

            // 处理 Geode 下所有 Drawable（几何体）的 StateSet
            for (unsigned int i = 0; i < geode.getNumDrawables(); ++i)
            {
                osg::Drawable* drawable = geode.getDrawable(i);
                if (drawable)
                {
                    processStateSet(drawable->getStateSet());
                }
            }

            // 继续遍历子节点
            traverse(geode);
        }

        // 访问普通 Node 时，处理其上的 StateSet
        void apply(osg::Node& node) override
        {
            processStateSet(node.getStateSet());
            // 继续遍历子节点
            traverse(node);
        }

    private:
        // **核心修正:** 这不是一个 override，而是被 apply() 调用的私有方法
        void processStateSet(osg::StateSet* ss)
        {
            if (ss == nullptr) return; // 检查指针是否为空

            // 遍历所有可能的纹理单元
            for (unsigned int i = 0; i < ss->getNumTextureAttributeLists(); ++i)
            {
                // 将 TextureAttribute 设为 nullptr，并使用 OVERRIDE | ON 确保属性被清除
                ss->setTextureAttribute(i, nullptr, osg::StateAttribute::OVERRIDE | osg::StateAttribute::ON);
                // 明确移除纹理属性
                ss->removeTextureAttribute(i, osg::StateAttribute::TEXTURE);
            }
        }
    };
} // namespace scially
