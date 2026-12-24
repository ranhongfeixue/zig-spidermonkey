//! 冒煙測試：直接呼叫 binding.h 的 C 介面，確認 V8 相容層在 SpiderMonkey 上的行為。
//! 執行：zig build test -Dprebuilt_sm_path=<libc_sm 歸檔>（或先 zig build build-sm）

const std = @import("std");
const c = @import("binding");
const testing = std.testing;

// ---------------------------------------------------------------- 測試用的小工具

var platform: ?*c.Platform = null;

/// 整個行程只初始化一次引擎（同 V8：InitializePlatform、Initialize）。
fn initEngine() void {
    if (platform != null) return;
    const flags = "--expose-gc";
    c.v8__V8__SetFlagsFromString(flags.ptr, flags.len);
    _ = c.v8__V8__InitializeICU();
    platform = c.v8__Platform__NewDefaultPlatform(0, 0);
    c.v8__V8__InitializePlatform(platform);
    c.v8__V8__Initialize();
}

/// 一個 isolate 加一個 context，測試結束時釋放。
const Env = struct {
    allocator: *c.ArrayBufferAllocator,
    iso: *c.Isolate,
    scope: c.HandleScope,
    ctx: *const c.Context,

    fn init(self: *Env) void {
        initEngine();
        self.allocator = c.v8__ArrayBuffer__Allocator__NewDefaultAllocator().?;
        var params: c.CreateParams = undefined;
        c.v8__Isolate__CreateParams__CONSTRUCT(&params);
        params.array_buffer_allocator = self.allocator;
        self.iso = c.v8__Isolate__New(&params).?;
        c.v8__Isolate__Enter(self.iso);
        c.v8__Isolate__SetMicrotasksPolicy(self.iso, c.kExplicit);
        c.v8__HandleScope__CONSTRUCT(&self.scope, self.iso);
        self.ctx = c.v8__Context__New(self.iso, null, null).?;
        c.v8__Context__Enter(self.ctx);
    }

    fn deinit(self: *Env) void {
        c.v8__Context__Exit(self.ctx);
        c.v8__HandleScope__DESTRUCT(&self.scope);
        c.v8__Isolate__Exit(self.iso);
        c.v8__Isolate__Dispose(self.iso);
        c.v8__ArrayBuffer__Allocator__DELETE(self.allocator);
    }

    fn str(self: *Env, s: []const u8) *const c.String {
        return c.v8__String__NewFromUtf8(self.iso, s.ptr, c.kNormal, @intCast(s.len)).?;
    }

    /// 編譯並執行；失敗回傳 null（例外留給呼叫端的 TryCatch）。
    fn run(self: *Env, src: []const u8) ?*const c.Value {
        var origin: c.ScriptOrigin = undefined;
        c.v8__ScriptOrigin__CONSTRUCT(&origin, self.str("test.js"));
        const script = c.v8__Script__Compile(self.ctx, self.str(src), &origin) orelse return null;
        return c.v8__Script__Run(script, self.ctx);
    }

    /// 執行並把結果轉成字串（String(value)）。
    fn eval(self: *Env, src: []const u8) ![]u8 {
        var tc: c.TryCatch = undefined;
        c.v8__TryCatch__CONSTRUCT(&tc, self.iso);
        defer c.v8__TryCatch__DESTRUCT(&tc);
        const v = self.run(src) orelse {
            if (c.v8__TryCatch__Exception(&tc)) |e| {
                const msg = try self.toUtf8(e);
                defer testing.allocator.free(msg);
                std.debug.print("JS 例外：{s}\n", .{msg});
            }
            return error.JsException;
        };
        return self.toUtf8(v);
    }

    fn toUtf8(self: *Env, v: *const c.Value) ![]u8 {
        const s = c.v8__Value__ToString(v, self.ctx) orelse return error.JsException;
        const n: usize = @intCast(c.v8__String__Utf8Length(s, self.iso));
        const buf = try testing.allocator.alloc(u8, n);
        _ = c.v8__String__WriteUtf8(s, self.iso, buf.ptr, buf.len, c.NO_OPTIONS);
        return buf;
    }

    fn expectEval(self: *Env, src: []const u8, want: []const u8) !void {
        const got = try self.eval(src);
        defer testing.allocator.free(got);
        try testing.expectEqualStrings(want, got);
    }

    fn global(self: *Env) *const c.Object {
        return c.v8__Context__Global(self.ctx).?;
    }

    fn setGlobal(self: *Env, name: []const u8, v: *const c.Value) void {
        var out: c.MaybeBool = undefined;
        c.v8__Object__Set(self.global(), self.ctx, self.str(name), v, &out);
    }

    fn function(self: *Env, comptime cb: fn (?*const c.FunctionCallbackInfo) callconv(.c) void, length: c_int, ctor: bool) *const c.FunctionTemplate {
        var cfg = c.v8__FunctionTemplateConfig{
            .callback = cb,
            .data = null,
            .signature = null,
            .length = length,
            .behavior = if (ctor) c.kConstructorBehavior_Allow else c.kConstructorBehavior_Throw,
            .side_effect_type = c.kSideEffectType_HasSideEffect,
        };
        return c.v8__FunctionTemplate__New__Config(self.iso, &cfg).?;
    }
};

