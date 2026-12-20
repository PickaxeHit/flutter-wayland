cmake_minimum_required(VERSION 3.16)
project(flutter-wayland LANGUAGES C)

option(FLUTTER_WAYLAND_BUILD_HOST "Build the Wayland Flutter host library" ON)
option(FLUTTER_WAYLAND_BUILD_LAUNCHER "Build the standalone flutter-wayland launcher" ON)
option(FLUTTER_WAYLAND_BUILD_TESTS "Build unit tests" ON)

set(FLUTTER_EMBEDDER_INCLUDE_DIR "" CACHE PATH "Directory containing embedder.h or flutter_embedder.h")
set(FLUTTER_ENGINE_LIBRARY "" CACHE FILEPATH "Path to libflutter_engine.so")

if(NOT FLUTTER_EMBEDDER_INCLUDE_DIR)
    message(FATAL_ERROR
        "FLUTTER_EMBEDDER_INCLUDE_DIR must be set to the directory containing embedder.h or flutter_embedder.h.")
endif()
if(NOT IS_DIRECTORY "${FLUTTER_EMBEDDER_INCLUDE_DIR}")
    message(FATAL_ERROR "FLUTTER_EMBEDDER_INCLUDE_DIR does not exist: ${FLUTTER_EMBEDDER_INCLUDE_DIR}")
endif()

set(FW_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${FW_GENERATED_DIR}")

if(EXISTS "${FLUTTER_EMBEDDER_INCLUDE_DIR}/embedder.h")
    file(REMOVE "${FW_GENERATED_DIR}/embedder.h")
elseif(EXISTS "${FLUTTER_EMBEDDER_INCLUDE_DIR}/flutter_embedder.h")
    file(WRITE "${FW_GENERATED_DIR}/embedder.h" "#include \"flutter_embedder.h\"\n")
else()
    message(FATAL_ERROR
        "Neither embedder.h nor flutter_embedder.h found in ${FLUTTER_EMBEDDER_INCLUDE_DIR}")
endif()

find_package(PkgConfig REQUIRED)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)

pkg_check_modules(FW_INPUT_DEPS REQUIRED IMPORTED_TARGET
    wayland-client
    glib-2.0
)

function(fw_generate_protocol NAME XML_PATH OUT_SRC OUT_HDR)
    set(HDR "${FW_GENERATED_DIR}/${NAME}.h")
    set(SRC "${FW_GENERATED_DIR}/${NAME}.c")
    add_custom_command(
        OUTPUT "${HDR}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${XML_PATH}" "${HDR}"
        DEPENDS "${XML_PATH}"
        COMMENT "Generating Wayland client header ${NAME}.h"
        VERBATIM
    )
    add_custom_command(
        OUTPUT "${SRC}"
        COMMAND "${WAYLAND_SCANNER}" private-code "${XML_PATH}" "${SRC}"
        DEPENDS "${XML_PATH}"
        COMMENT "Generating Wayland protocol code ${NAME}.c"
        VERBATIM
    )
    set(${OUT_SRC} "${SRC}" PARENT_SCOPE)
    set(${OUT_HDR} "${HDR}" PARENT_SCOPE)
endfunction()

set(TABLET_XML "${WAYLAND_PROTOCOLS_DIR}/stable/tablet/tablet-v2.xml")
if(NOT EXISTS "${TABLET_XML}")
    set(TABLET_XML "${WAYLAND_PROTOCOLS_DIR}/unstable/tablet/tablet-unstable-v2.xml")
endif()
fw_generate_protocol(tablet-v2 "${TABLET_XML}" TABLET_SRC TABLET_HDR)

# Reusable input bridge & frame clock library
add_library(flutter_wayland_input STATIC
    src/input.c
    src/clock.c
    "${TABLET_SRC}"
    "${TABLET_HDR}"
)
add_library(flutter_wayland::input ALIAS flutter_wayland_input)

set_target_properties(flutter_wayland_input PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_STANDARD 11
)
target_include_directories(flutter_wayland_input
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${FLUTTER_EMBEDDER_INCLUDE_DIR}"
        "${FW_GENERATED_DIR}"
)
target_link_libraries(flutter_wayland_input
    PUBLIC
        PkgConfig::FW_INPUT_DEPS
)
target_compile_options(flutter_wayland_input PRIVATE -Wall -Wextra)

