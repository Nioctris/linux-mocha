# Linux for Xiaomi Mi Pad 1 (mocha, Tegra K1)

Experimental board support based on Linux next-20261023
(20a33c6b6cbe7e4805dfb6cd68816937443aa148), not the NVIDIA 3.10 BSP. The original Linux
documentation starts in [README](README).

## Hardware status

Earlier related builds demonstrated native DSI, touch, USB networking,
eMMC, microSD, Wi-Fi, Bluetooth, Nouveau rendering and speaker output.
These are not acceptance results for this build. Display startup can be
intermittent. GPU hangs remain unresolved. Speaker DSP, wireless firmware,
CPU policy and networking require separate userspace support.
Camera capture experiments are not included. The supplied memory timings
target RAM code 1 only. Do not assume other variants are compatible.

## Build

On Ubuntu 24.04 with build-essential, Python 3, gzip, git and the
[CI dependencies](.github/workflows/mocha.yml), run:

```sh
bash tools/mocha/build.sh
(cd dist && sha256sum -c SHA256SUMS)
```

The script uses ARCH=arm, arm-linux-gnueabihf-, mocha_defconfig and
tegra124-xiaomi-mocha-native-speaker3.dtb. No modules,
vendor firmware, credentials or Alpine rootfs are bundled.
The Android v0 image has an appended DTB and an external diagnostic
initramfs. PID 1 prints a console message and waits. No shell, SSH,
display reinitialization or CPU cap service. A blank display is inconclusive.

## Test and releases

Only after separate approval on the development tablet, from a cold start:
`fastboot boot dist/mocha-ram-test.img`. Never flash. Power off fully
(hold Power 10-15 seconds) after the test or immediately on artifacts.
Do not enable cameras, speakers or run load tests in this environment.

Pushes to main build Actions artifacts. A reviewed mocha-ram-v*
tag creates a draft prerelease, not an automatic publication. Check
the commit and hashes before use.
