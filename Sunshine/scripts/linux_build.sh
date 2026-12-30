#!/bin/bash
set -e

# Version requirements - centralized for easy maintenance
cmake_min="3.25.0"
target_cmake_version="3.30.1"
doxygen_min="1.10.0"
_doxygen_min="${doxygen_min//\./_}"  # Convert dots to underscores for URL
doxygen_max="1.12.0"

# Default value for arguments
appimage_build=0
cuda_patches=0
num_processors=$(nproc)
publisher_name="Third Party Publisher"
publisher_website=""
publisher_issue_url="https://app.lizardbyte.dev/support"
skip_cleanup=0
skip_cuda=0
skip_libva=0
skip_package=0
sudo_cmd="sudo"
ubuntu_test_repo=0
step="all"

# constants
AARCH64="aarch64"
DOXYGEN="doxygen"

# Reusable function to detect nvcc path
function detect_nvcc_path() {
  local nvcc_path=""

  # First check for system-installed CUDA
  nvcc_path=$(command -v nvcc 2>/dev/null) || true
  if [[ -n "$nvcc_path" ]]; then
    echo "$nvcc_path"
    return 0
  fi

  # Then check for locally installed CUDA in build directory
  if [[ -f "${build_dir}/cuda/bin/nvcc" ]]; then
    echo "${build_dir}/cuda/bin/nvcc"
    return 0
  fi

  # §REVIEW-1204 U438#3：Arch／CachyOS 的 cuda 套件裝在 /opt/cuda，重新登入之前不在 PATH 裡。
  if [[ -x "/opt/cuda/bin/nvcc" ]]; then
    echo "/opt/cuda/bin/nvcc"
    return 0
  fi

  # No CUDA found
  return 1
}

# CachyOS 的 gcc 套件只提供 /usr/bin/gcc，沒有 gcc-14 這種版號檔名。有版號檔名就用它，否則用系統 gcc。
function export_gcc() {
  if [[ -n "${gcc_version}" ]] && command -v "gcc-${gcc_version}" >/dev/null 2>&1 && command -v "g++-${gcc_version}" >/dev/null 2>&1; then
    export CC="gcc-${gcc_version}"
    export CXX="g++-${gcc_version}"
  else
    export CC="${CC:-gcc}"
    export CXX="${CXX:-g++}"
  fi
}

function setup_nvm_environment() {
  # Only setup NVM if it should be used for this distro
  if [[ "$nvm_node" == 1 ]]; then
    # Check if NVM is installed and source it
    if [[ -f "$HOME/.nvm/nvm.sh" ]]; then
      # shellcheck source=/dev/null
      source "$HOME/.nvm/nvm.sh"
      # Use the default node version installed by NVM
      nvm use default 2>/dev/null || nvm use node 2>/dev/null || true
      echo "Using NVM Node.js version: $(node --version 2>/dev/null || echo 'not available')"
      echo "Using NVM npm version: $(npm --version 2>/dev/null || echo 'not available')"
    else
      echo "NVM not found, using system Node.js if available"
    fi
  fi
  return 0
}

function _usage() {
  local exit_code=$1

  cat <<EOF
This script installs the dependencies and builds the project.
The script is intended to be run on a Debian-based or Fedora-based system.

Usage:
  $0 [options]

Options:
  -h, --help               Display this help message.
  -s, --sudo-off           Disable sudo command.
  --appimage-build         Compile for AppImage, this will not create the AppImage, just the executable.
  --cuda-patches           Apply cuda patches.
  --num-processors         The number of processors to use for compilation. Default is the value of 'nproc'.
  --publisher-name         The name of the publisher (not developer) of the application.
  --publisher-website      The URL of the publisher's website.
  --publisher-issue-url    The URL of the publisher's support site or issue tracker.
                           If you provide a modified version of Sunshine, we kindly request that you use your own url.
  --skip-cleanup           Do not restore the original gcc alternatives, or the math-vector.h file.
  --skip-cuda              Skip CUDA installation.
  --skip-libva             Skip libva installation. This will automatically be enabled if passing --appimage-build.
  --skip-package           Skip creating DEB, or RPM package.
  --ubuntu-test-repo       Install ppa:ubuntu-toolchain-r/test repo on Ubuntu.
  --step                   Which step(s) to run: deps, cmake, validation, build, package, cleanup, or all (default: all)

Steps:
  deps                     Install dependencies only
  cmake                    Run cmake configure only
  validation               Run validation commands only
  build                    Build the project only
  package                  Create packages only
  cleanup                  Cleanup alternatives and backups only
  all                      Run all steps (default)
EOF

  exit "$exit_code"
}

