set(SRC
    main.cpp
    cameraorientation.cpp
    fileutils.cpp
    libcameracapture.cpp
    softwarehdr.cpp
    exifwriter.cpp)

set(HEADERS
    cameraorientation.h
    fileutils.h
    libcameracapture.h
    softwarehdr.h
    exifwriter.h
    hdrprocessor.h)

qt_add_resources(RESOURCES qml/glacier-camera.qrc)

add_executable(glacier-camera ${SRC} ${HEADERS} ${RESOURCES})

target_compile_definitions(glacier-camera PRIVATE
    QT_NO_KEYWORDS
    GLACIER_CAMERA_PLUGIN_DIR="${CMAKE_INSTALL_FULL_LIBDIR}/glacier-camera/plugins")

target_link_libraries(glacier-camera
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::Multimedia
        PkgConfig::GLACIER
        PkgConfig::LIBCAMERA
        PkgConfig::EXIV2)

install(TARGETS glacier-camera RUNTIME
	DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY qml
	DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/glacier-camera)

option(BUILD_HDRPLUS_PLUGIN "Build HDR+ burst processing plugin" ON)
if(BUILD_HDRPLUS_PLUGIN)
    add_subdirectory(plugins/hdrplus)
endif()
