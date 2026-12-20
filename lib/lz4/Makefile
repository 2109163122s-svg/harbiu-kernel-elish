# SPDX-License-Identifier: GPL-2.0-only
ccflags-y += -O3 \
    -Wframe-larger-than=131072 \
    -DLZ4_FREESTANDING=1 \
    -DLZ4_FAST_DEC_LOOP=1

obj-$(CONFIG_LZ4) += lz4.o
ifeq ($(CONFIG_ARM64)$(CONFIG_KERNEL_MODE_NEON)$(CONFIG_EROFS_FS),yyy)
obj-y += lz4armv8/lz4accel.o lz4armv8/lz4armv8.o
endif
obj-$(CONFIG_LZ4HC) += lz4hc.o