var current_env: *Env = undefined;

fn retValue(info: ?*const c.FunctionCallbackInfo, v: *const c.Value) void {
    var rv: c.ReturnValue = undefined;
    c.v8__FunctionCallbackInfo__GetReturnValue(info, &rv);
    c.v8__ReturnValue__Set(rv, v);
}

// ---------------------------------------------------------------- 測試

test "版本與基本運算" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    const ver = std.mem.span(c.sm__Version());
    try testing.expect(std.mem.startsWith(u8, ver, "SpiderMonkey "));
    try env.expectEval("1 + 2", "3");
    try env.expectEval("[1, 2, 3].map(x => x * 2).join()", "2,4,6");
    try env.expectEval("typeof Intl.DateTimeFormat", "function");
    try env.expectEval("new Intl.NumberFormat('de-DE').format(1234567.891)", "1.234.567,891");
}

test "是 SpiderMonkey：錯誤訊息與堆疊格式跟 Firefox 一樣" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    try env.expectEval("try { null.x } catch (e) { e.message }", "can't access property \"x\" of null");
    try env.expectEval("function f() { return new Error('x').stack } f()", "f@test.js:1:23\n@test.js:1:46\n");
    try env.expectEval("typeof Error.captureStackTrace", "function");
}

test "字串：UTF-8、Latin-1、孤立代理字元" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    const s = env.str("中文 😀 café");
    try testing.expectEqual(@as(c_int, 10), c.v8__String__Length(s));
    try testing.expect(!c.v8__String__ContainsOnlyOneByte(s));
    const latin = c.v8__String__NewFromOneByte(env.iso, "caf\xe9", c.kNormal, 4).?;
    try testing.expect(c.v8__String__ContainsOnlyOneByte(latin));
    var buf: [4]u8 = undefined;
    c.v8__String__WriteOneByte(latin, env.iso, 0, 4, &buf);
    try testing.expectEqualSlices(u8, "caf\xe9", &buf);
    try testing.expectEqual(@as(c_int, 5), c.v8__String__Utf8Length(latin, env.iso));
    // 孤立的代理字元寫成 U+FFFD（3 個位元組）
    const lone = env.run("'a\\uD800b'").?;
    const u = try env.toUtf8(lone);
    defer testing.allocator.free(u);
    try testing.expectEqualStrings("a\xef\xbf\xbdb", u);
}

fn addCallback(info: ?*const c.FunctionCallbackInfo) callconv(.c) void {
    const env = current_env;
    var sum: f64 = 0;
    var i: c_int = 0;
    while (i < c.v8__FunctionCallbackInfo__Length(info)) : (i += 1) {
        var out: c.MaybeF64 = undefined;
        c.v8__Value__NumberValue(c.v8__FunctionCallbackInfo__INDEX(info, i), env.ctx, &out);
        if (!out.has_value) return;
        sum += out.value;
    }
    retValue(info, c.v8__Number__New(env.iso, sum).?);
}

