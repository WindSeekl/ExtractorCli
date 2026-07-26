add_executable(ExtractorCli main.cpp)

target_link_libraries(ExtractorCli 
    PRIVATE 
    OSGConvert 
)

# Deployment and data copy macros defined in root/tests
# link_qt_library is removed as it's no longer needed
deploy_osg_runtime(ExtractorCli)
copy_gdal_data(ExtractorCli)

# Copy test data or just ensure binary is available
set_target_properties(ExtractorCli PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
