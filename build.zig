//! zig-spidermonkey：把 SpiderMonkey（Firefox 的 JS 引擎）包成 V8 相容的 C 介面給 Zig 用。
//!
//! 兩種用法：
//!   1. 用 GitHub Actions 編好的歸檔（建議）：
//!        zig build test -Dprebuilt_sm_path=/path/to/libc_sm_162.0_linux_x86_64.a
//!   2. 自己從原始碼編（下載 Firefox 原始碼約 800 MB，第一次編譯 10～40 分鐘）：
//!        zig build build-sm          # 產生 zig-out/lib/libc_sm_<版本>_<os>_<arch>.a
//!        zig build test
//!
//! 給其他專案當依賴時，module("v8") 的 `c` 是 binding.h 的宣告（V8 相容的 `v8__*` 函式），
//! 也可以用 module("spidermonkey")。

const std = @import("std");

/// SpiderMonkey 的版本，跟 Firefox 正式版相同。
pub const SM_VERSION = "162.0";

const LazyPath = std.Build.LazyPath;

pub fn build(b: *std.Build) !void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    const os_tag = target.result.os.tag;

    const cache_root = b.option([]const u8, "cache_root", "原始碼、objdir 的快取資料夾") orelse b.pathFromRoot(".lp-cache");
    const prebuilt = b.option(LazyPath, "prebuilt_sm_path", "預先編好的 libc_sm 歸檔（.a／.lib），可以是建置期產生的檔案");
    const sm_debug = b.option(bool, "sm_debug", "從原始碼編 debug 版 SpiderMonkey（含 DEBUG 斷言）") orelse false;
    const jobs = b.option(u32, "jobs", "從原始碼編時的平行工作數");

    const os_name = switch (os_tag) {
        .linux => "linux",
        .macos => "macos",
        .windows => "windows",
        else => "unsupported",
    };
    const arch_name = switch (target.result.cpu.arch) {
        .x86_64 => "x86_64",
        .aarch64 => "aarch64",
        else => "unsupported",
    };
    const ext = if (os_tag == .windows) "lib" else "a";
    const archive_name = b.fmt("libc_sm_{s}_{s}_{s}{s}.{s}", .{ SM_VERSION, os_name, arch_name, if (sm_debug) "_debug" else "", ext });

    // ---- SpiderMonkey 歸檔：預編或從原始碼編 ----
    const build_step = b.step("build-sm", "從原始碼編 SpiderMonkey 與 binding（產生 libc_sm 歸檔）");
    const fetch_step = b.step("fetch-sm", "只下載並核對 Firefox 原始碼包");

    const fetch = b.addSystemCommand(&.{ "python3", "build-tools/fetch_source.py", "--version", SM_VERSION, "--out", cache_root });
    fetch.setCwd(b.path("."));
    fetch.has_side_effects = true;
    fetch_step.dependOn(&fetch.step);

    const sm_lib: LazyPath = if (prebuilt) |path| path else blk: {
        const run = b.addSystemCommand(&.{ "python3", "build-tools/build_spidermonkey.py", "--version", SM_VERSION, "--cache", cache_root });
        run.setCwd(b.path("."));
        if (!target.query.isNative()) {
            run.addArgs(&.{ "--target", llvmTriple(b, target) });
        }
        if (sm_debug) run.addArg("--debug");
        if (jobs) |j| run.addArgs(&.{ "--jobs", b.fmt("{d}", .{j}) });
        run.addArg("--out");
        const out_dir = run.addOutputDirectoryArg("sm");
        // binding 或建置腳本改了就重新打包（SpiderMonkey 本身由 mach 增量編譯）
        run.addFileInput(b.path("src/binding.cpp"));
        run.addFileInput(b.path("src/binding.h"));
        run.addFileInput(b.path("build-tools/build_spidermonkey.py"));
        const lib = out_dir.path(b, archive_name);
        const install = b.addInstallLibFile(lib, archive_name);
        build_step.dependOn(&install.step);
        break :blk lib;
    };
    if (prebuilt != null) {
        const install = b.addInstallLibFile(sm_lib, archive_name);
        build_step.dependOn(&install.step);
    }

    // ---- 給其他專案用的模組 ----
    const binding = b.addTranslateC(.{
        .root_source_file = b.path("src/binding.h"),
        .target = target,
        .optimize = optimize,
    });
    const binding_module = binding.createModule();

    const modules = [_]*std.Build.Module{
        b.addModule("spidermonkey", .{ .root_source_file = b.path("src/sm.zig"), .target = target, .optimize = optimize }),
        b.addModule("v8", .{ .root_source_file = b.path("src/sm.zig"), .target = target, .optimize = optimize }),
    };
    for (modules) |m| {
        m.addImport("binding", binding_module);
        linkSpiderMonkey(m, sm_lib, os_tag);
    }

    // ---- 測試 ----
    const test_module = b.createModule(.{
        .root_source_file = b.path("src/tests.zig"),
        .target = target,
        .optimize = optimize,
    });
    test_module.addImport("binding", binding_module);
    linkSpiderMonkey(test_module, sm_lib, os_tag);
    const tests = b.addTest(.{ .root_module = test_module, .use_llvm = true });
    const run_tests = b.addRunArtifact(tests);
    const test_step = b.step("test", "執行冒煙測試（需要 libc_sm 歸檔）");
    test_step.dependOn(&run_tests.step);
    // 交叉編譯時本機跑不了測試（例如在 Intel Mac 上編 aarch64）：只編譯並連結，確認歸檔沒有缺符號
    const test_build_step = b.step("test-build", "只編譯、連結冒煙測試，不執行（交叉編譯用）");
    test_build_step.dependOn(&b.addInstallArtifact(tests, .{}).step);
}

