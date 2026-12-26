#!/usr/bin/env python3
"""Generate a Ninja build file to cross-compile AOSP SwiftShader (android-9.0.0_r61)
with the Subzero ARM32 JIT backend using Android NDK r19c.

Produces:
  - libEGL_swiftshader.so
  - libGLESv1_CM_swiftshader.so
  - libGLESv2_swiftshader.so
"""

import argparse
import os
import sys


def ninja_escape(path: str) -> str:
    return path.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


LIBSUBZERO_SOURCES = [
    "third_party/subzero/src/IceAssembler.cpp",
    "third_party/subzero/src/IceCfg.cpp",
    "third_party/subzero/src/IceCfgNode.cpp",
    "third_party/subzero/src/IceClFlags.cpp",
    "third_party/subzero/src/IceELFObjectWriter.cpp",
    "third_party/subzero/src/IceELFSection.cpp",
    "third_party/subzero/src/IceFixups.cpp",
    "third_party/subzero/src/IceGlobalContext.cpp",
    "third_party/subzero/src/IceGlobalInits.cpp",
    "third_party/subzero/src/IceInst.cpp",
    "third_party/subzero/src/IceInstrumentation.cpp",
    "third_party/subzero/src/IceIntrinsics.cpp",
    "third_party/subzero/src/IceLiveness.cpp",
    "third_party/subzero/src/IceLoopAnalyzer.cpp",
    "third_party/subzero/src/IceMangling.cpp",
    "third_party/subzero/src/IceMemory.cpp",
    "third_party/subzero/src/IceOperand.cpp",
    "third_party/subzero/src/IceRangeSpec.cpp",
    "third_party/subzero/src/IceRegAlloc.cpp",
    "third_party/subzero/src/IceRevision.cpp",
    "third_party/subzero/src/IceRNG.cpp",
    "third_party/subzero/src/IceSwitchLowering.cpp",
    "third_party/subzero/src/IceTargetLowering.cpp",
    "third_party/subzero/src/IceThreading.cpp",
    "third_party/subzero/src/IceTimerTree.cpp",
    "third_party/subzero/src/IceTypes.cpp",
    "third_party/subzero/src/IceVariableSplitting.cpp",
    # ARM32 backend
    "third_party/subzero/src/IceAssemblerARM32.cpp",
    "third_party/subzero/src/IceTargetLoweringARM32.cpp",
    "third_party/subzero/src/IceInstARM32.cpp",
    # llvm-subzero Support dependencies
    "third_party/llvm-subzero/lib/Support/APInt.cpp",
    "third_party/llvm-subzero/lib/Support/Atomic.cpp",
    "third_party/llvm-subzero/lib/Support/circular_raw_ostream.cpp",
    "third_party/llvm-subzero/lib/Support/CommandLine.cpp",
    "third_party/llvm-subzero/lib/Support/ConvertUTF.cpp",
    "third_party/llvm-subzero/lib/Support/ConvertUTFWrapper.cpp",
    "third_party/llvm-subzero/lib/Support/Debug.cpp",
    "third_party/llvm-subzero/lib/Support/ErrorHandling.cpp",
    "third_party/llvm-subzero/lib/Support/FoldingSet.cpp",
    "third_party/llvm-subzero/lib/Support/Hashing.cpp",
    "third_party/llvm-subzero/lib/Support/Host.cpp",
    "third_party/llvm-subzero/lib/Support/ManagedStatic.cpp",
    "third_party/llvm-subzero/lib/Support/MemoryBuffer.cpp",
    "third_party/llvm-subzero/lib/Support/Mutex.cpp",
    "third_party/llvm-subzero/lib/Support/NativeFormatting.cpp",
    "third_party/llvm-subzero/lib/Support/Path.cpp",
    "third_party/llvm-subzero/lib/Support/Process.cpp",
    "third_party/llvm-subzero/lib/Support/Program.cpp",
    "third_party/llvm-subzero/lib/Support/raw_ostream.cpp",
    "third_party/llvm-subzero/lib/Support/raw_os_ostream.cpp",
    "third_party/llvm-subzero/lib/Support/regcomp.c",
    "third_party/llvm-subzero/lib/Support/regerror.c",
    "third_party/llvm-subzero/lib/Support/Regex.cpp",
    "third_party/llvm-subzero/lib/Support/regexec.c",
    "third_party/llvm-subzero/lib/Support/regfree.c",
    "third_party/llvm-subzero/lib/Support/regstrlcpy.c",
    "third_party/llvm-subzero/lib/Support/Signals.cpp",
    "third_party/llvm-subzero/lib/Support/SmallPtrSet.cpp",
    "third_party/llvm-subzero/lib/Support/SmallVector.cpp",
    "third_party/llvm-subzero/lib/Support/StringExtras.cpp",
    "third_party/llvm-subzero/lib/Support/StringMap.cpp",
    "third_party/llvm-subzero/lib/Support/StringRef.cpp",
    "third_party/llvm-subzero/lib/Support/StringSaver.cpp",
    "third_party/llvm-subzero/lib/Support/TargetParser.cpp",
    "third_party/llvm-subzero/lib/Support/Threading.cpp",
    "third_party/llvm-subzero/lib/Support/Timer.cpp",
    "third_party/llvm-subzero/lib/Support/Triple.cpp",
    "third_party/llvm-subzero/lib/Support/Twine.cpp",
]

