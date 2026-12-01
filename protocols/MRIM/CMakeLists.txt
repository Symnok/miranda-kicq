file(GLOB SOURCES "src/*.h" "src/*.cpp" "res/*.rc")
set(TARGET mrim)
include(${CMAKE_SOURCE_DIR}/cmake/plugin.cmake)
target_link_libraries(${TARGET} ws2_32.lib)

add_subdirectory(proto_mrim)
