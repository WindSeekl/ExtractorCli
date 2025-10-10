#include <OSGConvert/OSGNode.h>

#include <CesiumReadWrite/BaseTileReadWriter.h>
#include <OSGConvert/B3DMTile.h>
#include <OSGConvert/OSGParseVisitor.h>

#include <osgDB/ReadFile>
#include <QDebug>

namespace scially
{
    bool OSGIndexNode::parentIndex(uint32_t z, int32_t& x, int32_t& y) const
    {
        if (z >= mZIndex)
        {
            qWarning() << "try to new level zoom";
            return false;
        }

        x = mXIndex >> (mZIndex - z);
        y = mYIndex >> (mZIndex - z);

        return true;
    }

    RootTile OSGIndexNode::toRootTile(bool withChilden, QString basePath) const
    {
        RootTile root;
        root.geometricError = geometricError() * 16;
        root.refine = "REPLACE";
        root.boundingVolume.box = osgBoundingToCesiumBoundBox(boundingBox());

        // child node to 3dtiles content
        if (withChilden)
        {
            for (size_t i = 0; i < size(); i++)
            {
                RootTile r;
                auto dyn = node<OSGIndexNode>(i);
                if (dyn->fileName() != mFileName)
                {
                    r = dyn->toRootTile(false, "../");
                }
                else
                {
                    r = dyn->toRootTile(true);
                }
                root.children.append(r);
            }
        }

        root.content.emplace();
        if (withChilden)
        {
            root.content.value().uri = tileName() + ".b3dm";
        }
        else
        {
            root.content.value().uri = basePath + fileName() + "/" + tileName() + ".json";
        }

        return root;
    }

    bool OSGIndexNode::saveJson(const TileStorage& storage, const osg::Matrixd& transform) const
    {
        RootTile r = toRootTile(true);
        BaseTile b;
        b.root = r;
        b.geometricError = r.geometricError;

        BaseTileReadWriter brw;

        QString outTilesetName = relativeNodePath(".json");
        if (!storage.saveJson(outTilesetName, brw.writeToJson(b)))
        {
            qCritical() << "save json" << outTilesetName << "failed";
            return false;
        }

        // for debug
        r.transform = osgMatrixToCesiumTransform(transform);
        b.root = r;
        b.geometricError = osgBoundingSize(boundingBox());
        outTilesetName = fileName() + "/tileset.json";
        if (!storage.saveJson(outTilesetName, brw.writeToJson(b)))
        {
            qCritical() << "save json " << outTilesetName << "failed";
            return false;
        }
        return true;
    }

    QSharedPointer<OSGIndexNode> OSGIndexNode::toB3DM(
        const SpatialTransform& transform, // 空间变换对象，用于坐标转换
        const TileStorage& storage) // 瓦片存储对象，用于保存文件
    {
        // 如果当前节点已经是 B3DMTile 类型，直接返回它自己，避免重复转换。
        if (isSameKindAs<B3DMTile>())
            return sharedFromThis();

        // 根据包围盒尺寸和简化像素（SPLIT_PIXEL）计算几何误差。
        double geometricError = osgBoundingSize(mBoundingBox) / SPLIT_PIXEL;

        // 从当前节点或其子节点中收集几何误差小于等于计算值的节点，用于简化。
        auto osgIndexNodes = collectChildrenMatchGeometricError<OSGIndexNode>(geometricError);

        // 如果没有找到符合条件的子节点，则返回空指针，表示无法转换。
        if (osgIndexNodes.isEmpty())
            return nullptr;

        // 获取瓦片包围盒的中心点，并应用空间变换。
        osg::Vec3d tileCenter = transform.transform(mBoundingBox.center());
        // 创建一个 CesiumMesh 列表，用于存储转换后的模型网格。
        QList<CesiumMesh> tileMeshes;

        // 初始化最大几何误差。
        double maxGeometricError = 0;

        // 遍历所有符合条件的 OSG 节点。
        for (const auto& node : osgIndexNodes)
        {
            // 从文件路径读取 OSG 节点，这是读取 .osgb 文件的关键行。
            // 这也是之前“文件未找到”和“插件未找到”错误的根源。
            auto osgNode = osgDB::readRefNodeFile(node->absoluteNodePath(".osgb").toStdString());

            // 如果文件读取失败，跳过当前节点。
            if (osgNode == nullptr)
                continue;

            // 调用 OSGBtoCesiumMesh 方法，将 OSG 节点转换为 Cesium Mesh 网格。
            auto meshes = OSGBtoCesiumMesh(
                *osgNode,
                tileCenter,
                transform);

            // 将转换后的网格添加到列表中。
            tileMeshes.append(meshes);
            // 更新最大几何误差，以父节点的最大误差为基准。
            maxGeometricError = std::max(maxGeometricError, node->geometricError());
        }

        // 如果转换后没有得到任何网格，则返回空指针。
        if (tileMeshes.isEmpty())
        {
            return nullptr;
        }

        // 创建一个新的 B3DMTile 节点，用于存储转换结果。
        auto b3dmNode = QSharedPointer<B3DMTile>::create();
        // 设置新瓦片的属性，如名称、索引、几何误差等。
        b3dmNode->tileName() = tileName();
        b3dmNode->fileName() = fileName();
        b3dmNode->xIndex() = xIndex();
        b3dmNode->yIndex() = yIndex();
        b3dmNode->zIndex() = zIndex();
        b3dmNode->geometricError() = maxGeometricError;
        b3dmNode->tileFolder() = tileFolder();
        QString outFileName = b3dmNode->relativeNodePath(".b3dm");

        // 将 Cesium Mesh 网格转换为 GLTF 二进制格式。
        QByteArray b3dmBuffer = CesiumMesh::toGltfBinaryWithNoPack(tileMeshes, tileCenter);
        // 如果转换失败，打印错误并返回空指针。
        if (b3dmBuffer.isEmpty())
        {
            qCritical("fialed convert meshes to b3dm buffer");
            return nullptr;
        }

        // 将生成的二进制数据保存为 .b3dm 文件。
        if (!storage.saveFile(outFileName, b3dmBuffer))
        {
            return nullptr;
        }

        // 遍历转换后的网格，扩展 B3DMTile 节点的包围盒。
        for (const auto& mesh : tileMeshes)
        {
            b3dmNode->boundingBox().expandBy(mesh.boundingBox());
        }

        // 将包围盒从局部坐标系转换到世界坐标系。
        // 注意: 这是将包围盒中心点偏移回其原始位置。
        b3dmNode->boundingBox().xMin() += tileCenter.x();
        b3dmNode->boundingBox().yMin() += tileCenter.y();
        b3dmNode->boundingBox().zMin() += tileCenter.z();
        b3dmNode->boundingBox().xMax() += tileCenter.x();
        b3dmNode->boundingBox().yMax() += tileCenter.y();
        b3dmNode->boundingBox().zMax() += tileCenter.z();

        // 收集所有子节点，用于递归处理。
        auto children = firstSplitedChild<OSGIndexNode>();
        if (children.isEmpty())
        {
            children = nodes<OSGIndexNode>();
        }

        // 递归调用 toB3DM 方法来处理所有子节点。
        for (const auto& cn : children)
        {
            auto n = cn->toB3DM(transform, storage);
            // 如果子节点成功转换，则添加到当前 B3DMTile 的子节点列表中。
            if (n)
            {
                b3dmNode->append(n);
            }
        }
        // 返回转换成功的 B3DMTile 节点。
        return b3dmNode;
    }
}
