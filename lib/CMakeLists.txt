cmake_minimum_required(VERSION 3.20)

# Collect all core sources
file(GLOB_RECURSE HAICODE_SOURCES CONFIGURE_DEPENDS
    "src/config/*.cpp"
    "src/db/*.cpp"
    "src/session/*.cpp"
    "src/engine/*.cpp"
    "src/compaction/*.cpp"
    "src/provider/*.cpp"
    "src/auth/*.cpp"
    "src/tool/*.cpp"
    "src/permission/*.cpp"
    "src/pricing/*.cpp"
    "src/skills/*.cpp"
    "src/util/*.cpp"
)

add_library(haicode STATIC ${HAICODE_SOURCES})

target_include_directories(haicode PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(haicode PUBLIC
    ${SQLITE3_LIB}
    ${CURL_LIB}
    ${CRYPTO_LIB}
    ${ROOT_LIB}
    ${BE_LIB}
    network
)

# Test executable for Phase 1 verification
add_executable(test_db tests/test_db.cpp)
target_link_libraries(test_db haicode)

add_executable(test_diff tests/test_diff.cpp)
target_link_libraries(test_diff haicode)

add_executable(test_git_find tests/test_git_find.cpp)
target_link_libraries(test_git_find haicode)

add_executable(test_process tests/test_process.cpp)
target_link_libraries(test_process haicode)

add_executable(test_file_tools tests/test_file_tools.cpp)
target_link_libraries(test_file_tools haicode)

add_executable(test_config_permission tests/test_config_permission.cpp)
target_link_libraries(test_config_permission haicode)

add_executable(test_step_budget tests/test_step_budget.cpp)
target_link_libraries(test_step_budget haicode)

add_executable(test_compaction tests/test_compaction.cpp)
target_link_libraries(test_compaction haicode)

add_executable(test_checkpoint tests/test_checkpoint.cpp)
target_link_libraries(test_checkpoint haicode)

add_executable(test_model_context tests/test_model_context.cpp)
target_link_libraries(test_model_context haicode)

add_executable(test_openai_translate tests/test_openai_translate.cpp)
target_link_libraries(test_openai_translate haicode)

add_executable(test_text_attachment tests/test_text_attachment.cpp)
target_link_libraries(test_text_attachment haicode)

add_executable(test_screenshot tests/test_screenshot.cpp)
target_link_libraries(test_screenshot haicode)

add_executable(test_tool_safety tests/test_tool_safety.cpp)
target_link_libraries(test_tool_safety haicode)

add_executable(test_skills tests/test_skills.cpp)
target_link_libraries(test_skills haicode)

add_executable(test_retry tests/test_retry.cpp)
target_link_libraries(test_retry haicode)

add_executable(test_http_client tests/test_http_client.cpp)
# Socket APIs (bind/accept/recv) live in libnetwork on Haiku, and nothing in
# libhaicode itself uses them, so the test links it directly.
target_link_libraries(test_http_client haicode network)

add_executable(test_symbols tests/test_symbols.cpp)
target_link_libraries(test_symbols haicode)

add_executable(test_codex_auth tests/test_codex_auth.cpp)
target_link_libraries(test_codex_auth haicode)

add_executable(test_permission_requests tests/test_permission_requests.cpp)
target_link_libraries(test_permission_requests haicode)

add_executable(test_db_upgrade tests/test_db_upgrade.cpp)
target_link_libraries(test_db_upgrade haicode)

add_executable(test_project_used tests/test_project_used.cpp)
target_link_libraries(test_project_used haicode)

add_executable(test_db_concurrency tests/test_db_concurrency.cpp)
target_link_libraries(test_db_concurrency haicode)

add_executable(test_config_write tests/test_config_write.cpp)
target_link_libraries(test_config_write haicode)

add_executable(test_config_trust tests/test_config_trust.cpp)
target_link_libraries(test_config_trust haicode)

add_executable(test_subprocess tests/test_subprocess.cpp)
target_link_libraries(test_subprocess haicode)

add_executable(test_turn_integrity tests/test_turn_integrity.cpp)
target_link_libraries(test_turn_integrity haicode)

add_executable(test_engine_correctness tests/test_engine_correctness.cpp)
target_link_libraries(test_engine_correctness haicode)

add_executable(test_session_lifecycle tests/test_session_lifecycle.cpp)
target_link_libraries(test_session_lifecycle haicode)

# Robo-Buddy: request_review tool, per-turn budget/dedup, A2A v0.3.0 wire
# shapes against fixtures, scoped reviewer cancellation, separate usage.
add_executable(test_robo_buddy tests/test_robo_buddy.cpp)
target_link_libraries(test_robo_buddy haicode)
# The A2A fixtures are validated from source, so the test must not depend on
# the working directory CTest happens to use.
target_compile_definitions(test_robo_buddy PRIVATE
    HAICODE_ROBO_BUDDY_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/robo_buddy/a2a-v0.3.0.json")

# Bulk session cleanup: SessionFilter selection, orphan sweep, checkpoint
# pruning, WAL/VACUUM reclaim, and the scratch-file sweep.
add_executable(test_session_cleanup tests/test_session_cleanup.cpp)
target_link_libraries(test_session_cleanup haicode)

# Capability-driven provider params: Anthropic effort/thinking mapping,
# thinking-block capture + replay (Task 23), OpenAI param matrix (Task 24).
add_executable(test_provider_params tests/test_provider_params.cpp)
target_link_libraries(test_provider_params haicode)

# Model metadata tables (Task 26): context-window prefixes, max-output
# clamps, pricing fallback chain + tiers, model-id normalization.
add_executable(test_pricing tests/test_pricing.cpp)
target_link_libraries(test_pricing haicode)

# ChatGPT (Codex) request body: prompt-cache layout (dynamic content last,
# prompt_cache_key) and encrypted-reasoning capture + replay gating.
add_executable(test_codex_params tests/test_codex_params.cpp)
target_link_libraries(test_codex_params haicode)

add_executable(test_model_db tests/test_model_db.cpp)
target_link_libraries(test_model_db haicode)

add_executable(test_models_dev tests/test_models_dev.cpp)
target_link_libraries(test_models_dev haicode)

# Local-socket tests (bind/accept/recv) need libnetwork directly.
add_executable(test_web_tools tests/test_web_tools.cpp)
target_link_libraries(test_web_tools haicode network)

# Plan-file lifecycle: propose creates .haicode/plans on demand; empty plan
# rejected; discard_plan retires the active marker.
add_executable(test_propose_plan tests/test_propose_plan.cpp)
target_link_libraries(test_propose_plan haicode)

# Plan review lifecycle in the engine: Stop, approve, discard, failed writes,
# discard_plan, and the session's claim on its plan.
add_executable(test_plan_review tests/test_plan_review.cpp)
target_link_libraries(test_plan_review haicode)

# Markdown -> styled text (GUI transcript + plan review): block/inline subset,
# GFM tables sized to the column budget, streaming frozen+tail == render.
add_executable(test_markdown tests/test_markdown.cpp)
target_link_libraries(test_markdown haicode)

add_executable(test_date_time tests/test_date_time.cpp)
target_link_libraries(test_date_time haicode)

# GlobTool `**` globstar expansion (glob() reads `**` as a plain `*`).
add_executable(test_glob tests/test_glob.cpp)
target_link_libraries(test_glob haicode)

# Sidebar "Group by day": local-calendar bucketing at midnight, week (Monday),
# month, and DST boundaries.
add_executable(test_session_groups tests/test_session_groups.cpp)
target_link_libraries(test_session_groups haicode)

# write_agents_md target selection (never shadows claude.md) and
# external_terminal's permission/mode contract (no Terminal launched).
add_executable(test_project_tools tests/test_project_tools.cpp)
target_link_libraries(test_project_tools haicode)

# Categorized, secret-free failure reports: provider HTTP/SSE failures,
# engine-authored strings, and config-layer errors reduce to a category,
# a reason code, and allowlisted detail only — credentials, URLs, and
# command text seeded into every path must never surface.
add_executable(test_error_report tests/test_error_report.cpp)
target_link_libraries(test_error_report haicode)

# Session export: Markdown/JSON documents carry only the visible
# conversation (seq order, compaction at its boundary, attachment
# placeholders); image payloads, thinking signatures, and encrypted
# reasoning items never appear.
add_executable(test_session_export tests/test_session_export.cpp)
target_link_libraries(test_session_export haicode)

# Per-session project configuration: each session resolves the project layer
# from its own directory (frozen per turn), the gate pulls that session's
# project rules at check time, and a directory switch or config refresh is a
# cache invalidation — never an engine restart that stops every session.
add_executable(test_session_config tests/test_session_config.cpp)
target_link_libraries(test_session_config haicode)

add_executable(test_provider_swap tests/test_provider_swap.cpp)
target_link_libraries(test_provider_swap haicode)

# Per-result tool output limits: middle cut (start+end kept, UTF-8 safe),
# cut note, saved-file storage (0600, complete), orphan folder sweep.
add_executable(test_tool_output tests/test_tool_output.cpp)
target_link_libraries(test_tool_output haicode)

# Register every test executable with CTest (ctest --test-dir build).
foreach(t test_date_time test_db test_diff test_git_find test_process test_file_tools
         test_config_permission test_step_budget test_compaction
         test_checkpoint test_model_context test_openai_translate
         test_text_attachment test_screenshot test_tool_safety
         test_skills test_retry test_http_client test_symbols
         test_codex_auth test_permission_requests test_db_upgrade
         test_db_concurrency test_config_write test_config_trust
         test_subprocess test_turn_integrity test_engine_correctness
         test_session_lifecycle test_session_cleanup test_web_tools test_provider_params
         test_pricing test_codex_params test_propose_plan test_model_db
         test_models_dev
         test_markdown test_project_used test_glob test_project_tools
         test_session_groups test_error_report test_session_export
         test_session_config test_provider_swap test_tool_output
         test_robo_buddy test_plan_review)
    add_test(NAME ${t} COMMAND ${t})
endforeach()
