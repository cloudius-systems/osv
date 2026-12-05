src = $(shell readlink -f ../..)
module-dir = $(src)/modules/libnfs

# The NFS module uses libnfs's API from before libnfs 6.0.0, which changed
# the order of the arguments of nfs_pread() and nfs_pwrite(). 5.0.3 doesn't
# build with GCC 14 and later (it calls writev() without declaring it).
version = 5.0.2

all: module
module: libnfs

libnfs: upstream/libnfs/lib/libnfs.so.$(version)

.PHONY: libnfs

upstream/libnfs/.git:
	mkdir -p $(module-dir)/upstream && cd $(module-dir)/upstream && \
	git clone --depth 1 --branch libnfs-$(version) https://github.com/sahlberg/libnfs.git

upstream/libnfs/lib/libnfs.so.$(version): | upstream/libnfs/.git
	cd $(module-dir)/upstream/libnfs && \
	cmake -DCMAKE_POLICY_VERSION_MINIMUM=3.5 . && make

clean:
	cd $(module-dir) && rm -rf upstream
