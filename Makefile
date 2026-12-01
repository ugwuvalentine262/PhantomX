# ============================================================================
#  PhantomX one-command build
# ============================================================================
#
#  The default target intentionally performs both CMake steps in one command:
#
#      make
#
#  1. Configure the project and generate the build files.
#  2. Build both phantomx-learner and phantomx-thinker.
#
#  The second step runs only when the first one succeeds because the commands
#  are joined with `&&`. This means a missing dependency produces the CMake
#  diagnostic instead of a confusing compiler/linker error afterward.
#
#  The defaults match the installed MSYS2 UCRT64 dependencies used for this
#  project. Every path can be overridden on the make command line, for example:
#
#      make NATS_ROOT=D:/deps/nats OPENSSL_ROOT_DIR=D:/deps/openssl
#
#  `CMAKE_PREFIX_PATH` must contain the installation prefix that contains
#  lib/cmake/cnats/cnats-config.cmake. The CMake file then obtains the static
#  NATS target (`cnats::nats_static`) through find_package(cnats CONFIG).
#
# ============================================================================

# The CMake executable. Override this when more than one CMake is installed.
CMAKE ?= cmake

# Ninja is the generator used by the verified MSYS2 build.
CMAKE_GENERATOR ?= Ninja

# Where CMake places generated files and the final binaries.
BUILD_DIR ?= build

# Release is appropriate for the command-line services. Override with
# CMAKE_BUILD_TYPE=Debug while investigating a problem.
CMAKE_BUILD_TYPE ?= Release

# Installed dependency prefix. These defaults match the user's environment.
NATS_ROOT ?= C:/msys64/ucrt64
OPENSSL_ROOT_DIR ?= C:/msys64/ucrt64
CMAKE_PREFIX_PATH ?= C:/msys64/ucrt64

.PHONY: build

# Configure and build in one invocation. The line must begin with a tab.
build:
	$(CMAKE) -S . -B "$(BUILD_DIR)" -G "$(CMAKE_GENERATOR)" -DCMAKE_BUILD_TYPE=$(CMAKE_BUILD_TYPE) -DCMAKE_PREFIX_PATH="$(CMAKE_PREFIX_PATH)" -DNATS_ROOT="$(NATS_ROOT)" -DOPENSSL_ROOT_DIR="$(OPENSSL_ROOT_DIR)" -DOPENSSL_USE_STATIC_LIBS=TRUE && $(CMAKE) --build "$(BUILD_DIR)" --parallel
