#include <OSGConvert/OSGVirtualFolder.h>
#include <OSGConvert/OSGVirtualTile.h>
#include <Commons/OSGSimplify.h>
#include <filesystem>
#include <algorithm>
#include <set>

#include <osg/Image>
#include <osg/Texture2D>
#include <osg/NodeVisitor>
#include <osg/Geometry>
#include <osg/Material>
#include <QtConcurrent>

#include <osgDB/ReadFile>
#include <osgDB/WriteFile>
#include <osgDB/FileUtils>
#include <osgDB/ReaderWriter>

namespace scially
{
    OSGVirtualFolder::OSGVirtualFolder(
        QPointerList<OSGIndexNode>& nodes,
        const SpatialReference& outSrs,
        const SpatialTransform& transform,
        const TileStorage& storage)
        : mOutSrs(outSrs)
          , mSTS(transform)
          , mStorage(storage)
    {
        mFileName = "Top";

        int32_t minx = std::numeric_limits<int32_t>::max();
        int32_t miny = std::numeric_limits<int32_t>::max();

        int32_t maxx = std::numeric_limits<int32_t>::min();
        int32_t maxy = std::numeric_limits<int32_t>::min();

        for (const auto& node : nodes)
        {
            nodes.push_back(node);

            minx = std::min(minx, node->xIndex());
            miny = std::min(miny, node->yIndex());

            maxx = std::max(maxx, node->xIndex());
            maxy = std::max(maxy, node->yIndex());
        }

        int32_t maxIndex = std::max({maxx - minx, maxy - miny});

        if (maxIndex <= 0)
        {
            return;
        }

        mMaxZ = static_cast<int32_t>(std::log2(maxIndex) + 1) + 1;

        buildPyramidIndex(nodes);
    }

    void OSGVirtualFolder::buildPyramidIndex(const QPointerList<OSGIndexNode>& nodes)
    {
        QQueue<QSharedPointer<OSGIndexNode>> nodeQueue;

        QMap<std::tuple<int32_t, int32_t, int32_t>, OSGVirtualTile::Ptr> buildCache;

        for (const auto& node : nodes)
        {
            node->zIndex() = mMaxZ;
            nodeQueue.enqueue(node);
        }

        for (int32_t i = mMaxZ; i > 0; --i)
        {
            size_t s = nodeQueue.size();
            for (size_t j = 0; j < s; ++j)
            {
                auto n = nodeQueue.dequeue();

                int32_t x, y;
                if (!n->parentIndex(i - 1, x, y))
                {
                    continue;
                }

                auto parent = buildCache.value(std::make_tuple(x, y, i - 1), nullptr);

                if (parent == nullptr)
                {
                    parent = OSGVirtualTile::Ptr::create(x, y, i - 1);
                    nodeQueue.enqueue(parent);
                    buildCache[std::make_tuple(x, y, i - 1)] = parent;

                    if (i == 2)
                    {
                        mNodes.append(parent);
                    }
                }

                parent->append(n);
            }
        }
    }

    QPointerList<OSGIndexNode> OSGVirtualFolder::to3DTiles(uint32_t thread) const
    {
        if (mMaxZ == 1)
        {
            return {};
        }

        generateOSGNodeInPyramid(nodes<OSGIndexNode>());

        QThreadPool threadPool;
        if (thread != 0)
        {
            threadPool.setMaxThreadCount(thread);
        }

        QList<QFuture<bool>> workFutures;
        QPointerList<OSGIndexNode> b3dms;

        for (size_t i = 0; i < size(); i++)
        {
            auto dyn = node<OSGIndexNode>(i);
            QFuture<bool> f = QtConcurrent::run(&threadPool, [this, dyn, &b3dms]()
            {
                auto r = dyn->toB3DM(mSTS, mStorage);
                if (r && r->saveJson(mStorage, mOutSrs.originENU()))
                {
                    b3dms.append(r);
                    return true;
                }
                return false;
            });
            workFutures.append(f);
        }

        for (auto& worker : workFutures)
        {
            worker.waitForFinished();
        }

        BaseTile b = B3DMTile::toBaseTile(b3dms, mOutSrs.originENU());
        BaseTileReadWriter brw;

        if (!mStorage.saveJson("tileset.json", brw.writeToJson(b)))
        {
            qCritical() << "write tileset.json failed";
        }

        return b3dms;
    }

    // 这个访问器现在变得不那么重要了，因为我们会在写入文件时直接打包纹理
    class TextureManagementVisitor : public osg::NodeVisitor
    {
    public:
        TextureManagementVisitor(const std::filesystem::path& destDir)
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            , m_destDir(destDir) {}