# Parse named arguments
while getopts ":hs-:" opt; do
  case ${opt} in
    h ) _usage 0 ;;
    s ) sudo_cmd="" ;;
    - )
      case "${OPTARG}" in
        help) _usage 0 ;;
        appimage-build)
          appimage_build=1
          skip_libva=1
          ;;
        cuda-patches)
          cuda_patches=1
          ;;
        num-processors=*)
          num_processors="${OPTARG#*=}"
          ;;
        publisher-name=*)
          publisher_name="${OPTARG#*=}"
          ;;
        publisher-website=*)
          publisher_website="${OPTARG#*=}"
          ;;
        publisher-issue-url=*)
          publisher_issue_url="${OPTARG#*=}"
          ;;
        skip-cleanup) skip_cleanup=1 ;;
        skip-cuda) skip_cuda=1 ;;
        skip-libva) skip_libva=1 ;;
        skip-package) skip_package=1 ;;
        sudo-off) sudo_cmd="" ;;
        ubuntu-test-repo) ubuntu_test_repo=1 ;;
        step=*)
          step="${OPTARG#*=}"
          ;;
        *)
          echo "Invalid option: --${OPTARG}" 1>&2
          _usage 1
          ;;
      esac
      ;;
    \? )
      echo "Invalid option: -${OPTARG}" 1>&2
      _usage 1
      ;;
  esac
done
shift $((OPTIND -1))

# dependencies array to build out
dependencies=()

function add_arch_deps() {
  dependencies+=(
    'appstream-glib'
    'avahi'
    'base-devel'
    'cmake'
    'curl'
    'doxygen'
    "gcc${gcc_version}"
    "gcc${gcc_version}-libs"
    'git'
    'graphviz'
    'libayatana-appindicator'
    'libcap'
    'libdrm'
    'libevdev'
    'libmfx'
    'libnotify'
    'libpulse'
    'libva'
    'libx11'
    'libxcb'
    'libxfixes'
    'libxrandr'
    'libxtst'
    'miniupnpc'
    'ninja'
    'nodejs'
    'npm'
    'numactl'
    'openssl'
    'opus'
    'python-jinja'  # glad OpenGL/EGL loader generator
    'python-setuptools'  # glad OpenGL/EGL loader generated, v2.0.0
    'shaderc'
    'udev'
    'vulkan-icd-loader'
    'wayland'
  )

  if [[ "$skip_libva" == 0 ]]; then
    dependencies+=(
      "libva"  # VA-API
    )
  fi

  if [[ "$skip_cuda" == 0 ]]; then
    dependencies+=(
      "cuda"  # VA-API
    )
  fi
  return 0
}

function add_debian_based_deps() {
  dependencies+=(
    "appstream"
    "appstream-util"
    "bison"  # required if we need to compile doxygen
    "build-essential"
    "cmake"
    "desktop-file-utils"
    "${DOXYGEN}"
    "file"
    "flex"  # required if we need to compile doxygen
    "gcc-${gcc_version}"
    "g++-${gcc_version}"
    "git"
    "graphviz"
    "libcap-dev"  # KMS
    "libcurl4-openssl-dev"
    "libdrm-dev"  # KMS
    "libevdev-dev"
    "libgbm-dev"
    "libminiupnpc-dev"
    "libnotify-dev"
    "libnuma-dev"
    "libopus-dev"
    "libpipewire-0.3-dev"
    "libpulse-dev"
    "libssl-dev"
    "libsystemd-dev"
    "libudev-dev"
    "libwayland-dev"  # Wayland
    "libx11-dev"  # X11
    "libxcb-shm0-dev"  # X11
    "libxcb-xfixes0-dev"  # X11
    "libxcb1-dev"  # X11
    "libxfixes-dev"  # X11
    "libxrandr-dev"  # X11
    "libxtst-dev"  # X11
    "libvulkan-dev"  # Vulkan
    "glslang-tools"  # Vulkan shader compiler
    # §VR-PKG：Linux PCVR 的擷取 PTX（clang 編 CUDA device code，不需要 CUDA toolkit）、OpenXR runtime（glslc、OpenXR 標頭）、
    # 一卡一眼 layer（python3 依 /usr/share/vulkan/registry/vk.xml 產生包裝）。缺了 cmake 只警告，發佈包就沒有 Linux PCVR
    "clang"
    "glslc"
    "libopenxr-dev"
    "python3"
    "ninja-build"
    "npm"  # web-ui
    "python3-jinja2"  # glad OpenGL/EGL loader generator
    "python3-setuptools"  # glad OpenGL/EGL loader generated, v2.0.0
    "systemd"
    "udev"
    "wget"  # necessary for cuda install with `run` file
    "xvfb"  # necessary for headless unit testing
  )

  if [[ "$skip_libva" == 0 ]]; then
    dependencies+=(
      "libva-dev"  # VA-API
    )
  fi
  return 0
}

function add_test_ppa() {
  if [[ "$ubuntu_test_repo" == 1 ]]; then
    $package_install_command "software-properties-common"
    ${sudo_cmd} add-apt-repository ppa:ubuntu-toolchain-r/test -y
  fi
  return 0
}

function add_debian_deps() {
  add_test_ppa
  add_debian_based_deps
  dependencies+=(
    "libayatana-appindicator3-dev"
    # §REVIEW-1215 R001：已知 Debian 12（bookworm）可能沒有 systemd-dev（較新 systemd 才拆出）；無法在本機確認套件庫，暫維持原樣待確認
    "systemd-dev"
  )
  return 0
}

