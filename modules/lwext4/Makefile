include ../common.gmk

module-dir = $(src)/modules/lwext4
# lwext4 is built in the build directory, with the compiler of the
# architecture being built, so that builds for different architectures
# (or modes) don't share one library.
module_out := $(out)/modules/lwext4

VERSION_MAJOR = 1
VERSION_MINOR = 0
VERSION_PATCH = 0

VERSION = $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_PATCH)

BUILD_TYPE = Release

COMMON_DEFINITIONS =                                      \
	-DCMAKE_BUILD_TYPE=$(BUILD_TYPE)                  \
	-DVERSION_MAJOR=$(VERSION_MAJOR)                  \
	-DVERSION_MINOR=$(VERSION_MINOR)                  \
	-DVERSION_PATCH=$(VERSION_PATCH)                  \
	-DVERSION=$(VERSION)                              \

all: module
module: lwext4

lwext4: $(module_out)/src/liblwext4.so

.PHONY: lwext4

# Pin the lwext4 checkout to an exact commit.  A bare `clone --depth 1` takes
# whatever the remote HEAD happens to be at build time, so two builds of the
# same OSv tree could link different lwext4 revisions and neither would record
# which one.  That makes any ext4 measurement or bug report unreproducible after
# the fork moves.  Override with `make lwext4_commit=<sha>` to test another
# revision.
lwext4_commit?=6f6d8f7c509da696e71e80cc5a59abfc48e4971b

# Fixes not yet in lwext4 or the osvunikernel fork, applied in order to the
# pinned checkout. Each patch says where it comes from; drop it once the
# pinned commit carries the fix. A patch that does not apply fails the build.
lwext4_patches := $(sort $(wildcard $(module-dir)/patches/*.patch))

upstream/lwext4/.git:
	mkdir -p $(module-dir)/upstream && cd $(module-dir)/upstream && \
	git clone https://github.com/osvunikernel/lwext4.git && \
	cd lwext4 && git checkout --detach $(lwext4_commit)

# The stamp records that the patches were applied, so they are applied once
# per checkout. A new or changed patch needs `make clean`, and so do a
# removed patch and a new lwext4_commit, which the stamp does not detect.
upstream/lwext4/.patched: $(lwext4_patches) | upstream/lwext4/.git
	cd $(module-dir)/upstream/lwext4 && \
	if [ -e .patched ]; then \
		echo "lwext4: patches changed; run make clean" >&2; exit 1; \
	fi && \
	for p in $(lwext4_patches); do patch -p1 --forward < $$p || exit 1; done && \
	touch .patched

# When cross-compiling, tell CMake so, and don't let it try to link a test
# executable: liblwext4.so is linked without the standard libraries, but a
# test program would need them for the target. $(gcc-sysroot) points the
# cross-compiler at the target's C library headers and startup files.
ifneq ($(CROSS_PREFIX),)
CROSS_DEFINITIONS =                                       \
	-DCMAKE_SYSTEM_NAME=Linux                         \
	-DCMAKE_SYSTEM_PROCESSOR=$(ARCH_STR)              \
	-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
endif

# lwext4's CMakeLists.txt asks for cmake_minimum_required(VERSION 3.4), and
# CMake 4 refuses to configure projects that claim compatibility with
# anything older than 3.5. CMAKE_POLICY_VERSION_MINIMUM lets it configure
# anyway; older CMake versions at most warn that the variable is unused.
$(module_out)/src/liblwext4.so: upstream/lwext4/.patched
	mkdir -p $(module_out) && cd $(module_out) && rm -f CMakeCache.txt && \
	cmake $(COMMON_DEFINITIONS) $(CROSS_DEFINITIONS) -DCMAKE_C_COMPILER=$(CC) \
		"-DCMAKE_C_FLAGS=$(gcc-sysroot)" "-DCMAKE_SHARED_LINKER_FLAGS=$(gcc-sysroot)" \
		-DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DLIB_ONLY=TRUE -DLWEXT4_BUILD_SHARED_LIB=ON $(module-dir)/upstream/lwext4 && make

clean:
	cd $(module-dir) && rm -rf upstream
