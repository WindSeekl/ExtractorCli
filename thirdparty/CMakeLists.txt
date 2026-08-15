set(TINYGLTF_BUILD_LOADER_EXAMPLE OFF CACHE BOOL "Do not build third-party examples" FORCE)
set(TINYGLTF_INSTALL OFF CACHE BOOL "Do not install bundled tinygltf" FORCE)
set(TINYGLTF_HEADER_ONLY OFF CACHE BOOL "Build bundled tinygltf library" FORCE)
add_subdirectory(tinygltf)