SWIFTSHADER_TOP_SOURCES = [
    "src/Common/CPUID.cpp",
    "src/Common/Configurator.cpp",
    "src/Common/DebugAndroid.cpp",
    "src/Common/GrallocAndroid.cpp",
    "src/Common/Half.cpp",
    "src/Common/Math.cpp",
    "src/Common/Memory.cpp",
    "src/Common/Resource.cpp",
    "src/Common/Socket.cpp",
    "src/Common/Thread.cpp",
    "src/Common/Timer.cpp",
    "src/Main/Config.cpp",
    "src/Main/FrameBuffer.cpp",
    "src/Main/FrameBufferAndroid.cpp",
    "src/Main/SwiftConfig.cpp",
    "src/Reactor/SubzeroReactor.cpp",
    "src/Reactor/Routine.cpp",
    "src/Reactor/Optimizer.cpp",
    "src/Renderer/Blitter.cpp",
    "src/Renderer/Clipper.cpp",
    "src/Renderer/Color.cpp",
    "src/Renderer/Context.cpp",
    "src/Renderer/ETC_Decoder.cpp",
    "src/Renderer/Matrix.cpp",
    "src/Renderer/PixelProcessor.cpp",
    "src/Renderer/Plane.cpp",
    "src/Renderer/Point.cpp",
    "src/Renderer/QuadRasterizer.cpp",
    "src/Renderer/Renderer.cpp",
    "src/Renderer/Sampler.cpp",
    "src/Renderer/SetupProcessor.cpp",
    "src/Renderer/Surface.cpp",
    "src/Renderer/TextureStage.cpp",
    "src/Renderer/Vector.cpp",
    "src/Renderer/VertexProcessor.cpp",
    "src/Shader/Constants.cpp",
    "src/Shader/PixelPipeline.cpp",
    "src/Shader/PixelProgram.cpp",
    "src/Shader/PixelRoutine.cpp",
    "src/Shader/PixelShader.cpp",
    "src/Shader/SamplerCore.cpp",
    "src/Shader/SetupRoutine.cpp",
    "src/Shader/Shader.cpp",
    "src/Shader/ShaderCore.cpp",
    "src/Shader/VertexPipeline.cpp",
    "src/Shader/VertexProgram.cpp",
    "src/Shader/VertexRoutine.cpp",
    "src/Shader/VertexShader.cpp",
    "src/OpenGL/common/Image.cpp",
    "src/OpenGL/common/Object.cpp",
    "src/OpenGL/common/MatrixStack.cpp",
]

