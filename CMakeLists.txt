cmake_minimum_required(VERSION 3.20)

# ============================================================================
#  PhantomX build configuration
# ============================================================================
#
#  This project produces two command-line programs:
#
#    phantomx-learner  - trains models, offline or through NATS;
#    phantomx-thinker  - serves predictions through NATS.
#
#  Both programs use the same model/data implementation files, but each has a
#  different algorithm-side main/helper implementation. Keeping the source
#  lists explicit below makes it difficult to accidentally link the learner
#  implementation into the thinker, or vice versa.
#
#  Dependencies
#  ------------
#
#  The repository contains the JSON and SHA-256 headers it uses, but it does
#  not contain the NATS C library or OpenSSL. Configure with an installed NATS
#  C static library and an OpenSSL installation. Examples:
#
#    cmake -S . -B build \
#      -DNATS_ROOT=/path/to/nats.c/build \
#      -DOPENSSL_ROOT_DIR=/path/to/openssl
#
#  If dependencies are installed outside the platform's normal search paths,
#  pass explicit, platform-appropriate paths:
#
#    cmake -S . -B build -G Ninja \
#      -DCMAKE_PREFIX_PATH=/path/to/nats \
#      -DNATS_ROOT=/path/to/nats \
#      -DOPENSSL_ROOT_DIR=/path/to/openssl
#
#  Static-linking note
#  -------------------
#
#  `OPENSSL_USE_STATIC_LIBS` is enabled before find_package(OpenSSL). NATS is
#  loaded through the CMake package exported by nats.c, which provides the
#  `cnats::nats_static` target. That target itself declares its OpenSSL SSL,
#  OpenSSL Crypto, and Threads dependencies.
#
# ============================================================================

project(PhantomX VERSION 1.0 LANGUAGES CXX)

# The source uses C++17-compatible features, but C++20 is the supported build
# mode. Requiring the standard prevents a compiler from silently selecting an
# older language mode with subtly different library behavior.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Make the build tree easier to understand when configuring from a clean copy.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# -----------------------------------------------------------------------------
# Compiler diagnostics
# -----------------------------------------------------------------------------

if(MSVC)
    # /W4 gives useful diagnostics without turning third-party headers into
    # fatal errors. /permissive- asks MSVC to follow standard C++ more closely.
    add_compile_options(/W4 /permissive-)
else()
    # These warnings are especially useful in the serialization and concurrency
    # code. They are warnings, not errors, because compiler versions differ in
    # how aggressively they diagnose third-party header code.
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# -----------------------------------------------------------------------------
# OpenSSL: require the static TLS dependencies before finding NATS
# -----------------------------------------------------------------------------

# This variable is documented by CMake's FindOpenSSL module. Setting it before
# find_package asks the module to prefer static libraries over shared ones.
set(OPENSSL_USE_STATIC_LIBS TRUE CACHE BOOL
    "Prefer static OpenSSL libraries for PhantomX" FORCE)

find_package(OpenSSL REQUIRED COMPONENTS SSL Crypto)

if(NOT TARGET OpenSSL::SSL OR NOT TARGET OpenSSL::Crypto)
    message(FATAL_ERROR
        "OpenSSL was found, but its SSL/Crypto imported targets are missing. "
        "Install the OpenSSL development package and set OPENSSL_ROOT_DIR if "
        "the installation is not on CMake's search path.")
endif()

message(STATUS "PhantomX: OpenSSL SSL target = OpenSSL::SSL")
message(STATUS "PhantomX: OpenSSL Crypto target = OpenSSL::Crypto")

# Threads are needed by the NATS client and by the learner's online condition
# variable/callback design. CMake chooses the correct platform implementation.
find_package(Threads REQUIRED)

# -----------------------------------------------------------------------------
# NATS C static library discovery through the installed CMake package
# -----------------------------------------------------------------------------

# nats.c installs `cnats-config.cmake`, which exports the static target
# `cnats::nats_static`. NATS_ROOT is optional; when supplied, adding it to
# CMAKE_PREFIX_PATH lets find_package locate that installed package without
# requiring the caller to repeat the prefix separately.
set(NATS_ROOT "" CACHE PATH
    "Install prefix containing lib/cmake/cnats/cnats-config.cmake")
