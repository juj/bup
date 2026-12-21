cmake_minimum_required(VERSION 3.16)
project(bup VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "bup currently supports Linux only")
endif()

find_package(OpenSSL 3.0 REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.9 REQUIRED)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

add_library(bup_common STATIC
  src/common/log.cpp
  src/common/util.cpp
  src/common/sha256.cpp
  src/common/wire.cpp
  src/common/tls.cpp
  src/common/net.cpp
)
target_include_directories(bup_common PUBLIC src)
target_compile_definitions(bup_common PUBLIC BUP_VERSION_STRING="${PROJECT_VERSION}")
target_link_libraries(bup_common PUBLIC OpenSSL::SSL OpenSSL::Crypto Threads::Threads)

add_library(bups_lib STATIC
  src/silo/store.cpp
  src/silo/silo_config.cpp
  src/silo/server.cpp
)
target_link_libraries(bups_lib PUBLIC bup_common nlohmann_json::nlohmann_json)

add_library(bup_client_lib STATIC
  src/client/config.cpp
  src/client/rules.cpp
  src/client/scan.cpp
  src/client/session.cpp
  src/client/backup_run.cpp
  src/client/commands.cpp
)
target_link_libraries(bup_client_lib PUBLIC bup_common nlohmann_json::nlohmann_json)

add_executable(bups src/silo/bups_main.cpp)
target_link_libraries(bups PRIVATE bups_lib)

add_executable(bup src/client/client_main.cpp)
target_link_libraries(bup PRIVATE bup_client_lib)

# bup_ui: tray daemon + settings window (GTK 3). Optional: skipped when GTK is missing.
find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(GTK3 IMPORTED_TARGET gtk+-3.0)
endif()

# Scheduling logic without GTK, so the unit tests can cover it.
add_library(bup_ui_core STATIC src/ui/schedule.cpp)
target_link_libraries(bup_ui_core PUBLIC bup_client_lib)

if(GTK3_FOUND)
  add_executable(bup_ui
    src/ui/bup_ui_main.cpp
    src/ui/app.cpp
    src/ui/panel.cpp
    src/ui/tray.cpp
    src/ui/idle.cpp
  )
  target_link_libraries(bup_ui PRIVATE bup_ui_core PkgConfig::GTK3)
else()
  message(STATUS "GTK 3 not found (apt install libgtk-3-dev): bup_ui will not be built")
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(bup_unit_tests test/unit_tests.cpp)
  target_link_libraries(bup_unit_tests PRIVATE bups_lib bup_client_lib bup_ui_core)
  add_test(NAME unit_tests COMMAND bup_unit_tests)

  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_test(NAME integration_tests
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/integration_test.py
              --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups>)
    if(TARGET bup_ui)
      add_test(NAME ui_tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/ui_test.py
                --ui $<TARGET_FILE:bup_ui> --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups>)
    endif()
  endif()
endif()
