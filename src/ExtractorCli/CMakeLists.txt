add_executable(ExtractorCli main.cpp)

add_executable(FullProxyRunner FullProxyRunner.cpp main.cpp)
target_compile_definitions(FullProxyRunner PRIVATE EXTRACTOR_PROTOCOL_LIBRARY)

add_executable(RawOsgbViewer RawOsgbViewer.cpp)

target_link_libraries(ExtractorCli 
    PRIVATE 
    OSGConvert 
)

target_link_libraries(FullProxyRunner
    PRIVATE
    OSGConvert
)

target_link_libraries(RawOsgbViewer
    PRIVATE
    OSGConvert
    osg::osgGA
    osg::osgViewer
)

# Deployment and data copy macros defined in root/tests
# link_qt_library is removed as it's no longer needed
deploy_osg_runtime(ExtractorCli)
deploy_osg_runtime(FullProxyRunner)
deploy_osg_runtime(RawOsgbViewer)
copy_gdal_data(ExtractorCli)
copy_gdal_data(FullProxyRunner)
copy_gdal_data(RawOsgbViewer)

# Copy test data or just ensure binary is available
set_target_properties(ExtractorCli PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set_target_properties(FullProxyRunner PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set_target_properties(RawOsgbViewer PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
