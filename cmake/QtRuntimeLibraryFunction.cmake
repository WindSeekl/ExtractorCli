# Consolidated deployment macros for framework-free build

macro(deploy_osg_runtime target)
    if (WIN32)
        # Copy ALL DLLs from project-local vcpkg bin dir to ensure transitive dependencies
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
                "${VCPKG_BASE}/plugins/osgPlugins-3.6.5"
                $<TARGET_FILE_DIR:${target}>/osgPlugins-3.6.5
            COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
                "${VCPKG_BASE}/bin"
                $<TARGET_FILE_DIR:${target}>
        )
    endif()
endmacro()

macro(copy_gdal_data target)
    add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
                    "${PROJECT_SOURCE_DIR}/share/proj_data"
                    $<TARGET_FILE_DIR:${target}>/proj_data
                COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
                    "${PROJECT_SOURCE_DIR}/share/gdal_data"
                    $<TARGET_FILE_DIR:${target}>/gdal_data
    )
endmacro(copy_gdal_data)
