# macOpenVM

An experimental, source-available macOS virtual machine app and CLI for Apple silicon.
Windows 11 ARM64 is the main development goal. ARM64 Linux uses Apple’s
Virtualization framework. This repository contains the **source-only alpha**.

Source builds require **Xcode 27 with the macOS 27 SDK and Swift 6.4**.
The app and CLI target macOS 14. The optional Windows runtime has its own
minimum macOS version.

## License and distribution

You can download, modify, and build macOpenVM under the
[macOpenVM Source License](LICENSE). You can also share source and patches
under those terms. Distributing compiled macOpenVM builds requires written
permission from the copyright holders. The official prebuilt macOS app is
planned as a one-time purchase.

[NOTICE](NOTICE) lists separately licensed code and components. Revisions
published under [Apache 2.0](https://github.com/alexanderisgood/macOpenVM/blob/baea3b7899e9abf013525ee72e97354d184a94d5/LICENSE)
remain available under those terms.

## What is here

The repository contains the original Swift app and CLI, lifecycle and storage
code, a VM library, input and display handling, generated protocols, and tests.
The native Linux backend has booted Alpine and run the Ubuntu desktop.
Windows 11 ARM64 development builds have run with hardware-accelerated Direct3D 11.

Running Windows requires an ARM64 Windows installation image, a compatible QEMU
runtime, and matching guest drivers. The
[Windows runtime packager](scripts/package-windows-runtime.py) prepares an
optional runtime for a local app bundle. Builds with Microsoft ARM64 firmware
defaults can enable Secure Boot from a stopped VM’s settings.

## Windows graphics performance

- **Counter-Strike 2.** The project owner reported **80–90 FPS** at roughly
  **2500 × 1800** during an informal play session in a Windows development VM.
- **Direct3D 11 display test.** On an M5 Pro, the Mac host recorded about
  **120 distinct frames per second** over eight seconds at **3456 × 2234**
  with the signed VirtIO v0.6 candidate driver. This measured frames received by
  the host during a synthetic workload.
  [Test source](Benchmarks/WindowsD3D11Readback.c)

## Windows 11 ARM64 guest drivers

macOpenVM includes a native **Guest Tools installer** and a reproducible recipe
for preparing optional driver discs. Development app bundles with these discs
offer **Machine → Install Guest Tools**. Inside Windows, one **Install / Repair**
action installs matching network, guest-communication and graphics drivers,
checks their status, and offers the recommended storage setup. The
[Guest Tools build script](scripts/build-guest-tools.py) prepares the installer.

**Stuck at “Let’s connect you to a network”?** Enable Shared networking, attach the
driver disc, then select `drivers/netkvm` from Windows’ **Install driver** button.
The same instructions are available in **Help → Windows Setup & Drivers**.

The separate [VirtIO driver preview](https://github.com/alexanderisgood/macOpenVM/releases/tag/windows-arm64-virtio-0.1.302-1)
provides the upstream NetKVM network, VirtIO serial and VirtIO GPU 2D display
packages as a ZIP with their licenses and checksums. The guest needs the matching
virtual device for each driver. This download contains guest drivers only. The
Windows installer and the experimental Windows host runtime are separate prerequisites.

Accelerated graphics requires a compatible host runtime and a separate Neptune
driver. The [upstream Neptune v0.4 release](https://github.com/osy/kvm-guest-drivers-windows/releases/tag/v0.4)
provides the ARM64X package for the matching wire protocol 2 host.
The accelerated Guest Tools profile packages this signed driver when building
with the required inputs; it is different from the VirtIO GPU 2D package.
Graphics remains experimental, with rendering and live-resize issues still open.
The public source build does not include the complete Windows host runtime or
Windows itself; it is not yet a turnkey Windows VM download.

## Storage and setup defaults

New Windows VMs use host-sized CPU and memory recommendations and a **128 GiB
sparse disk limit**. The disk file grows as Windows writes data.
**Customize hardware** exposes the manual controls.

Use **Machine → Expand Storage** while a VM is stopped. The **Use Added Space
in Windows** guide explains how to extend a Windows volume or create a separate
drive in the added space.

Guest Tools' **Save disk space** option turns off Windows hibernation and Fast
Startup and asks Windows to reclaim unused disk blocks. It preserves paging,
recovery, updates and personal files, and adds no compression. Users can opt out,
review separate storage results, or open Windows Storage settings from the
installer. Guest free space is not the same as physical space reclaimed on the Mac.

## Build and check

Select the full Xcode installation, confirm its SDK is version 27, and have
Python 3 available. Run these commands from the source directory.

```sh
xcrun --sdk macosx --show-sdk-version
xcrun swift --version
./scripts/check.sh
./scripts/swift.sh build --configuration release
./scripts/swift.sh build --configuration release --show-bin-path
```

SwiftPM builds the `macOpenVMDesktop` and `macopenvm` executables. The last command
prints their output directory. Running VMs requires a build signed with the
virtualization entitlement. Native guest and hardware tests have separate
prerequisites.

The December 1 source update passed the local source checks on Apple silicon
with Xcode 27.2, including Swift and Python tests, formatting, and verification
of the generated protocol and SPDX inventory.
[Hosted checks](https://github.com/alexanderisgood/macOpenVM/actions/workflows/ci.yml)

## Contribute

Useful work includes a reproducible Windows source-build recipe, graphics
performance measurements and fixes, audio, HDR producer integration, and failure
tests. Open an issue describing the behavior and evidence you can reproduce.

The [source license](LICENSE) describes the terms for contributions to macOpenVM.

Project: [github.com/alexanderisgood/macOpenVM](https://github.com/alexanderisgood/macOpenVM).
