# generate_version.cmake — runs in script mode (-P) at BUILD time
# Produces build_version.h with fresh git metadata on every build.
# configure_file() only writes if content changed, preventing unnecessary recompilation.

find_package(Git QUIET)

# Read version.txt
if(EXISTS "${SRC_DIR}/version.txt")
    file(STRINGS "${SRC_DIR}/version.txt" PROJECT_VER)
else()
    set(PROJECT_VER "unknown")
endif()

# Git metadata — runs fresh every build
set(GIT_TAG "unknown")
set(GIT_SHA "unknown")
set(GIT_BRANCH "unknown")

# CI sets BUILD_GIT_TAG_OVERRIDE to the exact release tag so the embedded
# version matches the published release, even though the git tag is created
# after the build and the tree may be dirty. Local/dev builds fall back to
# git describe.
if(DEFINED ENV{BUILD_GIT_TAG_OVERRIDE} AND NOT "$ENV{BUILD_GIT_TAG_OVERRIDE}" STREQUAL "")
    set(GIT_TAG "$ENV{BUILD_GIT_TAG_OVERRIDE}")
endif()

if(GIT_FOUND)
    if(GIT_TAG STREQUAL "unknown")
        execute_process(
            COMMAND ${GIT_EXECUTABLE} describe --tags --always --dirty
            WORKING_DIRECTORY ${SRC_DIR}
            OUTPUT_VARIABLE GIT_TAG
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
    endif()
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        WORKING_DIRECTORY ${SRC_DIR}
        OUTPUT_VARIABLE GIT_SHA
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --abbrev-ref HEAD
        WORKING_DIRECTORY ${SRC_DIR}
        OUTPUT_VARIABLE GIT_BRANCH
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
endif()

# Upstream base tag: the original repository's release this fork was based on.
# Used only to notify about upstream updates; the installable OTA target comes
# from this fork's own releases. The tracked file names the upstream release the
# fork has actually merged, so update it when merging upstream. CI may override
# it for one-off builds.
set(UPSTREAM_BASE_TAG "unknown")
if(DEFINED ENV{BUILD_UPSTREAM_BASE_TAG_OVERRIDE} AND NOT "$ENV{BUILD_UPSTREAM_BASE_TAG_OVERRIDE}" STREQUAL "")
    set(UPSTREAM_BASE_TAG "$ENV{BUILD_UPSTREAM_BASE_TAG_OVERRIDE}")
elseif(EXISTS "${SRC_DIR}/upstream_base.txt")
    file(STRINGS "${SRC_DIR}/upstream_base.txt" UPSTREAM_BASE_TAG LIMIT_COUNT 1)
endif()

if(UPSTREAM_BASE_TAG STREQUAL "unknown")
    if(NOT GIT_TAG STREQUAL "unknown")
        set(UPSTREAM_BASE_TAG "${GIT_TAG}")
    else()
        set(UPSTREAM_BASE_TAG "${PROJECT_VER}")
    endif()
endif()
string(STRIP "${UPSTREAM_BASE_TAG}" UPSTREAM_BASE_TAG)
if(UPSTREAM_BASE_TAG STREQUAL "")
    set(UPSTREAM_BASE_TAG "unknown")
endif()

# Only writes the file if content actually changed
configure_file(
    ${SRC_DIR}/main/build_version.h.in
    ${DST_DIR}/build_version.h
    @ONLY
)