function add_ubuntu_deps() {
  add_test_ppa
  add_debian_based_deps
  # VipleStream §PKG-AYATANA（2026-11-04）：改用 ayatana。原本裝 libappindicator3-dev，CMake 找不到 ayatana 就連結舊的
  # libappindicator3，dpkg-shlibdeps 於是在 Depends 硬加一條 libappindicator3-1——它和桌面預設的
  # libayatana-appindicator3-1 互相 Conflicts，Ubuntu 26.04 桌面上 apt 會拒裝或要求移除 ayatana。
  # 22.04 起的 Ubuntu 都有 libayatana-appindicator3-dev；CMake 本來就優先找 ayatana。
  dependencies+=(
    "libayatana-appindicator3-dev"
  )
  # VipleStream §PKG-SYSTEMD: Ubuntu 24.04 起 systemd.pc／udev.pc 移到 systemd-dev；少了它 FindSystemd／FindUdev
  # 找不到，.deb 會默默漏掉 systemd 使用者單元、udev 規則與 modules-load 設定。
  if [[ "$version" != "22.04" ]]; then
    dependencies+=(
      "systemd-dev"
    )
  fi
  return 0
}

function add_fedora_deps() {
  # §REVIEW-1215 R001：已知清單缺少 systemd-devel／libudev-devel；無法在本機確認 Fedora 各版實際提供 systemd.pc／udev.pc 的套件，暫維持原樣待確認
  dependencies+=(
    "appstream"
    "cmake"
    "desktop-file-utils"
    "${DOXYGEN}"
    "gcc${gcc_version}"
    "gcc${gcc_version}-c++"
    "git"
    "graphviz"
    "libappindicator-gtk3-devel"
    "libappstream-glib"
    "libcap-devel"
    "libcurl-devel"
    "libdrm-devel"
    "libevdev-devel"
    "libnotify-devel"
    "libX11-devel"  # X11
    "libxcb-devel"  # X11
    "libXcursor-devel"  # X11
    "libXfixes-devel"  # X11
    "libXi-devel"  # X11
    "libXinerama-devel"  # X11
    "libXrandr-devel"  # X11
    "libXtst-devel"  # X11
    "mesa-libGL-devel"
    "mesa-libgbm-devel"
    "miniupnpc-devel"
    "ninja-build"
    "npm"
    "numactl-devel"
    "openssl-devel"
    "opus-devel"
    "pipewire-devel"
    "pulseaudio-libs-devel"
    "python3-jinja2"  # glad OpenGL/EGL loader generator
    "python3-setuptools"  # glad OpenGL/EGL loader generated, v2.0.0
    "rpm-build"  # if you want to build an RPM binary package
    "vulkan-loader-devel"
    "glslc"
    # §VR-PKG：見 Debian 清單的說明
    "clang"
    "openxr-devel"
    "vulkan-headers"  # /usr/share/vulkan/registry/vk.xml
    "wget"  # necessary for cuda install with `run` file
    "which"  # necessary for cuda install with `run` file
    "xorg-x11-server-Xvfb"  # necessary for headless unit testing
  )

  if [[ "$skip_libva" == 0 ]]; then
    dependencies+=(
      "libva-devel"  # VA-API
    )
  fi
  return 0
}

