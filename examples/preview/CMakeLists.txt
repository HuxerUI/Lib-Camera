cmake_minimum_required(VERSION 3.20)

# CMake initializes Apple deployment defaults during the first project() call.
# Explicit settings and toolchains retain ownership of their target platform.
if (CMAKE_HOST_APPLE AND (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        AND NOT CMAKE_TOOLCHAIN_FILE AND "$ENV{CMAKE_TOOLCHAIN_FILE}" STREQUAL ""
        AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment target")
endif ()

project(example_camera VERSION 0.1.0 LANGUAGES NONE)

include("${CMAKE_CURRENT_SOURCE_DIR}/HuxerUIProject.cmake")
if (HUXERUI_PROJECT_PLAN_ONLY)
    return()
endif ()

file(GLOB_RECURSE APP_SOURCE_FILES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx"
)
if (NOT HUXERUI_LIBRARY_GRAPH_ONLY)
    if (WIN32)
        list(APPEND APP_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/main.cpp")
    elseif (APPLE AND NOT IOS)
        list(APPEND APP_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/main.cpp")
    elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND APP_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/main.cpp")
    endif ()
endif ()

huxerui_add_app(example_camera
        SOURCES
            ${APP_SOURCE_FILES}
        RESOURCES
            resources
        RESOURCE_NAMESPACE
            app
        ${HUXERUI_APP_RESOURCE_OUTPUT_ARGUMENTS}
        BUNDLE_NAME
            "Camera Preview"
        BUNDLE_IDENTIFIER
            "org.huxerui.lib.camera.preview"
)

huxerui_configure_project_app(example_camera)

huxerui_use_library(example_camera
        TARGET HuxerUI::Camera
        PATH "${CMAKE_CURRENT_SOURCE_DIR}/../.."
)

huxerui_use_library(example_camera
        TARGET HuxerUI::QRCode
        URL "https://github.com/HuxerUI/Lib-QRCode.git"
        COMMIT "533c793e3e4dc0d735bb1083763023afc3755ac7"
)

if (NOT HUXERUI_LIBRARY_GRAPH_ONLY AND TARGET HuxerUI::huxerui_static)
    # The pinned QRCode target adds a second framework dependency after huxerui_add_library selects the static one.
    get_target_property(camera_qrcode_target HuxerUI::QRCode ALIASED_TARGET)
    foreach (camera_qrcode_property IN ITEMS LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
        get_target_property(camera_qrcode_links ${camera_qrcode_target} ${camera_qrcode_property})
        list(REMOVE_ITEM camera_qrcode_links HuxerUI::huxerui)
        set_property(TARGET ${camera_qrcode_target} PROPERTY ${camera_qrcode_property} "${camera_qrcode_links}")
    endforeach ()
endif ()
