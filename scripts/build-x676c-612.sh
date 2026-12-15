#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

devices=$(realpath "$(dirname "$0")/..")
workspace=$(realpath -m "${1:?pass a build directory}")
jobs=${JOBS:-$(nproc)}
gki="$workspace/gki"
ack="$workspace/common"
out="$workspace/out"
vendor="$workspace/vendor/mediatek/kernel_modules"
dist="$workspace/dist"
build_id=16901051
ack_revision=7cc7455426123221ba503e4251c3e829baf3a56c
clang_revision=77c95e8253c2c82ffd4fee92c0ad9f5ac1e8ca04
vendor_revision=d2b52a6c956fbefde22aef4df69edbc1e3144c3a
base="https://ci.android.com/builds/submitted/$build_id/kernel_aarch64/latest/raw"

download() {
    local url=$1 file=$2 hash=${3:-}
    if [[ ! -s "$file" ]]; then
        echo "Fetching ${file##*/}"
        curl --fail --silent --show-error --location --retry 2 --retry-max-time 1200 \
            --connect-timeout 15 --max-time 900 "$url" -o "$file.part"
        mv "$file.part" "$file"
    fi
    if [[ -n "$hash" ]]; then
        printf '%s  %s\n' "$hash" "$file" | sha256sum -c
    fi
}

mkdir -p "$gki" "$out" "$ack" "$workspace/clang" "$dist"/{modules,gki-modules,third-party} "$(dirname "$vendor")"
download "$base/Image.gz" "$gki/Image.gz" 99885297bef439c252be77ba72a2feebd334981a4e0c15bd7df49a4d52d3e3e4
download "$base/kernel-headers.tar.gz" "$gki/kernel-headers.tar.gz" f44fc5dfc29af0b1bc0395140ec95edfd073661d5c19a41a67d2ee6084abc995
download "$base/kernel_aarch64_filegroup_decl.tar.gz" "$gki/ddk.tar.gz" 72aad0d61798560ab277d850ed8bf1e2aa23652b80adfbfd0725b149a6cdb5e3
download "$base/vmlinux.symvers" "$gki/vmlinux.symvers" 68e4189b08a690fb16949a6eaac845a334a1835c6ca2a7b0628e8403b0885623
download "$base/system_dlkm_staging_archive.tar.gz" "$gki/system_dlkm.tar.gz" 11878c67925177c6f4cb05bd2f72cb4b6ed87753bcd9fef245f354b8d55000b5
download "https://android.googlesource.com/kernel/common/+archive/$ack_revision.tar.gz" "$gki/ack.tar.gz" &
ack_download=$!
download "https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86/+archive/$clang_revision/clang-r536225.tar.gz" "$gki/clang.tar.gz" &
clang_download=$!
wait "$ack_download"
wait "$clang_download"
download "https://android.googlesource.com/platform/system/libufdt/+/1601937b4c0e9246c28026f981443a7915899ead/utils/src/mkdtboimg.py?format=TEXT" "$gki/mkdtboimg.b64"
download "https://github.com/KernelSU-Next/KernelSU-Next/releases/download/v3.4.2/aarch64_android16-6.12_kernelsu.ko" "$dist/third-party/kernelsu.ko" 67c5d9e9026c52ff4c9b2e681aa81d1884160282ecef71bfa72f53e7a8c211e7
download "https://github.com/inforcqb/susfs4ksu-for-lkm/releases/download/v2.4.0-r8/susfs_guard_lkm-android16-6.12.ko" "$dist/third-party/susfs_guard_lkm.ko" fcd60bb71e5dd8fa4e0cf78897f48104c8e2c677c5f3ed0f3a35e32506a8e867

if [[ ${2:-} == --fetch-only ]]; then
    exit 0
fi

if [[ ! -e "$ack/.extracted" ]]; then
    tar -xzf "$gki/ack.tar.gz" -C "$ack"
    touch "$ack/.extracted"