function install_cuda() {
  # Check if CUDA is already available
  if detect_nvcc_path > /dev/null 2>&1; then
    return
  fi

  # §REVIEW-1204 U438#3：Arch／CachyOS 沒有定義安裝器版號（CUDA 由 pacman 裝）。硬組網址會抓空版號，wget 失敗就中止整個建置。
  if [[ -z "${cuda_version}" ]] || [[ -z "${cuda_build}" ]]; then
    echo "No CUDA installer version is defined for ${distro}; skipping the CUDA toolkit download."
    return 0
  fi

  local cuda_override_arg=""
  if [[ "$distro" == "fedora" ]]; then
    cuda_override_arg="--override"
  fi

  local cuda_prefix="https://developer.download.nvidia.com/compute/cuda/"
  local cuda_suffix=""
  if [[ "$architecture" == "${AARCH64}" ]]; then
    local cuda_suffix="_sbsa"
  fi

  if [[ "$architecture" == "${AARCH64}" ]]; then
    # we need to patch the math-vector.h file for aarch64 fedora
    # back up /usr/include/bits/math-vector.h
    math_vector_file=""
    if [[ "$distro" == "ubuntu" ]] || [[ "$version" == "24.04" ]]; then
      math_vector_file="/usr/include/aarch64-linux-gnu/bits/math-vector.h"
    elif [[ "$distro" == "fedora" ]]; then
      math_vector_file="/usr/include/bits/math-vector.h"
    fi

    if [[ -n "$math_vector_file" ]]; then
      # patch headers https://bugs.launchpad.net/ubuntu/+source/mumax3/+bug/2032624
      # VipleStream: keep the first backup. A previous run that died after patching (set -e: a failed download or
      # installer exits the whole script, and the restore in run_step_cleanup never ran) leaves the patched header
      # in place; copying again would overwrite the only pristine copy with the patched one.
      if [[ -f "$math_vector_file.bak" ]]; then
        ${sudo_cmd} cp -f "$math_vector_file.bak" "$math_vector_file"
      else
        ${sudo_cmd} cp "$math_vector_file" "$math_vector_file.bak"
      fi
      # ...and put the system header back if this run fails from here on (a successful run restores it in cleanup,
      # because the CUDA build still needs the patched header until then).
      trap 'rc=$?; if [[ $rc -ne 0 && -n "${math_vector_file:-}" && -f "$math_vector_file.bak" ]]; then ${sudo_cmd} mv -f "$math_vector_file.bak" "$math_vector_file"; fi; exit $rc' EXIT
      ${sudo_cmd} sed -i 's/__Float32x4_t/int/g' "$math_vector_file"
      ${sudo_cmd} sed -i 's/__Float64x2_t/int/g' "$math_vector_file"
      ${sudo_cmd} sed -i 's/__SVFloat32_t/float/g' "$math_vector_file"
      ${sudo_cmd} sed -i 's/__SVFloat64_t/float/g' "$math_vector_file"
      ${sudo_cmd} sed -i 's/__SVBool_t/int/g' "$math_vector_file"
    fi
  fi

  local url="${cuda_prefix}${cuda_version}/local_installers/cuda_${cuda_version}_${cuda_build}_linux${cuda_suffix}.run"
  echo "cuda url: ${url}"
  # VipleStream：上一次中途失敗留下的安裝檔（約 5 GB）沿用，不重下載；不完整的話 makeself 的校驗會擋下來
  if [[ ! -s "${build_dir}/cuda.run" ]]; then
    wget "$url" --progress=bar:force:noscroll -q --show-progress -O "${build_dir}/cuda.run"
  fi
  chmod a+x "${build_dir}/cuda.run"
  if ! "${build_dir}/cuda.run" --silent --toolkit --toolkitpath="${build_dir}/cuda" --no-opengl-libs --no-man-page --no-drm $cuda_override_arg; then
    # VipleStream 2026-12-07：CUDA 12.x 的安裝精靈（cuda-installer）連結 libxml2.so.2，Ubuntu 26.04 的 libxml2 換了 soname
    # （libxml2.so.16），精靈根本載不起來。toolkit 本身不需要它：改成只解開安裝檔（makeself 的 --noexec），把建置用得到的
    # 元件（nvcc、crt、cudart、cccl 標頭、nvml 標頭）合併進同一個 toolkit 目錄。
    echo "CUDA installer failed; extracting the toolkit components instead"
    rm -rf "${build_dir}/cuda" "${build_dir}/cuda_extract"
    "${build_dir}/cuda.run" --noexec --target "${build_dir}/cuda_extract" > /dev/null
    mkdir -p "${build_dir}/cuda"
    local comp
    for comp in cuda_nvcc cuda_crt cuda_cudart cuda_cccl cuda_nvml_dev cuda_nvrtc cuda_profiler_api; do
      if [[ -d "${build_dir}/cuda_extract/builds/${comp}" ]]; then
        cp -a "${build_dir}/cuda_extract/builds/${comp}/." "${build_dir}/cuda/"
      fi
    done
    rm -rf "${build_dir}/cuda_extract"
    if [[ ! -x "${build_dir}/cuda/bin/nvcc" ]]; then
      echo "CUDA toolkit extraction did not produce bin/nvcc"
      exit 1
    fi
  fi
  rm "${build_dir}/cuda.run"

  # run cuda patches
  if [[ "$cuda_patches" == 1 ]]; then
    echo "Applying CUDA patches"
    local patch_dir="${script_dir}/../packaging/linux/patches/${architecture}"
    local patch_file=""

    # Select the patch based on the CUDA major version, not the distro version.
    # see https://forums.developer.nvidia.com/t/error-exception-specification-is-incompatible-for-cospi-sinpi-cospif-sinpif-with-glibc-2-41/323591/3
    local cuda_major="${cuda_version%%.*}"
    if [[ "${cuda_major}" -eq 12 ]]; then
      # CUDA 12.x: the extern declarations lack noexcept(true); add it to match glibc 2.41.
      patch_file="${patch_dir}/cuda-12-math_functions.patch"
    elif [[ "${cuda_major}" -eq 13 ]]; then
      # CUDA 13.x: the extern declarations already have noexcept(true), but the __func__()
      # macro invocations at the bottom still lack it, causing a redeclaration conflict.
      patch_file="${patch_dir}/cuda-13-math_functions.patch"
    else
      echo "Warning: no math_functions.h patch available for CUDA ${cuda_major}.x, skipping."
    fi

    if [[ -n "$patch_file" ]]; then
      if [[ -f "$patch_file" ]]; then
        echo "Applying patch: $patch_file"
        patch -p2 \
          --backup \
          --directory="${build_dir}/cuda" \
          --verbose \
          < "$patch_file"
      else
        echo "Patch file not found: $patch_file"
      fi
    else
      echo "No CUDA patch required for ${distro} ${version}"
    fi
  fi
  return 0
}

