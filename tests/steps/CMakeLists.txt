# Scripted UI test: libglacierapp runs glacier-camera.steps in the app and saves the screenshots in build/screenshots.
# No camera: no libcamera pipeline handler matches "none". The app gets a new home and its own session bus.
pkg_check_modules(GLACIERAPP_STEPS REQUIRED glacierapp>=1.2.13)

set(HOME ${CMAKE_CURRENT_BINARY_DIR}/home)
set(HOME_ENVIRONMENT HOME=${HOME} XDG_DATA_HOME=${HOME}/.local/share XDG_CONFIG_HOME=${HOME}/.config
    XDG_CACHE_HOME=${HOME}/.cache)

add_test(NAME ui_steps_home COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/prepare-home.sh ${HOME})
set_tests_properties(ui_steps_home PROPERTIES
    FIXTURES_SETUP ui_steps_home
    ENVIRONMENT "${HOME_ENVIRONMENT}")

add_test(NAME ui_steps COMMAND dbus-run-session --config-file=${CMAKE_CURRENT_SOURCE_DIR}/session-bus.conf --
    $<TARGET_FILE:glacier-camera>)
set_tests_properties(ui_steps PROPERTIES
    FIXTURES_REQUIRED ui_steps_home
    TIMEOUT 300
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_FORCE_STDERR_LOGGING=1;LIBCAMERA_PIPELINES_MATCH_LIST=none;\
GLACIER_TEST_STEPS=${CMAKE_CURRENT_SOURCE_DIR}/glacier-camera.steps;\
GLACIER_TEST_DIR=${CMAKE_BINARY_DIR}/screenshots;${HOME_ENVIRONMENT}")
