#!/usr/bin/env python3
"""從 Firefox 原始碼編出 SpiderMonkey 靜態函式庫，連同 src/binding.cpp 打包成一個歸檔。

流程（Linux／macOS／Windows 相同）：
  1. 解開 firefox-<版本>.source.tar.xz（只解 SpiderMonkey 需要的目錄）
  2. 寫 mozconfig（--enable-project=js、靜態、不帶 jemalloc），跑 `mach build`
  3. 用同一套編譯器與旗標編 src/binding.cpp
  4. 打包：
     - Linux：binding.o、js_static、jsrust 與 libstdc++ 做一次 `ld -r` 部分連結，只留 C 介面
       （v8__* / sm__* / std__*）是全域符號，其他（含 libstdc++、Rust std）全部降成 local，
       所以可以跟 Zig 的 libc++、V8 自帶的 libc++ 放在同一個執行檔裡。
     - macOS：同樣 `ld -r` 加 -exported_symbols_list；libc++ 是系統的，不打包。
     - Windows（clang-cl，MSVC ABI）：把 binding.obj 跟 js_static.lib、jsrust.lib 合成一個 .lib。
  5. 輸出 <out>/libc_sm_<版本>_<os>_<arch>.{a,lib}

用法：
  python3 build-tools/build_spidermonkey.py --version 162.0 --cache .lp-cache --out zig-out/lib \
      [--debug] [--jobs N] [--target aarch64-apple-darwin]

需要：python3、clang／clang++（Windows 是 clang-cl，跑在 MozillaBuild 裡）、Rust（cargo、rustc）、
Linux 另需 binutils（ld、objcopy、ar）。
"""

import argparse
import glob
import os
import platform
import re
import shutil
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# SpiderMonkey 獨立建置需要的檔案：照抄 Firefox 原始碼 js/src/make-source-package.py 的 rsync 規則
# （Mozilla 打包 SpiderMonkey 原始碼包用的清單），由上往下第一條符合的規則決定要不要。
RSYNC_RULES = """
# Top-level config and build files

+ /client.mk
+ /configure.py
+ /LICENSE
+ /mach
+ /Makefile.in
+ /moz.build
+ /moz.configure
+ /test.mozbuild
+ /.babel-eslint.rc.js
+ /.eslintrc*.js
+ /.flake8
+ /.gitignore
+ /.hgignore
+ /.lldbinit
+ /.prettierignore
+ /.prettierrc
+ /.ycm_extra_conf.py

# Additional libraries (optionally) used by SpiderMonkey

+ /mfbt/**
+ /nsprpub/**

+ /intl/bidi/**

- /intl/icu/source/data
- /intl/icu/source/test
- /intl/icu/source/tools
+ /intl/icu/**

+ /intl/icu_capi/**
+ /intl/icu_segmenter_data/**

- /intl/components/gtest
+ /intl/components/**

+ /memory/replace/dmd/dmd.py
+ /memory/build/**
+ /memory/moz.build
+ /memory/mozalloc/**

+ /modules/fdlibm/**
+ /modules/zlib/**

+ /mozglue/baseprofiler/**
+ /mozglue/build/**
+ /mozglue/interposers/**
+ /mozglue/misc/**
+ /mozglue/moz.build
+ /mozglue/static/**

+ /tools/rb/fix_stacks.py
+ /tools/lint/spidermonkey/**
+ /tools/fuzzing/moz.build
+ /tools/fuzzing/interface/**
+ /tools/fuzzing/registry/**
+ /tools/fuzzing/libfuzzer/**
+ /tools/fuzzing/*.mozbuild

# Build system and dependencies

+ /Cargo.lock
+ /build/**
+ /config/**
+ /python/**

+ /.cargo/config.toml.in

+ /third_party/fmt/**
+ /third_party/function2/**
- /third_party/python/gyp
+ /third_party/python/**
+ /third_party/rust/**
+ /third_party/gemmology/**
+ /third_party/xsimd/**
+ /layout/tools/reftest/reftest/**

+ /testing/*.py
+ /testing/manifest/**
+ /testing/moz.build
+ /testing/mozbase/**
+ /testing/mozharness/**
+ /testing/performance/**
+ /testing/test/**
+ /testing/web-platform/*.ini
+ /testing/web-platform/*.py
+ /testing/web-platform/python.toml
+ /testing/web-platform/meta/streams/**
+ /testing/web-platform/mozilla/**
+ /testing/web-platform/tests/resources/**
+ /testing/web-platform/tests/streams/**
+ /testing/web-platform/tests/tools/**

+ /toolkit/crashreporter/tools/symbolstore.py
+ /toolkit/mozapps/installer/package-name.mk

+ /toolkit/components/glean/build_scripts/glean_parser_ext/**
+ /toolkit/components/glean/glean.mozbuild
+ /toolkit/components/glean/tags.yaml
- /toolkit/components/glean/bindings/jog/**
+ /toolkit/components/glean/bindings/**
+ /toolkit/components/glean/ipc/FOGIPC.h
+ /xpcom/ds/tools/perfecthash.py

+ /xpcom/geckoprocesstypes_generator/**

# List of prefs.
+ /modules/libpref/init/StaticPrefList.yaml

# SpiderMonkey itself

+ /js/src/**
+ /js/app.mozbuild
+ /js/moz.build
+ /js/*.configure
+ /js/examples/**
+ /js/public/**

+ */
- /**
"""


