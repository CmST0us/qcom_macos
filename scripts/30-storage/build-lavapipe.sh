#!/usr/bin/env bash
# Snapshot the same Mesa/LLVM inputs as the XnuCpuMetal release, then install
# a SectionMemoryManager::MemoryMapper for macOS JIT code pages.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
cd "$REPO_ROOT"
for cmd in cmake ninja xcrun curl shasum tar glslangValidator patch; do require_cmd "$cmd"; done
python="${QCOM_MACOS_PYTHON:-python3.13}"
jobs="${QCOM_MACOS_BUILD_JOBS:-8}"
work="$BUILD_DIR/cpu-metal"
downloads="${QCOM_MACOS_DL_DIR:-$REPO_ROOT/dl}/q8b-cpu-metal"
upstream="$THIRD_PARTY_DIR/xnulinux/gpu/xnu-cpu-metal"
llvm_rev=ca7933e47d3a3451d81e72ac174dcb5aa28b59d1
llvm="$work/llvm-project-$llvm_rev"
mesa="$work/mesa-26.3.1"
mkdir -p "$downloads" "$work"
[ -f "$upstream/scripts/fetch-sources.sh" ] || die "请先执行 make fetch"
stage=$(mktemp -d "$work/lavapipe.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT

fetch_pinned() {
    local dest="$downloads/$1" url="$2" digest="$3"
    if [ ! -f "$dest" ]; then
        curl -fLsS --retry 3 "$url" -o "$stage/input"
        printf '%s  %s\n' "$digest" "$stage/input" | shasum -a 256 -c -
        mv "$stage/input" "$dest"
    else
        printf '%s  %s\n' "$digest" "$dest" | shasum -a 256 -c -
    fi
}

fetch_pinned llvm22.tar.gz "https://codeload.github.com/llvm/llvm-project/tar.gz/$llvm_rev" \
    9dd0aba32a0c2b9e8e808e9b67502cc977f22220f67268bbfd937fa07e5ee6ce
fetch_pinned mesa-26.3.1.tar.xz "https://archive.mesa3d.org/mesa-26.3.1.tar.xz" \
    4e4e438eac7b840a9383988cbb7c08dad8041da544b9319fc26d319fa7348961

if [ ! -d "$llvm" ]; then
    tar xf "$downloads/llvm22.tar.gz" -C "$stage" --exclude '*/llvm/test' \
        --exclude '*/llvm/unittests' --exclude '*/llvm/docs' \
        "llvm-project-$llvm_rev/llvm" "llvm-project-$llvm_rev/cmake" \
        "llvm-project-$llvm_rev/third-party" "llvm-project-$llvm_rev/libc"
    mv "$stage/llvm-project-$llvm_rev" "$llvm"
fi

# The unpacked source is inside the board checkout. Give LLVM the archive's
# revision explicitly so the parent Git HEAD cannot change the renderer.
cmake -G Ninja -S "$llvm/llvm" -B "$work/llvm-q8b" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
    -DLLVM_FORCE_VC_REVISION="$llvm_rev" -DLLVM_FORCE_VC_REPOSITORY=https://github.com/llvm/llvm-project \
    -DCMAKE_OSX_ARCHITECTURES=arm64e -DCMAKE_INSTALL_PREFIX="$work/llvm-q8b-install" \
    -DLLVM_TARGETS_TO_BUILD=AArch64 -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_DOCS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_BUILD_UTILS=OFF \
    -DLLVM_BUILD_TOOLS=OFF -DLLVM_TOOL_LLVM_CONFIG_BUILD=ON -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_ZLIB=ON -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_RTTI=ON \
    -DLLVM_BUILD_LLVM_DYLIB=OFF -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_ENABLE_PROJECTS= \
    -DLLVM_PARALLEL_LINK_JOBS=2 -DLLVM_ENABLE_BINDINGS=OFF \
    -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG"
ninja -C "$work/llvm-q8b" -j"$jobs"
ninja -C "$work/llvm-q8b" llvm-config
"$work/llvm-q8b/bin/llvm-config" --version --targets-built --shared-mode

venv="$work/mesa-env"
if [ ! -x "$venv/bin/python3" ]; then "$python" -m venv "$venv"; fi
"$venv/bin/python3" -m pip install --disable-pip-version-check meson==1.10.2 mako==1.3.10 \
    pyyaml==6.0.3 packaging==26.0 MarkupSafe==3.0.3

patches=("$upstream"/patches/mesa/*.patch "$BOARD_DIR/runtime/qcom-macos-lavapipe.patch")
shasum -a 256 "${patches[@]}" | cut -d' ' -f1 > "$stage/inputs"
if ! cmp -s "$stage/inputs" "$mesa/.q8b-patches"; then
    tar xf "$downloads/mesa-26.3.1.tar.xz" -C "$stage"
    for change in "${patches[@]}"; do
        patch -s -F 0 -p1 -d "$stage/mesa-26.3.1" -i "$change"
    done
    cp "$stage/inputs" "$stage/mesa-26.3.1/.q8b-patches"
    if [ -d "$mesa" ]; then mv "$mesa" "$stage/previous"; fi
    mv "$stage/mesa-26.3.1" "$mesa"
fi
target="$mesa/src/gallium/auxiliary/gallivm/qcom_macos_shader_memory.h"
cmp -s "$BOARD_DIR/runtime/qcom_macos_shader_memory.h" "$target" || cp "$BOARD_DIR/runtime/qcom_macos_shader_memory.h" "$target"
export CC=/usr/bin/clang CXX=/usr/bin/clang++ OBJC=/usr/bin/clang OBJCXX=/usr/bin/clang++
export PATH="$venv/bin:$work/llvm-q8b/bin:$PATH"
output="$work/mesa-q8b"
if [ ! -f "$output/build.ninja" ]; then
    meson setup "$output" "$mesa" --prefix="$work/mesa-target" --buildtype=release --wrap-mode=nofallback \
        -Dc_args="-arch arm64e" -Dcpp_args="-arch arm64e" -Dobjc_args="-arch arm64e" -Dobjcpp_args="-arch arm64e" \
        -Dc_link_args="-arch arm64e" -Dcpp_link_args="-arch arm64e" -Dobjc_link_args="-arch arm64e" -Dobjcpp_link_args="-arch arm64e" \
        -Dplatforms= -Dgallium-drivers=llvmpipe -Dvulkan-drivers=swrast -Dglx=disabled \
        -Degl=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled \
        -Dllvm-orcjit=false -Dshared-llvm=disabled -Dzstd=disabled -Dxmlconfig=disabled \
        -Dshader-cache=enabled -Dshader-cache-max-size=256M -Dvideo-codecs= -Dvalgrind=disabled \
        -Dlibunwind=disabled -Dbuild-tests=false -Dspirv-tools=disabled
fi
driver=src/gallium/targets/lavapipe/libvulkan_lvp.dylib
ninja -j"$jobs" -C "$output" "$driver"
xcrun lipo "$output/$driver" -verify_arch arm64e
xcrun otool -L "$output/$driver"