function check_version() {
  local package_name=$1
  local min_version=$2
  local max_version=$3
  local installed_version

  echo "Checking if $package_name is installed and at least version $min_version"

  if [[ "$distro" == "debian" ]] || [[ "$distro" == "ubuntu" ]]; then
    installed_version=$(dpkg -s "$package_name" 2>/dev/null | grep '^Version:' | awk '{print $2}')
  elif [[ "$distro" == "fedora" ]]; then
    installed_version=$(rpm -q --queryformat '%{VERSION}' "$package_name" 2>/dev/null)
  elif [[ "$distro" == "arch" ]]; then
    installed_version=$(pacman -Q "$package_name" | awk '{print $2}' )
  else
    echo "Unsupported Distro"
    return 1
  fi

  if [[ -z "$installed_version" ]]; then
    echo "Package not installed"
    return 1
  fi

if [[ "$(printf '%s\n' "$installed_version" "$min_version" | sort -V | head -n1)" = "$min_version" ]] && \
   [[ "$(printf '%s\n' "$installed_version" "$max_version" | sort -V | head -n1)" = "$installed_version" ]]; then
    echo "Installed version is within range"
    return 0
  else
    echo "$package_name version $installed_version is out of range"
    return 1
  fi
}

function run_step_deps() {
  echo "Running step: Install dependencies"

  # Update the package list
  $package_update_command

  if [[ "$distro" == "arch" ]]; then
    add_arch_deps
  elif [[ "$distro" == "debian" ]]; then
    add_debian_deps
  elif [[ "$distro" == "ubuntu" ]]; then
    add_ubuntu_deps
  elif [[ "$distro" == "fedora" ]]; then
    add_fedora_deps
    ${sudo_cmd} dnf group install "development-tools" -y
  fi

  # Install the dependencies
  $package_install_command "${dependencies[@]}"

  # reload the environment
  # shellcheck source=/dev/null
  # §REVIEW-1215 R001：set -e 下 ~/.bashrc 不存在或最後一行非 0 會中止建置；存在才讀且失敗不中止
  if [[ -f ~/.bashrc ]]; then
    source ~/.bashrc || true
  fi

  #set gcc version based on distros
  export_gcc

  # compile cmake if the version is too low
  if ! check_version "cmake" "$cmake_min" "inf"; then
    cmake_prefix="https://github.com/Kitware/CMake/releases/download/v"
    if [[ "$architecture" == "x86_64" ]]; then
      cmake_arch="x86_64"
    elif [[ "$architecture" == "${AARCH64}" ]]; then
      cmake_arch="${AARCH64}"
    fi
    url="${cmake_prefix}${target_cmake_version}/cmake-${target_cmake_version}-linux-${cmake_arch}.sh"
    echo "cmake url: ${url}"
    wget "$url" --progress=bar:force:noscroll -q --show-progress -O "${build_dir}/cmake.sh"
    ${sudo_cmd} sh "${build_dir}/cmake.sh" --skip-license --prefix=/usr/local
    echo "cmake installed, version:"
    cmake --version
  fi

  # compile doxygen if version is too low
  if ! check_version "${DOXYGEN}" "$doxygen_min" "$doxygen_max"; then
    if [[ "${SUNSHINE_COMPILE_DOXYGEN}" == "true" ]]; then
      echo "Compiling doxygen"
      doxygen_url="https://github.com/doxygen/doxygen/releases/download/Release_${_doxygen_min}/${DOXYGEN}-${doxygen_min}.src.tar.gz"
      echo "${DOXYGEN} url: ${doxygen_url}"
      pushd "${build_dir}"
        wget "$doxygen_url" --progress=bar:force:noscroll -q --show-progress -O "${DOXYGEN}.tar.gz"
        tar -xzf "${DOXYGEN}.tar.gz"
        cd "${DOXYGEN}-${doxygen_min}"
        cmake -DCMAKE_BUILD_TYPE=Release -G="Ninja" -B="build" -S="."
        ninja -C "build" -j"${num_processors}"
        ${sudo_cmd} ninja -C "build" install
      popd
    else
      echo "${DOXYGEN} version not in range, skipping docs"
      # Note: cmake_args will be set in cmake step
    fi
  fi

  # install node from nvm
  if [[ "$nvm_node" == 1 ]]; then
    # §REVIEW-1215 SV-R001：不修——nvm 抓 master 的 install.sh 直接 pipe 給 bash、node 裝當下最新版，上面的 cmake.sh 與
    # doxygen 原始碼、下面的 CUDA .run 也只靠 HTTPS、沒有釘 SHA-256（同目錄的 build-portable.sh 有釘）。釘版本與雜湊會改變
    # 建置用的工具版本與產出，要各發行版跑完整建置才驗得了；nvm_node=1 只有 Ubuntu 22.04／24.04，正式發佈的建置
    # （Ubuntu 26.04，nvm_node=0，帶 --skip-cuda）不走 nvm 與 CUDA 這兩段。
    nvm_url="https://raw.githubusercontent.com/nvm-sh/nvm/master/install.sh"
    echo "nvm url: ${nvm_url}"
    wget -qO- ${nvm_url} | bash

    # shellcheck source=/dev/null  # we don't care that shellcheck cannot find nvm.sh
    source "$HOME/.nvm/nvm.sh"
    nvm install node
    nvm use node
  fi

  # run the cuda install
  if [[ "$skip_cuda" == 0 ]]; then
    install_cuda
  fi
  return 0
}

