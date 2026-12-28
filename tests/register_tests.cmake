# Functional/runtime tests owned by the application checkout.
# Included by the external verification checkout's cmake/register_tests.cmake
# after it defines _bs_source, _bs_verification and bs_verification_harness.
# Runtime tests are C/C++17; add new runtime tests here.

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

find_package(Threads REQUIRED)
find_library(BSESS_UTIL_LIBRARY util)
if(NOT BSESS_UTIL_LIBRARY)
  message(FATAL_ERROR "openpty requires libutil")
endif()

function(bs_source_cxx name source)
  add_executable(${name} "${_bs_source}/tests/${source}")
  bs_verification_harness(${name})
  set_target_properties(${name} PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  target_include_directories(${name} PRIVATE "${_bs_source}/tests")
  target_compile_definitions(${name} PRIVATE ${BSESS_PLATFORM_DEFINE})
  target_compile_options(${name} PRIVATE -UNDEBUG -Wno-conversion
    -Wno-unused-parameter -Wno-unused-function -Wno-range-loop-construct)
  target_link_libraries(${name} PRIVATE PkgConfig::DEPS Threads::Threads ${BSESS_UTIL_LIBRARY})
endfunction()

add_executable(test-session-json "${_bs_source}/tests/test_session_model.cpp")
bs_verification_harness(test-session-json)
set_target_properties(test-session-json PROPERTIES
  CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(test-session-json PRIVATE "${_bs_source}/tests")
target_compile_definitions(test-session-json PRIVATE ${BSESS_PLATFORM_DEFINE})
target_compile_options(test-session-json PRIVATE -UNDEBUG -Wno-conversion
  -Wno-unused-parameter -Wno-unused-function -Wno-range-loop-construct)
target_link_libraries(test-session-json PRIVATE PkgConfig::DEPS Threads::Threads ${BSESS_UTIL_LIBRARY})
add_dependencies(test-session-json test-session-model)
add_test(NAME session-json COMMAND test-session-json $<TARGET_FILE:test-session-model>)

bs_source_cxx(test-tui test_tui.cpp)
add_test(NAME tui COMMAND test-tui $<TARGET_FILE:${BS_RELEASE_NAME}>)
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
  bs_source_cxx(test-darwin-offline test_darwin_offline.cpp)
  add_test(NAME darwin-offline COMMAND test-darwin-offline $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-darwin-chrome-profiles test_darwin_chrome_profiles.cpp)
  add_test(NAME darwin-chrome-profiles COMMAND test-darwin-chrome-profiles $<TARGET_FILE:${BS_RELEASE_NAME}>)
  set_tests_properties(darwin-offline darwin-chrome-profiles PROPERTIES TIMEOUT 90)
else()
  bs_source_cxx(test-branding test_branding.cpp)
  add_test(NAME branding COMMAND test-branding $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-platform-runtime test_platform.cpp)
  add_test(NAME platform-runtime COMMAND test-platform-runtime $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-integration test_cli.cpp)
  add_test(NAME integration COMMAND test-integration $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-ux test_ux.cpp)
  add_test(NAME ux COMMAND test-ux $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-completion test_completion.cpp)
  add_test(NAME completion COMMAND test-completion $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-offline-extra test_offline_extra.cpp)
  add_test(NAME offline-extra COMMAND test-offline-extra)
  if(BSESS_SANITIZE)
    set_property(TEST offline-extra APPEND PROPERTY ENVIRONMENT
      "BSESS_TEST_CFLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer")
  endif()
  bs_source_cxx(test-live-protocol test_live_protocol.cpp)
  add_test(NAME live-protocol COMMAND test-live-protocol $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-chrome-offline test_chrome_offline.cpp)
  add_test(NAME chrome-offline COMMAND test-chrome-offline $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-chrome-profiles test_chrome_profiles.cpp)
  add_test(NAME chrome-profiles COMMAND test-chrome-profiles $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-extended-features test_extended_features.cpp)
  add_test(NAME extended-features COMMAND test-extended-features $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-audit test_audit.cpp)
  add_test(NAME audit COMMAND test-audit $<TARGET_FILE:${BS_RELEASE_NAME}>)
  bs_source_cxx(test-mcp test_mcp.cpp)
  add_test(NAME mcp COMMAND test-mcp $<TARGET_FILE:${BS_RELEASE_NAME}>)
  set_tests_properties(session-json branding platform-runtime integration ux completion
    offline-extra live-protocol chrome-offline chrome-profiles extended-features audit mcp
    PROPERTIES TIMEOUT 120)
endif()

bs_source_cxx(test-sessionstore-cookies test_sessionstore_cookies.cpp)
add_test(NAME sessionstore-cookies COMMAND test-sessionstore-cookies $<TARGET_FILE:${BS_RELEASE_NAME}>)
set_tests_properties(sessionstore-cookies PROPERTIES TIMEOUT 120)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${_bs_source}/tests/test_sessionstore_cookies.cpp")
