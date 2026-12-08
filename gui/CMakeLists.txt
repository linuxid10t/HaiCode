cmake_minimum_required(VERSION 3.20)

file(GLOB_RECURSE GUI_SOURCES CONFIGURE_DEPENDS "src/*.cpp")

add_executable(haicode-gui ${GUI_SOURCES})

target_include_directories(haicode-gui PRIVATE
    ${CMAKE_SOURCE_DIR}/lib/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Find tracker library for find_directory support
find_library(TRACKER_LIB tracker HINTS ${HAIKU_DEVELOP_LIB_DIRS} ${HAIKU_LIB_DIRS})

# Compile and attach the app metadata and icons.
# rc/xres are Haiku system tools at /boot/system/bin.
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/haicode.rsrc"
    COMMAND rc -I "${CMAKE_CURRENT_SOURCE_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/haicode.rdef"
            -o "${CMAKE_CURRENT_BINARY_DIR}/haicode.rsrc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/haicode.rdef"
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
    $<$<BOOL:${TRACKER_LIB}>:${TRACKER_LIB}>
)

add_executable(test_snapshot_menu tests/test_snapshot_menu.cpp src/SnapshotMenu.cpp)
target_include_directories(test_snapshot_menu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_snapshot_menu PRIVATE ${BE_LIB} ${ROOT_LIB})
add_test(NAME snapshot_menu COMMAND test_snapshot_menu)

add_executable(test_plan_cleanup tests/test_plan_cleanup.cpp src/PlanCleanup.cpp)
target_include_directories(test_plan_cleanup PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME plan_cleanup COMMAND test_plan_cleanup)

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
