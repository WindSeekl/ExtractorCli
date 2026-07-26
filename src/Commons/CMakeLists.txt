set(Commons_Sources
	"OSGSimplify.cpp"
)

file(GLOB Commons_Headers
	"${PROJECT_SOURCE_DIR}/include/Commons/*.h"
)

add_library(Commons
	STATIC 
    ${Commons_Sources}
    ${Commons_Headers}
)

target_compile_features(
    Commons PUBLIC cxx_std_17
)

target_include_directories(
    Commons PUBLIC
	"${PROJECT_SOURCE_DIR}/include"
)

target_link_libraries(Commons
	PUBLIC
	osg::osg
    osg::osgUtil
    GDAL::GDAL
)