def _compile_rules(text):
    """把 rsync 規則轉成 (是否包含, 只比對目錄, 正規表示式) 的清單。"""
    out = []
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        sign, pat = line.split(None, 1)
        dir_only = pat.endswith("/")
        pat = pat.rstrip("/")
        anchored = pat.startswith("/")
        pat = pat.lstrip("/")
        rx = ""
        i = 0
        while i < len(pat):
            if pat.startswith("**", i):
                rx += ".*"
                i += 2
            elif pat[i] == "*":
                rx += "[^/]*"
                i += 1
            elif pat[i] == "?":
                rx += "[^/]"
                i += 1
            else:
                rx += re.escape(pat[i])
                i += 1
        rx = ("^" if anchored else "(^|.*/)") + rx + "$"
        out.append((sign == "+", dir_only, re.compile(rx)))
    return out


RULES = _compile_rules(RSYNC_RULES)


# mach 在 Windows 上對原始碼路徑長度的限制
WINDOWS_SRC_MAX = 62

EXPORT_PREFIXES = ("v8__", "v8_inspector__", "sm__", "std__shared_ptr__v8__")


def log(msg):
    """輸出帶前綴的進度訊息。"""
    print(f"[build-sm] {msg}", flush=True)


def run(cmd, **kw):
    """執行指令，失敗就結束。"""
    log("$ " + " ".join(str(c) for c in cmd))
    subprocess.run([str(c) for c in cmd], check=True, **kw)


def host_os():
    """回傳 linux／macos／windows。"""
    s = platform.system().lower()
    return {"darwin": "macos"}.get(s, s)


def norm_arch(machine):
    """把 uname 的架構名稱統一成 x86_64／aarch64。"""
    m = machine.lower()
    if m in ("amd64", "x86_64", "x64"):
        return "x86_64"
    if m in ("arm64", "aarch64"):
        return "aarch64"
    return m


def target_os_arch(target):
    """從 --target（Rust／LLVM 三元組）或本機推出 os 與 arch。"""
    if not target:
        return host_os(), norm_arch(platform.machine())
    arch = norm_arch(target.split("-")[0])
    if "darwin" in target or "apple" in target:
        return "macos", arch
    if "windows" in target:
        return "windows", arch
    return "linux", arch


def _match(rel, is_dir):
    """第一條符合的規則；都不符合時回傳 None。"""
    for include, dir_only, rx in RULES:
        if dir_only and not is_dir:
            continue
        if rx.match(rel):
            return include
    return None


def wanted(name, is_dir):
    """原始碼包裡的路徑要不要解壓。跟 rsync 一樣：上層目錄被排除時，底下全部不要。"""
    rel = name.split("/", 1)[1] if "/" in name else ""
    if not rel:
        return False
    parts = rel.split("/")
    for i in range(1, len(parts)):
        if _match("/".join(parts[:i]), True) is False:
            return False
    return bool(_match(rel, is_dir))


def filter_cargo_toml(text):
    """照 make-source-package.py 的 copy_cargo_toml：workspace 只留 js/ 的成員，
    [patch.crates-io] 只留指向 js、build、third_party/rust、intl 的本地修補。"""
    out = []
    state = "before_member"
    for line in text.splitlines(keepends=True):
        stripped = line.strip()
        if state == "before_member":
            if stripped == "members = [":
                state = "inside_member"
        elif state == "inside_member":
            if stripped == "]":
                state = "after_member"
            elif '"js/' not in line:
                continue
        elif state == "after_member":
            if stripped == "[patch.crates-io]":
                state = "inside_patch"
        elif state == "inside_patch":
            if line.startswith("["):
                state = "after_patch"
            if "path = " in line and not any(f'path = "{p}' in line for p in ("js", "build", "third_party/rust", "intl")):
                continue
        out.append(line)
    return "".join(out)


def ensure_cargo_toml(tarball, dest):
    """頂層 Cargo.toml 不在 rsync 清單裡，要另外取出並過濾。"""
    path = os.path.join(dest, "Cargo.toml")
    if os.path.exists(path):
        return
    log("取出並過濾頂層 Cargo.toml")
    with tarfile.open(tarball, "r:xz") as tf:
        for m in tf:
            if m.name.count("/") == 1 and m.name.endswith("/Cargo.toml"):
                text = tf.extractfile(m).read().decode("utf-8")
                break
        else:
            raise SystemExit("原始碼包裡沒有 Cargo.toml")
    with open(path, "w", encoding="utf-8") as f:
        f.write(filter_cargo_toml(text))