function run_step_cmake() {
  echo "Running step: CMake configure"

  # Setup NVM environment if needed (for web UI builds)
  setup_nvm_environment

  # Detect CUDA path using the reusable function
  nvcc_path=""
  if [[ "$skip_cuda" == 0 ]]; then
    # §REVIEW-1204 U438#3：沒有 || true 時，找不到 nvcc 會被 set -e 無聲中止。沒有安裝器可用的發行版改成不帶 CUDA 建置，
    # 其他發行版照舊失敗（由 CMake 說明找不到 CUDA）。
    nvcc_path=$(detect_nvcc_path) || true
    if [[ -z "$nvcc_path" ]] && [[ -z "${cuda_version}" ]]; then
      echo "nvcc not found (checked PATH, ${build_dir}/cuda and /opt/cuda); building without CUDA. Install the ${distro} cuda package to enable it."
      skip_cuda=1
    fi
  fi

  #set gcc version based on distros
  export_gcc

  # prepare CMAKE args
  # §REVIEW-1215 R001：和後面 build／package 步驟共用 build_dir，不隨呼叫者 CWD 改變
  cmake_args=(
    "-B=${build_dir}"
    "-G=Ninja"
    "-S=${script_dir}/.."
    "-DBUILD_WERROR=OFF"
    "-DBUILD_TESTS=OFF"  # 發佈用的建置不編測試（和 Windows 的建置腳本一致）；要跑測試自己建一個目錄
    "-DCMAKE_BUILD_TYPE=Release"
    "-DCMAKE_INSTALL_PREFIX=/usr"
    "-DSUNSHINE_ASSETS_DIR=share/sunshine"
    "-DSUNSHINE_EXECUTABLE_PATH=/usr/bin/viplestream-server"
    "-DSUNSHINE_ENABLE_DRM=ON"
    "-DSUNSHINE_ENABLE_PORTAL=ON"
    "-DSUNSHINE_ENABLE_WAYLAND=ON"
    "-DSUNSHINE_ENABLE_X11=ON"
  )

  if [[ "$appimage_build" == 1 ]]; then
    cmake_args+=("-DSUNSHINE_BUILD_APPIMAGE=ON")
  fi

  # VipleStream §K.1: VAAPI=OFF doesn't help — FetchContent FFmpeg pre-built
  # libavutil.a unconditionally pulls hwcontext_vaapi.o which references
  # vaMapBuffer2 (libva 2.21+ symbol).  Ubuntu 24.04 noble apt's libva-dev is
  # 2.20 (no vaMapBuffer2); scripts/wsl_build_moonlight.sh installs libva
  # 2.23 from intel/libva source build into /usr/local/lib.  Force the linker
  # to look there first so the symbol resolves.
  cmake_args+=("-DCMAKE_PREFIX_PATH=/usr/local")
  # §REVIEW-1204 U438#1：只有這台真的自備那份 libva 時才加。無條件加的話，發佈的 server 會帶 RUNPATH /usr/local/lib，
  # 先載入使用者機器上那裡的同名函式庫。不加時也要明講空值：既有建置目錄的 CMakeCache 會留著舊旗標。
  local exe_linker_flags=""
  if [[ -e "/usr/local/lib/libva.so.2" ]]; then
    exe_linker_flags="-L/usr/local/lib -Wl,-rpath,/usr/local/lib"
  fi
  cmake_args+=("-DCMAKE_EXE_LINKER_FLAGS=${exe_linker_flags}")
  if [[ "$skip_libva" == 1 ]]; then
    cmake_args+=("-DSUNSHINE_ENABLE_VAAPI=OFF")
  fi

  # Publisher metadata
  # §REVIEW-1215 R001：雙引號陣列元素內不再包單引號，否則單引號會原樣進到 CMake 變數值
  if [[ -n "$publisher_name" ]]; then
    cmake_args+=("-DSUNSHINE_PUBLISHER_NAME=${publisher_name}")
  fi
  if [[ -n "$publisher_website" ]]; then
    cmake_args+=("-DSUNSHINE_PUBLISHER_WEBSITE=${publisher_website}")
  fi
  if [[ -n "$publisher_issue_url" ]]; then
    cmake_args+=("-DSUNSHINE_PUBLISHER_ISSUE_URL=${publisher_issue_url}")
  fi

  # §MPQUIC-LINUX：多路徑 QUIC（client 早就編入）。子模組沒初始化就不開，主機會照實說沒有 QUIC
  if [[ -f "third-party/picoquic/CMakeLists.txt" ]]; then
    cmake_args+=("-DVIPLE_MPQUIC=ON" "-DBUILD_DEMO=OFF" "-DBUILD_LOGREADER=OFF" "-Dpicoquic_BUILD_TESTS=OFF" "-DCMAKE_POLICY_VERSION_MINIMUM=3.5")
  fi

  # Handle doxygen docs flag
  if ! check_version "${DOXYGEN}" "$doxygen_min" "$doxygen_max" && [[ "${SUNSHINE_COMPILE_DOXYGEN}" != "true" ]]; then
    cmake_args+=("-DBUILD_DOCS=OFF")
  fi

  # CachyOS 這類 PEP 668 系統不能對系統 Python 跑 pip。呼叫端給一個已裝 jinja2 的 venv 時，glad 就用它。
  if [[ -n "${SUNSHINE_PYTHON:-}" ]]; then
    cmake_args+=("-DGLAD_SKIP_PIP_INSTALL=ON")
    cmake_args+=("-DPython_EXECUTABLE=${SUNSHINE_PYTHON}")
  fi

  # Handle CUDA
  if [[ "$skip_cuda" == 0 ]]; then
    cmake_args+=("-DSUNSHINE_ENABLE_CUDA=ON")
    if [[ -n "$nvcc_path" ]]; then
      cmake_args+=("-DCMAKE_CUDA_COMPILER:PATH=$nvcc_path")
      cmake_args+=("-DCMAKE_CUDA_HOST_COMPILER=${CC}")
    fi
  else
    cmake_args+=("-DSUNSHINE_ENABLE_CUDA=OFF")
  fi

  # Cmake stuff here
  mkdir -p "${build_dir}"
  echo "cmake args:"
  echo "${cmake_args[@]}"
  cmake "${cmake_args[@]}"
  return 0
}

