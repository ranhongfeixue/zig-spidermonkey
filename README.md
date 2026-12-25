# zig-spidermonkey

把 **SpiderMonkey**（Firefox 的 JS 引擎，版本跟 Firefox 正式版同步，目前 162.0）包成 **V8 相容的 C 介面**給 Zig 用。

`src/binding.h` 的函式名稱、型別沿用 Zig 生態常見的 V8 C binding 命名（`v8__Isolate__New`、`v8__Script__Compile`、`v8__FunctionTemplate__New__Config`…），所以透過這類 V8 binding 寫的 Zig 程式可以直接換成 SpiderMonkey，不用改。

> 名稱前綴是 `v8__`，但背後執行 JS 的是 SpiderMonkey；差異見下方「跟 V8 的差異」。

## 用法

### 1. 用預編好的歸檔（建議）

到 GitHub Release 下載對應平台的 `libc_sm_162.0_<os>_<arch>.a`（Windows 是 `.lib`），然後：

```bash
zig build test -Dprebuilt_sm_path=/path/to/libc_sm_162.0_linux_x86_64.a
```

當成依賴使用（`build.zig.zon` 加 `.spidermonkey = .{ .path = ... }` 或 url）：

```zig
const sm = b.dependency("spidermonkey", .{
    .target = target,
    .optimize = optimize,
    .prebuilt_sm_path = @as(std.Build.LazyPath, .{ .cwd_relative = "/path/to/libc_sm_162.0_linux_x86_64.a" }),
});
exe_mod.addImport("v8", sm.module("v8")); // 模組裡的 `c` 就是 binding.h 的宣告
```

### 2. 自己從原始碼編

```bash
zig build fetch-sm     # 只下載並核對 Firefox 原始碼包（約 820 MB）
zig build build-sm     # 編 SpiderMonkey 與 binding → zig-out/lib/libc_sm_162.0_<os>_<arch>.a
zig build test         # 冒煙測試
```

本機 clang 不到 19 時，用 `CC`／`CXX` 指到較新的 clang（例如 LLVM 官方發行版），`PATH` 裡要找得到 `llvm-objdump`：

```bash
LLVM=/path/to/llvm/bin
CC=$LLVM/clang CXX=$LLVM/clang++ PATH=$LLVM:$PATH zig build build-sm
```

也可以直接跑腳本（CI 用的就是這兩支）：

```bash
python3 build-tools/fetch_source.py --version 162.0 --out .lp-cache --jobs 32
python3 build-tools/build_spidermonkey.py --version 162.0 --cache .lp-cache --out dist --bootstrap
```

| 參數 | 說明 |
|---|---|
| `--bootstrap` | 用 Mozilla 官方 CI 的工具鏈（clang、Linux sysroot、macOS SDK、Windows SDK），由 mach 自動下載。CI 一律用這個；Linux 編出來的歸檔只需要 glibc 2.28 |
| （不加 `--bootstrap`） | 用本機的工具鏈：clang 19 以上、`llvm-objdump`、Rust 1.95 以上、`cbindgen`（`cargo install cbindgen`）、Python 3.10 以上。用 `CC`／`CXX` 指定 clang。歸檔需要的 glibc 版本跟建置機器相同（腳本最後會列出用到的新版 glibc 符號） |
| `--debug` | debug 版 SpiderMonkey（含 `DEBUG` 斷言），檔名加 `_debug` |
| `--rebuild-binding` | 只重編 `src/binding.cpp` 並重新打包（SpiderMonkey 已經編好時） |
| `--jobs N` | 平行工作數 |

`fetch_source.py` 用 HTTP Range 分段並行下載（archive.mozilla.org 對單一連線限速時有用），中斷後重跑會續傳，完成後核對 Mozilla 發布的 SHA256。

## 歸檔裡有什麼

| 平台 | 內容 |
|---|---|
| Linux | `binding.o` + SpiderMonkey（js_static、jsrust、mfbt、mozglue、ICU、zlib）+ libstdc++，用 `ld -r` 部分連結成一個物件，**只有 C 介面（`v8__*`、`sm__*`）是全域符號**，其他全部降成 local。所以可以跟 Zig 的 libc++、V8 自帶的 libc++、其他 Rust 靜態庫放在同一個執行檔，不會符號衝突 |
| macOS | 同上，用 `ld -r -exported_symbols_list`；C++ 執行期用系統的 libc++（Zig 提供） |
| Windows | clang-cl（MSVC ABI）編的 `.lib`，binding 與 SpiderMonkey 合成一個；要用 `-Dtarget=x86_64-windows-msvc` 連結 |

