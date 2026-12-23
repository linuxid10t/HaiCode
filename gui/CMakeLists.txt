cmake_minimum_required(VERSION 3.20)

file(GLOB_RECURSE GUI_SOURCES CONFIGURE_DEPENDS "src/*.cpp")

configure_file(${CMAKE_SOURCE_DIR}/README.md README.md COPYONLY)
file(GLOB help_files CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/docs/*.md")
foreach(help_file IN LISTS help_files)
    get_filename_component(help_name "${help_file}" NAME)
    configure_file("${help_file}" "docs/${help_name}" COPYONLY)
endforeach()

list(FILTER GUI_SOURCES EXCLUDE REGEX "/main\\.cpp$")
add_library(haicode-gui-core OBJECT ${GUI_SOURCES})
add_executable(haicode-gui src/main.cpp)
target_link_libraries(haicode-gui PRIVATE haicode-gui-core)

target_include_directories(haicode-gui-core PUBLIC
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
target_include_directories(haicode-gui-core PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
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

target_link_libraries(haicode-gui-core PUBLIC
    haicode
    ${BE_LIB}
    ${ROOT_LIB}
    ${LOCALESTUB_LIB}
    $<$<BOOL:${TRACKER_LIB}>:${TRACKER_LIB}>
)

add_executable(test_session_routing tests/test_session_routing.cpp)
target_link_libraries(test_session_routing PRIVATE haicode-gui-core)
add_test(NAME session_routing COMMAND test_session_routing)
set_tests_properties(session_routing PROPERTIES TIMEOUT 30)

add_executable(test_compaction_status tests/test_compaction_status.cpp)
target_link_libraries(test_compaction_status PRIVATE haicode-gui-core)
add_test(NAME compaction_status COMMAND test_compaction_status)
set_tests_properties(compaction_status PROPERTIES TIMEOUT 30)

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

add_executable(test_session_picker tests/test_session_picker.cpp)
target_link_libraries(test_session_picker PRIVATE haicode-gui-core)
add_test(NAME session_picker COMMAND test_session_picker)

add_executable(test_snapshot_menu tests/test_snapshot_menu.cpp src/SnapshotMenu.cpp)
target_include_directories(test_snapshot_menu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_snapshot_menu PRIVATE ${BE_LIB} ${ROOT_LIB})
add_test(NAME snapshot_menu COMMAND test_snapshot_menu)

# Effort menu choices and effective labels follow the provider's mapper.
add_executable(test_effort_menu tests/test_effort_menu.cpp src/EffortMenu.cpp)
target_include_directories(test_effort_menu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_effort_menu PRIVATE haicode)
add_test(NAME effort_menu COMMAND test_effort_menu)

# Robo-Buddy reviewer controls in Settings: saved state round-trips and the
# enable checkbox gates the provider/model pickers.
add_executable(test_settings_robo_buddy tests/test_settings_robo_buddy.cpp)
target_include_directories(test_settings_robo_buddy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_settings_robo_buddy PRIVATE haicode-gui-core)
add_test(NAME settings_robo_buddy COMMAND test_settings_robo_buddy)

# Model discovery: a slow probe never blocks the window looper, stale
# replies are dropped by generation, and the requested effort outlives a
# menu rebuild.
add_executable(test_model_discovery tests/test_model_discovery.cpp)
target_include_directories(test_model_discovery PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_model_discovery PRIVATE haicode-gui-core)
add_test(NAME model_discovery COMMAND test_model_discovery)
set_tests_properties(model_discovery PROPERTIES TIMEOUT 60)

add_executable(test_session_list_item tests/test_session_list_item.cpp src/SessionListItem.cpp)
target_include_directories(test_session_list_item PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_session_list_item PRIVATE ${BE_LIB} ${ROOT_LIB})
add_test(NAME session_list_item COMMAND test_session_list_item)
# Its fixed timestamp expectation is in UTC, not the machine's local zone.
set_tests_properties(session_list_item PROPERTIES ENVIRONMENT "TZ=UTC0")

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

# Streaming performance: 500+ entry load, then five reply shapes at n and
# 2n. Pass/fail uses only deterministic work-counter doubling ratios for the
# shapes that must be linear (frozen lines); timings are printed for the
# record (--record prints a table).
add_executable(chat_view_bench tests/chat_view_bench.cpp src/ChatView.cpp
               src/MarkdownView.cpp)
target_include_directories(chat_view_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(chat_view_bench PRIVATE haicode ${BE_LIB} ${ROOT_LIB})
add_test(NAME chat_view_bench COMMAND chat_view_bench)

# --- Localization catalogs -------------------------------------------------
# Source keys are collected from the preprocessed sources (collectcatkeys
# scans B_CATKEY markers) into the checked-in gui/locales/haicode.catkeys;
# gui_catkeys_sync fails when a B_TRANSLATE string changed without it being
# regenerated. Each gui/locales/<lang>.catkeys is linked into a catalog
# that the Locale kit finds beside the executable (locale/catalogs/<sig>/)
# or under data/locale/catalogs/<sig>/ in the standard locations.
set(HAICODE_SIGNATURE "application/x-vnd.haicode")
set(HAICODE_CATALOG_SIG "x-vnd.haicode")
set(HAICODE_SOURCE_CATKEYS "${CMAKE_CURRENT_BINARY_DIR}/haicode.catkeys")
set(HAICODE_COLLECT_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/locales/collect-catkeys.sh")
file(GLOB HAICODE_SOURCE_LIST CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
add_custom_command(
    OUTPUT "${HAICODE_SOURCE_CATKEYS}"
    COMMAND bash "${HAICODE_COLLECT_SCRIPT}" "${CMAKE_CXX_COMPILER}"
            "${HAICODE_SOURCE_CATKEYS}" "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}"
            ${HAICODE_SOURCE_LIST}
    DEPENDS ${HAICODE_SOURCE_LIST} "${HAICODE_COLLECT_SCRIPT}"
    COMMENT "Collecting catalog keys" VERBATIM)
add_custom_target(haicode-catkeys DEPENDS "${HAICODE_SOURCE_CATKEYS}")
add_test(NAME gui_catkeys_sync
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/locales/check-catkeys.sh"
        "${CMAKE_CURRENT_SOURCE_DIR}/locales/haicode.catkeys"
        "${HAICODE_COLLECT_SCRIPT}" "${CMAKE_CXX_COMPILER}"
        "${CMAKE_CURRENT_BINARY_DIR}/haicode.check.catkeys"
        "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}"
        ${HAICODE_SOURCE_LIST})

file(GLOB HAICODE_TRANSLATION_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/locales/*.catkeys")
list(REMOVE_ITEM HAICODE_TRANSLATION_FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/locales/haicode.catkeys")
set(HAICODE_CATALOG_DIR "${CMAKE_CURRENT_BINARY_DIR}/locale/catalogs/${HAICODE_CATALOG_SIG}")
set(HAICODE_CATALOGS "")
set(HAICODE_TEST_CATALOGS "")
foreach(catkeys IN LISTS HAICODE_TRANSLATION_FILES)
    get_filename_component(lang "${catkeys}" NAME_WE)
    set(catalog "${HAICODE_CATALOG_DIR}/${lang}.catalog")
    add_custom_command(
        OUTPUT "${catalog}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${HAICODE_CATALOG_DIR}"
        COMMAND linkcatkeys -o "${catalog}" -l "${lang}" -s "${HAICODE_SIGNATURE}"
                "${catkeys}" "${HAICODE_SOURCE_CATKEYS}"
        DEPENDS "${catkeys}" "${HAICODE_SOURCE_CATKEYS}" VERBATIM)
    if(lang MATCHES "^x")   # test languages (xx) are never installed
        list(APPEND HAICODE_TEST_CATALOGS "${catalog}")
    else()
        list(APPEND HAICODE_CATALOGS "${catalog}")
    endif()
endforeach()
add_custom_target(haicode-catalogs
    DEPENDS ${HAICODE_CATALOGS} ${HAICODE_TEST_CATALOGS})
if(HAICODE_CATALOGS)
    # Beside the binary is the first lookup location (staged installs);
    # data/locale is what a package exposes through the standard dirs.
    install(FILES ${HAICODE_CATALOGS}
        DESTINATION apps/HaiCode/locale/catalogs/${HAICODE_CATALOG_SIG})
    install(FILES ${HAICODE_CATALOGS}
        DESTINATION data/locale/catalogs/${HAICODE_CATALOG_SIG})
endif()

# Catalog loading: the test binary carries the app's resource file (xres,
# like the app itself) so its signature resolves, and the xx catalog sits
# beside it exactly where the Locale kit looks first.
add_executable(test_locale_catalog tests/test_locale_catalog.cpp)
target_include_directories(test_locale_catalog PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_locale_catalog PRIVATE ${BE_LIB} ${ROOT_LIB} ${LOCALESTUB_LIB})
add_dependencies(test_locale_catalog haicode-catalogs haicode-resources)
add_custom_command(TARGET test_locale_catalog POST_BUILD
    COMMAND xres -o "$<TARGET_FILE:test_locale_catalog>"
            "${CMAKE_CURRENT_BINARY_DIR}/haicode.rsrc"
    COMMENT "Attaching the app signature to test_locale_catalog" VERBATIM)
add_test(NAME locale_catalog COMMAND test_locale_catalog)