function run_step_validation() {
  echo "Running step: Validation"

  # Run appstream validation, etc.
  appstreamcli validate "${build_dir}/app.viplestream.server.metainfo.xml"
  appstream-util validate "${build_dir}/app.viplestream.server.metainfo.xml"
  desktop-file-validate "${build_dir}/app.viplestream.server.desktop"
  if [[ "$appimage_build" == 0 ]]; then
    desktop-file-validate "${build_dir}/app.viplestream.server.terminal.desktop"
  fi
  return 0
}

function run_step_build() {
  echo "Running step: Build"

  # Setup NVM environment if needed (for web UI builds)
  setup_nvm_environment

  # Build the project. 測試目標編不過不該讓 server 二進位建不出來，所以 all 失敗時改只建 server。
  # web-ui 不是 sunshine 的相依，要明講，否則安裝包可能缺網頁介面；這兩個再失敗就真的失敗。
  if ! ninja -C "${build_dir}" -j"${num_processors}"; then
    echo "ninja all failed; building the sunshine and web-ui targets so the server and its web interface are still produced"
    ninja -C "${build_dir}" -j"${num_processors}" sunshine web-ui || return 1
  fi
  return 0
}

function run_step_package() {
  echo "Running step: Package"

  # Create the package
  if [[ "$skip_package" == 0 ]]; then
    if [[ "$distro" == "debian" ]] || [[ "$distro" == "ubuntu" ]]; then
      cpack -G DEB --config "${build_dir}/CPackConfig.cmake"
      # VipleStream §PKG-SYSTEMD：單元檔名要是 app-<FQDN>.service，portal 才認得出程式（權限對話框才有名稱）
      local deb="${build_dir}/cpack_artifacts/VipleStream-Server.deb"
      local f listing
      listing=$(dpkg-deb -c "$deb")  # 先存起來：直接接 grep -q 會讓 dpkg-deb 吃到 SIGPIPE、印一堆錯誤
      for f in "/systemd/user/app-app.viplestream.server.service" "/rules.d/60-sunshine.rules" "/modules-load.d/60-sunshine.conf"; do
        if ! grep -q -- "$f\$" <<< "$listing"; then
          echo "error: $deb is missing *$f (systemd-dev / pkg-config systemd udev not found?)"
          return 1
        fi
      done
    elif [[ "$distro" == "fedora" ]]; then
      cpack -G RPM --config "${build_dir}/CPackConfig.cmake"
    fi
  fi
  return 0
}

function run_step_cleanup() {
  echo "Running step: Cleanup"

  # restore the math-vector.h file
  if [[ "$skip_cleanup" == 0 ]] && [[ "$architecture" == "${AARCH64}" ]] && [[ -n "$math_vector_file" ]] && [[ -f "$math_vector_file.bak" ]]; then
    ${sudo_cmd} mv -f "$math_vector_file.bak" "$math_vector_file"
  fi
  return 0
}