def extract(tarball, dest, full):
    """解壓原始碼；已經解好的（有標記檔）不重做。
    full：整包解壓（bootstrap 要算工具鏈的 taskgraph，需要 taskcluster/ 等目錄）；
    否則只取 SpiderMonkey 需要的部分（rsync 規則）。"""
    marker = os.path.join(dest, ".extracted")
    if os.path.exists(marker):
        log(f"原始碼已解壓：{dest}")
        if not full:
            ensure_cargo_toml(tarball, dest)
        return
    if os.path.exists(dest):
        shutil.rmtree(dest)
    os.makedirs(dest)
    log(f"解壓 {tarball} → {dest}（{'整包' if full else '只取 SpiderMonkey 需要的部分'}）")
    n = 0
    with tarfile.open(tarball, "r:xz") as tf:
        for m in tf:
            if "/" not in m.name:
                continue
            if not full and not wanted(m.name, m.isdir()):
                continue
            rel = m.name.split("/", 1)[1]
            m.name = rel
            if m.issym() or m.islnk():
                # Windows 上建不了符號連結：連到的檔案也在清單裡的，事後複製一份
                if host_os() == "windows":
                    continue
            if hasattr(tarfile, "data_filter"):
                tf.extract(m, dest, filter="tar")
            else:
                tf.extract(m, dest)
            n += 1
    log(f"解壓了 {n} 個項目")
    if not full:
        ensure_cargo_toml(tarball, dest)
    with open(marker, "w") as f:
        f.write("ok\n")


def path_maps(src, objdir):
    """歸檔裡不留建置機器的路徑：原始碼、objdir、本專案、cargo 目錄改寫成固定的名稱。"""
    cargo_home = os.environ.get("CARGO_HOME") or os.path.join(os.path.expanduser("~"), ".cargo")
    pairs = [(ROOT, "/zig-spidermonkey"), (cargo_home, "/cargo"), (objdir, "/objdir"), (src, "/firefox")]
    # 原始碼、objdir 通常在專案目錄底下：rustc 用最後一條符合的規則，所以越具體的放越後面
    pairs = [(os.path.abspath(a), b) for a, b in pairs]
    return sorted(pairs, key=lambda p: len(p[0]))


def write_mozconfig(path, objdir, debug, target, jobs, bootstrap, src, os_name):
    """產生 SpiderMonkey 的 mozconfig。"""
    maps = path_maps(src, objdir)
    lines = [
        "ac_add_options --enable-project=js",
        f"mk_add_options MOZ_OBJDIR={objdir.replace(os.sep, '/')}",
        f"mk_add_options MOZ_PARALLEL_BUILD={jobs}",
        # bootstrap：clang、sysroot（Linux glibc 2.28）、macOS／Windows SDK、Rust、cbindgen 都用 Mozilla 官方 CI 的版本
        "ac_add_options --enable-bootstrap" if bootstrap else "ac_add_options --disable-bootstrap",
        "ac_add_options --disable-tests",
        "ac_add_options --disable-shared-js",
        "ac_add_options --disable-jemalloc",
        "ac_add_options --with-intl-api",
        "ac_add_options --enable-jit",
        # 嵌入端用 -fno-exceptions／-fno-rtti 也能直接連結
        "ac_add_options --disable-debug-symbols" if not debug else "ac_add_options --enable-debug-symbols",
    ]
    if debug:
        lines += ["ac_add_options --enable-debug", "ac_add_options --disable-optimize"]
    else:
        lines += ["ac_add_options --disable-debug", "ac_add_options --enable-optimize=-O2"]
    if target:
        lines.append(f"ac_add_options --target={target}")
    if os_name == "linux":
        # zlib 用原始碼裡的那份並打包進歸檔，使用端不需要系統的 libz（只有 Linux 有這個選項，
        # macOS、Windows 本來就用原始碼裡的 zlib）
        lines.append("ac_add_options --without-system-zlib")
    # 編進 panic／assert 訊息的檔案路徑改寫掉（clang-cl 不支援 -ffile-prefix-map，Windows 只改 Rust 的）
    rust_maps = " ".join(f"--remap-path-prefix={a}={b}" for a, b in maps)
    lines.append(f'export RUSTFLAGS="{rust_maps}"')
    if host_os() != "windows":
        c_maps = " ".join(f"-ffile-prefix-map={a}={b}" for a, b in maps)
        lines.append(f'export CFLAGS="{c_maps}"')
        lines.append(f'export CXXFLAGS="{c_maps}"')
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")


