add_library(hdrplusplugin MODULE
    hdrplusprocessor.cpp
    hdrplusprocessor.h
    rawpipeline.cpp
    rawpipeline.h
)

target_include_directories(hdrplusplugin PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../..
)

target_link_libraries(hdrplusplugin PRIVATE
    Qt6::Core
    Qt6::Gui
)

install(TARGETS hdrplusplugin
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/glacier-camera/plugins)
