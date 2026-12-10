# VipleStream Windows VR Runtime — Third-Party Notices

This directory (`vr\`) ships VipleStream's Windows VR runtime components (`viple_openxr.dll`, `VkLayer_viple_dualgpu.dll`, `vr_bgra_to_nv12.ptx`, licensed under GPL-3.0 — see `LICENSE`) together with the third-party components listed below.

---

## 1. OpenComposite (OpenOVR)

- **File:** `opencomposite\bin\vrclient_x64.dll`
- **Upstream:** <https://gitlab.com/znixian/OpenOVR> (`openxr` branch, commit `cff07db75c4823afe93ed7027b03d5f7bc86f164`)
- **Version:** `cff07db7-viple-sdk2.12.14`
- **License:** GPL-3.0 (`opencomposite\LICENSE.txt`)
- **Corresponding Source:** Available in the VipleStream repository at release tag `assets-opencomposite-cff07db75c48` (<https://github.com/finaltwinsen/VipleStream/releases/tag/assets-opencomposite-cff07db75c48>), including our patches (`docs/third_party/patches/opencomposite.patch`), submodules, and build scripts (`Sunshine/tools/win_vr/opencomposite/`). See `opencomposite\SOURCE.txt`.

### Components bundled into `vrclient_x64.dll`

- **OpenXR SDK Loader (1.0.12)** — commit `91a8a8d9d70f4b469bca0726122c3b5a6096010e` (<https://github.com/KhronosGroup/OpenXR-SDK>)
  - License: Apache-2.0
- **JsonCpp** — bundled in OpenXR-SDK (`src/external/jsoncpp`), Copyright (c) 2007-2010 Baptiste Lepilleur and The JsonCpp Authors
  - License: Public Domain / MIT
- **GLM (OpenGL Mathematics)** — commit `bf71a834948186f4097caa076cd2663c69a10e1e` (<https://github.com/g-truc/glm>), Copyright (c) 2005 G-Truc Creation
  - License: The Happy Bunny License / MIT
- **LodePNG (20180910)** — `OpenOVR/Misc/lodepng.*`, Copyright (c) 2005-2018 Lode Vandevenne
  - License: zlib
- **inih** — Copyright (c) 2009 Ben Hoyt
  - License: BSD-3-Clause (`opencomposite\LICENSE_INIH.txt`)
- **OpenVR Headers (including v2.12.14)** — Copyright (c) 2015 Valve Corporation
  - License: BSD-3-Clause (`opencomposite\LICENSE_OPENVR.txt`)
- **debug-break** — Copyright (c) 2011-2021 Scott Tsai
  - License: BSD-2-Clause (`opencomposite\LICENCE_DEBUG_BREAK.txt`)
- **build_util** — Copyright (c) 2016 Domagoj Šarić
  - License: BSD-3-Clause (`opencomposite\LICENCE_BUILD_UTIL.txt`)

---

## 2. DXVK

- **Files:** `dxvk\d3d11.dll`, `dxvk\dxgi.dll` (unmodified official release binaries)
- **Version:** `3.1.1` (tag `v3.1.1`, commit `b1a1c99ab52b687cf950d62c88bc2fa316b41663`)
- **Upstream:** <https://github.com/doitsujin/dxvk>
- **License:** zlib/libpng (`dxvk\LICENSE`)
- **Source & Provenance:** See `dxvk\SOURCE.txt`.
- **Subcomponents in DXVK:** DXVK's Windows binaries incorporate headers and subprojects from the DXVK v3.1.1 source tree, including `dxbc-spirv`, `SPIRV-Headers`, `Vulkan-Headers`, `DirectX` native headers, `openvr` headers, and `libdisplay-info` (where applicable on Windows), under their respective MIT / Apache-2.0 / BSD-3-Clause / zlib licenses as documented in the DXVK v3.1.1 source repository.

---

## 3. VipleStream OpenXR Runtime & Dual-GPU Vulkan Layer

- **Files:** `viple_openxr.dll` (GPL-3.0), `VkLayer_viple_dualgpu.dll` (GPL-3.0-only)
- **OpenXR Headers (release-1.1.65):** Used when compiling `viple_openxr.dll` (<https://github.com/KhronosGroup/OpenXR-SDK>)
  - License: Apache-2.0
- **Vulkan Headers & Registry (`vk.xml`, Vulkan SDK 1.4.341.1):** Used when compiling `viple_openxr.dll` and generating Vulkan dispatch wrappers in `VkLayer_viple_dualgpu.dll` (<https://github.com/KhronosGroup/Vulkan-Headers>, <https://github.com/KhronosGroup/Vulkan-Docs>)
  - License: Apache-2.0 OR MIT