fi
if [[ ! -e "$workspace/clang/.extracted" ]]; then
    tar -xzf "$gki/clang.tar.gz" -C "$workspace/clang"
    touch "$workspace/clang/.extracted"
fi
(
    cd "$workspace/clang/bin"
    sha256sum -c <<'EOF'
93d88cfd3d346b0ba009ff4119f9c3b4e642bddedbd08e547bfbe7e27fffa1ed  clang.real
530fcc1ada9016b14788c953d3fa7cc915b6946346071c1e842be8f9c6355cc9  ld.lld
EOF
)
export PATH="$workspace/clang/bin:$PATH"
clang --version
ld.lld --version

# The DDK archive contains the prepared build output and its matching .config.
ddk=bazel-out/k8-fastbuild/bin/common
tar -xzf "$gki/ddk.tar.gz" -C "$gki" \
    "$ddk/kernel_aarch64/Module.symvers" \
    "$ddk/kernel_aarch64_config/out_dir/.config" \
    "$ddk/kernel_aarch64_config/out_dir/protected_module_names_list" \
    "$ddk/kernel_aarch64_modules_prepare/modules_prepare_outdir.tar.gz"
tar -xzf "$gki/$ddk/kernel_aarch64_modules_prepare/modules_prepare_outdir.tar.gz" -C "$out"
cp "$gki/$ddk/kernel_aarch64_config/out_dir/.config" "$out/.config"
cp "$gki/$ddk/kernel_aarch64_config/out_dir/protected_module_names_list" "$out/"
cp "$gki/$ddk/kernel_aarch64/Module.symvers" "$out/Module.symvers"
release=$(<"$out/include/config/kernel.release")
[[ "$release" == 6.12.*-android16-*-ab"$build_id"-4k ]]

dt="$devices/arch/arm64/boot/dts/mediatek"
for source in x676c.dts x676c-overlay.dtso; do
    name=${source%%.*}
    if [[ "$source" == *.dtso ]]; then ext=dtbo; else ext=dtb; fi
    clang -E -x assembler-with-cpp -nostdinc -undef -D__DTS__ \
        -I "$dt/x676c-soc/include" -I "$devices/include" -I "$ack/include" \
        "$dt/$source" -o "$out/$name.dts"
    dtc -@ -I dts -O dtb -o "$dist/$name.$ext" "$out/$name.dts"
done
fdtoverlay -i "$dist/x676c.dtb" -o "$out/x676c-merged.dtb" "$dist/x676c-overlay.dtbo"
merged="$out/x676c-merged.dtb"
dsi=$(fdtget "$merged" /__symbols__ dsi0)
i2c0=$(fdtget "$merged" /__symbols__ i2c0)
charger=$(fdtget "$merged" /__symbols__ rt9471)
[[ $(fdtget "$merged" "$dsi/panel@0" compatible) == ili7835,fhdp,dsi,cmd,edo,edo,x676b ]]
[[ $(fdtget "$merged" "$i2c0/cap_touch@38" compatible) == focaltech,ft3519 ]]
[[ $(fdtget "$merged" "$charger" compatible) == richtek,rt9471 ]]
base64 -d "$gki/mkdtboimg.b64" > "$gki/mkdtboimg.py"
python3 "$gki/mkdtboimg.py" create "$dist/dtbo.img" --page_size=4096 "$dist/x676c-overlay.dtbo"
python3 "$gki/mkdtboimg.py" dump "$dist/dtbo.img"

if [[ ! -d "$vendor/.git" ]]; then
    git clone --no-checkout --single-branch --branch lineage-23.2 --depth=1 \
        https://github.com/mt6789-transsion/android_vendor_mediatek_kernel_modules-6.12.git "$vendor"
fi
if ! git -C "$vendor" cat-file -e "$vendor_revision^{commit}"; then
    git -C "$vendor" fetch --depth=1 origin "$vendor_revision"
