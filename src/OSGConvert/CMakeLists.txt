set(OSGConvert_Sources
	"OSGExtractorBridge.cpp"
	"OSGParseVisitor.cpp"
)

set(OSGConvert_Headers
	"${PROJECT_SOURCE_DIR}/include/OSGConvert/OSGExtractorBridge.h"
	"${PROJECT_SOURCE_DIR}/include/OSGConvert/OSGParseVisitor.h"
)

add_library(OSGConvert 
	STATIC 
	${OSGConvert_Sources}
	${OSGConvert_Headers}
)

target_compile_features(
	OSGConvert PUBLIC cxx_std_17
)

target_include_directories(
	OSGConvert PUBLIC 
	"${PROJECT_SOURCE_DIR}/include/OSGConvert"
)

target_link_libraries(OSGConvert 
	PUBLIC 
	CesiumMath
	CesiumGLTF
	osg::osg 
    osg::osgDB 
    osg::osgUtil
    OpenThreads::OpenThreads
    nlohmann_json::nlohmann_json
)