def mach_env(cache, bootstrap):
    """mach 用的環境變數：狀態（含 bootstrap 下載的工具鏈）放在 cache 裡。
    bootstrap 要用 PyPI 的 taskcluster-taskgraph 算工具鏈，所以允許 pip；否則完全不連網裝套件。"""
    env = dict(os.environ)
    env["MOZBUILD_STATE_PATH"] = os.path.join(cache, "mozbuild-state")
    env["MACH_BUILD_PYTHON_NATIVE_PACKAGE_SOURCE"] = "pip" if bootstrap else "none"
    env["MACH_NO_TERMINAL_FOOTER"] = "1"
    env["MACH_NO_WRITE_TIMES"] = "1"
    # 編完不要發桌面通知：macOS runner 裝了 terminal-notifier，但沒有桌面環境，會一直卡住到逾時
    env["MOZ_NOSPAM"] = "1"
    os.makedirs(env["MOZBUILD_STATE_PATH"], exist_ok=True)
    return env


def config_status_substs(objdir):
    """讀 objdir/config/autoconf.mk（configure 產生的 make 變數：編譯器、旗標、版本）。"""
    data = {}
    path = os.path.join(objdir, "config", "autoconf.mk")
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = re.match(r"^([A-Za-z0-9_]+)\s*:?=\s*(.*)$", line.rstrip("\n"))
            if m:
                data[m.group(1)] = m.group(2).strip()
    return data


def as_list(v):
    """substs 裡的值可能是字串或清單。"""
    if v is None:
        return []
    if isinstance(v, (list, tuple)):
        return [str(x) for x in v]
    return str(v).split()


def find_one(pattern, what):
    """找到唯一一個符合的檔案。"""
    hits = sorted(glob.glob(pattern, recursive=True))
    if not hits:
        raise SystemExit(f"找不到 {what}：{pattern}")
    return hits[0]


def sysroot_flags(substs):
    """configure 決定的 sysroot（bootstrap 的 Linux sysroot、macOS SDK），編 binding 與找 libstdc++ 要帶。"""
    out = []
    for key in ("CXX", "OS_CFLAGS", "OS_CXXFLAGS", "OS_LDFLAGS", "CXXFLAGS", "LDFLAGS"):
        toks = as_list(substs.get(key))
        for i, t in enumerate(toks):
            if t.startswith("--sysroot=") or t.startswith("--gcc-toolchain="):
                out.append(t)
            elif t in ("--sysroot", "-isysroot") and i + 1 < len(toks):
                out += [t, toks[i + 1]]
    seen = []
    for t in out:
        if t not in seen or t in ("--sysroot", "-isysroot"):
            seen.append(t)
    return seen


# 對 SpiderMonkey 原始碼的小修補：(檔案, 原文, 改成)。只加「隱藏腳本」：嵌入端用 JS 實作平台 API 時，
# 那些腳本的框架不該出現在 error.stack、fileName、lineNumber、Function.caller 裡（瀏覽器的實作是 C++，本來就沒有框架）。
# 做法是讓它們跟引擎自己的 self-hosted 腳本走同一條「略過」的路；沒設過濾函式時行為跟原版完全一樣。
HIDDEN_DECL = """namespace js {
// zig-spidermonkey：嵌入端指定哪些腳本（依檔名）不出現在堆疊裡
JS_PUBLIC_DATA bool (*gHiddenScriptFilter)(const char* filename,
                                           size_t length) = nullptr;
bool IsHiddenScriptSource(const JSAtom* source) {
  if (!gHiddenScriptFilter || !source) {
    return false;
  }
  // 檔名的前綴就足以判斷，超過緩衝區的部分不看；非 ASCII 的字元用 '?' 代替
  char buf[256];
  size_t n = std::min(size_t(source->length()), sizeof(buf));
  for (size_t i = 0; i < n; i++) {
    char16_t c = source->latin1OrTwoByteChar(i);
    buf[i] = c < 128 ? char(c) : '?';
  }
  return gHiddenScriptFilter(buf, n);
}
}  // namespace js
"""
SOURCE_PATCHES = [
    ("js/src/vm/FrameIter.cpp",
     """void NonBuiltinFrameIter::settle() {
  if (!SelfHostedFramesVisible()) {
    while (!done() && hasScript() && script()->selfHosted()) {""",
     """namespace js {
extern JS_PUBLIC_DATA bool (*gHiddenScriptFilter)(const char* filename,
                                                  size_t length);
}
static bool IsBuiltinOrHidden(JSScript* script) {
  if (script->selfHosted()) {
    return true;
  }
  if (!js::gHiddenScriptFilter) {
    return false;
  }
  const char* name = script->filename();
  return js::gHiddenScriptFilter(name ? name : "", name ? strlen(name) : 0);
}

void NonBuiltinFrameIter::settle() {
  if (!SelfHostedFramesVisible()) {
    while (!done() && hasScript() && IsBuiltinOrHidden(script())) {"""),
    ("js/src/vm/FrameIter.cpp",
     """    while (!done() && script()->selfHosted()) {
      ScriptFrameIter::operator++();""",
     """    while (!done() && IsBuiltinOrHidden(script())) {
      ScriptFrameIter::operator++();"""),
    ("js/src/vm/SavedStacks.cpp",
     """bool SavedFrame::isSelfHosted(JSContext* cx) {
  JSAtom* source = getSource();
  return source == cx->names().self_hosted_;
}""",
     """bool SavedFrame::isSelfHosted(JSContext* cx) {
  JSAtom* source = getSource();
  return source == cx->names().self_hosted_ || IsHiddenScriptSource(source);
}"""),
    ("js/src/vm/SavedStacks.cpp",
     """              frameSource_ != cx_->names().self_hosted_);
    }

    bool operator()(JS::MaxFrames& target) { return target.maxFrames == 1; }""",
     """              (frameSource_ != cx_->names().self_hosted_ &&
               !IsHiddenScriptSource(frameSource_)));
    }

    bool operator()(JS::MaxFrames& target) {
      return target.maxFrames == 1 && !IsHiddenScriptSource(frameSource_);
    }"""),
    ("js/src/vm/SavedStacks.cpp",
     "    if (framePushed && capture.is<JS::MaxFrames>()) {",
     "    if (framePushed && capture.is<JS::MaxFrames>() &&\n        !IsHiddenScriptSource(location.source())) {"),
    # 宣告放在 SavedStacks.cpp 第一次使用之前（要在 namespace js 開始的地方之前）
    ("js/src/vm/SavedStacks.cpp", "\nnamespace js {\n", "\n" + HIDDEN_DECL + "\nnamespace js {\n"),
]


