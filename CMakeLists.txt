cmake_minimum_required(VERSION 3.16)

if(CMAKE_HOST_WIN32)
  # Dependencies come from vcpkg, linked statically so that the programs need
  # no DLLs. tools/build_windows.cmd installs it into build-vcpkg/.
  if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    foreach(dir "$ENV{VCPKG_ROOT}" "${CMAKE_CURRENT_SOURCE_DIR}/build-vcpkg")
      if(dir AND EXISTS "${dir}/scripts/buildsystems/vcpkg.cmake")
        set(CMAKE_TOOLCHAIN_FILE "${dir}/scripts/buildsystems/vcpkg.cmake" CACHE FILEPATH "")
      endif()
    endforeach()
  endif()
  if(NOT DEFINED VCPKG_TARGET_TRIPLET)
    set(VCPKG_TARGET_TRIPLET x64-windows-static CACHE STRING "")
  endif()
  if(VCPKG_TARGET_TRIPLET MATCHES "-static$")
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  endif()
endif()

if(CMAKE_HOST_APPLE)
  # OpenSSL and nlohmann-json come from the vcpkg that tools/build_macos.sh
  # installs into build-vcpkg/, or else from Homebrew.
  if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    foreach(dir "$ENV{VCPKG_ROOT}" "${CMAKE_CURRENT_SOURCE_DIR}/build-vcpkg")
      if(dir AND EXISTS "${dir}/scripts/buildsystems/vcpkg.cmake")
        set(CMAKE_TOOLCHAIN_FILE "${dir}/scripts/buildsystems/vcpkg.cmake" CACHE FILEPATH "")
      endif()
    endforeach()
  endif()
  if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND NOT DEFINED OPENSSL_ROOT_DIR)
    foreach(dir /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3)
      if(EXISTS "${dir}/include/openssl/ssl.h")
        set(OPENSSL_ROOT_DIR "${dir}" CACHE PATH "")
      endif()
    endforeach()
  endif()
endif()

# Before project(), which would default to Debug on Windows.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "")
endif()

project(bup VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT WIN32 AND NOT APPLE)
  message(FATAL_ERROR "bup supports Linux, macOS and Windows only")
endif()
if(APPLE)
  enable_language(OBJCXX)
  set(CMAKE_OBJCXX_STANDARD 17)
  set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
  set(CMAKE_OBJCXX_EXTENSIONS OFF)
endif()

find_package(OpenSSL 3.0 REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.9 REQUIRED)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Wno-unused-parameter)
elseif(MSVC)
  add_compile_options(/W3 /utf-8 /permissive- /EHsc)
  add_link_options(/INCREMENTAL:NO /OPT:REF /OPT:ICF)  # leaves out unused code
endif()
if(WIN32)
  add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000006
                          _CRT_SECURE_NO_WARNINGS)
endif()

add_library(bup_common STATIC
  src/common/log.cpp
  src/common/util.cpp
  src/common/sha256.cpp
  src/common/wire.cpp
  src/common/tls.cpp
  src/common/net.cpp
)
if(WIN32)
  target_sources(bup_common PRIVATE src/common/os_win.cpp)
  target_link_libraries(bup_common PUBLIC ws2_32 shell32 ole32 advapi32)
elseif(APPLE)
  target_sources(bup_common PRIVATE src/common/os_posix.cpp src/common/os_mac.cpp)
  target_link_libraries(bup_common PUBLIC "-framework CoreFoundation" "-framework SystemConfiguration")
else()
  target_sources(bup_common PRIVATE src/common/os_posix.cpp src/common/os_linux.cpp)
endif()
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
  src/client/status.cpp
  src/client/commands.cpp
)
target_link_libraries(bup_client_lib PUBLIC bup_common nlohmann_json::nlohmann_json)

add_executable(bups src/silo/bups_main.cpp)
target_link_libraries(bups PRIVATE bups_lib)

add_executable(bup src/client/client_main.cpp)
target_link_libraries(bup PRIVATE bup_client_lib)

# Scheduling logic without a UI toolkit, so the unit tests can cover it.
add_library(bup_ui_core STATIC src/ui/schedule.cpp)
target_link_libraries(bup_ui_core PUBLIC bup_client_lib)

# bup_ui: tray daemon + settings window.
if(WIN32)
  add_executable(bup_ui WIN32
    src/ui/app.cpp
    src/ui/win/main.cpp
    src/ui/win/panel.cpp
    src/ui/win/form.cpp
    src/ui/win/tray.cpp
    src/ui/win/idle.cpp
    src/ui/win/desktop.cpp
    src/ui/win/bup_ui.rc
    src/ui/win/bup_ui.manifest
  )
  target_link_libraries(bup_ui PRIVATE bup_ui_core comctl32 gdi32 gdiplus user32 uxtheme shlwapi)

  # Explorer extension that shows the backup state on file icons.
  add_library(bup_overlay SHARED
    src/overlay/overlay.cpp
    src/overlay/overlay_state.cpp
    src/overlay/overlay.def
    src/overlay/overlay.rc
  )
  target_link_libraries(bup_overlay PRIVATE bup_client_lib shlwapi)
