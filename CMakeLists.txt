cmake_minimum_required(VERSION 3.6.0)

project(glacier-camera
        VERSION 0.2
	DESCRIPTION "The Glacier camera")

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(CMAKE_INCLUDE_CURRENT_DIR ON)

include(FeatureSummary)
include(GNUInstallDirs)

option(BUILD_TESTS "Build tests" OFF)

set(CMAKE_INSTALL_PREFIX /usr)

set(QT_MIN_VERSION "6.0.0")
find_package(Qt6 COMPONENTS Gui Qml Quick Multimedia LinguistTools REQUIRED)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GLACIER glacierapp6 IMPORTED_TARGET)
if(NOT GLACIER_FOUND)
    pkg_check_modules(GLACIER glacierapp REQUIRED IMPORTED_TARGET)
endif()
pkg_check_modules(LIBCAMERA libcamera REQUIRED IMPORTED_TARGET)
pkg_check_modules(EXIV2 exiv2 REQUIRED IMPORTED_TARGET)

add_definitions(-DHAVE_LIBCAMERA)

add_subdirectory(src)

if(BUILD_TESTS)
    find_package(Qt6 COMPONENTS Test REQUIRED)
    enable_testing()
    add_subdirectory(tests)
endif()

# Translations
file(GLOB TS_FILES translations/*.ts)
qt_add_translation(QM_FILES ${TS_FILES})
add_custom_target(translations DEPENDS ${QM_FILES})
add_dependencies(glacier-camera translations)

install(FILES ${QM_FILES}
	DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/glacier-camera/translations)

install(FILES glacier-camera.desktop
	DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications)
install(DIRECTORY images
	DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/glacier-camera)
