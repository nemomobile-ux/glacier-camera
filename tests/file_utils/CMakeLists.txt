add_executable(tst_fileutils
    tst_fileutils.cpp
    ${CMAKE_SOURCE_DIR}/src/fileutils.cpp
    ${CMAKE_SOURCE_DIR}/src/cameraorientation.cpp
    ${CMAKE_SOURCE_DIR}/src/exifwriter.cpp)

target_include_directories(tst_fileutils PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(tst_fileutils Qt6::Gui Qt6::Test PkgConfig::EXIV2)

add_test(NAME file_utils COMMAND tst_fileutils)