function run_install() {
  case "$step" in
    deps)
      run_step_deps
      ;;
    cmake)
      run_step_cmake
      ;;
    validation)
      run_step_validation
      ;;
    build)
      run_step_build
      ;;
    package)
      run_step_package
      ;;
    cleanup)
      run_step_cleanup
      ;;
    all)
      run_step_deps
      run_step_cmake
      run_step_validation
      run_step_build
      run_step_package
      run_step_cleanup
      ;;
    *)
      echo "Invalid step: $step"
      echo "Valid steps are: deps, cmake, validation, build, package, cleanup, all"
      exit 1
      ;;
  esac
  return 0
}

# Determine the OS and call the appropriate function
cat /etc/os-release

if grep -q "Arch Linux" /etc/os-release || grep -q '^ID=cachyos$' /etc/os-release; then
  # CachyOS 的 os-release 沒有 "Arch Linux" 字樣，套件庫與 Arch 相同。gcc 版號檔名見 export_gcc。
  distro="arch"
  version=""
  package_update_command="${sudo_cmd} pacman -Syu --noconfirm"
  package_install_command="${sudo_cmd} pacman -Sy --needed"
  nvm_node=0
  gcc_version="14"
elif grep -q "Debian GNU/Linux 12 (bookworm)" /etc/os-release; then
  distro="debian"
  version="12"
  package_update_command="${sudo_cmd} apt-get update"
  package_install_command="${sudo_cmd} apt-get install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="13"
  nvm_node=0
elif grep -q "Debian GNU/Linux 13 (trixie)" /etc/os-release; then
  distro="debian"
  version="13"
  package_update_command="${sudo_cmd} apt-get update"
  package_install_command="${sudo_cmd} apt-get install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="14"
  nvm_node=0
elif grep -q "PLATFORM_ID=\"platform:f42\"" /etc/os-release; then
  distro="fedora"
  version="42"
  package_update_command="${sudo_cmd} dnf update -y"
  package_install_command="${sudo_cmd} dnf install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="14"
  nvm_node=0
elif grep -q '^ID=fedora$' /etc/os-release && grep -q '^VERSION_ID=43$' /etc/os-release; then
  distro="fedora"
  version="43"
  package_update_command="${sudo_cmd} dnf update -y"
  package_install_command="${sudo_cmd} dnf install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="14"
  nvm_node=0
elif grep -q '^ID=fedora$' /etc/os-release && grep -q '^VERSION_ID=44$' /etc/os-release; then
  distro="fedora"
  version="44"
  package_update_command="${sudo_cmd} dnf update -y"
  package_install_command="${sudo_cmd} dnf install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="14"
  nvm_node=0
elif grep -q '^ID=fedora$' /etc/os-release && grep -q '^VERSION_ID=45$' /etc/os-release; then
  distro="fedora"
  version="45"
  package_update_command="${sudo_cmd} dnf update -y"
  package_install_command="${sudo_cmd} dnf install -y"
  cuda_version="13.1.1"
  cuda_build="590.48.01"
  gcc_version="15"
  nvm_node=0
elif grep -q "Ubuntu 22.04" /etc/os-release; then
  distro="ubuntu"
  version="22.04"
  package_update_command="${sudo_cmd} apt-get update"
  package_install_command="${sudo_cmd} apt-get install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="14"
  nvm_node=1
elif grep -q "Ubuntu 24.04" /etc/os-release; then
  distro="ubuntu"
  version="24.04"
  package_update_command="${sudo_cmd} apt-get update"
  package_install_command="${sudo_cmd} apt-get install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="14"
  nvm_node=1
elif grep -q "Ubuntu 25.04" /etc/os-release; then
  distro="ubuntu"
  version="25.04"
  package_update_command="${sudo_cmd} apt-get update"
  package_install_command="${sudo_cmd} apt-get install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="14"
  nvm_node=0
elif grep -qE "Ubuntu (25.10|26.04)" /etc/os-release; then
  distro="ubuntu"
  version="25.10"
  package_update_command="${sudo_cmd} apt-get update"
  package_install_command="${sudo_cmd} apt-get install -y"
  cuda_version="12.9.1"
  cuda_build="575.57.08"
  gcc_version="14"
  nvm_node=0
else
  echo "Unsupported Distro or Version"
  exit 1
fi

architecture=$(uname -m)

echo "Detected Distro: $distro"
echo "Detected Version: $version"
echo "Detected Architecture: $architecture"

if [[ "$architecture" != "x86_64" ]] && [[ "$architecture" != "${AARCH64}" ]]; then
  echo "Unsupported Architecture"
  exit 1
fi

# export variables for github actions ci
if [[ -f "$GITHUB_ENV" ]]; then
  {
    echo "CC=gcc-${gcc_version}"
    echo "CXX=g++-${gcc_version}"
    echo "GCC_VERSION=${gcc_version}"
  } >> "$GITHUB_ENV"
fi

# get directory of this script
script_dir="$( cd "$( dirname "${BASH_SOURCE[0]}" )" >/dev/null 2>&1 && pwd )"
build_dir=$(readlink -f "$script_dir/../build")
echo "Script Directory: $script_dir"
echo "Build Directory: $build_dir"
mkdir -p "$build_dir"

run_install
