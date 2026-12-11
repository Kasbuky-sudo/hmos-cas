# Third-party and source notices

The tree has component-specific terms. The MIT text for new adaptation files does not relicense the Linux kernel or external dependencies.

| Files | Origin and terms |
| --- | --- |
| `kernel/`, except snapshot notes | LineageOS `android_kernel_xiaomi_sm8250`, `lineage-24.0` at `6b34d24765327d746074c8e53b5ad0d24a51acc7`, plus the six cas integration files listed in [SOURCE_SNAPSHOT.md](kernel/SOURCE_SNAPSHOT.md). See the original [COPYING](kernel/COPYING), [LICENSES/](kernel/LICENSES/), the syscall exception, and the notices in individual files. This export does not include the original port's out-of-tree modules. |
| `adaptation/wifi/` | Public-facing implementation of the project's `cas_wlan_start_v175` core and host-test contract, rewritten for injected operations and synthetic input. New code is MIT. SHA‑256 calls the user's installed OpenSSL library via EVP; no library implementation is included. |
| `adaptation/mtp/` | Project-local USB/MTP experiment, with an explicit device-path argument and a synthetic endpoint in its tests. The source files had no separate license notice; no new grant is claimed for pre-existing material. The 64-bit interface facts were checked against the preserved GPLv2 Android/Linux [MTP UAPI header](kernel/include/uapi/linux/usb/f_mtp.h), by Mike Lockwood, Copyright (C) 2010 Google, Inc.; that header retains its own notice in the kernel. |
| `adaptation/graphics/tu_ohos.cc`, `tu_ohos.h` | Turnip/OHOS import helper adapted to a public-facing linear buffer descriptor. MIT. Explicit sync is derived from `src/vulkan/runtime/vk_android.c` at the project's pinned Mesa commit `ea74a6339917390657db153cb9792f9ccac9f5ae`; Copyright © 2022 Intel Corporation. The complete original permission and warranty notice is retained in `tu_ohos.cc`. The Mesa tree, drivers, SDK, and old platform-specific headers are not bundled. |
| `adaptation/graphics/*.example.ini`, `adaptation/diagnostics/`, `adaptation/docs/` | Project-written, parameterized Meson examples, generic diagnostic scripts, synthetic trace and repair description. MIT, see [LICENSE-MIT](adaptation/LICENSE-MIT). |
| `repro/cas/` | Project-written boot input notes, a read-only inspector for the Android boot v2 and `newc` formats, and synthetic tests. MIT, see [LICENSE-MIT](adaptation/LICENSE-MIT). No original images or internal packaging scripts are included. |

[FILES.tsv](FILES.tsv) lists the exact paths, source descriptions, observed license markers or notices, and SHA‑256 digests (for symlinks, the digest covers the link target string). A missing SPDX tag is not an assertion of a new license. The manifest lists itself without a self-referential checksum.