const Point = struct { x: f64 };
var point_storage: Point = .{ .x = 0 };

fn pointCtor(info: ?*const c.FunctionCallbackInfo) callconv(.c) void {
    const env = current_env;
    if (!c.v8__FunctionCallbackInfo__IsConstructCall(info)) {
        _ = c.v8__Isolate__ThrowException(env.iso, c.v8__Exception__TypeError(env.str("Illegal constructor")).?);
        return;
    }
    const this = c.v8__FunctionCallbackInfo__This(info).?;
    var out: c.MaybeF64 = undefined;
    c.v8__Value__NumberValue(c.v8__FunctionCallbackInfo__INDEX(info, 0), env.ctx, &out);
    point_storage.x = out.value;
    c.v8__Object__SetAlignedPointerInInternalField(this, 0, &point_storage);
}

fn pointGetX(info: ?*const c.FunctionCallbackInfo) callconv(.c) void {
    const env = current_env;
    const this = c.v8__FunctionCallbackInfo__This(info).?;
    if (c.v8__Object__InternalFieldCount(this) < 1) {
        _ = c.v8__Isolate__ThrowException(env.iso, c.v8__Exception__TypeError(env.str("Illegal invocation")).?);
        return;
    }
    const p: *Point = @ptrCast(@alignCast(c.v8__Object__GetAlignedPointerFromInternalField(this, 0).?));
    retValue(info, c.v8__Number__New(env.iso, p.x).?);
}

fn pointKind(_: ?*const c.Name, info: ?*const c.PropertyCallbackInfo) callconv(.c) void {
    var rv: c.ReturnValue = undefined;
    c.v8__PropertyCallbackInfo__GetReturnValue(info, &rv);
    c.v8__ReturnValue__Set(rv, current_env.str("point"));
}

test "函式範本：原生函式、類別、internal field、存取器" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    current_env = &env;

    const add = env.function(addCallback, 2, false);
    env.setGlobal("add", c.v8__FunctionTemplate__GetFunction(add, env.ctx).?);
    try env.expectEval("add(1, 2, 3.5)", "6.5");
    try env.expectEval("add.length + ':' + add.name + ':' + ('prototype' in add)", "2::false");
    try env.expectEval("try { new add() } catch (e) { e instanceof TypeError }", "true");

    const point = env.function(pointCtor, 1, true);
    c.v8__FunctionTemplate__SetClassName(point, env.str("Point"));
    const inst = c.v8__FunctionTemplate__InstanceTemplate(point).?;
    c.v8__ObjectTemplate__SetInternalFieldCount(inst, 1);
    c.v8__ObjectTemplate__SetNativeDataProperty__DEFAULT(inst, env.str("kind"), pointKind);
    const proto = c.v8__FunctionTemplate__PrototypeTemplate(point).?;
    const getx = env.function(pointGetX, 0, false);
    c.v8__Template__SetAccessorProperty(@ptrCast(proto), env.str("x"), getx, null, c.DontEnum);
    c.v8__Template__Set(@ptrCast(proto), env.str("dims"), c.v8__Integer__New(env.iso, 2), c.ReadOnly);
    env.setGlobal("Point", c.v8__FunctionTemplate__GetFunction(point, env.ctx).?);
    // 同一個 context 裡 GetFunction 回傳同一個函式
    try testing.expect(c.v8__Value__IsFunction(c.v8__FunctionTemplate__GetFunction(point, env.ctx).?));
    try env.expectEval("Point === globalThis.Point && Point.name", "Point");
    try env.expectEval("const p = new Point(42); [p.x, p.kind, p.dims, p instanceof Point, p.constructor === Point].join()", "42,point,2,true,true");
    try env.expectEval("try { Point(1) } catch (e) { e.message }", "Illegal constructor");
    try env.expectEval("class P3 extends Point { constructor() { super(7) } } new P3().x", "7");
    try env.expectEval("Object.keys(Point.prototype).join() + '|' + Object.getOwnPropertyNames(Point.prototype).sort().join()", "dims|constructor,dims,x");
}

