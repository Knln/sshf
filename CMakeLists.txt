cmake_minimum_required(VERSION 3.24)
project(sshf VERSION 1.0.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME MATCHES "^(Darwin|Linux)$")
    message(FATAL_ERROR "sshf requires macOS or Linux")
endif()

set(CMAKE_CXX_EXTENSIONS OFF)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(VTERM REQUIRED IMPORTED_TARGET vterm>=0.3.3)

add_library(sshf_core STATIC
    src/session/bracketed_paste.cpp
    src/session/pending_input.cpp
    src/session/run_session.cpp
    src/session/session.cpp
    src/session/session_input.cpp
    src/terminal/optimistic_render.cpp
    src/terminal/screen_painter.cpp
    src/terminal/screen_types.cpp
    src/terminal/terminal_callbacks.cpp
    src/terminal/terminal_model.cpp
    src/transport/chunk_queue.cpp
    src/transport/file_descriptor.cpp
    src/transport/local_terminal.cpp
    src/transport/pty_transport.cpp
    src/transport/session_signals.cpp
    src/transport/ssh_process.cpp
    src/transport/wakeup_pipe.cpp
)
target_include_directories(sshf_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(sshf_core PUBLIC cxx_std_23)
target_compile_options(sshf_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(sshf_core PUBLIC Threads::Threads)
option(SSHF_STATIC_VTERM "Link Homebrew libvterm into the macOS release binary" OFF)
if(APPLE AND SSHF_STATIC_VTERM)
    pkg_get_variable(vterm_libdir vterm libdir)
    find_file(vterm_archive libvterm.a PATHS "${vterm_libdir}" NO_DEFAULT_PATH REQUIRED)
    target_include_directories(sshf_core SYSTEM PUBLIC ${VTERM_INCLUDE_DIRS})
    target_link_libraries(sshf_core PUBLIC "${vterm_archive}")
    install(FILES "${vterm_libdir}/../LICENSE" DESTINATION share/doc/sshf RENAME LICENSE.libvterm)
else()
    target_link_libraries(sshf_core PUBLIC PkgConfig::VTERM)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(sshf_core PRIVATE util)
endif()

add_executable(sshf src/main.cpp)
target_compile_options(sshf PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(sshf PRIVATE sshf_core)

add_executable(sshf_frame_benchmark EXCLUDE_FROM_ALL tests/frame_benchmark.cpp)
target_compile_options(sshf_frame_benchmark PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(sshf_frame_benchmark PRIVATE sshf_core)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

include(GNUInstallDirs)
install(TARGETS sshf RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DOCDIR}" RENAME copyright)
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Responsive interactive terminal wrapper for OpenSSH")
if(APPLE)
    set(CPACK_GENERATOR TGZ)
    if(CMAKE_OSX_ARCHITECTURES)
        list(JOIN CMAKE_OSX_ARCHITECTURES "-" package_arch)
    else()
        set(package_arch "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    set(CPACK_PACKAGE_FILE_NAME "sshf-${PROJECT_VERSION}-macos-${package_arch}")
else()
    set(CPACK_GENERATOR DEB)
    set(CPACK_PACKAGING_INSTALL_PREFIX /usr)
    set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
    set(CPACK_DEBIAN_PACKAGE_MAINTAINER "knln")
    set(CPACK_DEBIAN_PACKAGE_SECTION net)
    set(CPACK_DEBIAN_PACKAGE_DEPENDS "openssh-client")
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
endif()
include(CPack)
