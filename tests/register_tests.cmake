# Functional/runtime tests owned by the application checkout.
# Included by the external verification checkout's cmake/register_tests.cmake
# after it defines _bs_source, _bs_verification, bs_verification_harness and
# bs_source_python. Add new runtime tests here.

add_executable(test-session-model "${_bs_source}/tests/test_session_model.c"
  "${_bs_source}/src/session.c" "${_bs_source}/src/session_json.c"
  "${_bs_source}/src/cookie.c" "${_bs_source}/src/cookie_json.c"
  "${_bs_source}/src/util.c" ${_bs_session_platform_sources})
bs_verification_harness(test-session-model)
target_include_directories(test-session-model PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_definitions(test-session-model PRIVATE ${BSESS_PLATFORM_DEFINE})
target_compile_options(test-session-model PRIVATE -UNDEBUG)
target_link_libraries(test-session-model PRIVATE PkgConfig::DEPS)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(test-session-model PRIVATE BS_SESSION_WRAP_ALLOCATIONS)
  target_link_options(test-session-model PRIVATE
    -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup)
endif()
add_test(NAME session-model COMMAND test-session-model)

add_executable(test-cookie-model "${_bs_source}/tests/test_cookie_model.c"
  "${_bs_source}/src/cookie.c" "${_bs_source}/src/cookie_json.c"
  "${_bs_source}/src/session.c" "${_bs_source}/src/session_json.c"
  "${_bs_source}/src/util.c" ${_bs_session_platform_sources})
bs_verification_harness(test-cookie-model)
target_include_directories(test-cookie-model PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_definitions(test-cookie-model PRIVATE ${BSESS_PLATFORM_DEFINE})
target_compile_options(test-cookie-model PRIVATE -UNDEBUG)
target_link_libraries(test-cookie-model PRIVATE PkgConfig::DEPS)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(test-cookie-model PRIVATE BS_COOKIE_WRAP_ALLOCATIONS)
  target_link_options(test-cookie-model PRIVATE
    -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup)
endif()
add_test(NAME cookie-model COMMAND test-cookie-model)

add_executable(test-tab-model "${_bs_source}/tests/test_tab_model.c"
  "${_bs_source}/src/tab.c" "${_bs_source}/src/tab_json.c" "${_bs_source}/src/ux.c"
  "${_bs_source}/src/util.c" ${_bs_session_platform_sources})
bs_verification_harness(test-tab-model)
target_compile_definitions(test-tab-model PRIVATE ${BSESS_PLATFORM_DEFINE})
target_compile_options(test-tab-model PRIVATE -UNDEBUG)
target_link_libraries(test-tab-model PRIVATE PkgConfig::DEPS)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(test-tab-model PRIVATE BS_TAB_WRAP_ALLOCATIONS)
  target_link_options(test-tab-model PRIVATE -Wl,--wrap=calloc)
endif()
add_test(NAME tab-model COMMAND test-tab-model)

add_executable(test-tui-input "${_bs_source}/tests/test_tui_input.c" "${_bs_source}/src/tui_input.c")
bs_verification_harness(test-tui-input)
target_compile_options(test-tui-input PRIVATE -UNDEBUG)
add_test(NAME tui-input COMMAND test-tui-input)
add_executable(test-tui-render "${_bs_source}/tests/test_tui_render.c" "${_bs_source}/src/tui_render.c")
bs_verification_harness(test-tui-render)
target_compile_options(test-tui-render PRIVATE -UNDEBUG)
target_link_libraries(test-tui-render PRIVATE PkgConfig::DEPS)
add_test(NAME tui-render COMMAND test-tui-render)
add_executable(test-tui-job "${_bs_source}/tests/test_tui_job.c" "${_bs_source}/src/tui_job.c")
bs_verification_harness(test-tui-job)
target_compile_definitions(test-tui-job PRIVATE ${BSESS_PLATFORM_DEFINE})
target_compile_options(test-tui-job PRIVATE -UNDEBUG)
target_link_libraries(test-tui-job PRIVATE PkgConfig::DEPS)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(test-tui-job PRIVATE BS_TUI_JOB_WRAP)
  target_link_options(test-tui-job PRIVATE
    -Wl,--wrap=pipe,--wrap=fcntl,--wrap=fork,--wrap=realloc,--wrap=read,--wrap=__read_chk,--wrap=waitpid,--wrap=kill,--wrap=OPENSSL_cleanse)
endif()
add_test(NAME tui-job COMMAND test-tui-job)
set_tests_properties(tui-job PROPERTIES TIMEOUT 30)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(test-process "${_bs_source}/tests/test_process.c"
    "${_bs_source}/src/process_linux.c" ${_bs_platform_sources} "${_bs_source}/src/util.c")
  bs_verification_harness(test-process)
  target_compile_definitions(test-process PRIVATE _GNU_SOURCE)
  target_link_libraries(test-process PRIVATE PkgConfig::DEPS)
  add_test(NAME process-adapter COMMAND test-process)
  set_tests_properties(process-adapter PROPERTIES TIMEOUT 15)
endif()

bs_source_python(session-json test_session_model.py $<TARGET_FILE:test-session-model>)
bs_source_python(tui test_tui.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
set_tests_properties(tui PROPERTIES TIMEOUT 90)

if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  add_executable(test-darwin-metadata "${_bs_source}/tests/test_darwin_metadata.c"
    "${_bs_source}/src/platform_darwin_metadata.c")
  add_executable(test-unavailable "${_bs_source}/tests/test_unavailable.c"
    "${_bs_source}/src/live_unavailable.c")
  foreach(harness test-darwin-metadata test-unavailable)
    target_include_directories(${harness} PRIVATE "${_bs_source}/include")
    target_compile_definitions(${harness} PRIVATE _DARWIN_C_SOURCE)
    target_compile_options(${harness} PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    target_link_libraries(${harness} PRIVATE PkgConfig::DEPS)
    if(BSESS_SANITIZE)
      target_compile_options(${harness} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
      target_link_options(${harness} PRIVATE -fsanitize=address,undefined)
    endif()
  endforeach()
  add_test(NAME darwin-metadata COMMAND test-darwin-metadata)
  add_test(NAME unavailable-capabilities COMMAND test-unavailable)
  bs_source_python(darwin-offline test_darwin_offline.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(darwin-chrome-profiles test_darwin_chrome_profiles.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
else()
  bs_source_python(branding test_branding.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(platform-runtime test_platform.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(integration test_cli.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(ux test_ux.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(completion test_completion.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(offline-extra test_offline_extra.py)
  bs_source_python(live-protocol test_live_protocol.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(chrome-offline test_chrome_offline.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(chrome-profiles test_chrome_profiles.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_python(extended-features test_extended_features.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
  if(BSESS_SANITIZE)
    set_property(TEST offline-extra APPEND PROPERTY ENVIRONMENT
      "BSESS_TEST_CFLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer")
  endif()
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${_bs_source}/tests/test_sessionstore_cookies.py")
if(EXISTS "${_bs_source}/tests/test_sessionstore_cookies.py")
  bs_source_python(sessionstore-cookies test_sessionstore_cookies.py $<TARGET_FILE:${BS_RELEASE_NAME}>)
endif()
