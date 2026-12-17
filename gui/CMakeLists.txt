cmake_minimum_required(VERSION 3.20)

file(GLOB_RECURSE GUI_SOURCES CONFIGURE_DEPENDS "src/*.cpp")

configure_file(${CMAKE_SOURCE_DIR}/README.md README.md COPYONLY)
file(GLOB help_files CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/docs/*.md")
foreach(help_file IN LISTS help_files)
    get_filename_component(help_name "${help_file}" NAME)
    configure_file("${help_file}" "docs/${help_name}" COPYONLY)
endforeach()

add_executable(haicode-gui ${GUI_SOURCES})

target_include_directories(haicode-gui PRIVATE
    ${CMAKE_SOURCE_DIR}/lib/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Find tracker library for find_directory support
find_library(TRACKER_LIB tracker HINTS ${HAIKU_DEVELOP_LIB_DIRS} ${HAIKU_LIB_DIRS})
# B_TRANSLATE resolves through the per-image catalog stub; every image
# using the translation macros must link liblocalestub (see Catalog.h).
find_library(LOCALESTUB_LIB localestub HINTS ${HAIKU_DEVELOP_LIB_DIRS} ${HAIKU_LIB_DIRS})
if(NOT LOCALESTUB_LIB)
    message(FATAL_ERROR "liblocalestub (locale kit translation stub) not found")
endif()

# Compile and attach the app metadata and icons.
# rc/xres are Haiku system tools at /boot/system/bin.
set(HAICODE_COPYRIGHT "Copyright (c) 2026 linuxid10t")
configure_file(HaiCodeVersion.h.in HaiCodeVersion.h @ONLY)
configure_file(version.rdef.in version.rdef @ONLY)
target_include_directories(haicode-gui PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME gui_version COMMAND haicode-gui --version)
set_tests_properties(gui_version PROPERTIES PASS_REGULAR_EXPRESSION "HaiCode ${PROJECT_VERSION}")

add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/haicode.rsrc"
    COMMAND rc -I "${CMAKE_CURRENT_BINARY_DIR}" -I "${CMAKE_CURRENT_SOURCE_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/haicode.rdef"
            -o "${CMAKE_CURRENT_BINARY_DIR}/haicode.rsrc"
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/version.rdef"
            "${CMAKE_CURRENT_SOURCE_DIR}/haicode.rdef"
            "${CMAKE_CURRENT_SOURCE_DIR}/haicode-icon.rdef"
    COMMENT "Compiling haicode.rdef"
    VERBATIM)
add_custom_target(haicode-resources
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/haicode.rsrc")
add_dependencies(haicode-gui haicode-resources)
set_property(TARGET haicode-gui APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_BINARY_DIR}/haicode.rsrc")
add_custom_command(
    TARGET haicode-gui POST_BUILD
    COMMAND xres -o "$<TARGET_FILE:haicode-gui>"
            "${CMAKE_CURRENT_BINARY_DIR}/haicode.rsrc"
    COMMENT "Attaching resources to haicode-gui"
    VERBATIM)

target_link_libraries(haicode-gui PRIVATE
    haicode
    ${BE_LIB}
    ${ROOT_LIB}
    ${LOCALESTUB_LIB}
    $<$<BOOL:${TRACKER_LIB}>:${TRACKER_LIB}>
)

add_executable(test_saved_frame tests/test_saved_frame.cpp)
target_include_directories(test_saved_frame PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_saved_frame PRIVATE ${BE_LIB} ${ROOT_LIB})
add_test(NAME saved_frame COMMAND test_saved_frame)

# Failure presentation: category/reason/detail map to localized text with
# a non-empty summary and action for every code, and the allowlisted detail
# is the only thing rendered — never the raw error text.
add_executable(test_error_presenter tests/test_error_presenter.cpp src/ErrorPresenter.cpp)
target_include_directories(test_error_presenter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_error_presenter PRIVATE haicode ${BE_LIB} ${ROOT_LIB}
    ${LOCALESTUB_LIB})
add_test(NAME error_presenter COMMAND test_error_presenter)

# First-run detection: the registry's usability rules (env credentials,
# keyless local flavors, ChatGPT sign-in) decide whether setup is offered.
add_executable(test_provider_setup tests/test_provider_setup.cpp src/ProviderSetup.cpp)
target_include_directories(test_provider_setup PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_provider_setup PRIVATE haicode ${BE_LIB} ${ROOT_LIB})
add_test(NAME provider_setup COMMAND test_provider_setup)

add_executable(test_snapshot_menu tests/test_snapshot_menu.cpp src/SnapshotMenu.cpp)
target_include_directories(test_snapshot_menu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_snapshot_menu PRIVATE ${BE_LIB} ${ROOT_LIB})
add_test(NAME snapshot_menu COMMAND test_snapshot_menu)

add_executable(test_session_list_item tests/test_session_list_item.cpp src/SessionListItem.cpp)
target_include_directories(test_session_list_item PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_session_list_item PRIVATE ${BE_LIB} ${ROOT_LIB})
add_test(NAME session_list_item COMMAND test_session_list_item)

# Status-strip glyph resolution: state glyphs must degrade to covered BMP
# symbols (never missing-glyph boxes) when no emoji font is installed.
add_executable(test_status_glyphs tests/test_status_glyphs.cpp src/Glyphs.cpp)
target_include_directories(test_status_glyphs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_status_glyphs PRIVATE ${BE_LIB} ${ROOT_LIB})
add_test(NAME status_glyphs COMMAND test_status_glyphs)

# ChatView markdown rendering: streamed / batched / re-laid-out transcripts
# must show byte-for-byte (text and per-byte font/color) the same view.
add_executable(test_chat_view tests/test_chat_view.cpp src/ChatView.cpp
               src/MarkdownView.cpp)
target_include_directories(test_chat_view PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_chat_view PRIVATE haicode ${BE_LIB} ${ROOT_LIB})
add_test(NAME chat_view COMMAND test_chat_view)