test "例外：TryCatch、原生函式丟出、JS 接住" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    current_env = &env;
    {
        var tc: c.TryCatch = undefined;
        c.v8__TryCatch__CONSTRUCT(&tc, env.iso);
        defer c.v8__TryCatch__DESTRUCT(&tc);
        try testing.expect(env.run("throw new RangeError('boom')") == null);
        try testing.expect(c.v8__TryCatch__HasCaught(&tc));
        const e = c.v8__TryCatch__Exception(&tc).?;
        const msg = try env.toUtf8(e);
        defer testing.allocator.free(msg);
        try testing.expectEqualStrings("RangeError: boom", msg);
    }
    // TryCatch 結束後例外已清掉，可以繼續執行
    try env.expectEval("'ok'", "ok");
    // 沒有 TryCatch 時失敗也不會留下例外
    try testing.expect(env.run("throw 1") == null);
    try env.expectEval("'still ok'", "still ok");
    // 語法錯誤
    {
        var tc: c.TryCatch = undefined;
        c.v8__TryCatch__CONSTRUCT(&tc, env.iso);
        defer c.v8__TryCatch__DESTRUCT(&tc);
        try testing.expect(env.run("let = ;") == null);
        try testing.expect(c.v8__TryCatch__HasCaught(&tc));
    }
    const point = env.function(pointCtor, 1, true);
    env.setGlobal("Ctor", c.v8__FunctionTemplate__GetFunction(point, env.ctx).?);
    try env.expectEval("try { Ctor() } catch (e) { e.constructor.name + ':' + e.message }", "TypeError:Illegal constructor");
}

fn thenCallback(info: ?*const c.FunctionCallbackInfo) callconv(.c) void {
    const env = current_env;
    env.setGlobal("fromQueue", c.v8__Integer__New(env.iso, 7).?);
    _ = info;
}

test "微任務與 Promise" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    current_env = &env;
    try env.expectEval("globalThis.log = []; Promise.resolve(1).then(v => log.push(v)); globalThis.queueMicrotask?.(() => log.push(2)); log.length", "0");
    c.v8__Isolate__PerformMicrotaskCheckpoint(env.iso);
    try env.expectEval("log.join()", "1");

    const resolver = c.v8__Promise__Resolver__New(env.ctx).?;
    const promise = c.v8__Promise__Resolver__GetPromise(resolver).?;
    try testing.expect(c.v8__Value__IsPromise(promise));
    env.setGlobal("p", promise);
    try env.expectEval("p.then(v => log.push('resolved:' + v)); 0", "0");
    var out: c.MaybeBool = undefined;
    c.v8__Promise__Resolver__Resolve(resolver, env.ctx, env.str("yes"), &out);
    try testing.expect(out.has_value);
    c.v8__Isolate__PerformMicrotaskCheckpoint(env.iso);
    try env.expectEval("log.join()", "1,resolved:yes");

    const queue = c.v8__MicrotaskQueue__New(env.iso, c.kExplicit).?;
    const f = env.function(thenCallback, 0, false);
    c.v8__MicrotaskQueue__EnqueueMicrotaskFunc(queue, env.iso, c.v8__FunctionTemplate__GetFunction(f, env.ctx).?);
    c.v8__MicrotaskQueue__PerformCheckpoint(queue, env.iso);
    try env.expectEval("fromQueue", "7");
    // async 函式也靠微任務推進
    try env.expectEval("(async () => { await null; globalThis.after = 'done' })(); typeof after", "undefined");
    c.v8__Isolate__PerformMicrotaskCheckpoint(env.iso);
    try env.expectEval("after", "done");
}

var weak_called: u32 = 0;
fn onWeak(info: ?*const c.WeakCallbackInfo) callconv(.c) void {
    const g: *c.Global = @ptrCast(@alignCast(c.v8__WeakCallbackInfo__GetParameter(info).?));
    c.v8__Global__Reset(g);
    weak_called += 1;
}