def apply_source_patches(src):
    """套用 SOURCE_PATCHES；已經套過的略過，原文對不上（換了版本）就停下來。"""
    for rel, old, new in SOURCE_PATCHES:
        path = os.path.join(src, *rel.split("/"))
        with open(path, encoding="utf-8") as f:
            text = f.read()
        if new in text:
            continue
        if old not in text:
            raise SystemExit(f"{rel}：找不到要修補的原文，SpiderMonkey 換版本後請更新 SOURCE_PATCHES")
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text.replace(old, new, 1))
        log(f"修補 {rel}")


def patch_macos_sdk_min(src):
    """Firefox 要求 macOS SDK 至少某個版本（162 是 27.2），那是給瀏覽器的系統 API 用的，SpiderMonkey 用不到。
    runner 上的 Xcode 比較舊時，把下限降到本機 SDK 的版本，免得 configure 直接失敗。"""
    path = os.path.join(src, "build", "moz.configure", "toolchain.configure")
    try:
        have = subprocess.run(["xcrun", "--show-sdk-version"], check=True, capture_output=True, text=True).stdout.strip()
    except Exception:
        return
    with open(path, encoding="utf-8") as f:
        text = f.read()
    m = re.search(r'def mac_sdk_min_version\(\):\s*return "([0-9.]+)"', text)
    if not m:
        return

    def ver(v):
        return tuple(int(x) for x in v.split(".") if x.isdigit())

    if ver(have) >= ver(m.group(1)):
        return
    log(f"macOS SDK {have} 比 Firefox 要求的 {m.group(1)} 舊，SpiderMonkey 不受影響，放寬檢查")
    text = text[: m.start(1)] + have + text[m.end(1):]
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def compile_binding(objdir, substs, os_name, debug, out_obj, maps, target=""):
    """用 SpiderMonkey 自己的編譯器與旗標編 src/binding.cpp。"""
    cxx = as_list(substs.get("CXX"))
    # 交叉編譯（例如在 Intel Mac 上編 aarch64）：mach 的 CXX 沒帶目標時補上
    if target and os_name != "windows" and not any(t.startswith(("--target", "-target")) for t in cxx):
        cxx += [f"--target={target}"]
    include = os.path.join(objdir, "dist", "include")
    src = os.path.join(ROOT, "src", "binding.cpp")
    version = substs.get("MOZILLA_VERSION", "")
    defines = [f'-DSM_VERSION_STRING="{version}"']
    if os_name == "windows":
        flags = ["/std:c++20", "/EHs-c-", "/GR-", "/O2" if not debug else "/Od", "/MD", "/Zc:__cplusplus",
                 "-Wno-invalid-offsetof", f"/I{include}", f"/I{os.path.join(ROOT, 'src')}"]
        flags += ["/DDEBUG"] if debug else []
        flags += ["-DXP_WIN", "-DWIN32"]
        flags += as_list(substs.get("OS_COMPILE_CXXFLAGS")) + as_list(substs.get("OS_CXXFLAGS"))
        run(cxx + flags + defines + ["/c", src, f"/Fo{out_obj}"])
    else:
        flags = ["-std=c++20", "-fno-exceptions", "-fno-rtti", "-fPIC",
                 "-O2" if not debug else "-O0", "-g" if debug else "-g0", "-Wno-invalid-offsetof",
                 f"-I{include}", f"-I{os.path.join(ROOT, 'src')}"]
        # Linux 打包時用 objcopy 把 C 介面以外的符號降成 local，隱藏的也能留成全域；
        # macOS 的 ld -r -exported_symbols_list 不能匯出隱藏符號，所以只在 Linux 預設隱藏
        if os_name == "linux":
            flags += ["-fvisibility=hidden"]
        flags += ["-DDEBUG"] if debug else []
        flags += as_list(substs.get("OS_COMPILE_CXXFLAGS")) + as_list(substs.get("OS_CXXFLAGS"))
        flags += sysroot_flags(substs)
        flags += [f"-ffile-prefix-map={a}={b}" for a, b in maps]
        if os_name == "macos":
            flags += [f"-mmacosx-version-min={substs.get('MACOS_DEPLOYMENT_TARGET', '11.0')}"]
        run(cxx + flags + defines + ["-c", src, "-o", out_obj])


