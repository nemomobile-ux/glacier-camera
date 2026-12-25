add_executable(tst_libcameracapture
    tst_libcameracapture.cpp
    ${CMAKE_SOURCE_DIR}/src/libcameracapture.cpp
    ${CMAKE_SOURCE_DIR}/src/cameraorientation.cpp
    ${CMAKE_SOURCE_DIR}/src/softwarehdr.cpp
    ${CMAKE_SOURCE_DIR}/src/exifwriter.cpp)

target_include_directories(tst_libcameracapture PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(tst_libcameracapture PRIVATE QT_NO_KEYWORDS)
target_link_libraries(tst_libcameracapture Qt6::Multimedia Qt6::Test PkgConfig::LIBCAMERA PkgConfig::EXIV2)
add_dependencies(tst_libcameracapture hdrplusplugin)

# No pipeline handler matches "none": the same empty camera list on every machine
add_test(NAME libcamera_capture COMMAND tst_libcameracapture)
set_tests_properties(libcamera_capture PROPERTIES ENVIRONMENT
    "LIBCAMERA_PIPELINES_MATCH_LIST=none;GLACIER_CAMERA_PLUGIN_DIR=$<TARGET_FILE_DIR:hdrplusplugin>")
