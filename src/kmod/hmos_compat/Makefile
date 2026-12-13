# hmos_compat.ko, built out of tree against the phone's own kernel (see build/build_kmod.sh):
#   make -C <kernel out or source> M=$(pwd) ARCH=arm64 LLVM=1 modules
obj-m += hmos_compat.o
ccflags-y += -Wno-unused-function
