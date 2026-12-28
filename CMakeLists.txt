cmake_minimum_required(VERSION 3.14)
project(LinuxCamPAM VERSION 0.10.0 LANGUAGES C CXX)

# --- Optional Git Hook Installation ---
# Installs the pre-push hook to prevent accidental pushes to master. Off by
# default. A hook that differs from the one of this project is never replaced.
# Only for a checkout of this repository itself: the source directory must be
# the top level of its git work tree, and git must use the hooks directory of
# that repository. A tarball or a copy inside another repository, or a shared
# core.hooksPath, would otherwise get somebody else's hook replaced.
option(INSTALL_GIT_HOOKS "Install the pre-push hook into the git directory of this checkout" OFF)
if(INSTALL_GIT_HOOKS AND EXISTS "${CMAKE_SOURCE_DIR}/scripts/hooks/pre-push")
    execute_process(
        COMMAND git rev-parse --show-toplevel
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE GIT_TOPLEVEL
        RESULT_VARIABLE GIT_HOOK_RESULT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    execute_process(
        COMMAND git config --get core.hooksPath
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE GIT_CUSTOM_HOOKS_PATH
        RESULT_VARIABLE GIT_HOOK_RESULT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    execute_process(
        COMMAND git rev-parse --git-path hooks
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE GIT_HOOKS_DIR
        RESULT_VARIABLE GIT_HOOK_RESULT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    set(GIT_HOOK_OWN_CHECKOUT FALSE)
    if(NOT "${GIT_TOPLEVEL}" STREQUAL "" AND NOT "${GIT_HOOKS_DIR}" STREQUAL ""
       AND "${GIT_CUSTOM_HOOKS_PATH}" STREQUAL "")
        get_filename_component(GIT_TOPLEVEL_REAL "${GIT_TOPLEVEL}" REALPATH)
        get_filename_component(GIT_SOURCE_DIR_REAL "${CMAKE_SOURCE_DIR}" REALPATH)
        if("${GIT_TOPLEVEL_REAL}" STREQUAL "${GIT_SOURCE_DIR_REAL}")
            set(GIT_HOOK_OWN_CHECKOUT TRUE)
        endif()
    endif()
    if(GIT_HOOK_OWN_CHECKOUT)
        # git answers with a path relative to the source directory, or with an
        # absolute one in a linked worktree.
        if(NOT IS_ABSOLUTE "${GIT_HOOKS_DIR}")
            set(GIT_HOOKS_DIR "${CMAKE_SOURCE_DIR}/${GIT_HOOKS_DIR}")
        endif()
        set(GIT_HOOK_SOURCE "${CMAKE_SOURCE_DIR}/scripts/hooks/pre-push")
        set(GIT_HOOK_TARGET "${GIT_HOOKS_DIR}/pre-push")
        if(NOT EXISTS "${GIT_HOOK_TARGET}" AND NOT IS_SYMLINK "${GIT_HOOK_TARGET}")
            message(STATUS "Installing git pre-push hook...")
            execute_process(
                COMMAND ${CMAKE_COMMAND} -E copy
                "${GIT_HOOK_SOURCE}" "${GIT_HOOK_TARGET}"
            )
            execute_process(
                COMMAND chmod +x "${GIT_HOOK_TARGET}"
            )
        else()
            execute_process(
                COMMAND ${CMAKE_COMMAND} -E compare_files
                "${GIT_HOOK_SOURCE}" "${GIT_HOOK_TARGET}"
                RESULT_VARIABLE GIT_HOOK_DIFFERS
                OUTPUT_QUIET
                ERROR_QUIET
            )
            if(GIT_HOOK_DIFFERS)
                message(WARNING "Not replacing ${GIT_HOOK_TARGET}: it differs from scripts/hooks/pre-push.")
            endif()
        endif()
    endif()
endif()

# --- Versioning with Git Hash ---
find_package(Git)
if(GIT_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE GIT_HASH
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
endif()

if(GIT_HASH)
    set(FULL_VERSION "${PROJECT_VERSION}+g${GIT_HASH}")
else()
    string(TIMESTAMP BUILD_DATE "%Y%m%d")
    set(FULL_VERSION "${PROJECT_VERSION}+dev${BUILD_DATE}")
endif()

# Scope the git-hash version macro to the files that use it so ccache entries
# for the rest of the codebase stay valid across commits.
set_source_files_properties(
    src/cli/main.cpp
    src/pam/pam_linuxcampam.cpp
    src/service/request_handler.cpp
    PROPERTIES COMPILE_DEFINITIONS "LINUXCAMPAM_VERSION=\"${FULL_VERSION}\""
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DISABLE_WELCOME_MESSAGE "Disable PAM welcome message completely at compile time" OFF)
if(DISABLE_WELCOME_MESSAGE)
    add_compile_definitions(DISABLE_WELCOME_MESSAGE)
    message(STATUS "Compile-time option: PAM welcome message is DISABLED")
endif()

# --- Security Hardening ---
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(
        -Wall -Wextra -Werror
        -fstack-protector-strong
        -Wformat -Wformat-security
        -Werror=format-security
    )

    # Apply _FORTIFY_SOURCE=2 only if not already set by the distro/environment
    # (e.g. Arch Linux sets _FORTIFY_SOURCE=3 via CXXFLAGS)
    if(NOT CMAKE_C_FLAGS MATCHES "_FORTIFY_SOURCE" AND NOT CMAKE_CXX_FLAGS MATCHES "_FORTIFY_SOURCE")
        add_compile_options(-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2)
    endif()
    # -fPIE is applied per-target to executables only (not the PAM .so module,
    # which needs pure -fPIC to avoid relocation errors with STL internals).
    add_link_options(
        -Wl,-z,relro,-z,now
        $<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:-pie>
    )
endif()

# --- Dependencies ---
# Prioritize local static build of OpenCV 4.12+
set(LOCAL_OPENCV "${CMAKE_SOURCE_DIR}/opencv_static")
if(EXISTS "${LOCAL_OPENCV}/lib/cmake/opencv4/OpenCVConfig.cmake")
    message(STATUS "Using Local Static OpenCV from: ${LOCAL_OPENCV}")
    set(OpenCV_DIR "${LOCAL_OPENCV}/lib/cmake/opencv4")
    set(OpenCV_STATIC ON)
else()
    message(WARNING "Local OpenCV not found at ${LOCAL_OPENCV}. Falling back to system OpenCV (might cause incompatibility).")
endif()
find_package(OpenCV REQUIRED COMPONENTS core videoio imgproc dnn objdetect photo)
find_package(Threads REQUIRED)

# PAM (Usually header-only or simple lib lookup)
find_library(PAM_LIBRARY pam)
find_path(PAM_INCLUDE_DIR security/pam_appl.h)
if(NOT PAM_LIBRARY OR NOT PAM_INCLUDE_DIR)
    message(FATAL_ERROR "PAM library or headers not found. Install libpam0g-dev.")
endif()

find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(HIDAPI IMPORTED_TARGET hidapi-hidraw)
endif()

if(TARGET PkgConfig::HIDAPI)
    message(STATUS "Found system HIDAPI (hidraw)")
    add_library(hidapi_hidraw ALIAS PkgConfig::HIDAPI)
else()
    message(STATUS "System HIDAPI not found, fetching from GitHub...")
    include(FetchContent)
    set(HIDAPI_WITH_LIBUSB OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
      hidapi
      URL https://github.com/libusb/hidapi/archive/refs/tags/hidapi-0.14.0.tar.gz
      URL_HASH SHA256=a5714234abe6e1f53647dd8cba7d69f65f71c558b7896ed218864ffcf405bcbd
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(hidapi)
endif()

# ONNX Runtime finding removed in favor of OpenCV DNN


# JSON (nlohmann/json) - use system if available, else vendored
find_package(nlohmann_json QUIET)

# --- Configuration ---
configure_file(${CMAKE_SOURCE_DIR}/config/config.ini ${CMAKE_BINARY_DIR}/config.ini COPYONLY)

# --- Targets ---

# PAM Module
add_library(pam_linuxcampam SHARED src/pam/pam_linuxcampam.cpp)
target_include_directories(pam_linuxcampam PRIVATE include src/common ${PAM_INCLUDE_DIR})
target_link_libraries(pam_linuxcampam PRIVATE ${PAM_LIBRARY} ${CMAKE_DL_LIBS})
set_target_properties(pam_linuxcampam PROPERTIES PREFIX "") # pam_ modules often don't want strict lib prefix, though standard is usually ok. PAM expects filename to match config.

# Service Core Library (Shared between Service and Tests)
add_library(service_core STATIC
    src/service/auth_engine.cpp
    src/service/deadline_worker.cpp
    src/service/camera.cpp
    src/service/camera_frames.cpp
    src/service/config.cpp
    src/service/pending_clients.cpp
    src/service/request_handler.cpp
    src/service/utils.cpp
    src/PresenceTripwire.cpp
    src/VirtualKeyboard.cpp
    src/HardwareManager.cpp
)
target_include_directories(service_core PUBLIC include src src/common ${OpenCV_INCLUDE_DIRS})
target_link_libraries(service_core PUBLIC 
    ${OpenCV_LIBS} 
    Threads::Threads
    stdc++fs
    hidapi_hidraw
)

if(nlohmann_json_FOUND)
    target_link_libraries(service_core PUBLIC nlohmann_json::nlohmann_json)
endif()

# Auth Service
add_executable(linuxcampamd src/service/main.cpp)
target_link_libraries(linuxcampamd PRIVATE service_core)

# CLI Tool
add_executable(linuxcampam src/cli/main.cpp src/service/utils.cpp)
target_include_directories(linuxcampam PRIVATE include src/pam src/common)
target_link_libraries(linuxcampam PRIVATE stdc++fs)

# Diagnostic Tool
add_executable(check_opencl src/tools/check_opencl.cpp)
target_link_libraries(check_opencl PRIVATE ${OpenCV_LIBS})

# Apply -fPIE to executables only (the PAM .so needs pure -fPIC).
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    foreach(exe_target linuxcampamd linuxcampam check_opencl)
        target_compile_options(${exe_target} PRIVATE -fPIE)
    endforeach()
endif()

# --- Testing ---
enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME SetupConfig COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_setup_config.py)
add_test(NAME BuildOpenCV COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_build_opencv.py)
add_test(NAME InstallScripts COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_install_scripts.py)

include(FetchContent)
# Handle DOWNLOAD_EXTRACT_TIMESTAMP for CMake 3.24+
set(GTEST_DOWNLOAD_ARGS "")
if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.24.0")
  set(GTEST_DOWNLOAD_ARGS DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
endif()

# Try to find system-installed GTest and GMock first
find_package(GTest QUIET)

# Both GTest and GMock targets are required to use the system version
if(TARGET GTest::gtest AND TARGET GTest::gmock)
    message(STATUS "Found system GTest and GMock: ${GTest_VERSION}")
    
    if(NOT TARGET gtest)
        add_library(gtest ALIAS GTest::gtest)
    endif()
    if(NOT TARGET gtest_main)
        add_library(gtest_main ALIAS GTest::gtest_main)
    endif()
    if(NOT TARGET gmock)
        add_library(gmock ALIAS GTest::gmock)
    endif()
    if(NOT TARGET gmock_main AND TARGET GTest::gmock_main)
        add_library(gmock_main ALIAS GTest::gmock_main)
    endif()
else()
    message(STATUS "System GTest/GMock incomplete or missing, fetching from GitHub (archive)...")
    
    # Prevent GTest from installing its files during `cpack` or `make install`
    set(INSTALL_GTEST OFF CACHE BOOL "Disable installation of googletest" FORCE)
    set(INSTALL_GMOCK OFF CACHE BOOL "Disable installation of gmock" FORCE)
    
    # Use archive URL instead of git clone for better robustness against network/proxy issues
    FetchContent_Declare(
      googletest
      URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
      URL_HASH SHA256=1f357c27ca988c3f7c6b4bf68a9395005ac6761f034046e9dde0896e3aba00e4
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(googletest)
endif()

if(TARGET gtest)
    add_executable(linuxcampam_tests
        tests/main.cpp
        tests/test_virtual_keyboard.cpp
        tests/test_auth_config.cpp
        tests/test_model_version.cpp
        tests/test_embeddings.cpp
        tests/test_security.cpp
        tests/test_stability.cpp
        tests/test_camera_detection.cpp
        tests/test_config_detection.cpp
        tests/test_auth_logic.cpp
        tests/test_protocol.cpp
        tests/test_pam_logic.cpp
        tests/test_kde_lockscreen.cpp
        tests/test_config_parsing.cpp
        tests/test_camera.cpp
        tests/test_hardware_manager.cpp
        tests/test_presence_tripwire.cpp
        tests/test_ite8353_parser.cpp
        tests/test_sensor_factory.cpp
        tests/test_scoped_worker.cpp
        tests/test_presence_actions.cpp
        tests/test_deadline_worker.cpp
        tests/test_pending_clients.cpp
        tests/test_request_handler.cpp
        tests/test_camera_frames.cpp
        tests/test_utils.cpp
    )
    
    # The tests link against the service_core library to test internal logic without
    # duplicating compilation units or pulling in the main service entry point.
    target_link_libraries(linuxcampam_tests PRIVATE
        gtest gtest_main gmock
        service_core
        ${CMAKE_DL_LIBS} # test_pam_logic.cpp loads a library as the PAM module does
    )

    # Expose private lockout methods for testing.
    target_compile_definitions(linuxcampam_tests PRIVATE UNIT_TESTING)
    add_executable(deadline_worker_fixture tests/deadline_worker_fixture.cpp)
    target_include_directories(deadline_worker_fixture PRIVATE src include)
    target_compile_definitions(linuxcampam_tests PRIVATE
        DEADLINE_WORKER_FIXTURE="$<TARGET_FILE:deadline_worker_fixture>"
        LINUXCAMPAMD_EXECUTABLE="$<TARGET_FILE:linuxcampamd>"
        LINUXCAMPAM_TEST_MODELS_DIR="${CMAKE_SOURCE_DIR}/models")
    add_dependencies(linuxcampam_tests deadline_worker_fixture linuxcampamd)
    
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(linuxcampam_tests PRIVATE -fPIE)
    endif()
    add_test(NAME UnitTests COMMAND linuxcampam_tests)

    set(PAM_IT_DIR ${CMAKE_BINARY_DIR}/pam_it)

    add_library(pam_linuxcampam_it MODULE src/pam/pam_linuxcampam.cpp)
    target_include_directories(pam_linuxcampam_it PRIVATE
        include src/common ${PAM_INCLUDE_DIR})
    target_link_libraries(pam_linuxcampam_it PRIVATE ${PAM_LIBRARY} ${CMAKE_DL_LIBS})
    target_compile_definitions(pam_linuxcampam_it PRIVATE
        LINUXCAMPAM_TEST_PAM_DIR="${PAM_IT_DIR}"
        LINUXCAMPAM_TEST_SOCKET_PATH="${PAM_IT_DIR}/socket"
        LINUXCAMPAM_TEST_CONFIG_PATH="${PAM_IT_DIR}/config.ini"
        LINUXCAMPAM_TEST_LOGIND_LIBRARY="${PAM_IT_DIR}/modules/fake_logind.so")

    add_library(pam_fake_kwallet MODULE tests/pam_it/pam_fake_kwallet.cpp)
    add_library(pam_fake_unix MODULE tests/pam_it/pam_fake_unix.cpp)
    # Answers for the PAM module in place of libsystemd, see fake_logind.cpp.
    add_library(fake_logind MODULE tests/pam_it/fake_logind.cpp)
    set_target_properties(pam_linuxcampam_it pam_fake_kwallet pam_fake_unix fake_logind
        PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY ${PAM_IT_DIR}/modules)
    set_target_properties(pam_fake_kwallet PROPERTIES OUTPUT_NAME pam_kwallet5)
    target_link_libraries(pam_fake_kwallet PRIVATE ${PAM_LIBRARY})
    target_link_libraries(pam_fake_unix PRIVATE ${PAM_LIBRARY})

    add_executable(pam_integration_tests tests/pam_it/test_kde_flow.cpp)
    # The test program defines getpwnam_r() for the PAM module that is loaded
    # into it, so its symbols must be exported to that module.
    set_target_properties(pam_integration_tests PROPERTIES ENABLE_EXPORTS ON)
    target_link_libraries(pam_integration_tests PRIVATE
        gtest gtest_main ${PAM_LIBRARY} Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_definitions(pam_integration_tests PRIVATE
        PAM_IT_DIR="${PAM_IT_DIR}")
    add_dependencies(pam_integration_tests
        pam_linuxcampam_it pam_fake_kwallet pam_fake_unix fake_logind)
    add_test(NAME PamIntegration COMMAND pam_integration_tests)
endif()

# --- Install Targets ---
include(GNUInstallDirs)
set(LINUXCAMPAM_SYSTEMD_UNIT_DIR "/lib/systemd/system" CACHE PATH
    "Directory for the LinuxCamPAM systemd service")
option(INSTALL_PAM_AUTH_UPDATE_PROFILE "Install the Debian pam-auth-update profile" ON)

install(TARGETS linuxcampamd linuxcampam check_opencl
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(TARGETS pam_linuxcampam
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/security
)

# --- Install Config and Models ---
install(CODE "
  if(NOT EXISTS \"\$ENV{DESTDIR}/etc/linuxcampam/config.ini\")
    file(INSTALL DESTINATION \"/etc/linuxcampam\" TYPE FILE
         FILES \"${CMAKE_SOURCE_DIR}/config/config.ini\")
  endif()
")

install(DIRECTORY ${CMAKE_SOURCE_DIR}/models/
    DESTINATION /usr/share/linuxcampam/models
    FILES_MATCHING PATTERN "*.onnx"
)

if(INSTALL_PAM_AUTH_UPDATE_PROFILE)
    install(FILES ${CMAKE_SOURCE_DIR}/config/linuxcampam_pam_profile
        DESTINATION /usr/share/pam-configs
        RENAME linuxcampam
    )
endif()
configure_file(${CMAKE_SOURCE_DIR}/scripts/linuxcampam.service.in
    ${CMAKE_BINARY_DIR}/linuxcampam.service @ONLY)
install(FILES ${CMAKE_BINARY_DIR}/linuxcampam.service
    DESTINATION ${LINUXCAMPAM_SYSTEMD_UNIT_DIR}
)

install(PROGRAMS ${CMAKE_SOURCE_DIR}/scripts/setup_config.sh
    DESTINATION bin
    RENAME linuxcampam-setup-config
)

# The IR emitter installer that linuxcampam-setup-config offers to run. The
# destination is the fixed directory that the script looks in, for every prefix.
install(PROGRAMS ${CMAKE_SOURCE_DIR}/scripts/install_ir_emitter.sh
    DESTINATION /usr/share/linuxcampam
)

install(PROGRAMS ${CMAKE_SOURCE_DIR}/scripts/detect_opencl.sh
    DESTINATION bin
)

# --- CPack Packaging ---
set(CPACK_PACKAGE_NAME "linuxcampam")
set(CPACK_PACKAGE_VENDOR "Vladimir Orlinski")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Linux PAM Face Authentication Module using OpenCV DNN")
set(CPACK_PACKAGE_DESCRIPTION_FILE "${CMAKE_SOURCE_DIR}/README.md")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/LICENSE")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_CONTACT "contact.github.submerge594@slmails.com")
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Vladimir Orlinski <contact.github.submerge594@slmails.com>")
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/Vladush/LinuxCamPAM")
set(CPACK_DEBIAN_PACKAGE_SECTION "admin")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")

set(CPACK_GENERATOR "DEB")
# Runtime dependencies (not -dev packages) for Ubuntu 24.04
# OpenCV is statically linked, avoiding the need for libopencv-* packages
set(CPACK_DEBIAN_PACKAGE_DEPENDS "libpam0g, libpam-runtime, v4l-utils, libatomic1, libhidapi-hidraw0")
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "rocm-opencl-runtime | intel-opencl-icd | nvidia-opencl-icd-340 | nvidia-opencl-icd")

set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA "${CMAKE_SOURCE_DIR}/debian/postinst;${CMAKE_SOURCE_DIR}/debian/prerm;${CMAKE_SOURCE_DIR}/debian/postrm;${CMAKE_SOURCE_DIR}/debian/preinst;${CMAKE_SOURCE_DIR}/packaging/cpack/conffiles")
set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION ON)

# Man pages installation (dynamic generation)
find_program(PANDOC_EXECUTABLE pandoc)
if(PANDOC_EXECUTABLE)
    # Define custom target to generate man pages
    add_custom_target(generate_man_pages ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_SOURCE_DIR}/docs/man/generated
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_man_pages.sh
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Generating man pages..."
    )

    # Note: installation is evaluated at CMake configure time, thus it must
    # specify the expected generated files explicitly since globs might be empty
    set(MAN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/docs/man/generated")
    install(FILES
        "${MAN_DIR}/linuxcampam.1"
        DESTINATION "${CMAKE_INSTALL_MANDIR}/man1"
        COMPONENT doc
    )
    install(FILES
        "${MAN_DIR}/linuxcampam.conf.5"
        DESTINATION "${CMAKE_INSTALL_MANDIR}/man5"
        COMPONENT doc
    )
    install(FILES
        "${MAN_DIR}/linuxcampamd.8"
        "${MAN_DIR}/pam_linuxcampam.8"
        DESTINATION "${CMAKE_INSTALL_MANDIR}/man8"
        COMPONENT doc
    )
else()
    message(WARNING "pandoc not found. Man pages will NOT be generated or installed. Please install pandoc.")
endif()

include(CPack)
