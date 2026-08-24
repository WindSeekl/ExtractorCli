#ifndef OSG_EXTRACTOR_BRIDGE_H
#define OSG_EXTRACTOR_BRIDGE_H

#include <string>
#include <vector>
#include <CesiumGLTF/CesiumMesh.h>

namespace scially {

// Registers the native OSG binary reader used by both extraction and the raw
// OSGB inspection viewer. Keeping this in one place prevents the viewer from
// accidentally using a different plugin/extension mapping than the converter.
void RegisterOsgbReader();

struct OSGExtractorOptions {
    bool includeTextureData = true;
};

struct OSGExtractResult {
    std::vector<CesiumMesh> meshes;
    
    // Using std::string for the final JSON to avoid Qt dependency
    std::string toJsonString(bool includeTextureData = true, bool indented = true);
};

struct OSGExtractMetadata {
    osg::BoundingBoxd boundingBox;
    std::size_t triangleCount = 0;
    double geometricError = 0.0;
};

// Returns true on success, false on failure
bool ExtractOSGB(
    const std::string& osgbPath,
    const OSGExtractorOptions& options,
    OSGExtractResult& result,
    std::string* errorMessage = nullptr
);

bool ExtractOSGBs(
    const std::vector<std::string>& osgbPaths,
    double simplifyRatio,
    const OSGExtractorOptions& options,
    OSGExtractResult& result,
    std::string* errorMessage = nullptr
);

bool ExtractOSGBsAsFullAndProxy(
    const std::vector<std::string>& osgbPaths,
    double proxySimplifyRatio,
    std::size_t proxyTargetTriangles,
    const OSGExtractorOptions& options,
    OSGExtractResult& full,
    OSGExtractResult& proxy,
    std::string* errorMessage = nullptr
);

bool WriteExtractBinary(const OSGExtractResult& result, const std::string& outputPath,
                        OSGExtractMetadata* metadata, std::string* errorMessage = nullptr);

// Full leaves are written directly by the native converter. This preserves the
// original texture encoding and avoids a second mesh/UV repack in Java.
bool WriteExtractB3dm(const OSGExtractResult& result, const std::string& outputPath,
                      OSGExtractMetadata* metadata, std::string* errorMessage = nullptr);

bool ReadExtractBinary(const std::string& inputPath, OSGExtractResult& result,
                       OSGExtractMetadata* metadata, std::string* errorMessage = nullptr);

// Reads only the self-contained B3DM layout emitted by WriteExtractB3dm.  It
// allows post-processing existing group outputs into a middle LOD without
// decoding their source OSGB files again.
bool ReadExtractB3dm(const std::string& inputPath, OSGExtractResult& result,
                     OSGExtractMetadata* metadata, std::string* errorMessage = nullptr);

// Merges only previously written Proxy binaries. targetTriangles is the desired
// budget when non-zero; preserving a connected patch from every source material
// may exceed it. This never causes a source OSGB read.
bool MergeExtractBinaries(const std::vector<std::string>& inputPaths, const std::string& outputPath,
                          std::size_t targetTriangles, double textureScale,
                          OSGExtractMetadata* metadata, std::string* errorMessage = nullptr);

bool MergeExtractB3dms(const std::vector<std::string>& inputPaths, const std::string& outputPath,
                       std::size_t targetTriangles, double textureScale,
                       OSGExtractMetadata* metadata, std::string* errorMessage = nullptr);

} // namespace scially

#endif // OSG_EXTRACTOR_BRIDGE_H
