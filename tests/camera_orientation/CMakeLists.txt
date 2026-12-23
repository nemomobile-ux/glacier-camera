add_executable(tst_cameraorientation
    tst_cameraorientation.cpp
    ${CMAKE_SOURCE_DIR}/src/cameraorientation.cpp
    ${CMAKE_SOURCE_DIR}/src/cameraorientation.h)

target_include_directories(tst_cameraorientation PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(tst_cameraorientation PRIVATE QT_NO_KEYWORDS)
target_link_libraries(tst_cameraorientation Qt6::Core Qt6::Test)

add_test(NAME camera_orientation COMMAND tst_cameraorientation)