## 跟 V8 的差異

binding.cpp 開頭有完整說明，重點：

- **handle**：V8 的 `Local` 在這裡是指向 isolate 內 handle 區的 `JS::Value` 槽位，GC 搬動物件時會一起更新；`HandleScope` 結束時退回。原生 callback 進出時自動開一層（跟 V8 一樣）。
- **context**：同一個 isolate 的 context 放在同一個 compartment，物件可以直接互傳（跟 V8 一樣，不需要 wrapper）。
- **TryCatch**：跟 V8 一樣會把例外「接住」（之後還能繼續呼叫 JS）；中間隔著 JS 時例外會先穿過 JS 再被外層接住；`TerminateExecution` 之後 `HasCaught` 為真、`Exception` 為 null。
- **微任務**：用 SpiderMonkey 162 的內建微任務佇列，所有 `MicrotaskQueue` 都對應到 isolate 的那一個。
- **模組**：SpiderMonkey 162 改用 `HostLoadImportedModule`，`InstantiateModule` 的 resolve callback 在載入 hook 裡同步呼叫；`GetModuleRequests` 用「記錄模式」的 `LoadRequestedModules` 取得（SpiderMonkey 沒有列出 import 的公開 API）；動態 `import()` 的 callback 回傳的 Promise 完成後用 `GetModuleForNamespace` 對回模組。
- **code cache**：用 SpiderMonkey 的 stencil XDR，前面加上版本與原始碼長度，對不上時 `rejected` 為真並改從原始碼編譯（跟 V8 一樣）。
- **V8 flags**：`--expose-gc`、`--no-expose-gc`、`--jitless`、`--no-opt`、`--no-sparkplug`、`--stack-size=KB`、`--max-old-space-size=MB` 有對應，其他忽略。
- **行程結束**：直接 `exit()` 而沒呼叫 `V8::Dispose` 時，atexit 會先 `JS_ShutDown`（收掉 SpiderMonkey 的背景執行緒），避免靜態 mutex 解構時當掉。
- **沒有做的**：Inspector（DevTools，`v8_inspector__*` 是空實作）、Signature、範本的 data 參數、global template 的 internal field。`ObjectTemplate` 的原生資料屬性（`SetNativeDataProperty`）在 JS 看來是存取器（有 get／set），不是資料屬性。

## GitHub Actions

`.github/workflows/build-release.yml`：推 tag（例如 `v0.1.0`）時在五個 runner 上編譯並上傳到 Release；也可以在 Actions 頁面手動執行（只上傳 artifact）。

| 工作 | runner | 產出 |
|---|---|---|
| x86_64-linux | ubuntu-24.04 | `libc_sm_162.0_linux_x86_64.a` |
| aarch64-linux | ubuntu-24.04-arm | `libc_sm_162.0_linux_aarch64.a` |
| aarch64-macos | macos-26-intel（交叉編譯） | `libc_sm_162.0_macos_aarch64.a` |
| x86_64-macos | macos-26-intel | `libc_sm_162.0_macos_x86_64.a` |
| x86_64-windows | windows-2025 | `libc_sm_162.0_windows_x86_64.lib` |

每個工作都用 `--bootstrap`（Mozilla 官方工具鏈），編完跑 `zig build test`；Linux 另外以 `-Dtarget=<arch>-linux-gnu.2.31` 再連結、測一次，確認較舊的 Linux（glibc 2.31）也能用。Windows 只編不測（Zig 端還沒有 Windows 的測試設定）。aarch64-macos 因為 arm64 的 Mac runner 常常排不到，改在 Intel Mac 上交叉編譯，冒煙測試只編譯、連結（`zig build test-build`），不執行。Mozilla 工具鏈與原始碼包都有 `actions/cache`，第二次以後快很多。

## 更新 SpiderMonkey 版本

改 `build.zig` 的 `SM_VERSION`（Firefox 正式版版本號），重新 `zig build build-sm`。新版 JSAPI 有變動時編譯 `src/binding.cpp` 會報錯，照 `js/public/*.h` 修正。