COMPILER_SOURCES = [
    "src/OpenGL/compiler/preprocessor/DiagnosticsBase.cpp",
    "src/OpenGL/compiler/preprocessor/DirectiveHandlerBase.cpp",
    "src/OpenGL/compiler/preprocessor/DirectiveParser.cpp",
    "src/OpenGL/compiler/preprocessor/ExpressionParser.cpp",
    "src/OpenGL/compiler/preprocessor/Input.cpp",
    "src/OpenGL/compiler/preprocessor/Lexer.cpp",
    "src/OpenGL/compiler/preprocessor/Macro.cpp",
    "src/OpenGL/compiler/preprocessor/MacroExpander.cpp",
    "src/OpenGL/compiler/preprocessor/Preprocessor.cpp",
    "src/OpenGL/compiler/preprocessor/Token.cpp",
    "src/OpenGL/compiler/preprocessor/Tokenizer.cpp",
    "src/OpenGL/compiler/AnalyzeCallDepth.cpp",
    "src/OpenGL/compiler/Compiler.cpp",
    "src/OpenGL/compiler/debug.cpp",
    "src/OpenGL/compiler/Diagnostics.cpp",
    "src/OpenGL/compiler/DirectiveHandler.cpp",
    "src/OpenGL/compiler/glslang_lex.cpp",
    "src/OpenGL/compiler/glslang_tab.cpp",
    "src/OpenGL/compiler/InfoSink.cpp",
    "src/OpenGL/compiler/Initialize.cpp",
    "src/OpenGL/compiler/InitializeParseContext.cpp",
    "src/OpenGL/compiler/IntermTraverse.cpp",
    "src/OpenGL/compiler/Intermediate.cpp",
    "src/OpenGL/compiler/intermOut.cpp",
    "src/OpenGL/compiler/ossource_posix.cpp",
    "src/OpenGL/compiler/OutputASM.cpp",
    "src/OpenGL/compiler/parseConst.cpp",
    "src/OpenGL/compiler/ParseHelper.cpp",
    "src/OpenGL/compiler/PoolAlloc.cpp",
    "src/OpenGL/compiler/SymbolTable.cpp",
    "src/OpenGL/compiler/TranslatorASM.cpp",
    "src/OpenGL/compiler/util.cpp",
    "src/OpenGL/compiler/ValidateLimitations.cpp",
    "src/OpenGL/compiler/ValidateSwitch.cpp",
]

LIBEGL_SOURCES = [
    "src/OpenGL/libEGL/Config.cpp",
    "src/OpenGL/libEGL/Display.cpp",
    "src/OpenGL/libEGL/Surface.cpp",
    "src/OpenGL/libEGL/libEGL.cpp",
    "src/OpenGL/libEGL/main.cpp",
]

LIBGLESV2_SOURCES = [
    "src/OpenGL/libGLESv2/Buffer.cpp",
    "src/OpenGL/libGLESv2/Context.cpp",
    "src/OpenGL/libGLESv2/Device.cpp",
    "src/OpenGL/libGLESv2/Fence.cpp",
    "src/OpenGL/libGLESv2/Framebuffer.cpp",
    "src/OpenGL/libGLESv2/IndexDataManager.cpp",
    "src/OpenGL/libGLESv2/libGLESv2.cpp",
    "src/OpenGL/libGLESv2/libGLESv3.cpp",
    "src/OpenGL/libGLESv2/main.cpp",
    "src/OpenGL/libGLESv2/entry_points.cpp",
    "src/OpenGL/libGLESv2/Program.cpp",
    "src/OpenGL/libGLESv2/Query.cpp",
    "src/OpenGL/libGLESv2/Renderbuffer.cpp",
    "src/OpenGL/libGLESv2/ResourceManager.cpp",
    "src/OpenGL/libGLESv2/Shader.cpp",
    "src/OpenGL/libGLESv2/Texture.cpp",
    "src/OpenGL/libGLESv2/TransformFeedback.cpp",
    "src/OpenGL/libGLESv2/utilities.cpp",
    "src/OpenGL/libGLESv2/VertexArray.cpp",
    "src/OpenGL/libGLESv2/VertexDataManager.cpp",
]

