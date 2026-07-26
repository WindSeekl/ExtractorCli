#include <OSGConvert/OSGExtractorBridge.h>

#include "TestTemplate.h"

#include <QtTest/QtTest>

namespace scially {
    class TestOSGExtractorBridge : public QObject {
        Q_OBJECT
    private slots:
        void testExtractFromFile() {
            OSGExtractorOptions options;
            OSGExtractResult result;
            QString errorMessage;

            const bool ok = ExtractOSGB(
                "data/Production_5/Data/Tile_+000_+012/Tile_+000_+012.osgb",
                options,
                result,
                &errorMessage);

            QVERIFY2(ok, qPrintable(errorMessage));
            QVERIFY(!result.meshes.isEmpty());
            QVERIFY(result.boundingBox.valid());
        }

        void testJsonExport() {
            OSGExtractorOptions options;
            OSGExtractResult result;
            QString errorMessage;

            const bool ok = ExtractOSGB(
                "data/Production_5/Data/Tile_+000_+012/Tile_+000_+012.osgb",
                options,
                result,
                &errorMessage);

            QVERIFY2(ok, qPrintable(errorMessage));

            const auto json = result.toJson(false);
            QVERIFY(json.contains("source"));
            QVERIFY(json.contains("meshes"));
            QVERIFY(json["meshes"].toArray().size() > 0);
        }
    };
}

TESTTEMPLAGE_MAIN(scially::TestOSGExtractorBridge)
#include "TestOSGExtractorBridge.moc"