test "Global：強引用跨 HandleScope、弱引用被 GC 後通知" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    var strong: c.Global = .{ .data_ptr = 0 };
    var weak: c.Global = .{ .data_ptr = 0 };
    {
        var hs: c.HandleScope = undefined;
        c.v8__HandleScope__CONSTRUCT(&hs, env.iso);
        defer c.v8__HandleScope__DESTRUCT(&hs);
        c.v8__Global__New(env.iso, env.run("({ name: 'kept' })").?, &strong);
        c.v8__Global__New(env.iso, env.run("({ name: 'dropped' })").?, &weak);
        c.v8__Global__SetWeakFinalizer(&weak, &weak, onWeak, c.kParameter);
    }
    c.sm__Isolate__GC(env.iso, true);
    try testing.expectEqual(@as(u32, 1), weak_called);
    try testing.expectEqual(@as(usize, 0), weak.data_ptr);
    const kept = c.v8__Global__Get(&strong, env.iso).?;
    const name = c.v8__Object__Get(kept, env.ctx, env.str("name")).?;
    const s = try env.toUtf8(name);
    defer testing.allocator.free(s);
    try testing.expectEqualStrings("kept", s);
    c.v8__Global__Reset(&strong);
}

test "HandleScope 會釋放 handle" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    const before = c.sm__Isolate__HandleCount(env.iso);
    {
        var hs: c.HandleScope = undefined;
        c.v8__HandleScope__CONSTRUCT(&hs, env.iso);
        defer c.v8__HandleScope__DESTRUCT(&hs);
        var i: usize = 0;
        while (i < 5000) : (i += 1) _ = c.v8__Number__New(env.iso, @floatFromInt(i));
        try testing.expect(c.sm__Isolate__HandleCount(env.iso) >= before + 5000);
        // handle 區跨了好幾個區塊，GC 之後值還在
        c.sm__Isolate__GC(env.iso, true);
    }
    try testing.expectEqual(before, c.sm__Isolate__HandleCount(env.iso));
}

test "新生代的 handle 在 minor GC 搬家後仍然有效" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    // 每一輪留一個剛建立的物件與字串，再配置大量垃圾讓新生代滿好幾次
    var handles: [64]*const c.Value = undefined;
    for (&handles, 0..) |*h, i| {
        h.* = env.run("({ tag: 'obj' + Math.floor(1.5), list: [1, 2, 3], text: ('ab' + Date.now()).slice(0, 2) })").?;
        _ = i;
        _ = env.run("{ let a = []; for (let i = 0; i < 200000; i++) a.push({ i, s: 'x' + i }); a = null }");
    }
    for (handles) |h| {
        const tag = c.v8__Object__Get(h, env.ctx, env.str("tag")).?;
        const text = c.v8__Object__Get(h, env.ctx, env.str("text")).?;
        const a = try env.toUtf8(tag);
        defer testing.allocator.free(a);
        const b = try env.toUtf8(text);
        defer testing.allocator.free(b);
        try testing.expectEqualStrings("obj1", a);
        try testing.expectEqualStrings("ab", b);
    }
}

fn resolveModule(ctx: ?*const c.Context, spec: ?*const c.String, _: ?*const c.FixedArray, _: ?*const c.Module) callconv(.c) ?*const c.Module {
    _ = ctx;
    const env = current_env;
    const name = env.toUtf8(spec.?) catch return null;
    defer testing.allocator.free(name);
    if (!std.mem.eql(u8, name, "./dep.js")) return null;
    return compileModule(env, "dep.js", "export const answer = 40 + 2; export default 'dep';");
}

fn compileModule(env: *Env, name: []const u8, src: []const u8) ?*const c.Module {
    var origin: c.ScriptOrigin = undefined;
    c.v8__ScriptOrigin__CONSTRUCT2(&origin, env.str(name), 0, 0, false, -1, null, false, false, true, null);
    var source: c.ScriptCompilerSource = undefined;
    c.v8__ScriptCompiler__Source__CONSTRUCT2(env.str(src), &origin, null, &source);
    defer c.v8__ScriptCompiler__Source__DESTRUCT(&source);
    return c.v8__ScriptCompiler__CompileModule(env.iso, &source, c.kNoCompileOptions, c.kNoCacheNoReason);
}