fi
git -C "$vendor" checkout --detach "$vendor_revision"

vendor_patch="$devices/scripts/x676c-vendor-6.12.patch"
if ! git -C "$vendor" apply --reverse --check "$vendor_patch" 2>/dev/null; then
    git -C "$vendor" apply "$vendor_patch"
fi

kernel_make=(make -C "$ack" O="$out" ARCH=arm64 LLVM=1 -j"$jobs")
"${kernel_make[@]}" M="$devices" modules

# GKI exports rfkill but leaves cfg80211 to the device. Retain the ACK
# defaults that require a regulatory database signed by a shipped key.
wireless="$ack/net/wireless"
"${kernel_make[@]}" M="$wireless" CONFIG_CFG80211=m CONFIG_CFG80211_USE_KERNEL_REGDB_KEYS=y \
    KCFLAGS="-DCONFIG_CFG80211_MODULE=1 -DCONFIG_CFG80211_DEFAULT_PS=1 \
-DCONFIG_CFG80211_REQUIRE_SIGNED_REGDB=1 -DCONFIG_CFG80211_USE_KERNEL_REGDB_KEYS=1" modules

extra_symbols=("$devices/Module.symvers" "$wireless/Module.symvers")
build_vendor() {
    local dir="$vendor/$1"
    shift
    "${kernel_make[@]}" M="$dir" TOP="$workspace" DEVICE_MODULES_PATH="$devices" \
        KBUILD_EXTRA_SYMBOLS="${extra_symbols[*]}" "$@" modules
    if [[ -s "$dir/Module.symvers" ]]; then
        extra_symbols+=("$dir/Module.symvers")
    fi
}

build_vendor gpu CONFIG_MTK_GPU_MT6789_SUPPORT=m
build_vendor connectivity/common
build_vendor connectivity/wlan/adaptor MODULE_NAME=wmt_chrdev_wifi CONNAC_VER=1_0 \
    KCFLAGS="-I$devices/drivers/misc/mediatek/include/mt-plat"
build_vendor connectivity/wlan/core/gen4m SEGMENT=SP MODULE_NAME=wlan_drv_gen4m_6789 \
    KCFLAGS="-DCONFIG_MTK_DVFSRC=1 -DCONFIG_CFG80211_MODULE=1"
build_vendor connectivity/bt/mt66xx/wmt BT_PLATFORM=6789 TARGET_BUILD_VARIANT=user

while IFS= read -r -d '' module; do
    name=${module##*/}
    if [[ -e "$dist/modules/$name" ]] && ! cmp -s "$module" "$dist/modules/$name"; then
        echo "Duplicate module $name" >&2
        exit 1
    fi
    install -m 0644 "$module" "$dist/modules/$name"
done < <(find "$devices" "$vendor" "$wireless" -type f -name '*.ko' -print0)
for module in panel-ili7835 rt9471 ft3519 mediatek-drm mtk-lpm ccci_md_all tran_touch \
              mali_kbase_mt6789 cfg80211 wlan_drv_gen4m_6789 wmt_chrdev_wifi bt_drv_6789 wmt_drv; do
    test -s "$dist/modules/$module.ko"
done

tar -xzf "$gki/system_dlkm.tar.gz" -C "$gki"
find "$gki/flatten/lib/modules" -type f -name '*.ko' -exec cp -t "$dist/gki-modules" {} +
cp "$gki/Image.gz" "$dist/Image.gz"
/usr/bin/python3 "$devices/scripts/x676c-kmi.py" --release "$release" --kernel-exports "$gki/vmlinux.symvers" \
    --symvers "$out/Module.symvers" "${extra_symbols[@]}" --modules "$dist/modules" \
    | tee "$dist/KMI.txt"
(
    cd "$dist"
    find . -type f ! -name SHA256SUMS.txt -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS.txt
    sha256sum -c SHA256SUMS.txt >/dev/null
)