        void apply(osg::Node& node) override
        {
            if (node.getStateSet())
            {
                osg::StateSet* stateset = node.getStateSet();
                for (unsigned int i = 0; i < stateset->getNumTextureAttributeLists(); ++i)
                {
                    osg::Texture2D* texture = dynamic_cast<osg::Texture2D*>(stateset->getTextureAttribute(
                        i, osg::StateAttribute::TEXTURE));
                    if (texture && texture->getImage())
                    {
                        osg::Image* image = texture->getImage();
                        std::filesystem::path originalFileName(image->getFileName());

                        if (!originalFileName.empty()) {
                            std::filesystem::path filename = originalFileName.filename();
                            std::filesystem::path fullOutputPath = m_destDir / filename;

                            // 无条件写入所有带文件名的纹理
                            std::cout << "Writing texture to: " << fullOutputPath.string() << std::endl;
                            bool success = osgDB::writeImageFile(*image, fullOutputPath.string());
                            if (!success) {
                                std::cerr << "CRITICAL ERROR: Failed to write texture file: " << fullOutputPath.string() << std::endl;
                            } else {
                                std::cout << "SUCCESS: Texture written to: " << fullOutputPath.string() << std::endl;
                            }

                            // 确保纹理的路径设置为相对于当前输出目录的路径
                            image->setFileName(filename.string());
                        }
                    }
                }
            }
            traverse(node);
        }

    private:
        std::filesystem::path m_destDir;
    };


    void OSGVirtualFolder::generateOSGNodeInPyramid(
        const QPointerList<OSGIndexNode>& nodes,
        uint32_t z) const
    {
        if (z == 0 || z == mMaxZ)
            return;

        for (const auto& topNode : nodes)
        {
            generateOSGNodeInPyramid(topNode->nodes<OSGIndexNode>(), z + 1);

            osg::ref_ptr<osg::Group> group = new osg::Group();

            double maxGeometricError = 0;
            osg::BoundingBoxd box;

            std::filesystem::path outOsgbPath(topNode->absoluteNodePath(".osgb").toStdString());
            std::filesystem::path outDirPath = outOsgbPath.parent_path();

            try
            {
                if (!std::filesystem::exists(outDirPath))
                {
                    std::filesystem::create_directories(outDirPath);
                }
            }
            catch (const std::filesystem::filesystem_error& e)
            {
                std::cerr << "Error creating directory " << outDirPath.string() << ": " << e.what() << std::endl;
                continue;
            }

            for (size_t i = 0; i < topNode->size(); i++)
            {
                auto dyn = topNode->node<OSGIndexNode>(i);
                if (dyn)
                {
                    if (dyn->isSameKindAs<B3DMTile>())
                    {
                        std::filesystem::path originalOsgbPath(dyn->absoluteNodePath(".osgb").toStdString());
                        std::filesystem::path originalDir = originalOsgbPath.parent_path();

                        // 使用 ReaderWriter::Options 为本次读取操作指定搜索路径
                        osg::ref_ptr<osgDB::ReaderWriter::Options> options = new osgDB::ReaderWriter::Options(originalDir.string());

                        // 加载子模型，并传递 Options
                        osg::ref_ptr<osg::Node> childNode = osgDB::readRefNodeFile(originalOsgbPath.string(), options);

                        if (childNode)
                        {
                            // 遍历子模型，确保其纹理被复制到父模型目录
                            TextureManagementVisitor copyVisitor(outDirPath);
                            childNode->accept(copyVisitor);

                            group->addChild(childNode);
                        } else {
                            std::cerr << "Failed to read child node: " << originalOsgbPath.string() << std::endl;
                        }
                    }
                    else
                    {
                        auto dycn = dyn.dynamicCast<OSGVirtualTile>();
                        group->addChild(dycn->osgNode());
                    }
                }
                maxGeometricError = std::max(maxGeometricError, dyn->geometricError());
                box.expandBy(dyn->boundingBox());
            }

            OSGSimplify simp(*group);
            simp.simplify(1.0 / mMaxZ);

            // 关键修正: 使用 Options 强制将纹理数据打包到 osgb 文件中
            osg::ref_ptr<osgDB::Options> writeOptions = new osgDB::Options("WriteImageHint=IncludeData");
            bool writeSuccess = osgDB::writeNodeFile(*group, outOsgbPath.string(), writeOptions);

            if (writeSuccess)
            {
                std::cout << "Successfully wrote file: " << outOsgbPath.string() << std::endl;
            }
            else
            {
                std::cerr << "Failed to write file: " << outOsgbPath.string() << std::endl;
            }

            if (topNode->isSameKindAs<OSGVirtualTile>())
            {
                auto dycn = topNode.dynamicCast<OSGVirtualTile>();
                dycn->osgNode() = group;
            }

            topNode->geometricError() = maxGeometricError * 0.1;
            topNode->boundingBox() = box;
        }
    }
}