fn importMeta(ctx: ?*c.Context, m: ?*c.Module, meta: ?*c.Data) callconv(.c) void {
    _ = ctx;
    const env = current_env;
    var out: c.MaybeBool = undefined;
    c.v8__Object__Set(meta, env.ctx, env.str("id"), c.v8__Integer__New(env.iso, c.v8__Module__ScriptId(m)).?, &out);
}

test "ES 模組：連結、執行、namespace、import.meta" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    current_env = &env;
    c.v8__Isolate__SetHostInitializeImportMetaObjectCallback(env.iso, importMeta);

    const main = compileModule(&env, "main.js", "import def, { answer } from './dep.js'; export const out = def + ':' + answer + ':' + typeof import.meta.id; await null;").?;
    const reqs = c.v8__Module__GetModuleRequests(main).?;
    try testing.expectEqual(@as(c_int, 1), c.v8__FixedArray__Length(reqs));
    const spec = c.v8__ModuleRequest__GetSpecifier(c.v8__FixedArray__Get(reqs, 0)).?;
    const spec_s = try env.toUtf8(spec);
    defer testing.allocator.free(spec_s);
    try testing.expectEqualStrings("./dep.js", spec_s);

    var ok: c.MaybeBool = undefined;
    c.v8__Module__InstantiateModule(main, env.ctx, resolveModule, &ok);
    try testing.expect(ok.has_value and ok.value);
    const result = c.v8__Module__Evaluate(main, env.ctx).?;
    try testing.expect(c.v8__Value__IsPromise(result));
    c.v8__Isolate__PerformMicrotaskCheckpoint(env.iso);
    const ns = c.v8__Module__GetModuleNamespace(main).?;
    const out = c.v8__Object__Get(ns, env.ctx, env.str("out")).?;
    const s = try env.toUtf8(out);
    defer testing.allocator.free(s);
    try testing.expectEqualStrings("dep:42:number", s);
    try testing.expect(c.v8__Module__ScriptId(main) > 0);
}

test "code cache：產生後再用，原始碼不同時拒絕" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    const src = "function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2) } fib(20)";
    var origin: c.ScriptOrigin = undefined;
    c.v8__ScriptOrigin__CONSTRUCT(&origin, env.str("cache.js"));

    const script = c.v8__Script__Compile(env.ctx, env.str(src), &origin).?;
    const cache = c.v8__ScriptCompiler__CreateCodeCache(c.v8__Script__GetUnboundScript(script)).?;
    defer c.v8__ScriptCompiler__CachedData__DELETE(cache);
    try testing.expect(cache.*.length > 0);
    const bytes = cache.*.data[0..@intCast(cache.*.length)];

    {
        var source: c.ScriptCompilerSource = undefined;
        c.v8__ScriptCompiler__Source__CONSTRUCT2(env.str(src), &origin, c.v8__ScriptCompiler__CachedData__NEW(bytes.ptr, @intCast(bytes.len)), &source);
        defer c.v8__ScriptCompiler__Source__DESTRUCT(&source);
        const s2 = c.v8__ScriptCompiler__Compile(env.ctx, &source, c.kConsumeCodeCache, c.kNoCacheNoReason).?;
        try testing.expect(!source.cached_data.*.rejected);
        const v = try env.toUtf8(c.v8__Script__Run(s2, env.ctx).?);
        defer testing.allocator.free(v);
        try testing.expectEqualStrings("6765", v);
    }
    {
        const other = "1 + 1";
        var source: c.ScriptCompilerSource = undefined;
        c.v8__ScriptCompiler__Source__CONSTRUCT2(env.str(other), &origin, c.v8__ScriptCompiler__CachedData__NEW(bytes.ptr, @intCast(bytes.len)), &source);
        defer c.v8__ScriptCompiler__Source__DESTRUCT(&source);
        const s3 = c.v8__ScriptCompiler__Compile(env.ctx, &source, c.kConsumeCodeCache, c.kNoCacheNoReason).?;
        try testing.expect(source.cached_data.*.rejected);
        const v = try env.toUtf8(c.v8__Script__Run(s3, env.ctx).?);
        defer testing.allocator.free(v);
        try testing.expectEqualStrings("2", v);
    }
}

