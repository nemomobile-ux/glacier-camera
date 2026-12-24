add_executable(tst_hdrplusplugin tst_hdrplusplugin.cpp)

target_include_directories(tst_hdrplusplugin PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(tst_hdrplusplugin PRIVATE HDRPLUS_PLUGIN="$<TARGET_FILE:hdrplusplugin>")
target_link_libraries(tst_hdrplusplugin Qt6::Gui Qt6::Test)
add_dependencies(tst_hdrplusplugin hdrplusplugin)

add_test(NAME hdrplus_plugin COMMAND tst_hdrplusplugin)
