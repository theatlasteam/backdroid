#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NDK="${ROOT}/.sources/android-ndk-r19c"
CORE_INC="${ROOT}/.sources/aosp-kitkat-core/include"
HW_INC="${ROOT}/.sources/aosp-kitkat-libhardware/include"
APIS="${1:-19 16}"

for API in ${APIS}; do
    echo "=== Building bare-metal HAL shims for API ${API} ==="
    BIN="${NDK}/toolchains/llvm/prebuilt/linux-x86_64/bin"
    CC="${BIN}/armv7a-linux-androideabi${API}-clang"
    CXX="${BIN}/armv7a-linux-androideabi${API}-clang++"
    LIBCXX="${NDK}/sources/cxx-stl/llvm-libc++/libs/armeabi-v7a"
    SYSLIBS="${ROOT}/build/shims/syslibs-api${API}"
    ODIR="${ROOT}/build/shims/api${API}/hw"
    BDIR="${ROOT}/build/shims-obj-api${API}"
    BINDIR="${ROOT}/build/shims/api${API}/bin"
    mkdir -p "${ODIR}" "${BDIR}" "${BINDIR}"

    COMMON_FLAGS=(
        -march=armv7-a -mfloat-abi=softfp -mfpu=neon -marm
        -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
        -DANDROID -DHAVE_ANDROID_OS=1 -DHAVE_SYS_UIO_H=1
        -D__ANDROID_API__="${API}"
        -I"${ROOT}/shims/include"
        -isystem "${CORE_INC}"
        -isystem "${HW_INC}"
    )

    LINK_COMMON=(
        -march=armv7-a -mfloat-abi=softfp -mfpu=neon
        -shared -Wl,--gc-sections -Wl,--exclude-libs,ALL
        -Wl,--hash-style=both -Wl,--no-undefined
        -L"${SYSLIBS}"
    )

    # 1. gralloc.default.so (bare-metal /dev/graphics/fb0 + ashmem)
    echo "  -> gralloc.default.so"
    for f in framebuffer.cpp gralloc.cpp mapper.cpp; do
        "${CXX}" "${COMMON_FLAGS[@]}" -std=c++11 -fno-exceptions -fno-rtti \
            -DLOG_TAG=\"gralloc_backdroid\" \
            -c "${ROOT}/shims/gralloc/${f}" -o "${BDIR}/gralloc_${f%.cpp}.o"
    done
    "${CXX}" "${LINK_COMMON[@]}" -nostdlib++ -Wl,-soname,gralloc.default.so \
        "${BDIR}/gralloc_framebuffer.o" "${BDIR}/gralloc_gralloc.o" "${BDIR}/gralloc_mapper.o" \
        -L"${LIBCXX}" -lc++_static -lc++abi -landroid_support -lunwind -latomic \
        -lcutils -llog -ldl -lm -lc \
        -o "${ODIR}/gralloc.default.so"

    # 2. audio.primary.default.so (TinyALSA MT6765/MT6357 + null PCM fallback)
    echo "  -> audio.primary.default.so"
    "${CC}" "${COMMON_FLAGS[@]}" -std=c99 \
        -c "${ROOT}/shims/hal/audio_primary_stub.c" -o "${BDIR}/audio_primary_stub.o"
    "${CC}" "${LINK_COMMON[@]}" -Wl,-soname,audio.primary.default.so \
        "${BDIR}/audio_primary_stub.o" -ltinyalsa -llog -lc \
        -o "${ODIR}/audio.primary.default.so"

    # 3. audio_policy.default.so (volume + headset routing + capture)
    echo "  -> audio_policy.default.so"
    "${CC}" "${COMMON_FLAGS[@]}" -std=c99 \
        -c "${ROOT}/shims/hal/audio_policy_stub.c" -o "${BDIR}/audio_policy_stub.o"
    "${CC}" "${LINK_COMMON[@]}" -Wl,-soname,audio_policy.default.so \
        "${BDIR}/audio_policy_stub.o" -llog -lm -lc \
        -o "${ODIR}/audio_policy.default.so"

    # 4. lights.default.so
    echo "  -> lights.default.so"
    "${CC}" "${COMMON_FLAGS[@]}" -std=c99 \
        -c "${ROOT}/shims/hal/lights_stub.c" -o "${BDIR}/lights_stub.o"
    "${CC}" "${LINK_COMMON[@]}" -Wl,-soname,lights.default.so \
        "${BDIR}/lights_stub.o" -llog -lc \
        -o "${ODIR}/lights.default.so"

    # 5. power.default.so
    echo "  -> power.default.so"
    "${CC}" "${COMMON_FLAGS[@]}" -std=c99 \
        -c "${ROOT}/shims/hal/power_stub.c" -o "${BDIR}/power_stub.o"
    "${CC}" "${LINK_COMMON[@]}" -Wl,-soname,power.default.so \
        "${BDIR}/power_stub.o" -llog -lc \
        -o "${ODIR}/power.default.so"

    # 6. hwcomposer.default.so (multi-threaded ARM NEON HWC 1.2, API 19+)
    if [[ "${API}" -ge 19 ]]; then
        echo "  -> hwcomposer.default.so"
        "${CXX}" "${COMMON_FLAGS[@]}" -O3 -std=c++11 -fno-exceptions -fno-rtti \
            -I"${ROOT}/shims/gralloc" \
            -DLOG_TAG=\"hwc_backdroid\" \
            -c "${ROOT}/shims/hal/hwcomposer_fb.cpp" -o "${BDIR}/hwcomposer_fb.o"
        "${CXX}" "${LINK_COMMON[@]}" -nostdlib++ -Wl,-soname,hwcomposer.default.so \
            "${BDIR}/hwcomposer_fb.o" \
            -L"${LIBCXX}" -lc++_static -lc++abi -landroid_support -lunwind -latomic \
            -lcutils -lhardware -llog -ldl -lm -lc \
            -o "${ODIR}/hwcomposer.default.so"

        echo "  -> bin/backdroid-wmt-init"
        "${CC}" "${COMMON_FLAGS[@]}" -std=c99 -pie \
            -Wl,--hash-style=both -L"${SYSLIBS}" \
            "${ROOT}/shims/hal/wmt_init.c" -lcutils -llog -lc \
            -o "${BINDIR}/backdroid-wmt-init"

        echo "  -> bin/ccci_mdinit"
        "${CC}" "${COMMON_FLAGS[@]}" -std=c99 -pie \
            -Wl,--hash-style=both -L"${SYSLIBS}" \
            "${ROOT}/shims/hal/ccci_init.c" -lcutils -llog -lc \
            -o "${BINDIR}/ccci_mdinit"
    fi

    ls -lh "${ODIR}"
done