fn stackCallback(info: ?*const c.FunctionCallbackInfo) callconv(.c) void {
    const env = current_env;
    const trace = c.v8__StackTrace__CurrentStackTrace__STATIC(env.iso, 10).?;
    const frame = c.v8__StackTrace__GetFrame(trace, env.iso, 0).?;
    const fname = c.v8__StackFrame__GetFunctionName(frame).?;
    const script = c.v8__StackFrame__GetScriptName(frame).?;
    var buf: [128]u8 = undefined;
    const a = env.toUtf8(fname) catch return;
    defer testing.allocator.free(a);
    const b = env.toUtf8(script) catch return;
    defer testing.allocator.free(b);
    const text = std.fmt.bufPrint(&buf, "{s}@{s}:{d}:{d}:{d}", .{ a, b, c.v8__StackFrame__GetLineNumber(frame), c.v8__StackFrame__GetColumn(frame), c.v8__StackTrace__GetFrameCount(trace) }) catch return;
    retValue(info, env.str(text));
}

test "呼叫堆疊" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    current_env = &env;
    const f = env.function(stackCallback, 0, false);
    env.setGlobal("where", c.v8__FunctionTemplate__GetFunction(f, env.ctx).?);
    try env.expectEval("function outer() {\n  return where();\n}\nouter()", "outer@test.js:2:10:2");
}

var started = std.atomic.Value(bool).init(false);

fn markStarted(_: ?*const c.FunctionCallbackInfo) callconv(.c) void {
    started.store(true, .release);
}

fn terminator(iso: *c.Isolate) void {
    while (!started.load(.acquire)) std.atomic.spinLoopHint();
    c.v8__Isolate__TerminateExecution(iso);
}

test "TerminateExecution 從別的執行緒中止無窮迴圈" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    current_env = &env;
    const f = env.function(markStarted, 0, false);
    env.setGlobal("started", c.v8__FunctionTemplate__GetFunction(f, env.ctx).?);
    started.store(false, .release);
    const t = try std.Thread.spawn(.{}, terminator, .{env.iso});
    {
        var tc: c.TryCatch = undefined;
        c.v8__TryCatch__CONSTRUCT(&tc, env.iso);
        defer c.v8__TryCatch__DESTRUCT(&tc);
        try testing.expect(env.run("started(); try { while (true) {} } catch (e) {} 'not reached'") == null);
        try testing.expect(c.v8__TryCatch__HasCaught(&tc));
        try testing.expect(c.v8__TryCatch__Exception(&tc) == null);
    }
    t.join();
    // 中止之後 isolate 還能用
    try env.expectEval("'alive'", "alive");
}