/// 連結 libc_sm 歸檔與 SpiderMonkey 需要的系統函式庫。
fn linkSpiderMonkey(m: *std.Build.Module, lib: LazyPath, os_tag: std.Target.Os.Tag) void {
    m.link_libc = true;
    m.addObjectFile(lib);
    switch (os_tag) {
        .linux => {
            // Linux 的歸檔已經把 libstdc++ 打包在內並降成 local，不需要另外的 C++ 執行期
            m.linkSystemLibrary("pthread", .{});
            m.linkSystemLibrary("dl", .{});
            m.linkSystemLibrary("m", .{});
        },
        .macos => {
            // macOS 的歸檔用系統 libc++（std::__1），由 Zig 提供
            m.link_libcpp = true;
            // 交叉編譯（例如在 Intel Mac 上編 aarch64）時 Zig 不會自己找 SDK：用 --sysroot 指定，
            // 例如 --sysroot "$(xcrun --show-sdk-path)"
            if (m.owner.sysroot) |sdk| {
                m.addSystemFrameworkPath(.{ .cwd_relative = m.owner.pathJoin(&.{ sdk, "System/Library/Frameworks" }) });
            }
            m.linkFramework("CoreFoundation", .{});
            m.linkFramework("Security", .{});
        },
        .windows => {
            m.link_libcpp = true;
            for ([_][]const u8{ "ws2_32", "winmm", "psapi", "user32", "advapi32", "dbghelp", "bcrypt", "ntdll", "userenv", "shell32", "ole32" }) |name| {
                m.linkSystemLibrary(name, .{});
            }
        },
        else => {},
    }
}

/// Zig 的目標轉成 SpiderMonkey configure 用的三元組。
fn llvmTriple(b: *std.Build, target: std.Build.ResolvedTarget) []const u8 {
    const arch = switch (target.result.cpu.arch) {
        .x86_64 => "x86_64",
        .aarch64 => "aarch64",
        else => @panic("不支援的 CPU 架構"),
    };
    return switch (target.result.os.tag) {
        .linux => b.fmt("{s}-unknown-linux-gnu", .{arch}),
        .macos => b.fmt("{s}-apple-darwin", .{arch}),
        .windows => b.fmt("{s}-pc-windows-msvc", .{arch}),
        else => @panic("不支援的作業系統"),
    };
}