def js_libs(objdir, os_name):
    """SpiderMonkey 嵌入時要連結的東西：照 js shell 的連結清單（js/src/shell/js.list）取 mfbt、mozglue、
    fmt、zlib 等物件檔（去掉 shell 自己的與 editline），加上 js_static、jsrust、pure_virtual 靜態函式庫。"""
    shell_dir = os.path.join(objdir, "js", "src", "shell")
    # 清單檔名是「程式名把 . 換成 _」：Windows 的程式名是 js.exe，所以叫 js_exe.list
    list_path = next((p for p in (os.path.join(shell_dir, n) for n in ("js.list", "js_exe.list")) if os.path.exists(p)), None)
    if not list_path:
        raise SystemExit(f"找不到 js shell 的連結清單（js.list／js_exe.list）：{shell_dir}")
    objs = []
    with open(list_path, encoding="utf-8") as f:
        for line in f:
            rel = line.strip()
            if not rel or "js_src_shell" in rel or "editline" in rel.replace("\\", "/"):
                continue
            objs.append(os.path.normpath(os.path.join(shell_dir, rel)))
    libs = []
    with open(os.path.join(shell_dir, "backend.mk"), encoding="utf-8") as f:
        for line in f:
            m = re.match(r"^STATIC_LIBS \+= \$\(DEPTH\)/(.+)$", line.strip())
            if m:
                libs.append(os.path.normpath(os.path.join(objdir, m.group(1))))
    missing = [p for p in objs + libs if not os.path.exists(p)]
    if missing:
        raise SystemExit("找不到連結需要的檔案：" + ", ".join(missing))
    if not any("jsrust" in os.path.basename(p) for p in libs):
        raise SystemExit("連結清單裡沒有 jsrust")
    return objs + libs


def write_export_list(obj_files, path, os_name):
    """列出要保留成全域的符號（C 介面）。"""
    out = subprocess.run(["nm", "-g", "--defined-only", *obj_files], check=True, capture_output=True, text=True).stdout
    names = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            name = parts[2]
            bare = name[1:] if os_name == "macos" and name.startswith("_") else name
            if bare.startswith(EXPORT_PREFIXES):
                names.add(name)
    if not names:
        raise SystemExit("binding 物件裡沒有任何 v8__* 符號")
    with open(path, "w") as f:
        f.write("\n".join(sorted(names)) + "\n")
    return len(names)


def system_lib(cxx, name):
    """問編譯器某個系統函式庫（例如 libstdc++.a）的路徑。"""
    p = subprocess.run(cxx + [f"-print-file-name={name}"], check=True, capture_output=True, text=True).stdout.strip()
    return p if os.path.isabs(p) and os.path.exists(p) else None


def llvm_tool(cxx, name):
    """找 LLVM 工具：先看編譯器旁邊（bootstrap 的 clang 有帶），再找 PATH（含帶版本號的名稱）。"""
    exe = ".exe" if host_os() == "windows" else ""
    beside = os.path.join(os.path.dirname(cxx[0]), name + exe)
    if os.path.exists(beside):
        return beside
    for cand in [name] + [f"{name}-{v}" for v in range(30, 14, -1)]:
        if shutil.which(cand):
            return cand
    raise SystemExit(f"找不到 {name}（裝 LLVM，或加 --bootstrap）")


