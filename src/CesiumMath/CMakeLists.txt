file(GLOB MATH_SOURCES
	"${CMAKE_CURRENT_LIST_DIR}/*.cpp"
)

file(GLOB MATH_HEADERS
	"${PROJECT_SOURCE_DIR}/include/CesiumMath/*.h"
)

add_library(CesiumMath 
	STATIC 
	${MATH_SOURCES}
	${MATH_HEADERS}
)

target_compile_features(
	CesiumMath PUBLIC cxx_std_17
)

target_include_directories(
	CesiumMath PUBLIC 
	"${PROJECT_SOURCE_DIR}/include"
)

# Linked OSG for matrix calculations (Qt remains purged)
target_link_libraries(CesiumMath 
	PUBLIC 
    osg::osg
)