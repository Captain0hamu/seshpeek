# Application files and functional/runtime tests always come from the
# configuring source checkout; verification-only harnesses, release tools and
# smoke tests come from this external verification checkout.
set(_bs_source "${CMAKE_SOURCE_DIR}")
set(_bs_verification "${BSESS_VERIFICATION_DIR}")

function(bs_verification_harness target)
  target_include_directories(${target} PRIVATE "${_bs_source}/include")
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wformat=2 -Wshadow -Wconversion)
  if(BSESS_SANITIZE)
    target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined)
  endif()
endfunction()

set(_bs_session_platform_sources "")
foreach(source IN LISTS BSESS_PLATFORM_SOURCES)
  list(APPEND _bs_session_platform_sources "${_bs_source}/${source}")
endforeach()
set(_bs_platform_sources "")
foreach(source IN LISTS BSESS_PLATFORM_SOURCES)
  list(APPEND _bs_platform_sources "${_bs_source}/${source}")
endforeach()
if(DEFINED ENV{BSESS_TEST_PYTHON})
  set(Python3_EXECUTABLE "$ENV{BSESS_TEST_PYTHON}" CACHE FILEPATH "Nix test Python" FORCE)
endif()
find_package(Python3 COMPONENTS Interpreter REQUIRED)
function(bs_verification_python name script)
  add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}" "${_bs_verification}/tests/${script}" ${ARGN})
endfunction()
function(bs_source_python name script)
  add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}" "${_bs_source}/tests/${script}" ${ARGN})
endfunction()

# Functional/runtime tests live in the application checkout. Older application
# sources may not have tests/register_tests.cmake; keep their smoke tests below.
if(EXISTS "${_bs_source}/tests/register_tests.cmake")
  include("${_bs_source}/tests/register_tests.cmake")
elseif(EXISTS "${_bs_source}/tests/test_cli.cpp")
  message(WARNING "Application tests/register_tests.cmake is missing; runtime tests are not registered")
endif()

bs_verification_python(completion-build test_completion_build.py)
bs_verification_python(capture-link test_capture_link.py)
bs_verification_python(verify-source-guards test_verify_source.py)
bs_verification_python(darwin-probe-guards test_darwin_probe.py)
set_tests_properties(completion-build capture-link verify-source-guards
  darwin-probe-guards PROPERTIES LABELS "host-tool")
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  add_subdirectory("${_bs_verification}/cmake/darwin-keychain-fixture"
    "${CMAKE_BINARY_DIR}/darwin-keychain-fixture")
else()
  foreach(shard RANGE 0 3)
    bs_verification_python(installer-${shard} test_installer.py)
    set_tests_properties(installer-${shard} PROPERTIES TIMEOUT 600 LABELS "host-tool")
    set_property(TEST installer-${shard} APPEND PROPERTY ENVIRONMENT
      "BSESS_INSTALLER_SHARDS=4" "BSESS_INSTALLER_SHARD=${shard}")
  endforeach()
  bs_verification_python(release test_release.py)
  bs_verification_python(source-audit test_audit.py)
  bs_verification_python(developer-entrypoint test_develop.py)
  bs_verification_python(demo-fixtures test_demo.py)
  bs_verification_python(real-check-guards test_real_firefox_check.py)
  set_tests_properties(release source-audit
    developer-entrypoint demo-fixtures real-check-guards
    PROPERTIES LABELS "host-tool")
endif()

# Append rather than replace per-test environment (notably sanitizer flags).
# Keep the caller's Python paths, including Nix's GI interpreter packages.
if(CMAKE_HOST_WIN32)
  set(_bs_path_separator ";")
else()
  set(_bs_path_separator ":")
endif()
set(_bs_pythonpath "${_bs_verification}")
if(NOT "$ENV{PYTHONPATH}" STREQUAL "")
  string(APPEND _bs_pythonpath "${_bs_path_separator}$ENV{PYTHONPATH}")
endif()
get_property(_bs_tests DIRECTORY PROPERTY TESTS)
foreach(test IN LISTS _bs_tests)
  set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT
    "SESHPEEK_SOURCE_DIR=${_bs_source}" "PYTHONPATH=${_bs_pythonpath}")
  if(DEFINED ENV{SESHPEEK_INSTALLER})
    set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT "SESHPEEK_INSTALLER=$ENV{SESHPEEK_INSTALLER}")
  endif()
endforeach()
