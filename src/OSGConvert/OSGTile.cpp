#include <Commons/OSGUtil.h>
#include <OSGConvert/B3DMTile.h>
#include <OSGConvert/OSGFolder.h>
#include <OSGConvert/OSGLodVisitor.h>
#include <OSGConvert/OSGParseVisitor.h>
#include <OSGConvert/OSGTile.h>
#include <Commons/TextureRemoveVisitor.h> // <-- 【新增】引入 TextureRemoveVisitor
#include <osgDB/Options>         // <-- 【新增】引入 osgDB::Options

#include <QDir>
#include <QDomDocument>
#include <QException>
#include <QtConcurrent>
#include <QtDebug>              // 确保 QtDebug 包含以便使用 qCritical

#include <osg/BoundingBox>
#include <osgDB/ReadFile>

namespace scially
{
    OSGTile::OSGTile(const QString& tileFolder, const QString& fileName, const QString& tileName)
    {
        mTileFolder = tileFolder;
        mFileName = fileName;
        mTileName = tileName;
        //Tile_+018_+019
        QStringList split = mTileName.split("_");

        if (split.length() >= 2)
        {
            mXIndex = split[1].toInt();
        }
        if (split.length() >= 3)
        {
            mYIndex = split[2].toInt();
        }
    }

    bool OSGTile::buildIndex()
    {
        osg::ref_ptr<osg::Node> osgNode = nullptr;
        std::string path = absoluteNodePath(".osgb").toStdString();

        // 步骤 1: 尝试标准方式读取 .osgb 文件
        osgNode = osgDB::readRefNodeFile(path);

        // 步骤 2: 如果标准读取失败，尝试使用兼容模式再次读取
        // 这对于处理一些非标准或有轻微损坏的文件（如您提到的“修模”数据）很有帮助
        if (osgNode == nullptr)
        {
            // 明确记录第一次读取失败，并说明将要重试
            qWarning("Initial read failed for %s. Retrying with compatibility options...", qUtf8Printable(mTileName));

            osg::ref_ptr<osgDB::Options> readOptions = new osgDB::Options();
            readOptions->setOptionString("notifyLevel=WARN"); // 压制OSG库自带的过多警告

            osgNode = osgDB::readRefNodeFile(path, readOptions.get());
        }

        // 步骤 3: 【核心容错逻辑】如果两次尝试后节点依然为空，则执行“跳过”
        // 这是捕获 "file not found" 和 "read error" 等严重问题的最后防线
        if (osgNode == nullptr)
        {
            // 记录严重错误，明确指出哪个文件无法读取，程序将跳过它
            qCritical("FATAL: Cannot read node file for tile %s at path: %s. THIS TILE WILL BE SKIPPED.",
                      qUtf8Printable(mTileName), path.c_str());
            return false; // 返回 false，上层调用者将不会把这个无效瓦片加入到场景树中
        }

        // --- 如果代码执行到这里，说明 osgNode 至少被成功读入内存了 ---

        // 您之前的代码中已有此步骤，保持不变
        scially::TextureRemoveVisitor remover;
        osgNode->accept(remover);

        // 步骤 4: 检查几何有效性
        OSGLodVisitor lodVisitor;
        osgNode->accept(lodVisitor);

        if (!lodVisitor.isValid())
        {
            // 即使文件读取成功，但如果几何数据无效（如空模型），也需要跳过
            qCritical("Bounding box for tile %s is not valid (empty or invalid geometry). THIS TILE WILL BE SKIPPED.",
                      qUtf8Printable(mTileName));
            return false; // 同样返回 false 执行“跳过”
        }

        mBoundingBox = lodVisitor.boundingBox;

        double sumPixel = 0;
        foreach(const auto & node, lodVisitor.children)
        {
            sumPixel += node.maxPixel;
        }

        mGeometricError = (sumPixel == 0) ? 0 : osgBoundingSize(mBoundingBox) / sumPixel;

        // 递归构建子节点
        for (const auto& node : lodVisitor.children)
        {
            for (const auto& tileName : node.tileNames)
            {
                auto leafNode = QSharedPointer<OSGTile>::create(
                    mTileFolder,
                    mFileName,
                    tileName
                );

                // 如果子节点的 buildIndex() 返回 false（即子节点被跳过），则不将其加入列表
                if (leafNode->buildIndex())
                {
                    mNodes.append(leafNode);
                }
                // 此处不需要 else，因为失败的日志已经在递归调用中打印了
            }
        }

        if (mNodes.isEmpty())
        {
            mGeometricError = 0;
        }
        else
        {
            if (lodVisitor.hasContentOutLOD)
            {
                auto leafNode = QSharedPointer<OSGTile>::create(
                    mTileFolder,
                    mFileName,
                    mTileName
                );
                leafNode->mBoundingBox = lodVisitor.boundingBox;
                leafNode->mGeometricError = 0;
                leafNode->mSkipOSGLod = true;
                mNodes.append(leafNode);
            }
        }

        return true; // 当前瓦片及其有效子节点已成功处理
    }
}