elseif(APPLE)
  # The Info.plist is embedded into the program; `bup_ui --install` builds the
  # application bundle from it.
  configure_file(src/ui/mac/Info.plist.in ${CMAKE_CURRENT_BINARY_DIR}/Info.plist @ONLY)
  set(BUP_UI_MAC_SOURCES
    src/ui/app.cpp
    src/ui/mac/main.mm
    src/ui/mac/panel.mm
    src/ui/mac/tray.mm
    src/ui/mac/idle.cpp
    src/ui/mac/desktop.mm
    src/ui/mac/finder.mm
    src/overlay/overlay_state.cpp
  )
  add_executable(bup_ui ${BUP_UI_MAC_SOURCES})
  set_source_files_properties(${BUP_UI_MAC_SOURCES} PROPERTIES COMPILE_OPTIONS "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
  target_link_libraries(bup_ui PRIVATE bup_ui_core "-framework AppKit")
  target_link_options(bup_ui PRIVATE "LINKER:-sectcreate,__TEXT,__info_plist,${CMAKE_CURRENT_BINARY_DIR}/Info.plist")
  set_target_properties(bup_ui PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/Info.plist)

  # Finder extension that shows the backup state on file icons. `bup_ui
  # --install` puts it into the application bundle.
  add_executable(bup_finder src/ui/mac/finder_sync.mm)
  target_compile_options(bup_finder PRIVATE -fobjc-arc -fapplication-extension)
  target_link_libraries(bup_finder PRIVATE bup_common "-framework AppKit" "-framework FinderSync")
  target_link_options(bup_finder PRIVATE -fapplication-extension LINKER:-e,_NSExtensionMain)
  add_dependencies(bup_ui bup_finder)
else()
  # GTK 3. Optional: skipped when missing.
  find_package(PkgConfig)
  if(PkgConfig_FOUND)
    pkg_check_modules(GTK3 IMPORTED_TARGET gtk+-3.0)
  endif()
  if(GTK3_FOUND)
    # The GNOME Shell extension is built into the program; `bup_ui --install` writes it out.
    set(BUP_GNOME_EXTENSION_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/gtk/gnome-extension)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      ${BUP_GNOME_EXTENSION_DIR}/metadata.json ${BUP_GNOME_EXTENSION_DIR}/extension.js)
    file(READ ${BUP_GNOME_EXTENSION_DIR}/metadata.json GNOME_EXTENSION_METADATA)
    file(READ ${BUP_GNOME_EXTENSION_DIR}/extension.js GNOME_EXTENSION_JS)
    configure_file(src/ui/gtk/gnome_extension_data.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/gnome_extension_data.h @ONLY)
    add_executable(bup_ui
      src/ui/app.cpp
      src/ui/gtk/main.cpp
      src/ui/gtk/panel.cpp
      src/ui/gtk/tray.cpp
      src/ui/gtk/idle.cpp
      src/ui/gtk/desktop.cpp
      src/ui/gtk/gnome_shell.cpp
    )
    target_include_directories(bup_ui PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
    target_link_libraries(bup_ui PRIVATE bup_ui_core PkgConfig::GTK3)
  else()
    message(STATUS "GTK 3 not found (apt install libgtk-3-dev): bup_ui will not be built")
  endif()
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(bup_unit_tests test/unit_tests.cpp)
  target_link_libraries(bup_unit_tests PRIVATE bups_lib bup_client_lib bup_ui_core)
  add_test(NAME unit_tests COMMAND bup_unit_tests)

  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    # One entry per test class, so that `ctest -j4` runs them in parallel.
    foreach(suite TestBackup TestRules TestFileTypes TestSilosAndSecurity TestStatusAndCli)
      add_test(NAME integration_${suite}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/integration_test.py
                --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups> ${suite})
    endforeach()
    if(WIN32)
      foreach(suite TestTray TestWindow)
        add_test(NAME ui_${suite}
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/ui_test_win.py
                  --ui $<TARGET_FILE:bup_ui> --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups> ${suite})
      endforeach()
      add_executable(bup_overlay_probe test/overlay_probe.cpp)
      target_link_libraries(bup_overlay_probe PRIVATE bup_common gdi32 comctl32)
      add_test(NAME overlay_tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/overlay_test.py
                --probe $<TARGET_FILE:bup_overlay_probe> --dll $<TARGET_FILE:bup_overlay>
                --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups>)
    elseif(APPLE)
      # Loaded into bup_ui by the test, to press its buttons and read its texts.
      add_library(bup_ui_probe SHARED test/ui_probe_mac.mm)
      target_compile_options(bup_ui_probe PRIVATE -fobjc-arc)
      target_link_libraries(bup_ui_probe PRIVATE "-framework AppKit")
      foreach(suite TestTray TestWindow)
        add_test(NAME ui_${suite}
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/ui_test_mac.py
                  --ui $<TARGET_FILE:bup_ui> --probe $<TARGET_FILE:bup_ui_probe>
                  --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups> ${suite})
        # A window that opens takes the focus, which closes the other's menu.
        set_tests_properties(ui_${suite} PROPERTIES RESOURCE_LOCK screen)
      endforeach()
      # Runs the Finder extension's code without the Finder.
      add_executable(bup_finder_probe test/finder_probe_mac.mm src/ui/mac/finder_sync.mm)
      target_compile_options(bup_finder_probe PRIVATE -fobjc-arc)
      target_link_libraries(bup_finder_probe PRIVATE bup_common "-framework AppKit" "-framework FinderSync")
      add_test(NAME ui_TestFinder
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/finder_test_mac.py
                --ui $<TARGET_FILE:bup_ui> --probe $<TARGET_FILE:bup_finder_probe>
                --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups>)
    elseif(TARGET bup_ui)
      add_test(NAME ui_tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/ui_test.py
                --ui $<TARGET_FILE:bup_ui> --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups>)
      foreach(test test_icon_menu_and_clicks test_icon_follows_bup_ui_and_other_hosts test_window_offers_the_extension)
        add_test(NAME gnome_shell_${test}
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/gnome_shell_test.py
                  --ui $<TARGET_FILE:bup_ui> --bup $<TARGET_FILE:bup> --silo $<TARGET_FILE:bups>
                  TestGnomeShell.${test})
      endforeach()
    endif()
  endif()
endif()
