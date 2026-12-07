# ============================================================================
#  PhantomXLearner - the learner command-line program
# ============================================================================
#
#  Trains models, either offline (from files) or online (through NATS).
#  Produces one executable: phantomx-learner.
#
# ============================================================================

# This sub-project has its OWN version, independent of the root PhantomX
# version and of the thinker's version. Bump it when the learner changes.
# Format: MAJOR.MINOR.PATCH (CMake then fills in PhantomXLearner_VERSION_MAJOR,
# PhantomXLearner_VERSION_MINOR and PhantomXLearner_VERSION_PATCH).
project(PhantomXLearner VERSION 1.0.0 LANGUAGES CXX)

# The program's only source file. All the real work lives in phantomx-core;
# main.cpp is just the command-line / NATS front end.
add_executable(phantomx-learner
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
target_link_libraries(phantomx-learner PRIVATE
    phantomx-core
    ${PHANTOMX_TOOLS_LINK_LIBRARIES}
)

# Expose the learner's version to the C++ code as three preprocessor macros.
# These are plain integers, so in main.cpp they can be used like this:
#
#     #define PX_STR_(x) #x
#     #define PX_STR(x)  PX_STR_(x)
#     constexpr const char* kVersion =
#         PX_STR(PHANTOMX_LEARNER_VERSION_MAJOR) "."
#         PX_STR(PHANTOMX_LEARNER_VERSION_MINOR) "."
#         PX_STR(PHANTOMX_LEARNER_VERSION_PATCH);
#
# or, as numbers:   int major = PHANTOMX_LEARNER_VERSION_MAJOR;
target_compile_definitions(phantomx-learner PRIVATE
    PHANTOMX_LEARNER_VERSION_MAJOR=${PhantomXLearner_VERSION_MAJOR}
    PHANTOMX_LEARNER_VERSION_MINOR=${PhantomXLearner_VERSION_MINOR}
    PHANTOMX_LEARNER_VERSION_PATCH=${PhantomXLearner_VERSION_PATCH}
)