# Full native Wayland host library
if(FLUTTER_WAYLAND_BUILD_HOST)
    if(NOT FLUTTER_ENGINE_LIBRARY)
        message(FATAL_ERROR
            "FLUTTER_ENGINE_LIBRARY must be set to /path/to/libflutter_engine.so when FLUTTER_WAYLAND_BUILD_HOST=ON.")
    endif()
    if(NOT EXISTS "${FLUTTER_ENGINE_LIBRARY}")
        message(FATAL_ERROR "FLUTTER_ENGINE_LIBRARY does not exist: ${FLUTTER_ENGINE_LIBRARY}")
    endif()

    pkg_check_modules(FW_HOST_DEPS REQUIRED IMPORTED_TARGET
        egl
        glesv2
        wayland-egl
        wayland-client
        wayland-cursor
        glib-2.0
        xkbcommon
        json-c
        vulkan
        libpng
    )

    set(FW_HOST_PROTO_SRCS "")
    set(FW_HOST_PROTO_HDRS "")
    foreach(SPEC IN ITEMS
        "xdg-shell|${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml"
        "xdg-decoration|${WAYLAND_PROTOCOLS_DIR}/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml"
        "presentation-time|${WAYLAND_PROTOCOLS_DIR}/stable/presentation-time/presentation-time.xml"
        "viewporter|${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml"
        "fractional-scale-v1|${WAYLAND_PROTOCOLS_DIR}/staging/fractional-scale/fractional-scale-v1.xml"
        "wlr-layer-shell|${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-layer-shell.xml"
        "virtual-keyboard-unstable-v1|${CMAKE_CURRENT_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml"
        "text-input-v3|${WAYLAND_PROTOCOLS_DIR}/unstable/text-input/text-input-unstable-v3.xml"
        "cursor-shape-v1|${WAYLAND_PROTOCOLS_DIR}/staging/cursor-shape/cursor-shape-v1.xml"
        "ext-background-effect-v1|${WAYLAND_PROTOCOLS_DIR}/staging/ext-background-effect/ext-background-effect-v1.xml"
        "ext-data-control-v1|${WAYLAND_PROTOCOLS_DIR}/staging/ext-data-control/ext-data-control-v1.xml"
        "ext-image-capture-source-v1|${WAYLAND_PROTOCOLS_DIR}/staging/ext-image-capture-source/ext-image-capture-source-v1.xml"
        "ext-image-copy-capture-v1|${WAYLAND_PROTOCOLS_DIR}/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml"
        "ext-foreign-toplevel-list-v1|${WAYLAND_PROTOCOLS_DIR}/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml"
    )
        string(REPLACE "|" ";" PARTS "${SPEC}")
        list(GET PARTS 0 PNAME)
        list(GET PARTS 1 PXML)
        fw_generate_protocol("${PNAME}" "${PXML}" PSRC PHDR)
        list(APPEND FW_HOST_PROTO_SRCS "${PSRC}")
        list(APPEND FW_HOST_PROTO_HDRS "${PHDR}")
    endforeach()

    add_library(flutter_wayland_host STATIC
        src/host.c
        src/backdrop.c
        src/blur.c
        src/window_channel.c
        src/platform.c
        src/text.c
        src/clipboard.c
        src/data_control.c
        src/screencopy.c
        src/cursor.c
        src/vkb.c
        src/egl.c
        src/vulkan.c
        ${FW_HOST_PROTO_SRCS}
        ${FW_HOST_PROTO_HDRS}
    )
    add_library(flutter_wayland::host ALIAS flutter_wayland_host)

    set_target_properties(flutter_wayland_host PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        C_STANDARD 11
    )
    target_include_directories(flutter_wayland_host
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${FLUTTER_EMBEDDER_INCLUDE_DIR}"
            "${FW_GENERATED_DIR}"
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(flutter_wayland_host
        PUBLIC
            flutter_wayland::input
            "${FLUTTER_ENGINE_LIBRARY}"
            PkgConfig::FW_HOST_DEPS
            m
    )
    target_compile_options(flutter_wayland_host PRIVATE -Wall -Wextra)

    include(CheckStructHasMember)
    set(CMAKE_REQUIRED_INCLUDES "${FLUTTER_EMBEDDER_INCLUDE_DIR}" "${FW_GENERATED_DIR}")
    check_struct_has_member("FlutterVulkanBackingStore" presentation_layout "embedder.h"
                            FW_HAS_VK_PRESENTATION_LAYOUT LANGUAGE C)
    if(FW_HAS_VK_PRESENTATION_LAYOUT)
        target_compile_definitions(flutter_wayland_host PRIVATE FW_HAS_VK_PRESENTATION_LAYOUT=1)
    endif()

    if(FLUTTER_WAYLAND_BUILD_LAUNCHER)
        get_filename_component(FW_ENGINE_DIR "${FLUTTER_ENGINE_LIBRARY}" DIRECTORY)
        add_executable(flutter-wayland src/main.c)
        set_target_properties(flutter-wayland PROPERTIES
            C_STANDARD 11
            BUILD_RPATH "${FW_ENGINE_DIR}"
        )
        target_link_libraries(flutter-wayland PRIVATE flutter_wayland::host)
        target_compile_options(flutter-wayland PRIVATE -Wall -Wextra)
    endif()
endif()

# Unit tests
if(FLUTTER_WAYLAND_BUILD_TESTS)
    enable_testing()

    add_executable(clock-test tests/clock_test.c)
    set_target_properties(clock-test PROPERTIES C_STANDARD 11)
    target_link_libraries(clock-test PRIVATE flutter_wayland::input)
    target_compile_options(clock-test PRIVATE -Wall -Wextra)
    add_test(NAME clock-test COMMAND clock-test)

    add_executable(input-test tests/input_test.c "${TABLET_SRC}" "${TABLET_HDR}")
    set_target_properties(input-test PROPERTIES C_STANDARD 11)
    target_include_directories(input-test PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${FLUTTER_EMBEDDER_INCLUDE_DIR}"
        "${FW_GENERATED_DIR}"
    )
    target_link_libraries(input-test PRIVATE PkgConfig::FW_INPUT_DEPS)
    target_compile_options(input-test PRIVATE -Wall -Wextra)
    add_test(NAME input-test COMMAND input-test)
endif()
