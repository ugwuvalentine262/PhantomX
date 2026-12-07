# ============================================================================
#  PhantomXThinker - the thinker command-line program
# ============================================================================
#
#  Serves predictions through NATS using a loaded model.
#  Produces one executable: phantomx-thinker.
#
# ============================================================================

# This sub-project has its OWN version, independent of the root PhantomX
# version and of the learner's version. Bump it when the thinker changes.
# Format: MAJOR.MINOR.PATCH (CMake then fills in PhantomXThinker_VERSION_MAJOR,
# PhantomXThinker_VERSION_MINOR and PhantomXThinker_VERSION_PATCH).
project(PhantomXThinker VERSION 1.0.0 LANGUAGES CXX)

# The program's only source file. All the real work lives in phantomx-core;
# main.cpp is just the NATS service front end.
add_executable(phantomx-thinker
    main.cpp
)

# Link against:
#   phantomx-core                   - the PhantomX library. Linking it also
#                                     gives this target the core's public
#                                     include folder and its C++20 requirement.
#   PHANTOMX_TOOLS_LINK_LIBRARIES   - NATS, OpenSSL and the platform libraries
#                                     (built in src/tools/CMakeLists.txt).
#
# The shared common/ include folder was already added by src/tools/CMakeLists.txt.
#
# Because phantomx-core is a static library, the linker only copies the parts
# the thinker actually uses, so the learner's training code is left out.
target_link_libraries(phantomx-thinker PRIVATE
    phantomx-core
    ${PHANTOMX_TOOLS_LINK_LIBRARIES}
)

# Expose the thinker's version to the C++ code as three preprocessor macros.
# These are plain integers, so in main.cpp they can be used like this:
#
#     #define PX_STR_(x) #x
#     #define PX_STR(x)  PX_STR_(x)
#     constexpr const char* kVersion =
#         PX_STR(PHANTOMX_THINKER_VERSION_MAJOR) "."
#         PX_STR(PHANTOMX_THINKER_VERSION_MINOR) "."
#         PX_STR(PHANTOMX_THINKER_VERSION_PATCH);
#
# or, as numbers:   int major = PHANTOMX_THINKER_VERSION_MAJOR;
target_compile_definitions(phantomx-thinker PRIVATE
    PHANTOMX_THINKER_VERSION_MAJOR=${PhantomXThinker_VERSION_MAJOR}
    PHANTOMX_THINKER_VERSION_MINOR=${PhantomXThinker_VERSION_MINOR}
    PHANTOMX_THINKER_VERSION_PATCH=${PhantomXThinker_VERSION_PATCH}
)
