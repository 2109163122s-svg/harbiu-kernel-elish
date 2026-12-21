#!/usr/bin/env bash
# Compile V8 with the existing protections, without building a flash package.
set -euo pipefail
toolchain="${HOME}/zyc-clang/bin"
test -x "$toolchain/clang"
# Validate the pinned toolchain archive already downloaded by the original workflow.
printf '%s  %s\n' '01b93913cc2be6c3a68f3d01239cedeab8b83486efd6c80c175eb600b7026cc7' "$HOME/zyc-clang/Clang-16.0.6-20260510.tar.gz" | sha256sum -c -
export PATH="$toolchain:$PATH"
export CCACHE_DIR="${HOME}/.cache/ccache_mikernel"
export CCACHE_COMPILERCHECK=content
mkdir -p "$CCACHE_DIR" "$HOME/toolchain-libs"
for deb in \
    "https://archive.ubuntu.com/ubuntu/pool/main/libx/libxml2/libxml2_2.9.13+dfsg-1ubuntu0.14_amd64.deb" \
    "https://archive.ubuntu.com/ubuntu/pool/main/i/icu/libicu70_70.1-2ubuntu1.2_amd64.deb"; do
    file="${RUNNER_TEMP:-/tmp}/$(basename "$deb")"
    curl -fsSL -o "$file" "$deb"
    dpkg-deb -x "$file" "$HOME/toolchain-libs"
done
export LD_LIBRARY_PATH="$HOME/toolchain-libs/usr/lib/x86_64-linux-gnu:$HOME/toolchain-libs/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# Keep the same Baseband Guard component as the established elish build.
# Pin the dependency, and run its setup only in CI's disposable source checkout.
bbg_ref=48d9fdea643bcb41d204541400e9d8656b97a54f
test ! -e Baseband-guard
git init -q Baseband-guard
git -C Baseband-guard remote add origin https://github.com/vc-teahouse/Baseband-guard
git -C Baseband-guard fetch --depth=1 origin "$bbg_ref"
git -C Baseband-guard checkout -q --detach FETCH_HEAD
test "$(git -C Baseband-guard rev-parse HEAD)" = "$bbg_ref"
sh ./Baseband-guard/setup.sh "$bbg_ref"
sed -i '/^config LSM$/,/^help$/{ /^[[:space:]]*default/ { /baseband_guard/! s/selinux/selinux,baseband_guard/ } }' security/Kconfig

args=(ARCH=arm64 SUBARCH=arm64 O=out "CC=ccache clang" HOSTCC=clang
      CLANG_TRIPLE=aarch64-linux-gnu- CROSS_COMPILE=aarch64-linux-gnu-
      CROSS_COMPILE_ARM32=arm-linux-gnueabi- CROSS_COMPILE_COMPAT=arm-linux-gnueabi-
      LD=ld.lld AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip)
make "${args[@]}" elish_defconfig
scripts/config --file out/.config -d THINLTO -d SECURITY_SELINUX_AVC_STATS -e BBG -d KSU -d KPM -d CFI_PERMISSIVE -d PAGE_REPORTING -d FUSE_BPF
make "${args[@]}" olddefconfig
require_enabled=(
    TCP_CONG_BBR2 F2FS_FS_COMPRESSION MQ_IOSCHED_DEADLINE XIAOMI_MIUI
    STACKPROTECTOR_STRONG CFI_CLANG SECURITY_SELINUX BBG BLK_CGROUP_IOCOST BLK_CGROUP_IOPRIO RCU_LAZY
    TRANSPARENT_HUGEPAGE TRANSPARENT_HUGEPAGE_MADVISE IOSCHED_BFQ BFQ_GROUP_IOSCHED
    MQ_IOSCHED_KYBER MQ_IOSCHED_ADIOS CRYPTO_ZSTD THP_SWAP MEMCOMP LRU_GEN LRU_GEN_ENABLED
    DAMON DAMON_VADDR DAMON_PADDR DAMON_SYSFS DAMON_RECLAIM DAMON_LRU_SORT
    REKERNEL REKERNEL_NETWORK IOSCHED_DEADLINE BOEFFLA_WL_BLOCKER MI_LAUNCH_BOOST FSCK_BOOST TCP_CONG_ROCCET
    MQ_IOSCHED_SSG MQ_IOSCHED_SSG_CGROUP SLIM_WALT CFS_BANDWIDTH F2FS_APPBOOST
    CPU_FREQ_GOV_SCHEDUTIL CPU_FREQ_GOV_RTX_XZR CPU_FREQ_GOV_WALT
    LUNAR_ZSMALLOC_OPT LUNAR_ZSMALLOC_OPT_X2
)
for feature in "${require_enabled[@]}"; do
    grep -qx "CONFIG_${feature}=y" out/.config || { echo "Missing $feature" >&2; exit 1; }
done
grep -qx 'CONFIG_UCLAMP_BUCKETS_COUNT=20' out/.config
if grep -Eq '^CONFIG_(THINLTO|SECURITY_SELINUX_AVC_STATS|KSU|KPM|PAGE_REPORTING|CFI_PERMISSIVE)=[ym]$' out/.config; then
    echo "Unexpected root, page reporting or permissive CFI configuration" >&2
    exit 1
fi
if grep -Eq '^CONFIG_FUSE_BPF=[ym]$' out/.config; then
    echo "FUSE_BPF must stay disabled (breaks /Android/data on FUSE)" >&2
    exit 1
fi
make "${args[@]}" -j"$(nproc)" -k drivers/gpu/msm/kgsl_pwrscale.o net/ipv4/tcp_plb.o net/ipv4/tcp_bbr2.o net/ipv4/sysctl_net_ipv4.o net/ipv4/tcp_ipv4.o fs/f2fs/file.o mm/memory.o mm/filemap.o mm/vmscan.o drivers/android/binder.o block/mq-deadline.o fs/f2fs/segment.o fs/f2fs/sysfs.o fs/f2fs/checkpoint.o fs/proc/task_mmu.o block/blk-iocost.o block/blk-cgroup.o block/blk-core.o \
    kernel/rcu/tree.o block/adios.o block/bfq-iosched.o block/kyber-iosched.o fs/fuse/ \
    mm/huge_memory.o mm/khugepaged.o mm/memcomp.o mm/swapfile.o kernel/sched/cpufreq_schedutil.o \
    kernel/sched/cpufreq_rtx_xzr.o kernel/sched/cpufreq_walt.o kernel/sched/walt.o
make "${args[@]}" -j"$(nproc)"
test -s out/arch/arm64/boot/Image
mkdir -p v8-validation
cp out/arch/arm64/boot/Image v8-validation/Image
cp out/.config v8-validation/kernel.config
git rev-parse HEAD > v8-validation/source-commit.txt
cat > v8-validation/README.txt <<'V8README'
Compile-only verification, not a flash package. Image is a raw kernel,
with no boot image, signing keys, installer, ramdisk or root payload.
CFI enforcing, SELinux and Baseband Guard retained. No KernelSU added.
V8README
(cd v8-validation && sha256sum Image kernel.config source-commit.txt > SHA256SUMS)
# The already authorized build workflow collects ZIPs. This one contains only build files.
(cd v8-validation && zip -q -0 "../elish-V8-FullLTO-CI-VERIFICATION-NOT-FLASHABLE.zip" Image kernel.config source-commit.txt SHA256SUMS README.txt)