def package_linux(work, binding_obj, libs, substs, out_path):
    """Linux：部分連結成一個物件，只留 C 介面是全域符號。"""
    cxx = as_list(substs.get("CXX")) + sysroot_flags(substs)
    extra = []
    for name in ("libstdc++.a", "libgcc_eh.a"):
        p = system_lib(cxx, name)
        if p:
            extra.append(p)
        else:
            log(f"警告：找不到 {name}，歸檔會留下對它的未定義參照")
    merged = os.path.join(work, "sm_merged.o")
    objs = [p for p in libs if not p.endswith(".a")]
    archives = [p for p in libs if p.endswith(".a")]
    # --force-group-allocation：解散 COMDAT 群組。符號降成 local 之後，使用端若也有同名的群組（例如另一份 libstdc++），
    # 連結器會丟掉其中一份的區段，留下的重定位就指到被丟掉的內容
    run(["ld", "-r", "--force-group-allocation", "-o", merged, binding_obj, *objs, "--start-group", *archives, *extra, "--end-group"])
    keep = os.path.join(work, "exports.txt")
    n = write_export_list([binding_obj], keep, "linux")
    log(f"保留 {n} 個全域符號，其餘降為 local")
    # GNU objcopy 不會把 STB_GNU_UNIQUE（libstdc++ 的 locale id 之類）降成 local，要用 LLVM 的
    objcopy = llvm_tool(cxx, "llvm-objcopy")
    run([objcopy, f"--keep-global-symbols={keep}", "--strip-debug", merged])
    if os.path.exists(out_path):
        os.remove(out_path)
    run(["ar", "rcs", out_path, merged])


def package_macos(work, binding_obj, libs, out_path):
    """macOS：ld -r 加 exported_symbols_list，libc++ 用系統的。"""
    merged = os.path.join(work, "sm_merged.o")
    keep = os.path.join(work, "exports.txt")
    write_export_list([binding_obj], keep, "macos")
    force = []
    for lib in libs:
        force += [lib]
    run(["ld", "-r", "-o", merged, binding_obj, *force, "-exported_symbols_list", keep])
    if os.path.exists(out_path):
        os.remove(out_path)
    run(["libtool", "-static", "-o", out_path, merged])


def package_windows(binding_obj, libs, substs, out_path):
    """Windows：用 llvm-lib 把 binding.obj 跟 SpiderMonkey 的 .lib 合成一個。
    bootstrap 的 clang-cl 旁邊就有 llvm-lib；msys bash 裡沒有 Visual Studio 的環境，PATH 上找不到 lib.exe。"""
    lib_tool = llvm_tool(as_list(substs.get("CXX")), "llvm-lib")
    inputs = []
    for lib in libs:
        inputs += thin_archive_members(lib) or [lib]
    if os.path.exists(out_path):
        os.remove(out_path)
    # 展開後有上千個物件檔，命令列會超過 Windows 的 32K 字元上限：改用 response file
    rsp = os.path.join(os.path.dirname(binding_obj), "llvm-lib.rsp")
    with open(rsp, "w", encoding="utf-8") as f:
        f.write("\n".join(f'"{p}"' for p in [binding_obj, *inputs]) + "\n")
    log(f"llvm-lib 輸入：{len(inputs) + 1} 個檔案（{rsp}）")
    run([lib_tool, "/NOLOGO", f"/OUT:{out_path}", f"@{rsp}"])


def thin_archive_members(path):
    """薄歸檔（Mozilla 在 Windows 用 llvm-lib -llvmlibthin 建 .lib）只記成員的路徑、不含內容，
    llvm-lib 不能把它當輸入合進一般歸檔：回傳成員物件檔的路徑。不是薄歸檔回傳 None。"""
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"!<thin>\n"):
        return None
    base = os.path.dirname(path)
    pos, longnames, members = 8, b"", []
    while pos + 60 <= len(data):
        hdr = data[pos:pos + 60]
        name = hdr[:16].decode("latin-1").rstrip()
        size = int(hdr[48:58].decode("latin-1").strip() or 0)
        body = pos + 60
        if name == "//":
            # 長檔名表：薄歸檔裡這張表的內容是有存的
            longnames = data[body:body + size]
            pos = body + size + (size & 1)
            continue
        if name in ("/", "/SYM64/", "/<ECSYMBOLS>/"):
            # 符號表內容也有存
            pos = body + size + (size & 1)
            continue
        if name.startswith("/") and name[1:].isdigit():
            off = int(name[1:])
            end = longnames.index(b"\n", off)
            member = longnames[off:end].decode("utf-8").rstrip("/")
        else:
            member = name.rstrip("/")
        full = os.path.normpath(member if os.path.isabs(member) else os.path.join(base, member))
        if not os.path.exists(full):
            raise SystemExit(f"{path} 的成員找不到：{full}")
        if os.path.getsize(full) != size:
            log(f"注意：{path} 記的 {os.path.basename(full)} 是 {size} bytes，實際檔案是 {os.path.getsize(full)} bytes（改用實際檔案）")
        members.append(full)
        pos = body  # 一般成員的內容不在薄歸檔裡
    return members


def utf8_output():
    """輸出一律用 UTF-8（Windows 主控台預設 cp1252，印中文會當掉）。"""
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")