test "ArrayBuffer、TypedArray、JSON、物件操作" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    const ab = c.v8__ArrayBuffer__New(env.iso, 8).?;
    var sp = c.v8__ArrayBuffer__GetBackingStore(ab);
    const data: [*]u8 = @ptrCast(c.v8__BackingStore__Data(c.std__shared_ptr__v8__BackingStore__get(&sp)).?);
    @memcpy(data[0..8], "abcdefgh");
    c.sm__Isolate__GC(env.iso, true); // 壓縮 GC 後位址仍有效
    try testing.expectEqualSlices(u8, "abcdefgh", data[0..8]);
    c.std__shared_ptr__v8__BackingStore__reset(&sp);
    const view = c.v8__Uint8Array__New(ab, 2, 3).?;
    try testing.expect(c.v8__Value__IsArrayBufferView(view));
    try testing.expectEqual(@as(usize, 2), c.v8__ArrayBufferView__ByteOffset(view));
    try testing.expectEqual(@as(usize, 3), c.v8__ArrayBufferView__ByteLength(view));
    env.setGlobal("view", view);
    try env.expectEval("String.fromCharCode(...view)", "cde");

    const parsed = c.v8__JSON__Parse(env.ctx, env.str("{\"a\":1,\"b\":[true,null]}")).?;
    const names = c.v8__Object__GetOwnPropertyNames(parsed, env.ctx).?;
    try testing.expectEqual(@as(u32, 2), c.v8__Array__Length(names));

    const obj = c.v8__Object__New(env.iso).?;
    var out: c.MaybeBool = undefined;
    c.v8__Object__DefineOwnProperty(obj, env.ctx, env.str("ro"), c.v8__Integer__New(env.iso, 1), c.ReadOnly | c.DontEnum, &out);
    c.v8__Object__SetAtIndex(obj, env.ctx, 3, env.str("three"), &out);
    env.setGlobal("obj", obj);
    try env.expectEval("'use strict'; try { obj.ro = 2 } catch (e) { e.name } ", "TypeError");
    try env.expectEval("Object.keys(obj).join() + ':' + obj.ro + ':' + obj[3]", "3:1:three");
    c.v8__Object__Delete(obj, env.ctx, c.v8__Integer__New(env.iso, 3), &out);
    try testing.expect(out.value);
    try env.expectEval("3 in obj", "false");
    const proto = env.run("({ hello: 'proto' })").?;
    c.v8__Object__SetPrototype(obj, env.ctx, proto, &out);
    try env.expectEval("obj.hello", "proto");
    try testing.expect(c.v8__Value__IsObject(c.v8__Object__GetPrototype(obj).?));
}

test "同一個 isolate 的兩個 context 可以直接共用物件" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    const shared = env.run("({ from: 'ctx1', fn() { return this.from } })").?;
    const ctx2 = c.v8__Context__New(env.iso, null, null).?;
    var out: c.MaybeBool = undefined;
    c.v8__Object__Set(c.v8__Context__Global(ctx2).?, ctx2, env.str("shared"), shared, &out);
    try testing.expect(out.has_value);
    c.v8__Context__Enter(ctx2);
    defer c.v8__Context__Exit(ctx2);
    var origin: c.ScriptOrigin = undefined;
    c.v8__ScriptOrigin__CONSTRUCT(&origin, env.str("ctx2.js"));
    const script = c.v8__Script__Compile(ctx2, env.str("shared.fn() + ':' + (shared instanceof Object)"), &origin).?;
    const v = c.v8__Script__Run(script, ctx2).?;
    const s = c.v8__Value__ToString(v, ctx2).?;
    var buf: [64]u8 = undefined;
    const n = c.v8__String__WriteUtf8(s, env.iso, &buf, buf.len, c.NO_OPTIONS);
    // 不同 context 的 Object 建構子不同（跟 V8、瀏覽器的 iframe 一樣）
    try testing.expectEqualStrings("ctx1:false", buf[0..n]);
}

test "--expose-gc 在 global 放 gc()" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    try env.expectEval("typeof gc", "function");
    try env.expectEval("gc(); 'collected'", "collected");
}

test "深遞迴丟 InternalError 而不是當掉" {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    try env.expectEval("function r() { return r() } try { r() } catch (e) { e.constructor.name + ':' + e.message }", "InternalError:too much recursion");
}

fn isolateThread(result: *[64]u8, len: *usize) void {
    var env: Env = undefined;
    env.init();
    defer env.deinit();
    const s = env.eval("[1,2,3].reduce((a, b) => a + b) + ' from worker'") catch return;
    defer testing.allocator.free(s);
    @memcpy(result[0..s.len], s);
    len.* = s.len;
}

test "別的執行緒可以有自己的 isolate" {
    initEngine();
    var result: [64]u8 = undefined;
    var len: usize = 0;
    const t = try std.Thread.spawn(.{}, isolateThread, .{ &result, &len });
    t.join();
    try testing.expectEqualStrings("6 from worker", result[0..len]);
}
