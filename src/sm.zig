//! zig-spidermonkey 的模組根：`c` 是 binding.h 翻成的 Zig 宣告（函式名稱沿用 V8 C binding 的 `v8__*` 命名）。

pub const c = @import("binding");

/// 引擎名稱與版本，例如 "SpiderMonkey 162.0"。
pub fn version() [:0]const u8 {
    return std.mem.span(c.sm__Version());
}

const std = @import("std");