def report_glibc(archive):
    """列出歸檔用到、只有較新 glibc 才有的符號（方便確認能不能給舊系統用）。"""
    newer = ("__isoc23_", "arc4random", "_dl_find_object", "__libc_single_threaded")
    out = subprocess.run(["nm", "-u", archive], capture_output=True, text=True).stdout
    hits = sorted({line.split()[-1] for line in out.splitlines() if line.split() and line.split()[-1].startswith(newer)})
    if hits:
        log("注意：歸檔參照了較新 glibc 才有的符號（建置機器的 glibc 太新，或沒用 --bootstrap）：" + ", ".join(hits))
    else:
        log("glibc：沒有參照 2.31 之後才有的常見符號")


def main():
    """解析參數並跑完整個建置流程。"""
    utf8_output()
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", required=True, help="Firefox 版本，例如 162.0")
    ap.add_argument("--cache", required=True, help="快取資料夾（原始碼包、解壓的原始碼、objdir）")
    ap.add_argument("--out", required=True, help="輸出歸檔的資料夾")
    ap.add_argument("--target", default="", help="交叉編譯的目標三元組（例如 x86_64-apple-darwin）")
    ap.add_argument("--debug", action="store_true", help="debug 版 SpiderMonkey（含 DEBUG 斷言）")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--skip-fetch", action="store_true", help="原始碼包已經在 cache 裡")
    ap.add_argument("--rebuild-binding", action="store_true", help="只重編 binding.cpp 並重新打包")
    ap.add_argument("--bootstrap", action="store_true",
                    help="用 Mozilla 官方工具鏈（mach 自動下載 clang、sysroot、SDK、Rust、cbindgen）；CI 用這個")
    args = ap.parse_args()

    cache = os.path.abspath(args.cache)
    out_dir = os.path.abspath(args.out)
    os.makedirs(cache, exist_ok=True)
    os.makedirs(out_dir, exist_ok=True)
    os_name, arch = target_os_arch(args.target)
    flavor = "debug" if args.debug else "release"

    tarball = os.path.join(cache, f"firefox-{args.version}.source.tar.xz")
    if not os.path.exists(tarball):
        if args.skip_fetch:
            raise SystemExit(f"找不到 {tarball}")
        run([sys.executable, os.path.join(HERE, "fetch_source.py"), "--version", args.version, "--out", cache])

    mode = "-bootstrap" if args.bootstrap else ""
    src = os.path.join(cache, f"firefox-{args.version}{'-full' if args.bootstrap else ''}")
    if host_os() == "windows" and len(src) > WINDOWS_SRC_MAX:
        raise SystemExit(f"Windows 上原始碼路徑最多 {WINDOWS_SRC_MAX} 個字元（mach 的限制），目前是 {len(src)}：{src}\n"
                         "請用較短的 --cache，例如 --cache D:/sm")
    extract(tarball, src, full=args.bootstrap)
    apply_source_patches(src)
    if os_name == "macos":
        patch_macos_sdk_min(src)

    objdir = os.path.join(cache, f"sm-{args.version}-{os_name}-{arch}-{flavor}{mode}")
    if not args.rebuild_binding:
        mozconfig = os.path.join(cache, f"mozconfig-{os_name}-{arch}-{flavor}{mode}")
        write_mozconfig(mozconfig, objdir, args.debug, args.target, args.jobs, args.bootstrap, src, os_name)
        env = mach_env(cache, args.bootstrap)
        env["MOZCONFIG"] = mozconfig
        run([sys.executable, os.path.join(src, "mach"), "--no-interactive", "build", f"-j{args.jobs}"], cwd=src, env=env)

    substs = config_status_substs(objdir)
    work = os.path.join(objdir, "zig-spidermonkey")
    os.makedirs(work, exist_ok=True)
    obj_ext = ".obj" if os_name == "windows" else ".o"
    binding_obj = os.path.join(work, "binding" + obj_ext)
    compile_binding(objdir, substs, os_name, args.debug, binding_obj, path_maps(src, objdir), args.target)
    libs = js_libs(objdir, os_name)

    suffix = "_debug" if args.debug else ""
    ext = ".lib" if os_name == "windows" else ".a"
    out_path = os.path.join(out_dir, f"libc_sm_{args.version}_{os_name}_{arch}{suffix}{ext}")
    if os_name == "linux":
        package_linux(work, binding_obj, libs, substs, out_path)
        report_glibc(out_path)
    elif os_name == "macos":
        package_macos(work, binding_obj, libs, out_path)
    else:
        package_windows(binding_obj, libs, substs, out_path)

    # 連結時要額外帶的系統函式庫，記在旁邊給 build.zig／使用者參考
    with open(out_path + ".link.txt", "w") as f:
        f.write(" ".join(as_list(substs.get("MOZ_ZLIB_LIBS")) + as_list(substs.get("OS_LIBS"))) + "\n")
    log(f"完成：{out_path}（{os.path.getsize(out_path) / 1e6:.1f} MB）")


if __name__ == "__main__":
    main()