if(NATS_ROOT)
    list(PREPEND CMAKE_PREFIX_PATH "${NATS_ROOT}")
endif()

find_package(cnats CONFIG REQUIRED)

if(NOT TARGET cnats::nats_static)
    message(FATAL_ERROR
        "The installed nats.c CMake package was found, but it does not export "
        "cnats::nats_static. Rebuild/install nats.c with its static library "
        "and CMake export targets enabled.")
endif()

message(STATUS "PhantomX: NATS target = cnats::nats_static")

# -----------------------------------------------------------------------------
# Shared PhantomX implementation
# -----------------------------------------------------------------------------

set(PHANTOMX_COMMON_SOURCES
    src/configuration.cpp
    src/dataset.cpp
    src/decision_tree.cpp
    src/boost.cpp
)

set(PHANTOMX_COMMON_INCLUDE_DIRS
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# Common model/data code is kept in a library so the two executables do not
# duplicate it and so link errors identify missing implementation files.
add_library(phantomx-core STATIC ${PHANTOMX_COMMON_SOURCES})
target_include_directories(phantomx-core PUBLIC ${PHANTOMX_COMMON_INCLUDE_DIRS})
target_compile_features(phantomx-core PUBLIC cxx_std_20)

# -----------------------------------------------------------------------------
# Platform libraries required by static NATS/OpenSSL
# -----------------------------------------------------------------------------

set(PHANTOMX_PLATFORM_LIBRARIES Threads::Threads)

if(WIN32)
    # NATS uses Winsock. Static OpenSSL/NATS builds may also require these
    # Windows system libraries depending on how the dependency was compiled.
    list(APPEND PHANTOMX_PLATFORM_LIBRARIES
        ws2_32
        advapi32
        crypt32
        bcrypt
    )
elseif(UNIX)
    # dl is needed by some Unix OpenSSL/NATS builds; CMAKE_DL_LIBS is empty on
    # platforms where it is not needed.
    if(CMAKE_DL_LIBS)
        list(APPEND PHANTOMX_PLATFORM_LIBRARIES ${CMAKE_DL_LIBS})
    endif()
endif()

set(PHANTOMX_TLS_LIBRARIES
    OpenSSL::SSL
    OpenSSL::Crypto
)

# -----------------------------------------------------------------------------
# Learner executable
# -----------------------------------------------------------------------------

add_executable(phantomx-learner
    src/learner/main.cpp
    src/learner/boost.cpp
    src/learner/decision_tree.cpp
    src/learner/objective.cpp
    # boost::evaluate(), which is used by the learner while growing the
    # ensemble, delegates to the thinker implementation. These two files are
    # therefore required even in the learner executable.
    src/thinker/boost.cpp
    src/thinker/decision_tree.cpp
)

target_include_directories(phantomx-learner PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/learner"
)

target_link_libraries(phantomx-learner PRIVATE
    phantomx-core
    cnats::nats_static
    ${PHANTOMX_TLS_LIBRARIES}
    ${PHANTOMX_PLATFORM_LIBRARIES}
)

# -----------------------------------------------------------------------------
# Thinker executable
# -----------------------------------------------------------------------------

add_executable(phantomx-thinker
    src/thinker/main.cpp
    src/thinker/boost.cpp
    src/thinker/decision_tree.cpp
)

target_include_directories(phantomx-thinker PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/thinker"
)

target_link_libraries(phantomx-thinker PRIVATE
    phantomx-core
    cnats::nats_static
    ${PHANTOMX_TLS_LIBRARIES}
    ${PHANTOMX_PLATFORM_LIBRARIES}
)

# -----------------------------------------------------------------------------
# Final configure-time summary
# -----------------------------------------------------------------------------

message(STATUS "")
message(STATUS "PhantomX configuration complete")
message(STATUS "  C++ standard: C++${CMAKE_CXX_STANDARD}")
message(STATUS "  Output directory: ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
message(STATUS "  Targets: phantomx-learner, phantomx-thinker")
message(STATUS "  NATS: static library requested")
message(STATUS "  OpenSSL: static libraries requested")
message(STATUS "")
