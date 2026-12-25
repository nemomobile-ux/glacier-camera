add_executable(tst_softwarehdr
    tst_softwarehdr.cpp
    ${CMAKE_SOURCE_DIR}/src/softwarehdr.cpp)

target_include_directories(tst_softwarehdr PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(tst_softwarehdr Qt6::Gui Qt6::Test)

add_test(NAME software_hdr COMMAND tst_softwarehdr)
