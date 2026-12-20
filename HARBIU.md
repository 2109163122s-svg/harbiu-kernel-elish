# Harbiu for elish

This tree contains the source for the Xiaomi Pad 5 Pro 11-inch Wi-Fi
(elish) kernel build `4.19.325-cip136-st20-harbiu.1.1.0-rc.1-20261130`.
This release candidate was tested on the `OS4.0.6.10.XLZCNXM` v47-r6
slim build. It inherits the `/proc/mv` and SoundTrigger LSM changes from
#10. The earlier #10 build was tested on the NODE54 HyperOS
`OS4.0.4.7.XLZCNXM` port.

The original source checkout was shallow. The initial commit preserves
the source tree at local compatibility commit
`c142c5cd906ac4668692629d4a35a35e4c4e5431`. Its upstream sources are
[LineageOS 24.0](https://github.com/LineageOS/android_kernel_xiaomi_sm8250/commit/6b34d24765327d746074c8e53b5ad0d24a51acc7)
and [Android 17 Aptusitu](https://github.com/Kamilek655/android_kernel_xiaomi_sm8250_kamilek655/commit/e1eaf6379deee670d45d041d0ebe4e53995c69f9).

## Build

Use ZyC Clang/LLD 16.0.6 (LLVM commit `7cbf1a2591520c2491aa35339f227775f4d3adf6`)
and put its tools and the AArch64 and ARM cross toolchains on `PATH`.
The checked-in `harbiu_1126_defconfig` is the saved #10 build
configuration. RC.1 uses the same options with its own local version
suffix. In the MIUI elish build, the kernel embeds the stock elish
configuration for IKCONFIG via `kernel/Makefile`.
From the source root, run with Bash.

```bash
out="$PWD/out-harbiu"
mkdir -p "$out"
sed 's/^CONFIG_LOCALVERSION="-harbiu-1126"$/CONFIG_LOCALVERSION="-harbiu.1.1.0-rc.1-20261130"/' \
  arch/arm64/configs/harbiu_1126_defconfig > "$out/.config"
export LOCALVERSION=
export KBUILD_BUILD_USER=harbiu KBUILD_BUILD_HOST=elish
args=(
  ARCH=arm64 SUBARCH=arm64 "O=$out" CC=clang HOSTCC=clang
  CLANG_TRIPLE=aarch64-linux-gnu- CROSS_COMPILE=aarch64-linux-gnu-
  CROSS_COMPILE_ARM32=arm-linux-gnueabi- CROSS_COMPILE_COMPAT=arm-linux-gnueabi-
  LD=ld.lld AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump
  STRIP=llvm-strip
)
make "${args[@]}" olddefconfig
make "${args[@]}" -j"$(nproc)" Image modules
```

The tested kernel came from `arch/arm64/boot/Image` in the build output.
The boot image also needs the matching ROM's ramdisk and boot chain.

## Validation and rollback

- The checked RC.1 build matches 13,970 exported symbol CRCs and types
  from the #10 reference.
- A temporary boot completed about 27 minutes unplugged, with 13
  successful suspend cycles and no resume failures. The device
  reconnected to USB in the same boot.
- The same image was written to slot A and verified after a normal
  reboot.
- The tested v47-r6 boot image has SHA-256
  `12c4cfb9224975f5ed8218c09121b6ef2f56bc29c5233eb457eaf3c0ec712a45`.
- Keep the original v47-r6 #10 boot image for rollback. Its SHA-256 is
  `d2698089816db4bb0fe8fef98d6e07342cb4930c3a0b3f2f9fe19cff507f3792`,
  and its source is commit `e72d14384`.