LIBGLES_CM_SOURCES = [
    "src/OpenGL/libGLES_CM/Buffer.cpp",
    "src/OpenGL/libGLES_CM/Context.cpp",
    "src/OpenGL/libGLES_CM/Device.cpp",
    "src/OpenGL/libGLES_CM/Framebuffer.cpp",
    "src/OpenGL/libGLES_CM/IndexDataManager.cpp",
    "src/OpenGL/libGLES_CM/libGLES_CM.cpp",
    "src/OpenGL/libGLES_CM/main.cpp",
    "src/OpenGL/libGLES_CM/Renderbuffer.cpp",
    "src/OpenGL/libGLES_CM/ResourceManager.cpp",
    "src/OpenGL/libGLES_CM/Texture.cpp",
    "src/OpenGL/libGLES_CM/utilities.cpp",
    "src/OpenGL/libGLES_CM/VertexDataManager.cpp",
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True, help="SwiftShader build source dir")
    ap.add_argument("--api", type=int, required=True, choices=[16, 19])
    ap.add_argument("--ndk", required=True, help="Android NDK r19c root")
    ap.add_argument("--core-inc", required=True, help="aosp-kitkat-core/include")
    ap.add_argument("--hw-inc", required=True, help="aosp-kitkat-libhardware/include")
    ap.add_argument("--syslibs", required=True, help="Extracted AOSP /lib dir")
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--out-dir", required=True)
    args = ap.parse_args()

    src = os.path.abspath(args.src)
    build_dir = os.path.abspath(args.build_dir)
    out_dir = os.path.abspath(args.out_dir)
    ndk_bin = os.path.join(args.ndk, "toolchains/llvm/prebuilt/linux-x86_64/bin")
    cc = os.path.join(ndk_bin, f"armv7a-linux-androideabi{args.api}-clang")
    cxx = os.path.join(ndk_bin, f"armv7a-linux-androideabi{args.api}-clang++")
    ar = os.path.join(ndk_bin, "arm-linux-androideabi-ar")
    libcxx_dir = os.path.join(args.ndk, "sources/cxx-stl/llvm-libc++/libs/armeabi-v7a")

    os.makedirs(build_dir, exist_ok=True)
    os.makedirs(out_dir, exist_ok=True)

    # Verify all sources exist
    all_groups = {
        "subzero": LIBSUBZERO_SOURCES,
        "top": SWIFTSHADER_TOP_SOURCES,
        "compiler": COMPILER_SOURCES,
        "egl": LIBEGL_SOURCES,
        "glesv2": LIBGLESV2_SOURCES,
        "glescm": LIBGLES_CM_SOURCES,
    }
    for name, files in all_groups.items():
        for f in files:
            full = os.path.join(src, f)
            if not os.path.exists(full):
                print(f"ERROR: missing source file ({name}): {full}", file=sys.stderr)
                return 1

    common_flags = [
        "-march=armv7-a",
        "-mfloat-abi=softfp",
        "-mfpu=neon",
        "-marm",
        "-fPIC",
        "-O2",
        "-fomit-frame-pointer",
        "-ffunction-sections",
        "-fdata-sections",
        "-DNDEBUG",
        "-D__STDC_CONSTANT_MACROS",
        "-D__STDC_LIMIT_MACROS",
        "-DANDROID_PLATFORM_SDK_VERSION=" + str(args.api),
        "-D__ANDROID_API__=" + str(args.api),
        "-DHAVE_SYS_UIO_H=1",
        "-DNO_SANITIZE_FUNCTION=",
        "-DALLOW_DUMP=0",
        "-DALLOW_TIMERS=0",
        "-DALLOW_LLVM_CL=0",
        "-DALLOW_LLVM_IR=0",
        "-DALLOW_LLVM_IR_AS_INPUT=0",
        "-DALLOW_MINIMAL_BUILD=0",
        "-DALLOW_WASM=0",
        "-DICE_THREAD_LOCAL_HACK=1",
        "-DSZTARGET=ARM32",
        "-Wall",
        "-Wno-format",
        "-Wno-format-extra-args",
        "-Wno-switch",
        "-Wno-sign-compare",
        "-Wno-unneeded-internal-declaration",
        "-Wno-unused-const-variable",
        "-Wno-unused-function",
        "-Wno-unused-local-typedef",
        "-Wno-unused-parameter",
        "-Wno-unused-private-field",
        "-Wno-unused-value",
        "-Wno-unused-variable",
        "-Wno-implicit-exception-spec-mismatch",
        "-Wno-overloaded-virtual",
        "-Wno-non-virtual-dtor",
        "-Wno-attributes",
        "-Wno-unknown-attributes",
        "-Wno-unknown-warning-option",
        "-Wno-undefined-var-template",
        "-Wno-unused-lambda-capture",
    ]
    if args.api == 16:
        common_flags.append("-D__STDC_INT64__")

    cxx_only = ["-std=c++11", "-fno-operator-names"]

    # Android platform headers (system/window.h, cutils/log.h, hardware/gralloc.h)
    android_incs = [
        f"-isystem {args.core_inc}",
        f"-isystem {args.hw_inc}",
    ]

    subzero_incs = [
        f"-I{src}/third_party/subzero",
        f"-I{src}/third_party/llvm-subzero/include",
        f"-I{src}/third_party/llvm-subzero/build/Android/include",
        f"-I{src}/third_party/subzero/pnacl-llvm/include",
    ] + android_incs

    top_incs = [
        f"-I{src}/include",
        f"-I{src}/src/OpenGL",
        f"-I{src}/src",
        f"-I{src}/third_party/subzero",
        f"-I{src}/third_party/llvm-subzero/include",
        f"-I{src}/third_party/llvm-subzero/build/Android/include",
        f"-I{src}/third_party/subzero/pnacl-llvm/include",
    ] + android_incs

    compiler_incs = [
        f"-I{src}/include",
        f"-I{src}/src/OpenGL",
        f"-I{src}/src",
        f"-I{src}/src/Renderer",
        f"-I{src}/src/Common",
        f"-I{src}/src/Shader",
        f"-I{src}/src/Main",
    ] + android_incs

    egl_incs = [
        f"-I{src}/include",
        f"-I{src}/src/OpenGL",
        f"-I{src}/src",
    ] + android_incs

    gles_incs = [
        f"-I{src}/include",
        f"-I{src}/src/OpenGL",
        f"-I{src}/src",
        f"-I{src}/src/Renderer",
        f"-I{src}/src/Common",
        f"-I{src}/src/Shader",
        f"-I{src}/src/Main",
    ] + android_incs

    # Note: static libc++_static + libc++abi + libandroid_support + libunwind + libatomic
    # with --exclude-libs,ALL ensures zero C++ ABI leakage and zero API 21+ Bionic refs.
    # For SubzeroReactor.cpp, we keep RTTI enabled? Check if Subzero uses dynamic_cast/typeid.
    # Actually AOSP Android.mk doesn't pass -fno-rtti; keep default RTTI/exceptions matching AOSP!
    cxx_only = ["-std=c++11", "-fno-operator-names"]

    lines = [
        f"cc = {cc}",
        f"cxx = {cxx}",
        f"ar = {ar}",
        f"common_flags = {' '.join(common_flags)}",
        f"cxx_flags = {' '.join(cxx_only)}",
        "",
        "rule cc",
        "  command = $cc $common_flags $cflags $incs -MMD -MT $out -MF $out.d -c $in -o $out",
        "  depfile = $out.d",
        "  deps = gcc",
        "  description = CC $out",
        "",
        "rule cxx",
        "  command = $cxx $common_flags $cxx_flags $cflags $incs -MMD -MT $out -MF $out.d -c $in -o $out",
        "  depfile = $out.d",
        "  deps = gcc",
        "  description = CXX $out",
        "",
        "rule ar",
        "  command = rm -f $out && $ar rcs $out $in",
        "  description = AR $out",
        "",
        "rule link_so",
        f"  command = $cxx -march=armv7-a -mfloat-abi=softfp -mfpu=neon -shared -nostdlib++ -Wl,-soname,$soname -Wl,--version-script=$lds -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--hash-style=both -Wl,--no-undefined -Wl,--start-group $in -L{libcxx_dir} -lc++_static -lc++abi -landroid_support -lunwind -latomic -Wl,--end-group -L{args.syslibs} -lcutils -lhardware -llog -ldl -lm -lc -o $out",
        "  description = LINK $out",
        "",
    ]

    def add_objects(group: str, files: list, cflags: str, incs: list) -> list:
        objs = []
        inc_str = " ".join(incs)
        for rel in files:
            src_path = os.path.join(src, rel)
            obj_rel = rel.replace("/", "_") + ".o"
            obj_path = os.path.join(build_dir, "obj", group, obj_rel)
            rule = "cc" if rel.endswith(".c") else "cxx"
            lines.append(f"build {ninja_escape(obj_path)}: {rule} {ninja_escape(src_path)}")
            lines.append(f"  cflags = {cflags}")
            lines.append(f"  incs = {inc_str}")
            objs.append(obj_path)
        return objs

    subzero_objs = add_objects("subzero", LIBSUBZERO_SOURCES, '-DLOG_TAG=\\"libsubzero\\" -Os', subzero_incs)
    top_objs = add_objects("top", SWIFTSHADER_TOP_SOURCES, '-DLOG_TAG=\\"swiftshader\\" -DANGLE_DISABLE_TRACE', top_incs)
    compiler_objs = add_objects("compiler", COMPILER_SOURCES, '-DLOG_TAG=\\"swiftshader_compiler\\" -DANGLE_DISABLE_TRACE', compiler_incs)
    egl_objs = add_objects("egl", LIBEGL_SOURCES, '-DLOG_TAG=\\"libEGL_swiftshader\\" -DEGLAPI= -DEGL_EGLEXT_PROTOTYPES -DANGLE_DISABLE_TRACE', egl_incs)
    glesv2_objs = add_objects("glesv2", LIBGLESV2_SOURCES, '-DLOG_TAG=\\"libGLESv2_swiftshader\\" -DGL_API= -DGL_APICALL= -DGL_GLEXT_PROTOTYPES -DANGLE_DISABLE_TRACE', gles_incs)
    glescm_objs = add_objects("glescm", LIBGLES_CM_SOURCES, '-DLOG_TAG=\\"libGLES_CM_swiftshader\\" -DEGLAPI= -DGL_API= -DGL_APICALL= -DGL_GLEXT_PROTOTYPES -DANGLE_DISABLE_TRACE', gles_incs)

    libsubzero = os.path.join(build_dir, "libsubzero.a")
    libtop = os.path.join(build_dir, "libswiftshader_top.a")
    libcomp = os.path.join(build_dir, "libswiftshader_compiler.a")

    lines.append(f"build {ninja_escape(libsubzero)}: ar {' '.join(ninja_escape(o) for o in subzero_objs)}")
    lines.append(f"build {ninja_escape(libtop)}: ar {' '.join(ninja_escape(o) for o in top_objs)}")
    lines.append(f"build {ninja_escape(libcomp)}: ar {' '.join(ninja_escape(o) for o in compiler_objs)}")

    egl_so = os.path.join(out_dir, "libEGL_swiftshader.so")
    glesv2_so = os.path.join(out_dir, "libGLESv2_swiftshader.so")
    glescm_so = os.path.join(out_dir, "libGLESv1_CM_swiftshader.so")

    lines.append(f"build {ninja_escape(egl_so)}: link_so {' '.join(ninja_escape(o) for o in egl_objs)} {ninja_escape(libtop)} {ninja_escape(libsubzero)}")
    lines.append("  soname = libEGL_swiftshader.so")
    lines.append(f"  lds = {src}/src/OpenGL/libEGL/libEGL.lds")

    lines.append(f"build {ninja_escape(glesv2_so)}: link_so {' '.join(ninja_escape(o) for o in glesv2_objs)} {ninja_escape(libcomp)} {ninja_escape(libtop)} {ninja_escape(libsubzero)}")
    lines.append("  soname = libGLESv2_swiftshader.so")
    lines.append(f"  lds = {src}/src/OpenGL/libGLESv2/libGLESv2.lds")

    lines.append(f"build {ninja_escape(glescm_so)}: link_so {' '.join(ninja_escape(o) for o in glescm_objs)} {ninja_escape(libtop)} {ninja_escape(libsubzero)}")
    lines.append("  soname = libGLESv1_CM_swiftshader.so")
    lines.append(f"  lds = {src}/src/OpenGL/libGLES_CM/libGLES_CM.lds")

    lines.append(f"default {ninja_escape(egl_so)} {ninja_escape(glesv2_so)} {ninja_escape(glescm_so)}")

    ninja_path = os.path.join(build_dir, "build.ninja")
    with open(ninja_path, "w") as fp:
        fp.write("\n".join(lines) + "\n")
    print(f"Generated {ninja_path} ({len(subzero_objs)+len(top_objs)+len(compiler_objs)+len(egl_objs)+len(glesv2_objs)+len(glescm_objs)} objects)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
