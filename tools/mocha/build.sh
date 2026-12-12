#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
export ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf-
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
make O="$out" mocha_defconfig
grep -qx 'CONFIG_INITRAMFS_SOURCE=""' "$out/.config"
dt=nvidia/tegra124-xiaomi-mocha-native-speaker3.dtb
make O="$out" -j"$(nproc)" zImage "$dt"
mkdir -p dist
cp "$out/.config" dist/mocha.config
cp "$out/arch/arm/boot/zImage" "$out/arch/arm/boot/dts/$dt" dist/
# Only package the diagnostic init and a console, never a local rootfs.
arm-linux-gnueabihf-gcc -static -Os -s tools/mocha/init.c -o "$out/mocha-init"
cc -O2 scripts/gen_init_cpio.c -o "$out/gen_init_cpio"
printf 'dir /dev 755 0 0\nnod /dev/console 600 0 0 c 5 1\nfile /init %s/mocha-init 755 0 0\n' "$out" > "$out/list"
"$out/gen_init_cpio" "$out/list" | gzip -n > "$out/init.gz"
python3 tools/mocha/pack_bootimg.py dist/zImage "dist/${dt##*/}" "$out/init.gz" dist/mocha-ram-test.img
git rev-parse HEAD > dist/commit.txt
cd dist
sha256sum zImage *.dtb mocha.config commit.txt mocha-ram-test.img > SHA256SUMS
