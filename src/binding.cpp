// binding.cpp - 用 SpiderMonkey（Firefox 的 JS 引擎）實作 binding.h 的 V8 相容 C 介面。
//
// 設計：
// - Isolate：一個 JSContext（SpiderMonkey 的 context 綁定建立它的執行緒），加上本實作的狀態
//   （handle 區、Global 串列、範本、微任務佇列、TryCatch 堆疊）。目前執行緒的 Isolate 放在
//   thread_local（V8 很多函式不帶 isolate 參數，例如 String::Length）。
// - Local handle：指向 handle 區槽位的 JS::Value*。handle 區由一塊塊固定大小的陣列組成（位址不會變），
//   掛在 PersistentRooted 上追蹤（minor、major GC 都會），GC 搬動物件時槽位裡的值會一起更新。HandleScope 記下位置，
//   結束時退回去。原生 callback 進出時自動開關一層（跟 V8 一樣）。
// - Context：槽位裡放 global 物件。同一個 Isolate 的所有 context 放在同一個 compartment，
//   物件可以直接互相引用（不需要 cross-compartment wrapper），行為跟 V8 的多個 context 一樣。
// - Global：串列節點，強引用由額外的 root tracer 追蹤；弱引用在 GC 後用 JS_UpdateWeakPointerAfterGC
//   判斷是否被回收，GC 結束（JSGC_END）時呼叫 finalizer。
// - FunctionTemplate／ObjectTemplate：C++ 物件（不是槽位），GetFunction 的結果依 context 快取在
//   global 物件的保留槽位裡。原生函式用 js::NewFunctionWithReserved 建立，保留槽位放範本指標。
// - 例外：SpiderMonkey 的例外掛在 JSContext 上（pending exception）。TryCatch 只是記號，
//   HasCaught 看有沒有 pending exception（或執行被中止）；最外層沒有 TryCatch 時呼叫失敗會直接清掉，
//   原生 callback 裡沒接住的例外則回傳 false 交給呼叫它的 JS。
// - 微任務：自己的 JS::JobQueue，MicrotaskQueue 物件都對應到 Isolate 的這一個佇列。
//
// 跟 V8 不同、目前沒有做的：Inspector（DevTools）、Signature、範本 data 參數、global template 的
// internal field、ObjectTemplate 的原生資料屬性在 JS 看來是存取器（getter／setter）而不是資料屬性。

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>

#include "jsapi.h"
#include "jsfriendapi.h"
#include "js/Array.h"
#include "js/ArrayBuffer.h"
#include "js/ArrayBufferMaybeShared.h"
#include "js/BuildId.h"
#include "js/CallAndConstruct.h"
#include "js/CallArgs.h"
#include "js/CharacterEncoding.h"
#include "js/ColumnNumber.h"
#include "js/CompilationAndEvaluation.h"
#include "js/CompileOptions.h"
#include "js/Conversions.h"
#include "js/ErrorReport.h"
#include "js/Exception.h"
#include "js/experimental/JSStencil.h"
#include "js/experimental/TypedData.h"
#include "js/friend/DumpFunctions.h"
#include "js/friend/ErrorMessages.h"
#include "js/friend/MicroTask.h"
#include "js/ScriptPrivate.h"
#include "js/GCAPI.h"
#include "js/GCVector.h"
#include "js/GlobalObject.h"
#include "js/Initialization.h"
#include "js/JSON.h"
#include "js/MemoryFunctions.h"
#include "js/Modules.h"
#include "js/Object.h"
#include "js/Date.h"
#include "js/Principals.h"
#include "js/Promise.h"
#include "js/Proxy.h"
#include "js/WeakMap.h"
#include "js/ContextOptions.h"
#include "js/PropertyAndElement.h"
#include "js/PropertyDescriptor.h"
#include "js/Realm.h"
#include "js/RegExp.h"
#include "js/RealmOptions.h"
#include "js/SavedFrameAPI.h"
#include "js/SourceText.h"
#include "js/StableStringChars.h"
#include "js/Stack.h"
#include "js/String.h"
#include "js/Symbol.h"
#include "js/TracingAPI.h"
#include "js/Transcoding.h"
#include "js/Value.h"
#include "js/Warnings.h"
#include "mozilla/Span.h"
#include "mozilla/Utf8.h"

#include "binding.h"

#ifndef SM_VERSION_STRING
#define SM_VERSION_STRING "unknown"
#endif

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#else
#include <pthread.h>
#endif

// SpiderMonkey 的修補（build-tools/build_spidermonkey.py 的 SOURCE_PATCHES）
namespace js {
extern JS_PUBLIC_DATA bool (*gHiddenScriptFilter)(const char* filename, size_t length);
bool SetFakeCPUCount(size_t count);  // vm/HelperThreads.h：背景執行緒數
}

namespace {

// ================================================================ 全域設定（flags）

struct EngineFlags {
    bool expose_gc = false;
    size_t stack_size_kb = 0;      // --stack-size（KB）；0 表示依執行緒堆疊大小
    size_t max_heap_mb = 0;        // --max-old-space-size（MB）
    bool jitless = false;          // --jitless：只用直譯器
    bool no_opt = false;           // --no-opt：關掉 Ion
    bool no_baseline = false;      // --no-sparkplug / --sm-no-baseline
    bool no_sab_constructor = false;  // --sm-no-sab-constructor：全域沒有 SharedArrayBuffer（沒有跨來源隔離的頁面）
    size_t max_nursery_mb = 0;     // --max-semi-space-size（MB）：新生代上限（預設跟 Firefox 一樣是 64MB）
    bool sync_async_stack = false; // --sm-async-stack-debuggee-only：只有除錯時才記錄 Promise 的建立位置（Firefox 的預設）
};
EngineFlags g_flags;
std::mutex g_init_mutex;
bool g_js_initialized = false;
size_t g_worker_threads = 0;

// code cache（stencil XDR）的 build id：不同版本的 SpiderMonkey 編出來的快取會被拒絕
bool BuildIdOp(JS::BuildIdCharVector* build_id) {
    const char id[] = "zig-spidermonkey " SM_VERSION_STRING;
    return build_id->append(id, sizeof(id) - 1);
}

// 行程結束時（exit() 而沒有呼叫 V8::Dispose）先收掉 SpiderMonkey 的背景執行緒：不然 SpiderMonkey 的
// 靜態 mutex 在解構時還被背景執行緒用著，會直接 MOZ_CRASH。atexit 在 JS_Init 之後才登記，
// 所以比那些靜態物件的解構先執行。
void ShutdownAtExit() {
    std::lock_guard<std::mutex> lock(g_init_mutex);
    if (g_js_initialized) {
        JS_ShutDown();
        g_js_initialized = false;
    }
}

bool ParseSizeFlag(const char* tok, size_t len, const char* name, size_t* out) {
    size_t n = strlen(name);
    if (len <= n + 1 || strncmp(tok, name, n) != 0 || tok[n] != '=') return false;
    *out = static_cast<size_t>(strtoull(tok + n + 1, nullptr, 10));  // tok 以 0 結尾（ApplyFlag 複製過）
    return true;
}

bool FlagIs(const char* tok, size_t len, const char* a) {
    size_t n = strlen(a);
    if (len != n) return false;
    for (size_t i = 0; i < n; i++) {
        char x = tok[i] == '_' ? '-' : tok[i];
        char y = a[i] == '_' ? '-' : a[i];
        if (x != y) return false;
    }
    return true;
}

void ApplyFlag(const char* tok, size_t len) {
    // 數值參數要用以 0 結尾的字串
    char buf[128];
    if (len >= sizeof(buf)) return;
    memcpy(buf, tok, len);
    buf[len] = 0;
    for (size_t i = 0; i < len && buf[i] != '='; i++) {
        if (buf[i] == '_') buf[i] = '-';
    }
    size_t v = 0;
    if (FlagIs(buf, len, "--expose-gc")) g_flags.expose_gc = true;
    else if (FlagIs(buf, len, "--no-expose-gc")) g_flags.expose_gc = false;
    else if (FlagIs(buf, len, "--jitless")) g_flags.jitless = true;
    else if (FlagIs(buf, len, "--no-jitless")) g_flags.jitless = false;
    else if (FlagIs(buf, len, "--no-opt")) g_flags.no_opt = true;
    else if (FlagIs(buf, len, "--opt")) g_flags.no_opt = false;
    else if (FlagIs(buf, len, "--no-sparkplug") || FlagIs(buf, len, "--sm-no-baseline")) g_flags.no_baseline = true;
    else if (FlagIs(buf, len, "--sm-no-sab-constructor")) g_flags.no_sab_constructor = true;
    else if (FlagIs(buf, len, "--sm-async-stack-debuggee-only")) g_flags.sync_async_stack = true;
    else if (ParseSizeFlag(buf, len, "--max-semi-space-size", &v)) g_flags.max_nursery_mb = v;
    else if (ParseSizeFlag(buf, len, "--stack-size", &v)) g_flags.stack_size_kb = v;
    else if (ParseSizeFlag(buf, len, "--max-old-space-size", &v)) g_flags.max_heap_mb = v;
    // 其他 V8 專用的 flag（--single-threaded、--no-maglev…）在 SpiderMonkey 沒有對應，略過
}

// ================================================================ Isolate 與 handle 區

constexpr size_t kBlockSize = 1024;
constexpr uint32_t kTemplateMagicFunction = 0x534d4654;  // 'SMFT'
constexpr uint32_t kTemplateMagicObject = 0x534d4f54;    // 'SMOT'

thread_local Isolate* tl_iso = nullptr;

struct HandleArena {
    JS::Value** blocks = nullptr;
    size_t nblocks = 0;    // 已配置的區塊數
    size_t cap = 0;        // blocks 陣列容量
    size_t block = 0;      // 目前區塊
    size_t pos = 0;        // 目前區塊下一個空位

    ~HandleArena() {
        for (size_t i = 0; i < nblocks; i++) free(blocks[i]);
        free(blocks);
    }

    JS::Value* Alloc(const JS::Value& v) {
        if (nblocks == 0 || pos == kBlockSize) {
            if (nblocks != 0) {
                block++;
                pos = 0;
            }
            if (block == nblocks) {
                if (nblocks == cap) {
                    size_t ncap = cap ? cap * 2 : 16;
                    auto* nb = static_cast<JS::Value**>(realloc(blocks, ncap * sizeof(JS::Value*)));
                    if (!nb) abort();
                    blocks = nb;
                    cap = ncap;
                }
                auto* b = static_cast<JS::Value*>(malloc(kBlockSize * sizeof(JS::Value)));
                if (!b) abort();
                for (size_t i = 0; i < kBlockSize; i++) new (&b[i]) JS::Value();
                blocks[nblocks++] = b;
            }
        }
        JS::Value* slot = &blocks[block][pos++];
        *slot = v;
        return slot;
    }

    void Trace(JSTracer* trc) {
        if (nblocks == 0) return;
        for (size_t b = 0; b <= block && b < nblocks; b++) {
            size_t n = (b == block) ? pos : kBlockSize;
            for (size_t i = 0; i < n; i++) JS::TraceRoot(trc, &blocks[b][i], "sm-handle");
        }
    }

    size_t Count() const { return nblocks == 0 ? 0 : block * kBlockSize + pos; }
};

// handle 區要在每一種 GC 都追蹤：JS_AddExtraGCRootsTracer 的回調在 minor GC（新生代搬家）時不會被呼叫
// （那裡只適合 JS::Heap 這種有 store buffer 屏障的欄位），槽位是裸的 JS::Value，所以掛在 PersistentRooted 上。
struct ArenaRoot {
    HandleArena* arena = nullptr;
    void trace(JSTracer* trc) {
        if (arena) arena->Trace(trc);
    }
};

struct FunctionTemplateImpl;
struct ObjectTemplateImpl;
struct GlobalNode;
struct ModuleInfo;
class JobQueueImpl;

struct TryCatchImpl {
    Isolate* iso;
    TryCatchImpl* prev;
    usize flags;      // bit0：執行被中止（沒有例外值）
    usize depth;      // 建立時的 callback 深度
    usize exception;  // 接到的例外（GlobalNode*），0 表示沒有
    usize reserved;
};
static_assert(sizeof(TryCatchImpl) <= sizeof(TryCatch), "TryCatch 太小");

struct HandleScopeImpl {
    Isolate* iso;
    usize block;
    usize pos;
    usize unused;
};
static_assert(sizeof(HandleScopeImpl) <= sizeof(HandleScope), "HandleScope 太小");

struct DispatchItem {
    JS::Dispatchable* task;
    int64_t due_ms;  // 0 表示立刻
};

struct DispatchQueue {
    std::mutex mu;
    js::Vector<DispatchItem, 0, js::SystemAllocPolicy> items;
};

}  // namespace

// binding.h 宣告的 Isolate 在這裡補完（要在全域命名空間）
struct Isolate {
    JSContext* cx = nullptr;
    HandleArena arena;
    mozilla::Maybe<JS::PersistentRooted<ArenaRoot>> arena_root;
    GlobalNode* globals = nullptr;           // Global 串列
    js::Vector<FunctionTemplateImpl*, 0, js::SystemAllocPolicy> ftemplates;
    js::Vector<ObjectTemplateImpl*, 0, js::SystemAllocPolicy> otemplates;
    js::Vector<ModuleInfo*, 0, js::SystemAllocPolicy> modules;
    js::Vector<JS::Realm*, 0, js::SystemAllocPolicy> realm_stack;
    js::Vector<GlobalNode*, 0, js::SystemAllocPolicy> dead_weak;  // GC 中發現被回收、等 JSGC_END 通知的弱引用
    JS::Heap<JSObject*> first_global;       // 同一個 compartment 的錨點，也是沒有 realm 時的預設 global
    JobQueueImpl* jobs = nullptr;
    TryCatchImpl* try_top = nullptr;
    size_t callback_depth = 0;   // 正在執行的原生 callback 層數
    size_t js_depth = 0;         // 從嵌入端進入 JS 的層數
    std::atomic<bool> terminate{false};
    uint32_t next_cache_id = 0;   // 每個 context 的函式快取索引
    int32_t next_module_id = 1;
    bool in_gc_callbacks = false;
    HostImportModuleDynamicallyCallback dynamic_import_cb = nullptr;
    HostInitializeImportMetaObjectCallback import_meta_cb = nullptr;
    JS::Heap<JSObject*> job_data;                  // 目前的工作資料（sm__Isolate__SetJobData）
    sm__JobCallback job_cb = nullptr;
    sm__PromiseRejectCallback reject_cb = nullptr;
    JS::Heap<JSObject*> eval_sources;              // WeakMap：物件 → 要執行的原始碼
    js::Vector<JS::Heap<JSObject*>, 0, js::SystemAllocPolicy> cleanup_jobs;  // FinalizationRegistry 等著執行的清理函式
    ResolveModuleCallback resolve_cb = nullptr;    // InstantiateModule 期間有效
    bool recording = false;                        // GetModuleRequests 的記錄模式
    JS::Heap<JSObject*> recorded_requests;
    bool load_failed = false;
    JS::Heap<JS::Value> load_error;
    const Context* resolve_ctx = nullptr;
    DispatchQueue dispatch;
    Isolate* prev_entered = nullptr;
    int enter_count = 0;
    JS::Value undefined_v = JS::UndefinedValue();
    JS::Value null_v = JS::NullValue();
};

namespace {

inline JS::Value* Slot(const void* p) { return reinterpret_cast<JS::Value*>(const_cast<void*>(p)); }
inline JS::HandleValue H(const void* p) { return JS::HandleValue::fromMarkedLocation(Slot(p)); }

template <typename T = Data>
inline const T* Local(Isolate* iso, const JS::Value& v) {
    return reinterpret_cast<const T*>(iso->arena.Alloc(v));
}

template <typename T = Data>
inline const T* LocalObj(Isolate* iso, JSObject* obj) {
    return obj ? Local<T>(iso, JS::ObjectValue(*obj)) : nullptr;
}

template <typename T = Data>
inline const T* LocalStr(Isolate* iso, JSString* s) {
    return s ? Local<T>(iso, JS::StringValue(s)) : nullptr;
}

inline Isolate* Cur() { return tl_iso; }

inline JSObject* ObjOf(const void* p) {
    JS::Value* v = Slot(p);
    return v->isObject() ? &v->toObject() : nullptr;
}

inline JSObject* GlobalOf(const Context* ctx) { return ObjOf(ctx); }

void SetMaybe(MaybeBool* out, bool ok, bool value) {
    if (!out) return;
    out->has_value = ok;
    out->value = ok && value;
}

// 沒有進入任何 realm 時，借用第一個 global 的 realm（建立字串、物件需要 zone）。
struct AutoRealmIfNeeded {
    mozilla::Maybe<JSAutoRealm> ar;
    explicit AutoRealmIfNeeded(Isolate* iso) {
        if (!JS::GetCurrentRealmOrNull(iso->cx) && iso->first_global) {
            ar.emplace(iso->cx, iso->first_global.get());
        }
    }
};

void OnFailure(Isolate* iso);

// 呼叫進 JS 的 API 共用：進入 context 的 realm、記錄深度、失敗時依 V8 規則處理例外。
struct JsCall {
    Isolate* iso;
    JSContext* cx;
    JSAutoRealm ar;
    bool blocked;

    JsCall(Isolate* i, JSObject* global) : iso(i), cx(i->cx), ar(i->cx, global) {
        // V8：已經有例外在等著往外傳時，不再進入 JS
        blocked = JS_IsExceptionPending(cx);
        if (!blocked) iso->js_depth++;
    }

    ~JsCall() {
        if (blocked) return;
        iso->js_depth--;
        if (iso->js_depth == 0 && iso->callback_depth == 0) iso->terminate.store(false);
    }

    // 呼叫失敗後呼叫：沒有例外值（被中止）時記在 TryCatch 上；最外層又沒有 TryCatch 時清掉例外。
    void Failed() { OnFailure(iso); }
};

// ================================================================ 微任務佇列
//
// SpiderMonkey 162 的微任務佇列由引擎自己持有（js/public/friend/MicroTask.h），JobQueue 只提供
// host-defined data 與排空的時機。原生排進來的函式用 MicroTask::FromEmbedderValue 放進同一個佇列。

void RunJobCallback(Isolate* iso, JSObject* data);

class JobQueueImpl final : public JS::JobQueue {
  public:
    bool getHostDefinedData(JSContext* cx, JS::MutableHandle<JSObject*> incumbentGlobal,
                            JS::MutableHandle<JSObject*> optionalHostDefinedData) const override {
        Isolate* iso = tl_iso;
        // 沒有工作資料時回傳 null：引擎可以走不配置物件的快速路徑
        if (iso && iso->job_data) {
            incumbentGlobal.set(JS::CurrentGlobalOrNull(cx));
            optionalHostDefinedData.set(incumbentGlobal ? iso->job_data.get() : nullptr);
        } else {
            incumbentGlobal.set(nullptr);
            optionalHostDefinedData.set(nullptr);
        }
        return true;
    }

    bool getHostDefinedGlobal(JSContext*, JS::MutableHandle<JSObject*> data) const override {
        data.set(nullptr);
        return true;
    }

    void runJobs(JSContext* cx) override { Drain(cx); }

    bool isDrainingStopped() const override { return stopped_; }

    // 執行佇列直到清空；JS 丟出的例外跟 V8 一樣丟掉後繼續，執行被中止時停下（剩下的留在佇列）。
    void Drain(JSContext* cx) {
        if (draining_) return;
        draining_ = true;
        stopped_ = false;
        Isolate* iso = tl_iso;
        JS::Rooted<mozilla::Maybe<JS::MicroTask>> job(cx);
        JS::RootedValue rval(cx);
        while (JS::HasAnyMicroTasks(cx)) {
            job = JS::DequeueNextMicroTask(cx);
            if (job.get().isNothing()) break;
            bool ok = true;
            if (iso) iso->js_depth++;
            if (job.get()->isJS()) {
                JSObject* global = job.get()->asJS().executionGlobal();
                if (global) {
                    JSAutoRealm ar(cx, global);
                    if (iso && iso->job_cb) {
                        JS::RootedObject incumbent(cx), data(cx);
                        if (!job.get()->asJS().maybeGetHostDefinedData(&incumbent, &data)) data = nullptr;
                        RunJobCallback(iso, data);
                    }
                    ok = JS::RunJSMicroTask(cx, job);
                }
            } else {
                JS::RootedValue fn(cx, job.get()->embedderValue());
                if (fn.isObject()) {
                    JSAutoRealm ar(cx, &fn.toObject());
                    ok = JS::Call(cx, JS::UndefinedHandleValue, fn, JS::HandleValueArray::empty(), &rval);
                }
            }
            if (iso) iso->js_depth--;
            if (!ok) {
                if (JS_IsExceptionPending(cx)) {
                    JS_ClearPendingException(cx);
                } else {
                    stopped_ = true;
                    break;
                }
            }
        }
        // 規格的 ClearKeptObjects：WeakRef 讀過的物件只保留到這次微任務檢查點結束
        JS::ClearKeptObjects(cx);
        if (iso && iso->js_depth == 0 && iso->callback_depth == 0) iso->terminate.store(false);
        draining_ = false;
    }

  private:
    class SavedQueue final : public JS::JobQueue::SavedJobQueue {
      public:
        SavedQueue(JSContext* cx, js::UniquePtr<JS::SavedMicroTaskQueue> q) : cx_(cx), q_(std::move(q)) {}
        ~SavedQueue() override { JS::RestoreMicroTaskQueue(cx_, std::move(q_)); }

      private:
        JSContext* cx_;
        js::UniquePtr<JS::SavedMicroTaskQueue> q_;
    };

    js::UniquePtr<SavedJobQueue> saveJobQueue(JSContext* cx) override {
        js::UniquePtr<JS::SavedMicroTaskQueue> q = JS::SaveMicroTaskQueue(cx);
        if (!q) return nullptr;
        auto saved = js::MakeUnique<SavedQueue>(cx, std::move(q));
        if (!saved) {
            JS_ReportOutOfMemory(cx);
            return nullptr;
        }
        return saved;
    }

    bool draining_ = false;
    bool stopped_ = false;
};

// ================================================================ Global（跨 scope 的引用）

struct GlobalNode {
    GlobalNode* prev = nullptr;
    GlobalNode* next = nullptr;
    Isolate* iso = nullptr;
    JS::Heap<JS::Value> value;
    JS::Heap<JSObject*> weak_obj;
    void* tmpl = nullptr;      // 指向範本時（不是 GC 物件）
    bool weak = false;
    bool pending = false;      // 在 dead_weak 裡等通知
    bool reset_while_pending = false;
    WeakCallback cb = nullptr;
    void* param = nullptr;
};

struct WeakInfo {
    void* param;
};

void LinkNode(Isolate* iso, GlobalNode* n) {
    n->iso = iso;
    n->next = iso->globals;
    if (iso->globals) iso->globals->prev = n;
    iso->globals = n;
}

void UnlinkNode(GlobalNode* n) {
    Isolate* iso = n->iso;
    if (n->prev) n->prev->next = n->next;
    else iso->globals = n->next;
    if (n->next) n->next->prev = n->prev;
    n->prev = n->next = nullptr;
}

// ================================================================ 例外的處理（V8 的 TryCatch 語意）
//
// API 呼叫失敗時：
// - 例外值在 isolate 上，而且最內層的 TryCatch 是這一層（callback 深度相同）建立的：把例外收進
//   TryCatch，清掉 isolate 上的例外（之後還能繼續呼叫 JS，跟 V8 一樣）。
// - TryCatch 屬於外層（中間隔著 JS）：留著，原生 callback 回傳 false 後例外往上穿過 JS，回到外層時再接。
// - 最外層、沒有任何 TryCatch：丟掉。
// - 沒有例外值（執行被中止）：標記在 TryCatch 上，HasCaught 為真、Exception 為 null。

void CaptureException(Isolate* iso) {
    JSContext* cx = iso->cx;
    TryCatchImpl* t = iso->try_top;
    if (!t || t->depth != iso->callback_depth || !JS_IsExceptionPending(cx)) return;
    AutoRealmIfNeeded ar(iso);
    JS::RootedValue exc(cx);
    bool ok = JS_GetPendingException(cx, &exc);
    JS_ClearPendingException(cx);
    if (!ok) return;
    auto* node = reinterpret_cast<GlobalNode*>(t->exception);
    if (!node) {
        node = js_new<GlobalNode>();
        LinkNode(iso, node);
        t->exception = reinterpret_cast<usize>(node);
    }
    node->value = exc;
}

void OnFailure(Isolate* iso) {
    JSContext* cx = iso->cx;
    if (!JS_IsExceptionPending(cx)) {
        if (iso->try_top) iso->try_top->flags |= 1;
        return;
    }
    if (iso->try_top && iso->try_top->depth == iso->callback_depth) {
        CaptureException(iso);
    } else if (iso->callback_depth == 0) {
        JS_ClearPendingException(cx);
    }
}

// ================================================================ 範本

enum class PropKind { kValue, kFunction, kAccessor, kNativeData };

struct TemplateProp {
    PropKind kind;
    JS::Heap<JS::Value> key;
    JS::Heap<JS::Value> value;
    FunctionTemplateImpl* ft = nullptr;
    FunctionTemplateImpl* getter = nullptr;
    FunctionTemplateImpl* setter = nullptr;
    AccessorNameGetterCallback native_getter = nullptr;
    AccessorNameSetterCallback native_setter = nullptr;
    uint32_t cache_id = 0;  // kNativeData：getter 用 cache_id，setter 用 cache_id + 1
    unsigned attrs = 0;
};

struct ObjectTemplateImpl {
    uint32_t magic = kTemplateMagicObject;
    Isolate* iso = nullptr;
    int internal_fields = 0;
    js::Vector<TemplateProp*, 0, js::SystemAllocPolicy> props;
    JSClass* clasp = nullptr;      // internal_fields > 0 時用的類別（第一次建立實例時產生）
    char* class_name = nullptr;
};

struct FunctionTemplateImpl {
    uint32_t magic = kTemplateMagicFunction;
    Isolate* iso = nullptr;
    FunctionCallback callback = nullptr;
    int length = 0;
    bool constructor = false;
    JS::Heap<JS::Value> class_name;  // string 或 undefined
    ObjectTemplateImpl* instance = nullptr;
    ObjectTemplateImpl* proto = nullptr;
    ObjectTemplateImpl* statics = nullptr;  // 直接設在函式上的屬性（Template::Set 用在 FunctionTemplate 時）
    uint32_t cache_id = 0;
};

// handle 是 JS::Value 槽位、範本是 C++ 物件；先比對開頭的魔數（快），符合時再查清單確認。
bool IsFunctionTemplate(const void* p) {
    Isolate* iso = Cur();
    if (!iso || !p || *static_cast<const uint32_t*>(p) != kTemplateMagicFunction) return false;
    for (auto* t : iso->ftemplates)
        if (t == p) return true;
    return false;
}

bool IsObjectTemplate(const void* p) {
    Isolate* iso = Cur();
    if (!iso || !p || *static_cast<const uint32_t*>(p) != kTemplateMagicObject) return false;
    for (auto* t : iso->otemplates)
        if (t == p) return true;
    return false;
}

ObjectTemplateImpl* NewObjectTemplate(Isolate* iso) {
    auto* t = js_new<ObjectTemplateImpl>();
    t->iso = iso;
    if (!iso->otemplates.append(t)) abort();
    return t;
}

void TraceTemplates(Isolate* iso, JSTracer* trc) {
    for (auto* ot : iso->otemplates) {
        for (auto* p : ot->props) {
            JS::TraceEdge(trc, &p->key, "sm-template-key");
            JS::TraceEdge(trc, &p->value, "sm-template-value");
        }
    }
    for (auto* ft : iso->ftemplates) JS::TraceEdge(trc, &ft->class_name, "sm-template-class-name");
}

// ================================================================ callback 資訊

struct FunctionCallbackInfoImpl {
    Isolate* iso;
    JS::CallArgs* args;
    JS::Value* this_slot;
    JS::Value* rv;
    bool construct;
};

struct PropertyCallbackInfoImpl {
    Isolate* iso;
    JS::Value* this_slot;
    JS::Value* rv;
};

// 原生 callback 進出：自動的 HandleScope 與 callback 深度
struct CallbackScope {
    Isolate* iso;
    size_t block, pos;
    explicit CallbackScope(Isolate* i) : iso(i), block(i->arena.block), pos(i->arena.pos) { iso->callback_depth++; }
    ~CallbackScope() {
        iso->callback_depth--;
        iso->arena.block = block;
        iso->arena.pos = pos;
    }
};

// ================================================================ 每個 context 的函式快取

// global 物件的 0～JSCLASS_GLOBAL_APPLICATION_SLOTS-1 號槽位保留給嵌入端；0 號放函式快取
constexpr uint32_t kGlobalCacheSlot = 0;

const JSClass kGlobalClass = {
    "global",
    JSCLASS_GLOBAL_FLAGS,
    &JS::DefaultGlobalClassOps,
};

JSObject* CacheArray(JSContext* cx, JS::HandleObject global) {
    JS::Value v = JS::GetReservedSlot(global, kGlobalCacheSlot);
    if (v.isObject()) return &v.toObject();
    JSObject* arr = JS::NewArrayObject(cx, 0);
    if (!arr) return nullptr;
    JS::SetReservedSlot(global, kGlobalCacheSlot, JS::ObjectValue(*arr));
    return arr;
}

JSObject* CacheGet(JSContext* cx, JS::HandleObject global, uint32_t id) {
    JS::RootedObject arr(cx, CacheArray(cx, global));
    if (!arr) return nullptr;
    JS::RootedValue v(cx);
    if (!JS_GetElement(cx, arr, id, &v) || !v.isObject()) return nullptr;
    return &v.toObject();
}

bool CachePut(JSContext* cx, JS::HandleObject global, uint32_t id, JS::HandleObject obj) {
    JS::RootedObject arr(cx, CacheArray(cx, global));
    if (!arr) return false;
    return JS_SetElement(cx, arr, id, obj);
}

// ================================================================ 物件建立（範本 → 物件）

bool FunctionTrampoline(JSContext* cx, unsigned argc, JS::Value* vp);
JSObject* GetTemplateFunction(JSContext* cx, FunctionTemplateImpl* ft);
bool ApplyTemplate(JSContext* cx, ObjectTemplateImpl* ot, JS::HandleObject obj);

unsigned JsAttrs(unsigned v8attrs, bool accessor = false) {
    unsigned f = 0;
    if (!(v8attrs & DontEnum)) f |= JSPROP_ENUMERATE;
    if (v8attrs & DontDelete) f |= JSPROP_PERMANENT;
    if (!accessor && (v8attrs & ReadOnly)) f |= JSPROP_READONLY;
    return f;
}

const JSClass* InstanceClass(ObjectTemplateImpl* ot) {
    if (ot->internal_fields <= 0) return nullptr;
    if (!ot->clasp) {
        auto* c = static_cast<JSClass*>(calloc(1, sizeof(JSClass)));
        if (!c) abort();
        c->name = ot->class_name ? ot->class_name : "Object";
        int n = ot->internal_fields > 200 ? 200 : ot->internal_fields;
        c->flags = JSCLASS_HAS_RESERVED_SLOTS(n);
        ot->clasp = c;
    }
    return ot->clasp;
}

bool NativeGetterTrampoline(JSContext* cx, unsigned argc, JS::Value* vp) {
    JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
    auto* prop = static_cast<TemplateProp*>(js::GetFunctionNativeReserved(&args.callee(), 0).toPrivate());
    Isolate* iso = Cur();
    CallbackScope scope(iso);
    JS::Value* this_slot = iso->arena.Alloc(args.thisv());
    JS::Value* key_slot = iso->arena.Alloc(prop->key.get());
    args.rval().setUndefined();
    PropertyCallbackInfoImpl info{iso, this_slot, args.rval().address()};
    prop->native_getter(reinterpret_cast<const Name*>(key_slot), reinterpret_cast<const PropertyCallbackInfo*>(&info));
    return !JS_IsExceptionPending(cx) && !iso->terminate.load();
}

bool NativeSetterTrampoline(JSContext* cx, unsigned argc, JS::Value* vp) {
    JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
    auto* prop = static_cast<TemplateProp*>(js::GetFunctionNativeReserved(&args.callee(), 0).toPrivate());
    Isolate* iso = Cur();
    CallbackScope scope(iso);
    JS::Value* this_slot = iso->arena.Alloc(args.thisv());
    JS::Value* key_slot = iso->arena.Alloc(prop->key.get());
    JS::Value* val_slot = iso->arena.Alloc(args.get(0));
    JS::Value ignored = JS::UndefinedValue();
    PropertyCallbackInfoImpl info{iso, this_slot, &ignored};
    if (prop->native_setter) {
        prop->native_setter(reinterpret_cast<const Name*>(key_slot), reinterpret_cast<const Value*>(val_slot),
                            reinterpret_cast<const PropertyCallbackInfo*>(&info));
    }
    args.rval().setUndefined();
    return !JS_IsExceptionPending(cx) && !iso->terminate.load();
}

JSObject* NativeAccessorFunction(JSContext* cx, TemplateProp* prop, bool setter) {
    JS::RootedObject global(cx, JS::CurrentGlobalOrNull(cx));
    uint32_t id = prop->cache_id + (setter ? 1 : 0);
    if (JSObject* cached = CacheGet(cx, global, id)) return cached;
    JSFunction* fn = js::NewFunctionWithReserved(cx, setter ? NativeSetterTrampoline : NativeGetterTrampoline,
                                                 setter ? 1 : 0, 0, "");
    if (!fn) return nullptr;
    JS::RootedObject obj(cx, JS_GetFunctionObject(fn));
    js::SetFunctionNativeReserved(obj, 0, JS::PrivateValue(prop));
    if (!CachePut(cx, global, id, obj)) return nullptr;
    return obj;
}

bool ApplyTemplate(JSContext* cx, ObjectTemplateImpl* ot, JS::HandleObject obj) {
    if (!ot) return true;
    JS::RootedId id(cx);
    JS::RootedValue key(cx);
    JS::RootedValue val(cx);
    JS::RootedObject getter(cx);
    JS::RootedObject setter(cx);
    for (TemplateProp* p : ot->props) {
        key = p->key.get();
        if (!JS_ValueToId(cx, key, &id)) return false;
        switch (p->kind) {
            case PropKind::kValue:
                val = p->value.get();
                if (!JS_DefinePropertyById(cx, obj, id, val, JsAttrs(p->attrs))) return false;
                break;
            case PropKind::kFunction: {
                JSObject* fn = GetTemplateFunction(cx, p->ft);
                if (!fn) return false;
                val.setObject(*fn);
                if (!JS_DefinePropertyById(cx, obj, id, val, JsAttrs(p->attrs))) return false;
                break;
            }
            case PropKind::kAccessor:
                getter = p->getter ? GetTemplateFunction(cx, p->getter) : nullptr;
                setter = p->setter ? GetTemplateFunction(cx, p->setter) : nullptr;
                if ((p->getter && !getter) || (p->setter && !setter)) return false;
                if (!JS_DefinePropertyById(cx, obj, id, getter, setter, JsAttrs(p->attrs, true))) return false;
                break;
            case PropKind::kNativeData:
                getter = NativeAccessorFunction(cx, p, false);
                if (!getter) return false;
                setter = nullptr;
                if (p->native_setter) {
                    setter = NativeAccessorFunction(cx, p, true);
                    if (!setter) return false;
                }
                if (!JS_DefinePropertyById(cx, obj, id, getter, setter, JsAttrs(p->attrs, true))) return false;
                break;
        }
    }
    return true;
}

JSObject* GetTemplateFunction(JSContext* cx, FunctionTemplateImpl* ft) {
    JS::RootedObject global(cx, JS::CurrentGlobalOrNull(cx));
    if (!global) return nullptr;
    if (JSObject* cached = CacheGet(cx, global, ft->cache_id)) return cached;

    JS::RootedId name(cx);
    JS::RootedValue cname(cx, ft->class_name.get());
    if (cname.isString()) {
        if (!JS_ValueToId(cx, cname, &name)) return nullptr;
    } else {
        JS::RootedString empty(cx, JS_GetEmptyString(cx));
        if (!JS_StringToId(cx, empty, &name)) return nullptr;
    }
    JSFunction* fun = js::NewFunctionByIdWithReserved(cx, FunctionTrampoline, ft->length,
                                                      ft->constructor ? JSFUN_CONSTRUCTOR : 0, name);
    if (!fun) return nullptr;
    JS::RootedObject fn(cx, JS_GetFunctionObject(fun));
    js::SetFunctionNativeReserved(fn, 0, JS::PrivateValue(ft));
    // 先放進快取：prototype 上的方法可能引用同一個範本（例如 constructor 互相參照）
    if (!CachePut(cx, global, ft->cache_id, fn)) return nullptr;

    if (ft->constructor) {
        JS::RootedObject object_proto(cx, JS::GetRealmObjectPrototype(cx));
        JS::RootedObject proto(cx, JS_NewObjectWithGivenProto(cx, nullptr, object_proto));
        if (!proto) return nullptr;
        JS::RootedValue fnv(cx, JS::ObjectValue(*fn));
        if (!JS_DefineProperty(cx, proto, "constructor", fnv, 0)) return nullptr;
        if (!ApplyTemplate(cx, ft->proto, proto)) return nullptr;
        JS::RootedValue protov(cx, JS::ObjectValue(*proto));
        if (!JS_DefineProperty(cx, fn, "prototype", protov, JSPROP_PERMANENT)) return nullptr;
    }
    if (!ApplyTemplate(cx, ft->statics, fn)) return nullptr;
    return fn;
}

bool FunctionTrampoline(JSContext* cx, unsigned argc, JS::Value* vp) {
    JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
    JSObject* callee = &args.callee();
    auto* ft = static_cast<FunctionTemplateImpl*>(js::GetFunctionNativeReserved(callee, 0).toPrivate());
    Isolate* iso = ft->iso;
    CallbackScope scope(iso);

    JS::RootedObject this_obj(cx);
    bool construct = args.isConstructing();
    if (construct) {
        const JSClass* clasp = InstanceClass(ft->instance);
        this_obj = JS_NewObjectForConstructor(cx, clasp ? clasp : JS::GetClass(JS::GetRealmObjectPrototype(cx)), args);
        if (!this_obj) return false;
        if (!ApplyTemplate(cx, ft->instance, this_obj)) return false;
    } else {
        JS::HandleValue thisv = args.thisv();
        if (thisv.isObject()) {
            this_obj = &thisv.toObject();
        } else if (thisv.isNullOrUndefined()) {
            this_obj = JS::CurrentGlobalOrNull(cx);
        } else {
            this_obj = JS::ToObject(cx, thisv);
            if (!this_obj) return false;
        }
    }
    JS::Value* this_slot = iso->arena.Alloc(JS::ObjectValue(*this_obj));
    JS::RootedValue rv(cx, JS::UndefinedValue());
    FunctionCallbackInfoImpl info{iso, &args, this_slot, rv.address(), construct};
    ft->callback(reinterpret_cast<const FunctionCallbackInfo*>(&info));
    if (JS_IsExceptionPending(cx) || iso->terminate.load()) return false;
    if (construct && !rv.isObject()) {
        args.rval().setObject(*this_obj);
    } else {
        args.rval().set(rv);
    }
    return true;
}

bool GcNative(JSContext* cx, unsigned argc, JS::Value* vp) {
    JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
    // 徹底回收：shrinking GC 會連 inline cache 抓住的物件一起放掉（V8 的 gc() 也會）
    JS::PrepareForFullGC(cx);
    JS::NonIncrementalGC(cx, JS::GCOptions::Shrink, JS::GCReason::API);
    args.rval().setUndefined();
    return true;
}

// ================================================================ GC 相關 callback

void TraceIsolateRoots(JSTracer* trc, void* data) {
    auto* iso = static_cast<Isolate*>(data);
    for (GlobalNode* n = iso->globals; n; n = n->next) {
        if (!n->weak) JS::TraceEdge(trc, &n->value, "sm-global");
    }
    TraceTemplates(iso, trc);
    JS::TraceEdge(trc, &iso->first_global, "sm-first-global");
    JS::TraceEdge(trc, &iso->job_data, "sm-job-data");
    JS::TraceEdge(trc, &iso->eval_sources, "sm-eval-sources");
    for (auto& f : iso->cleanup_jobs) JS::TraceEdge(trc, &f, "sm-finalization-cleanup");
}

void WeakPointerZonesCallback(JSTracer* trc, void* data) {
    auto* iso = static_cast<Isolate*>(data);
    for (GlobalNode* n = iso->globals; n; n = n->next) {
        if (!n->weak || n->pending || !n->weak_obj) continue;
        if (!JS_UpdateWeakPointerAfterGC(trc, &n->weak_obj)) {
            n->pending = true;
            if (!iso->dead_weak.append(n)) abort();
        }
    }
}

void GcCallback(JSContext* cx, JSGCStatus status, JS::GCReason reason, void* data) {
    auto* iso = static_cast<Isolate*>(data);
    if (status != JSGC_END || iso->dead_weak.empty() || iso->in_gc_callbacks) return;
    iso->in_gc_callbacks = true;
    js::Vector<GlobalNode*, 0, js::SystemAllocPolicy> dead;
    std::swap(dead, iso->dead_weak);
    for (GlobalNode* n : dead) {
        n->value = JS::UndefinedValue();
        if (n->cb && !n->reset_while_pending) {
            WeakInfo info{n->param};
            n->cb(reinterpret_cast<const WeakCallbackInfo*>(&info));
        }
    }
    for (GlobalNode* n : dead) {
        n->pending = false;
        if (n->reset_while_pending) {
            UnlinkNode(n);
            js_delete(n);
        }
    }
    iso->in_gc_callbacks = false;
}

bool InterruptCallback(JSContext* cx) {
    Isolate* iso = Cur();
    return !(iso && iso->terminate.load());
}

// ================================================================ 模組
//
// V8 的流程是 GetModuleRequests → InstantiateModule(resolve callback) → Evaluate；SpiderMonkey 162 照
// 新版規格改成 HostLoadImportedModule（ModuleLoadHook）+ FinishLoadingImportedModule。對應方式：
// - InstantiateModule：設好 resolve callback 後呼叫 LoadRequestedModules，hook 裡同步呼叫 resolve
//   callback 並立刻 FinishLoadingImportedModule，載完再 ModuleLink。
// - GetModuleRequests：SpiderMonkey 沒有列出 import 的公開 API，用「記錄模式」呼叫 LoadRequestedModules：
//   hook 只記下 moduleRequest 物件、不完成載入（照規格，載入狀態留在未完成，之後真正連結時會重新載入）。
// - 動態 import()：hook 呼叫 V8 式的 HostImportModuleDynamically callback 拿到 Promise（值是 namespace），
//   Promise 完成後用 GetModuleForNamespace 找回模組，再 FinishLoadingImportedModule。

struct ModuleInfo {
    int32_t id;
    JS::Heap<JSObject*> module;
    JS::Heap<JS::Value> filename;
};

ModuleInfo* InfoOfModule(JSObject* module) {
    JS::Value priv = JS::GetModulePrivate(module);
    return priv.isUndefined() ? nullptr : static_cast<ModuleInfo*>(priv.toPrivate());
}

ModuleInfo* RegisterModule(Isolate* iso, JSObject* module, JSString* filename) {
    if (ModuleInfo* info = InfoOfModule(module)) return info;
    auto* info = js_new<ModuleInfo>();
    info->id = iso->next_module_id++;
    info->module = module;
    info->filename = filename ? JS::StringValue(filename) : JS::UndefinedValue();
    if (!iso->modules.append(info)) abort();
    JS::SetModulePrivate(module, JS::PrivateValue(info));
    return info;
}

void TraceModules(Isolate* iso, JSTracer* trc) {
    for (ModuleInfo* m : iso->modules) {
        JS::TraceEdge(trc, &m->module, "sm-module");
        JS::TraceEdge(trc, &m->filename, "sm-module-filename");
    }
    if (iso->recorded_requests) JS::TraceEdge(trc, &iso->recorded_requests, "sm-module-requests");
    JS::TraceEdge(trc, &iso->load_error, "sm-module-load-error");
}

// 動態 import 的 Promise 完成後：找回模組並完成載入。保留槽位：0 referrer、1 moduleRequest、2 payload。
bool DynamicImportFulfilled(JSContext* cx, unsigned argc, JS::Value* vp) {
    JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
    JSObject* self = &args.callee();
    JS::RootedValue referrer(cx, js::GetFunctionNativeReserved(self, 0));
    JS::RootedObject request(cx, &js::GetFunctionNativeReserved(self, 1).toObject());
    JS::RootedValue payload(cx, js::GetFunctionNativeReserved(self, 2));
    args.rval().setUndefined();
    JS::RootedObject module(cx);
    if (args.get(0).isObject()) {
        JS::RootedObject ns(cx, &args.get(0).toObject());
        module = JS::GetModuleForNamespace(cx, ns);
        if (!module && JS_IsExceptionPending(cx)) JS_ClearPendingException(cx);
    }
    if (!module) {
        JS_ReportErrorASCII(cx, "import(): the import hook did not resolve to a module namespace");
        return JS::FinishLoadingImportedModuleFailedWithPendingException(cx, payload);
    }
    return JS::FinishLoadingImportedModule(cx, referrer, request, payload, module, true);
}

bool DynamicImportRejected(JSContext* cx, unsigned argc, JS::Value* vp) {
    JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
    JS::RootedValue payload(cx, js::GetFunctionNativeReserved(&args.callee(), 2));
    args.rval().setUndefined();
    return JS::FinishLoadingImportedModuleFailed(cx, payload, args.get(0));
}

JSObject* NewImportReaction(JSContext* cx, JSNative native, JS::HandleValue referrer, JS::HandleObject request,
                            JS::HandleValue payload) {
    JSFunction* fun = js::NewFunctionWithReserved(cx, native, 1, 0, "");
    if (!fun) return nullptr;
    JSObject* obj = JS_GetFunctionObject(fun);
    js::SetFunctionNativeReserved(obj, 0, referrer);
    js::SetFunctionNativeReserved(obj, 1, JS::ObjectValue(*request));
    js::SetFunctionNativeReserved(obj, 2, payload);
    return obj;
}

bool ModuleLoadHook(JSContext* cx, JS::HandleValue referrer, JS::HandleObject moduleRequest, JS::HandleValue hostDefined,
                    JS::HandleValue payload, uint32_t, JS::ColumnNumberOneOrigin) {
    Isolate* iso = Cur();
    // 記錄模式：只記下 request
    if (iso->recording) {
        JS::RootedObject arr(cx, iso->recorded_requests);
        uint32_t len = 0;
        if (!JS::GetArrayLength(cx, arr, &len)) return false;
        JS::RootedValue v(cx, JS::ObjectValue(*moduleRequest));
        return JS_SetElement(cx, arr, len, v);
    }

    JS::RootedValue priv(cx, JS::GetReferrerPrivate(referrer));
    ModuleInfo* ref_info = (priv.isDouble() && !priv.isUndefined()) ? static_cast<ModuleInfo*>(priv.toPrivate()) : nullptr;
    JS::RootedString spec(cx, JS::GetModuleRequestSpecifier(cx, moduleRequest));
    if (!spec) return false;
    JS::RootedObject global(cx, JS::CurrentGlobalOrNull(cx));
    CallbackScope scope(iso);
    const Context* ctx = LocalObj<Context>(iso, global);
    const String* spec_h = LocalStr<String>(iso, spec);
    JS::RootedObject empty(cx, JS::NewArrayObject(cx, 0));
    if (!empty) return false;
    const FixedArray* attrs = LocalObj<FixedArray>(iso, empty);

    // 靜態 import：InstantiateModule 正在進行
    if (iso->resolve_cb) {
        const Module* ref_mod = ref_info ? LocalObj<Module>(iso, ref_info->module.get()) : nullptr;
        const Module* result = iso->resolve_cb(iso->resolve_ctx, spec_h, attrs, ref_mod);
        JSObject* mod = result ? ObjOf(result) : nullptr;
        if (!mod) {
            if (!JS_IsExceptionPending(cx)) {
                JS::UniqueChars s = JS_EncodeStringToUTF8(cx, spec);
                JS_ReportErrorUTF8(cx, "Cannot resolve module specifier \"%s\"", s ? s.get() : "");
            }
            return false;
        }
        JS::RootedObject module(cx, mod);
        return JS::FinishLoadingImportedModule(cx, referrer, moduleRequest, payload, module, false);
    }

    // 動態 import()
    if (!iso->dynamic_import_cb) {
        JS_ReportErrorASCII(cx, "import() is not supported");
        return false;
    }
    JS::RootedValue name(cx);
    if (ref_info) {
        name = ref_info->filename.get();
    } else if (priv.isString()) {
        name = priv;  // 一般 script 的 private 是檔名
    }
    const Value* name_h = name.isUndefined() ? nullptr : Local<Value>(iso, name);
    const Promise* p = iso->dynamic_import_cb(const_cast<Context*>(ctx), nullptr, const_cast<Value*>(name_h),
                                              const_cast<String*>(spec_h), const_cast<FixedArray*>(attrs));
    if (!p) {
        if (!JS_IsExceptionPending(cx)) JS_ReportErrorASCII(cx, "import() failed");
        return false;
    }
    JS::RootedObject promise(cx, ObjOf(p));
    if (!promise || !JS::IsPromiseObject(promise)) {
        JS_ReportErrorASCII(cx, "import(): the import hook did not return a Promise");
        return false;
    }
    JS::RootedObject on_ok(cx, NewImportReaction(cx, DynamicImportFulfilled, referrer, moduleRequest, payload));
    JS::RootedObject on_err(cx, NewImportReaction(cx, DynamicImportRejected, referrer, moduleRequest, payload));
    if (!on_ok || !on_err) return false;
    return JS::AddPromiseReactions(cx, promise, on_ok, on_err);
}

bool MetadataHook(JSContext* cx, JS::HandleObject moduleRecord, JS::HandleObject metaObject) {
    Isolate* iso = Cur();
    if (!iso->import_meta_cb) return true;
    CallbackScope scope(iso);
    JS::RootedObject global(cx, JS::CurrentGlobalOrNull(cx));
    const Context* ctx = LocalObj<Context>(iso, global);
    const Module* mod = LocalObj<Module>(iso, moduleRecord);
    const Object* meta = LocalObj<Object>(iso, metaObject);
    iso->import_meta_cb(const_cast<Context*>(ctx), const_cast<Module*>(mod), const_cast<Object*>(meta));
    return !JS_IsExceptionPending(cx);
}

bool LoadResolved(JSContext*, JS::HandleValue) { return true; }

bool LoadRejected(JSContext* cx, JS::HandleValue, JS::HandleValue error) {
    Isolate* iso = Cur();
    iso->load_failed = true;
    iso->load_error = error;
    return true;
}

void TraceExtra(JSTracer* trc, void* data) {
    TraceIsolateRoots(trc, data);
    TraceModules(static_cast<Isolate*>(data), trc);
}

// ================================================================ 執行緒堆疊大小（給 SpiderMonkey 的遞迴上限）

size_t ThreadStackSize() {
#if defined(_WIN32)
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return static_cast<size_t>(high - low);
#elif defined(__APPLE__)
    return pthread_get_stacksize_np(pthread_self());
#else
    pthread_attr_t attr;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        pthread_attr_getstacksize(&attr, &size);
        pthread_attr_destroy(&attr);
    }
    return size ? size : 8 * 1024 * 1024;
#endif
}

// ================================================================ 背景工作（WebAssembly 非同步編譯等）回到 isolate 執行緒

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool DispatchToEventLoop(void* closure, js::UniquePtr<JS::Dispatchable>&& dispatchable) {
    auto* iso = static_cast<Isolate*>(closure);
    std::lock_guard<std::mutex> lock(iso->dispatch.mu);
    return iso->dispatch.items.append(DispatchItem{dispatchable.release(), 0});
}

bool DelayedDispatchToEventLoop(void* closure, js::UniquePtr<JS::Dispatchable>&& dispatchable, uint32_t delay) {
    auto* iso = static_cast<Isolate*>(closure);
    std::lock_guard<std::mutex> lock(iso->dispatch.mu);
    return iso->dispatch.items.append(DispatchItem{dispatchable.release(), NowMs() + delay});
}

// 執行 Promise 工作之前通知嵌入端（例外丟掉）
void RunJobCallback(Isolate* iso, JSObject* data) {
    CallbackScope scope(iso);
    iso->job_cb(iso, LocalObj<Object>(iso, data));
    if (JS_IsExceptionPending(iso->cx)) JS_ClearPendingException(iso->cx);
}

// ================================================================ 平台 API 的支援：FinalizationRegistry、eval 的來源、不可偵測物件

void FinalizationCleanup(JSFunction* do_cleanup, JSObject*, void* data) {
    // 在 GC 裡呼叫，只能記下來；由 PumpMessageLoop 執行
    auto* iso = static_cast<Isolate*>(data);
    if (!iso->cleanup_jobs.append(JS::Heap<JSObject*>(JS_GetFunctionObject(do_cleanup)))) abort();
}

bool CodeForEval(JSContext* cx, JS::HandleObject code, JS::MutableHandle<JSString*> out) {
    Isolate* iso = tl_iso;
    if (!iso || !iso->eval_sources) return true;
    JS::RootedObject map(cx, iso->eval_sources.get());
    JS::RootedValue key(cx, JS::ObjectValue(*code)), val(cx);
    if (!JS::GetWeakMapEntry(cx, map, key, &val)) return false;
    if (val.isString()) out.set(val.toString());
    return true;
}

const JSSecurityCallbacks kSecurityCallbacks = {nullptr, CodeForEval, nullptr};

void RejectionTracker(JSContext* cx, bool, JS::HandleObject promise, JS::PromiseRejectionHandlingState state, void* data) {
    auto* iso = static_cast<Isolate*>(data);
    if (!iso->reject_cb) return;
    CallbackScope scope(iso);
    bool unhandled = state == JS::PromiseRejectionHandlingState::Unhandled;
    const Value* reason = unhandled ? Local<Value>(iso, JS::GetPromiseResult(promise)) : nullptr;
    iso->reject_cb(iso, unhandled ? 0 : 1, LocalObj<Promise>(iso, promise), reason, LocalObj<Object>(iso, iso->job_data.get()));
}

// document.all：照 Gecko 的 DOMProxyHandler（索引 → 自己加的屬性 → 不蓋過原型的具名成員），
// 類別帶 JSCLASS_EMULATES_UNDEFINED。proxy private 是放自訂屬性的物件，槽位 0、1 是 lookup、keys。
class UndetectableHandler final : public js::BaseProxyHandler {
  public:
    static const char family;
    constexpr UndetectableHandler() : js::BaseProxyHandler(&family, true) {}

    bool isCallable(JSObject*) const override { return true; }

    bool call(JSContext* cx, JS::HandleObject proxy, const JS::CallArgs& args) const override {
        JS::RootedValue key(cx, args.get(0));
        return Lookup(cx, proxy, key, true, args.rval());
    }

    bool getOwnPropertyDescriptor(JSContext* cx, JS::HandleObject proxy, JS::HandleId id,
                                  JS::MutableHandle<mozilla::Maybe<JS::PropertyDescriptor>> desc) const override {
        return OwnDescriptor(cx, proxy, id, false, desc);
    }

    bool defineProperty(JSContext* cx, JS::HandleObject proxy, JS::HandleId id, JS::Handle<JS::PropertyDescriptor> desc,
                        JS::ObjectOpResult& result) const override {
        if (id.isInt()) return result.failNoIndexedSetter();
        bool named = false;
        JS::RootedValue v(cx);
        if (!Named(cx, proxy, id, &v, &named)) return false;
        if (named) return result.failNoNamedSetter();
        JS::RootedObject expando(cx, Expando(proxy));
        return JS_DefinePropertyById(cx, expando, id, desc, result);
    }

    bool ownPropertyKeys(JSContext* cx, JS::HandleObject proxy, JS::MutableHandleIdVector props) const override {
        JS::RootedValue keys(cx, js::GetProxyReservedSlot(proxy, 1));
        if (keys.isObject()) {
            JS::RootedValue rval(cx);
            if (!JS::Call(cx, JS::UndefinedHandleValue, keys, JS::HandleValueArray::empty(), &rval)) return false;
            if (rval.isObject()) {
                JS::RootedObject arr(cx, &rval.toObject());
                uint32_t n = 0;
                JS::RootedValue v(cx);
                JS::RootedId id(cx);
                if (!JS::GetArrayLength(cx, arr, &n)) return false;
                for (uint32_t i = 0; i < n; i++) {
                    if (!JS_GetElement(cx, arr, i, &v)) return false;
                    if (i == 0) {
                        int32_t len = v.isInt32() ? v.toInt32() : 0;
                        for (int32_t k = 0; k < len; k++)
                            if (!props.append(JS::PropertyKey::Int(k))) return false;
                        continue;
                    }
                    if (!JS_ValueToId(cx, v, &id)) return false;
                    if (!props.append(id)) return false;
                }
            }
        }
        JS::RootedObject expando(cx, Expando(proxy));
        return js::GetPropertyKeys(cx, expando, JSITER_OWNONLY | JSITER_HIDDEN | JSITER_SYMBOLS, props);
    }

    bool delete_(JSContext* cx, JS::HandleObject proxy, JS::HandleId id, JS::ObjectOpResult& result) const override {
        bool found = false;
        JS::RootedValue v(cx);
        if (id.isInt() ? !Indexed(cx, proxy, id, &v, &found) : !Named(cx, proxy, id, &v, &found)) return false;
        if (found) return result.failCantDelete();
        JS::RootedObject expando(cx, Expando(proxy));
        return JS_DeletePropertyById(cx, expando, id, result);
    }

    bool set(JSContext* cx, JS::HandleObject proxy, JS::HandleId id, JS::HandleValue v, JS::HandleValue receiver,
             JS::ObjectOpResult& result) const override {
        JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> own(cx);
        if (!OwnDescriptor(cx, proxy, id, true, &own)) return false;
        return js::SetPropertyIgnoringNamedGetter(cx, proxy, id, v, receiver, own, result);
    }

    bool getPrototypeIfOrdinary(JSContext*, JS::HandleObject proxy, bool* ordinary, JS::MutableHandleObject proto) const override {
        *ordinary = true;
        proto.set(js::GetStaticPrototype(proxy));
        return true;
    }
    bool preventExtensions(JSContext*, JS::HandleObject, JS::ObjectOpResult& result) const override {
        return result.failCantPreventExtensions();
    }
    bool isExtensible(JSContext*, JS::HandleObject, bool* extensible) const override {
        *extensible = true;
        return true;
    }

  private:
    static JSObject* Expando(JSObject* proxy) { return &js::GetProxyPrivate(proxy).toObject(); }

    static bool Lookup(JSContext* cx, JS::HandleObject proxy, JS::HandleValue key, bool is_call, JS::MutableHandleValue out) {
        JS::RootedValue fn(cx, js::GetProxyReservedSlot(proxy, 0));
        JS::RootedValueArray<2> argv(cx);
        argv[0].set(key);
        argv[1].setBoolean(is_call);
        return JS::Call(cx, JS::UndefinedHandleValue, fn, argv, out);
    }
    static bool Indexed(JSContext* cx, JS::HandleObject proxy, JS::HandleId id, JS::MutableHandleValue out, bool* found) {
        JS::RootedValue key(cx, JS::Int32Value(id.toInt()));
        if (!Lookup(cx, proxy, key, false, out)) return false;
        *found = !out.isUndefined();
        return true;
    }
    // 具名成員：只看字串鍵，自己加的屬性與原型上找得到的名稱優先
    static bool Named(JSContext* cx, JS::HandleObject proxy, JS::HandleId id, JS::MutableHandleValue out, bool* found) {
        *found = false;
        if (!id.isString()) return true;
        bool has = false;
        JS::RootedObject expando(cx, Expando(proxy));
        if (!JS_HasOwnPropertyById(cx, expando, id, &has)) return false;
        if (has) return true;
        JS::RootedObject proto(cx, js::GetStaticPrototype(proxy));
        if (proto && !JS_HasPropertyById(cx, proto, id, &has)) return false;
        if (has) return true;
        JS::RootedValue key(cx);
        if (!JS_IdToValue(cx, id, &key) || !Lookup(cx, proxy, key, false, out)) return false;
        *found = !out.isUndefined();
        return true;
    }
    static bool OwnDescriptor(JSContext* cx, JS::HandleObject proxy, JS::HandleId id, bool ignore_named,
                              JS::MutableHandle<mozilla::Maybe<JS::PropertyDescriptor>> desc) {
        desc.reset();
        bool found = false;
        JS::RootedValue v(cx);
        if (id.isInt()) {
            if (!Indexed(cx, proxy, id, &v, &found)) return false;
            if (found) {
                desc.set(mozilla::Some(JS::PropertyDescriptor::Data(
                    v, {JS::PropertyAttribute::Configurable, JS::PropertyAttribute::Enumerable})));
                return true;
            }
        }
        JS::RootedObject expando(cx, Expando(proxy));
        if (!JS_GetOwnPropertyDescriptorById(cx, expando, id, desc)) return false;
        if (desc.isSome() || ignore_named || id.isInt()) return true;
        if (!Named(cx, proxy, id, &v, &found)) return false;
        // [LegacyUnenumerableNamedProperties]
        if (found) desc.set(mozilla::Some(JS::PropertyDescriptor::Data(v, {JS::PropertyAttribute::Configurable})));
        return true;
    }
};
const char UndetectableHandler::family = 0;
const UndetectableHandler kUndetectableHandler;

// ================================================================ 字串工具

JSLinearString* Linear(JSContext* cx, JSString* s) { return JS_EnsureLinearString(cx, s); }

// WHATWG 的 UTF-8 解碼（replacement 模式）：每個不合法序列的最大合法前綴換成一個 U+FFFD，跟 TextDecoder、V8 相同
bool DecodeUtf8Lossy(const char* data, size_t len, js::Vector<char16_t, 0, js::SystemAllocPolicy>& out) {
    if (!out.reserve(len)) return false;
    const auto* p = reinterpret_cast<const uint8_t*>(data);
    size_t i = 0;
    while (i < len) {
        uint8_t b = p[i++];
        if (b < 0x80) {
            if (!out.append(b)) return false;
            continue;
        }
        int need = b >= 0xC2 && b <= 0xDF ? 1 : b >= 0xE0 && b <= 0xEF ? 2 : b >= 0xF0 && b <= 0xF4 ? 3 : 0;
        uint32_t cp = need == 1 ? b & 0x1F : need == 2 ? b & 0x0F : b & 0x07;
        uint8_t lo = b == 0xE0 ? 0xA0 : b == 0xF0 ? 0x90 : 0x80, hi = b == 0xED ? 0x9F : b == 0xF4 ? 0x8F : 0xBF;
        bool ok = need != 0;
        for (int k = 0; ok && k < need; k++) {
            if (i >= len || p[i] < lo || p[i] > hi) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (p[i++] & 0x3F);
            lo = 0x80;
            hi = 0xBF;
        }
        if (!ok) cp = 0xFFFD;
        if (cp > 0xFFFF) {
            cp -= 0x10000;
            if (!out.append(static_cast<char16_t>(0xD800 + (cp >> 10)))) return false;
            cp = 0xDC00 + (cp & 0x3FF);
        }
        if (!out.append(static_cast<char16_t>(cp))) return false;
    }
    return true;
}

char* DupUtf8(JSContext* cx, JS::HandleString s) {
    JS::UniqueChars chars = JS_EncodeStringToUTF8(cx, s);
    return chars ? strdup(chars.get()) : nullptr;
}

}  // namespace

// ================================================================================== C 介面

extern "C" {

// ---------------------------------------------------------------- 引擎

void v8__V8__SetFlagsFromString(const char* str, size_t length) {
    size_t i = 0;
    while (i < length) {
        while (i < length && (str[i] == ' ' || str[i] == '\t' || str[i] == '\n')) i++;
        size_t start = i;
        while (i < length && str[i] != ' ' && str[i] != '\t' && str[i] != '\n') i++;
        if (i > start) ApplyFlag(str + start, i - start);
    }
}

bool v8__V8__InitializeICU(void) { return true; }

void v8__V8__InitializePlatform(Platform*) {}

void v8__V8__Initialize(void) {
    std::lock_guard<std::mutex> lock(g_init_mutex);
    if (g_js_initialized) return;
    if (g_flags.jitless) JS::DisableJitBackend();
    JS::SetProcessBuildIdOp(BuildIdOp);
    if (!JS_Init()) {
        fprintf(stderr, "SpiderMonkey JS_Init failed\n");
        abort();
    }
    g_js_initialized = true;
    if (g_worker_threads) js::SetFakeCPUCount(g_worker_threads);
    static bool registered = false;
    if (!registered) {
        registered = true;
        atexit(ShutdownAtExit);
    }
}

int v8__V8__Dispose(void) {
    std::lock_guard<std::mutex> lock(g_init_mutex);
    if (g_js_initialized) {
        JS_ShutDown();
        g_js_initialized = false;
    }
    return 1;
}

void v8__V8__DisposePlatform(void) {}

struct Platform {
    int unused;
};

Platform* v8__Platform__NewDefaultPlatform(int thread_pool_size, int) {
    // 背景執行緒（JIT 編譯、GC）的數量，JS_Init 之後套用；0 表示照 CPU 核數
    g_worker_threads = thread_pool_size > 0 ? static_cast<size_t>(thread_pool_size) : 0;
    return js_new<Platform>();
}

void v8__Platform__DELETE(Platform* platform) { js_delete(platform); }

bool v8__Platform__PumpMessageLoop(Platform*, Isolate* iso, bool) {
    JS::Dispatchable* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(iso->dispatch.mu);
        int64_t now = NowMs();
        for (size_t i = 0; i < iso->dispatch.items.length(); i++) {
            if (iso->dispatch.items[i].due_ms <= now) {
                d = iso->dispatch.items[i].task;
                iso->dispatch.items.erase(iso->dispatch.items.begin() + i);
                break;
            }
        }
    }
    if (!d) {
        // FinalizationRegistry 的清理：每次執行一個，跟瀏覽器一樣是獨立的工作
        if (iso->cleanup_jobs.empty()) return false;
        JSContext* cx = iso->cx;
        JS::RootedObject fn(cx, iso->cleanup_jobs[0].get());
        iso->cleanup_jobs.erase(iso->cleanup_jobs.begin());
        JSAutoRealm ar(cx, fn);
        JS::RootedValue fval(cx, JS::ObjectValue(*fn)), rval(cx);
        iso->js_depth++;
        if (!JS::Call(cx, JS::UndefinedHandleValue, fval, JS::HandleValueArray::empty(), &rval)) JS_ClearPendingException(cx);
        iso->js_depth--;
        return true;
    }
    js::UniquePtr<JS::Dispatchable> owned(d);
    JS::Dispatchable::Run(iso->cx, std::move(owned), JS::Dispatchable::NotShuttingDown);
    return true;
}

struct ArrayBufferAllocator {
    int unused;
};

ArrayBufferAllocator* v8__ArrayBuffer__Allocator__NewDefaultAllocator(void) { return js_new<ArrayBufferAllocator>(); }

void v8__ArrayBuffer__Allocator__DELETE(ArrayBufferAllocator* self) { js_delete(self); }

void v8__Isolate__CreateParams__CONSTRUCT(CreateParams* buf) { memset(buf, 0, sizeof(*buf)); }

Isolate* v8__Isolate__New(CreateParams* params) {
    v8__V8__Initialize();
    // 預設不設限（UINT32_MAX 在 SpiderMonkey 表示無上限，Firefox 的 javascript.options.mem.max 也是）；
    // JS::DefaultHeapMaxBytes 只有 32MB，一般網頁的腳本就會一直卡在 GC
    size_t limit = params && params->max_heap_bytes ? params->max_heap_bytes : g_flags.max_heap_mb * 1024 * 1024;
    uint32_t max_bytes = limit && limit < UINT32_MAX ? static_cast<uint32_t>(limit) : UINT32_MAX;
    JSContext* cx = JS_NewContext(max_bytes);
    if (!cx) return nullptr;
    auto* iso = js_new<Isolate>();
    iso->cx = cx;
    Isolate* prev = tl_iso;
    tl_iso = iso;
    JS_SetContextPrivate(cx, iso);

    // 遞迴上限：--stack-size 是 JS 可以用的位元組數（不超過執行緒的堆疊），沒給就用整個執行緒堆疊
    size_t stack = ThreadStackSize();
    size_t margin = 256 * 1024;
    size_t quota = stack > 2 * margin ? stack - margin : stack / 2;
    if (g_flags.stack_size_kb && g_flags.stack_size_kb * 1024 < quota) quota = g_flags.stack_size_kb * 1024;
    JS_SetNativeStackQuota(cx, quota);

    if (!JS::InitSelfHostedCode(cx)) {
        JS_DestroyContext(cx);
        js_delete(iso);
        tl_iso = prev;
        return nullptr;
    }
    iso->arena_root.emplace(cx, ArenaRoot{&iso->arena});
    iso->jobs = js_new<JobQueueImpl>();
    JS::SetJobQueue(cx, iso->jobs);
    JS_AddExtraGCRootsTracer(cx, TraceExtra, iso);
    JS_AddWeakPointerZonesCallback(cx, WeakPointerZonesCallback, iso);
    JS_SetGCCallback(cx, GcCallback, iso);
    JS_AddInterruptCallback(cx, InterruptCallback);
    JS::InitAsyncTaskCallbacks(cx, DispatchToEventLoop, DelayedDispatchToEventLoop, nullptr, nullptr, iso);
    if (g_flags.max_nursery_mb) {
        JS_SetGCParameter(cx, JSGC_MAX_NURSERY_BYTES, static_cast<uint32_t>(g_flags.max_nursery_mb * 1024 * 1024));
    }
    JS::SetHostCleanupFinalizationRegistryCallback(cx, FinalizationCleanup, iso);
    JS_SetSecurityCallbacks(cx, &kSecurityCallbacks);
    if (g_flags.sync_async_stack) JS::ContextOptionsRef(cx).setAsyncStack(true).setAsyncStackCaptureDebuggeeOnly(true);
    JS::SetModuleLoadHook(JS_GetRuntime(cx), ModuleLoadHook);
    JS::SetModuleMetadataHook(JS_GetRuntime(cx), MetadataHook);
    if (g_flags.no_opt || g_flags.jitless) JS_SetGlobalJitCompilerOption(cx, JSJITCOMPILER_ION_ENABLE, 0);
    if (g_flags.no_baseline || g_flags.jitless) JS_SetGlobalJitCompilerOption(cx, JSJITCOMPILER_BASELINE_ENABLE, 0);
    tl_iso = prev;
    return iso;
}

void v8__Isolate__Dispose(Isolate* iso) {
    Isolate* prev = tl_iso;
    tl_iso = iso;
    JSContext* cx = iso->cx;
    // Global 與模組的節點：先放掉，讓最後的 GC 可以回收
    while (iso->globals) {
        GlobalNode* n = iso->globals;
        UnlinkNode(n);
        js_delete(n);
    }
    iso->arena_root.reset();
    JS_RemoveExtraGCRootsTracer(cx, TraceExtra, iso);
    JS_RemoveWeakPointerZonesCallback(cx, WeakPointerZonesCallback);
    JS_SetGCCallback(cx, nullptr, nullptr);
    {
        std::lock_guard<std::mutex> lock(iso->dispatch.mu);
        for (DispatchItem& item : iso->dispatch.items) {
            js::UniquePtr<JS::Dispatchable> owned(item.task);
            JS::Dispatchable::Run(cx, std::move(owned), JS::Dispatchable::ShuttingDown);
        }
        iso->dispatch.items.clear();
    }
    JS::SetJobQueue(cx, nullptr);
    js_delete(iso->jobs);
    iso->jobs = nullptr;
    // 模組資訊與範本：JS_DestroyContext 的最後一次 GC 還會讀到用範本建立的物件的 JSClass（clasp、class_name；
    // 搬出新生代時 allocKindForTenure 要看 class），所以記憶體要等它之後才釋放。以前在這裡先 free，最後的 GC
    // 讀到已釋放（或被重新使用）的 JSClass，偶爾在結束時 General protection exception。
    // 裡面的 JS::Heap 先清掉：寫入屏障要在 runtime 還在的時候跑，之後的解構就不用碰 runtime。
    for (ModuleInfo* m : iso->modules) {
        m->module = nullptr;
        m->filename = JS::UndefinedValue();
    }
    for (auto* ft : iso->ftemplates) ft->class_name = JS::UndefinedValue();
    for (auto* ot : iso->otemplates) {
        for (auto* p : ot->props) {
            p->key = JS::UndefinedValue();
            p->value = JS::UndefinedValue();
        }
    }
    iso->first_global = nullptr;
    iso->job_data = nullptr;
    iso->eval_sources = nullptr;
    iso->cleanup_jobs.clear();
    JS_DestroyContext(cx);
    for (ModuleInfo* m : iso->modules) js_delete(m);
    iso->modules.clear();
    for (auto* ft : iso->ftemplates) js_delete(ft);
    for (auto* ot : iso->otemplates) {
        for (auto* p : ot->props) js_delete(p);
        if (ot->clasp) free(ot->clasp);
        free(ot->class_name);
        js_delete(ot);
    }
    iso->ftemplates.clear();
    iso->otemplates.clear();
    tl_iso = (prev == iso) ? nullptr : prev;
    js_delete(iso);
}

void v8__Isolate__Enter(Isolate* iso) {
    if (iso->enter_count++ == 0) {
        iso->prev_entered = tl_iso;
    }
    tl_iso = iso;
}

void v8__Isolate__Exit(Isolate* iso) {
    if (--iso->enter_count == 0) {
        tl_iso = iso->prev_entered;
        iso->prev_entered = nullptr;
    }
}

void v8__Isolate__SetMicrotasksPolicy(Isolate*, MicrotasksPolicy) {}

void v8__Isolate__PerformMicrotaskCheckpoint(Isolate* iso) {
    if (iso->callback_depth != 0 && iso->js_depth != 0) return;
    if (JS_IsExceptionPending(iso->cx)) return;
    iso->jobs->Drain(iso->cx);
}

void v8__Isolate__TerminateExecution(Isolate* iso) {
    iso->terminate.store(true);
    JS_RequestInterruptCallback(iso->cx);
}

const Value* v8__Isolate__ThrowException(Isolate* iso, const Value* exception) {
    AutoRealmIfNeeded ar(iso);
    JS_SetPendingException(iso->cx, H(exception));
    return reinterpret_cast<const Value*>(&iso->undefined_v);
}

void v8__Isolate__GetHeapStatistics(Isolate* iso, HeapStatistics* st) {
    memset(st, 0, sizeof(*st));
    JSContext* cx = iso->cx;
    size_t used = JS_GetGCParameter(cx, JSGC_BYTES);
    size_t limit = JS_GetGCParameter(cx, JSGC_MAX_BYTES);
    st->used_heap_size = used;
    st->total_heap_size = used;
    st->total_physical_size = used;
    st->heap_size_limit = limit;
    st->total_available_size = limit > used ? limit - used : 0;
    st->number_of_native_contexts = 1;
}

void v8__Isolate__SetHostImportModuleDynamicallyCallback(Isolate* iso, HostImportModuleDynamicallyCallback cb) {
    iso->dynamic_import_cb = cb;
}

void v8__Isolate__SetHostInitializeImportMetaObjectCallback(Isolate* iso, HostInitializeImportMetaObjectCallback cb) {
    iso->import_meta_cb = cb;
}

const Primitive* v8__Undefined(Isolate* iso) { return reinterpret_cast<const Primitive*>(&iso->undefined_v); }

const Primitive* v8__Null(Isolate* iso) { return reinterpret_cast<const Primitive*>(&iso->null_v); }

struct MicrotaskQueue {
    Isolate* iso;
};

MicrotaskQueue* v8__MicrotaskQueue__New(Isolate* iso, MicrotasksPolicy) {
    auto* q = js_new<MicrotaskQueue>();
    q->iso = iso;
    return q;
}

void v8__MicrotaskQueue__EnqueueMicrotaskFunc(MicrotaskQueue*, Isolate* iso, const Function* function) {
    JSObject* fn = ObjOf(function);
    if (!fn) return;
    AutoRealmIfNeeded ar(iso);
    if (!JS::EnqueueMicroTask(iso->cx, JS::MicroTask::FromEmbedderValue(JS::ObjectValue(*fn)))) abort();
}

void v8__MicrotaskQueue__PerformCheckpoint(MicrotaskQueue*, Isolate* iso) { v8__Isolate__PerformMicrotaskCheckpoint(iso); }

// ---------------------------------------------------------------- context 與 scope

Context* v8__Context__New__Config(Isolate* iso, const v8__ContextConfig* config) {
    JSContext* cx = iso->cx;
    JS::RealmOptions options;
    if (iso->first_global) {
        options.creationOptions().setExistingCompartment(iso->first_global.get());
    } else {
        options.creationOptions().setNewCompartmentAndZone();
    }
    // Firefox 的一般頁面：Atomics 與 shared 的 WebAssembly.Memory 都有，只有跨來源隔離時才有 SharedArrayBuffer 建構子
    options.creationOptions().setSharedMemoryAndAtomicsEnabled(true);
    if (g_flags.no_sab_constructor) options.creationOptions().setDefineSharedArrayBufferConstructor(false);
    options.creationOptions().setToSourceEnabled(false);
    JS::RootedObject global(cx, JS_NewGlobalObject(cx, &kGlobalClass, nullptr, JS::DontFireOnNewGlobalHook, options));
    if (!global) return nullptr;
    {
        JSAutoRealm ar(cx, global);
        if (!JS::InitRealmStandardClasses(cx)) return nullptr;
        if (g_flags.expose_gc && !JS_DefineFunction(cx, global, "gc", GcNative, 0, JSPROP_ENUMERATE | JSPROP_PERMANENT)) return nullptr;
        if (config && config->global_template) {
            auto* ot = reinterpret_cast<ObjectTemplateImpl*>(const_cast<ObjectTemplate*>(config->global_template));
            if (!ApplyTemplate(cx, ot, global)) return nullptr;
        }
    }
    if (!iso->first_global) iso->first_global = global;
    return const_cast<Context*>(LocalObj<Context>(iso, global));
}

Context* v8__Context__New(Isolate* iso, const ObjectTemplate* global_tmpl, const Value*) {
    v8__ContextConfig cfg{global_tmpl, nullptr, nullptr};
    return v8__Context__New__Config(iso, &cfg);
}

void v8__Context__Enter(const Context* context) {
    Isolate* iso = Cur();
    JS::Realm* old = JS::EnterRealm(iso->cx, GlobalOf(context));
    if (!iso->realm_stack.append(old)) abort();
}

void v8__Context__Exit(const Context*) {
    Isolate* iso = Cur();
    JS::Realm* old = iso->realm_stack.popCopy();
    JS::LeaveRealm(iso->cx, old);
}

const Object* v8__Context__Global(const Context* self) {
    return Local<Object>(Cur(), *Slot(self));
}

void v8__HandleScope__CONSTRUCT(HandleScope* buf, Isolate* iso) {
    auto* s = reinterpret_cast<HandleScopeImpl*>(buf);
    s->iso = iso;
    s->block = iso->arena.block;
    s->pos = iso->arena.pos;
}

void v8__HandleScope__DESTRUCT(HandleScope* buf) {
    auto* s = reinterpret_cast<HandleScopeImpl*>(buf);
    s->iso->arena.block = s->block;
    s->iso->arena.pos = s->pos;
}

void v8__TryCatch__CONSTRUCT(TryCatch* buf, Isolate* iso) {
    auto* t = reinterpret_cast<TryCatchImpl*>(buf);
    t->iso = iso;
    t->prev = iso->try_top;
    t->flags = 0;
    t->depth = iso->callback_depth;
    t->exception = 0;
    t->reserved = 0;
    iso->try_top = t;
}

void v8__TryCatch__DESTRUCT(TryCatch* buf) {
    auto* t = reinterpret_cast<TryCatchImpl*>(buf);
    Isolate* iso = t->iso;
    if (t->depth == iso->callback_depth && JS_IsExceptionPending(iso->cx)) JS_ClearPendingException(iso->cx);
    if (t->exception) {
        auto* node = reinterpret_cast<GlobalNode*>(t->exception);
        UnlinkNode(node);
        js_delete(node);
        t->exception = 0;
    }
    iso->try_top = t->prev;
}

bool v8__TryCatch__HasCaught(const TryCatch* buf) {
    auto* t = reinterpret_cast<const TryCatchImpl*>(buf);
    if (t->iso->try_top == t) CaptureException(t->iso);
    return t->exception != 0 || (t->flags & 1);
}

const Value* v8__TryCatch__Exception(const TryCatch* buf) {
    auto* t = reinterpret_cast<const TryCatchImpl*>(buf);
    if (t->iso->try_top == t) CaptureException(t->iso);
    if (!t->exception) return nullptr;
    auto* node = reinterpret_cast<GlobalNode*>(t->exception);
    return Local<Value>(t->iso, node->value.get());
}

// ---------------------------------------------------------------- 值

bool v8__Value__IsUndefined(const Value* self) { return Slot(self)->isUndefined(); }
bool v8__Value__IsNull(const Value* self) { return Slot(self)->isNull(); }
bool v8__Value__IsNullOrUndefined(const Value* self) { return Slot(self)->isNullOrUndefined(); }
bool v8__Value__IsBoolean(const Value* self) { return Slot(self)->isBoolean(); }
bool v8__Value__IsNumber(const Value* self) { return Slot(self)->isNumber(); }
bool v8__Value__IsBigInt(const Value* self) { return Slot(self)->isBigInt(); }
bool v8__Value__IsString(const Value* self) { return Slot(self)->isString(); }
bool v8__Value__IsSymbol(const Value* self) { return Slot(self)->isSymbol(); }
bool v8__Value__IsObject(const Value* self) { return Slot(self)->isObject(); }

bool v8__Value__IsFunction(const Value* self) {
    JSObject* o = ObjOf(self);
    return o && JS::IsCallable(o);
}

bool v8__Value__IsArray(const Value* self) {
    JSObject* o = ObjOf(self);
    if (!o) return false;
    Isolate* iso = Cur();
    bool is_array = false;
    JS::RootedObject obj(iso->cx, o);
    if (!JS::IsArrayObject(iso->cx, obj, &is_array)) {
        JS_ClearPendingException(iso->cx);
        return false;
    }
    return is_array;
}

bool v8__Value__IsArrayBuffer(const Value* self) {
    JSObject* o = ObjOf(self);
    return o && JS::IsArrayBufferObject(o);
}

bool v8__Value__IsArrayBufferView(const Value* self) {
    JSObject* o = ObjOf(self);
    return o && JS_IsArrayBufferViewObject(o);
}

bool v8__Value__IsPromise(const Value* self) {
    JSObject* o = ObjOf(self);
    return o && JS::IsPromiseObject(JS::HandleObject::fromMarkedLocation(&o));
}

bool v8__Value__BooleanValue(const Value* self, Isolate*) { return JS::ToBoolean(H(self)); }

void v8__Value__NumberValue(const Value* self, const Context* ctx, MaybeF64* out) {
    Isolate* iso = Cur();
    JS::Value* v = Slot(self);
    if (v->isNumber()) {
        out->has_value = true;
        out->value = v->toNumber();
        return;
    }
    JsCall call(iso, GlobalOf(ctx));
    double d = 0;
    bool ok = !call.blocked && JS::ToNumber(iso->cx, H(self), &d);
    if (!ok) call.Failed();
    out->has_value = ok;
    out->value = ok ? d : 0;
}

String* v8__Value__ToString(const Value* self, const Context* ctx) {
    Isolate* iso = Cur();
    JS::Value* v = Slot(self);
    if (v->isString()) return const_cast<String*>(reinterpret_cast<const String*>(self));
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return nullptr;
    JSString* s = JS::ToString(iso->cx, H(self));
    if (!s) {
        call.Failed();
        return nullptr;
    }
    return const_cast<String*>(LocalStr<String>(iso, s));
}

const Object* v8__Object__New(Isolate* iso) {
    AutoRealmIfNeeded ar(iso);
    JSObject* o = JS_NewPlainObject(iso->cx);
    return LocalObj<Object>(iso, o);
}

const Value* v8__Object__Get(const Object* self, const Context* ctx, const Value* key) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return nullptr;
    JSContext* cx = iso->cx;
    JS::RootedObject obj(cx, ObjOf(self));
    JS::RootedId id(cx);
    JS::RootedValue out(cx);
    if (!JS_ValueToId(cx, H(key), &id) || !JS_GetPropertyById(cx, obj, id, &out)) {
        call.Failed();
        return nullptr;
    }
    return Local<Value>(iso, out);
}

const Value* v8__Object__GetIndex(const Object* self, const Context* ctx, uint32_t idx) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return nullptr;
    JS::RootedObject obj(iso->cx, ObjOf(self));
    JS::RootedValue out(iso->cx);
    if (!JS_GetElement(iso->cx, obj, idx, &out)) {
        call.Failed();
        return nullptr;
    }
    return Local<Value>(iso, out);
}

void v8__Object__Set(const Object* self, const Context* ctx, const Value* key, const Value* value, MaybeBool* out) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return SetMaybe(out, false, false);
    JSContext* cx = iso->cx;
    JS::RootedObject obj(cx, ObjOf(self));
    JS::RootedId id(cx);
    bool ok = JS_ValueToId(cx, H(key), &id) && JS_SetPropertyById(cx, obj, id, H(value));
    if (!ok) call.Failed();
    SetMaybe(out, ok, true);
}

void v8__Object__SetAtIndex(const Object* self, const Context* ctx, uint32_t idx, const Value* value, MaybeBool* out) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return SetMaybe(out, false, false);
    JS::RootedObject obj(iso->cx, ObjOf(self));
    bool ok = JS_SetElement(iso->cx, obj, idx, H(value));
    if (!ok) call.Failed();
    SetMaybe(out, ok, true);
}

void v8__Object__Delete(const Object* self, const Context* ctx, const Value* key, MaybeBool* out) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return SetMaybe(out, false, false);
    JSContext* cx = iso->cx;
    JS::RootedObject obj(cx, ObjOf(self));
    JS::RootedId id(cx);
    JS::ObjectOpResult result;
    bool ok = JS_ValueToId(cx, H(key), &id) && JS_DeletePropertyById(cx, obj, id, result);
    if (!ok) call.Failed();
    SetMaybe(out, ok, ok && result.ok());
}

void v8__Object__DefineOwnProperty(const Object* self, const Context* ctx, const Name* key, const Value* value,
                                   PropertyAttribute attr, MaybeBool* out) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return SetMaybe(out, false, false);
    JSContext* cx = iso->cx;
    JS::RootedObject obj(cx, ObjOf(self));
    JS::RootedId id(cx);
    bool ok = JS_ValueToId(cx, H(key), &id) && JS_DefinePropertyById(cx, obj, id, H(value), JsAttrs(attr));
    if (!ok) call.Failed();
    SetMaybe(out, ok, ok);
}

const Array* v8__Object__GetOwnPropertyNames(const Object* self, const Context* ctx) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return nullptr;
    JSContext* cx = iso->cx;
    JS::RootedObject obj(cx, ObjOf(self));
    JS::Rooted<JS::IdVector> ids(cx, JS::IdVector(cx));
    if (!JS_Enumerate(cx, obj, &ids)) {
        call.Failed();
        return nullptr;
    }
    JS::RootedObject arr(cx, JS::NewArrayObject(cx, ids.length()));
    if (!arr) {
        call.Failed();
        return nullptr;
    }
    JS::RootedValue v(cx);
    uint32_t n = 0;
    for (size_t i = 0; i < ids.length(); i++) {
        JS::RootedId id(cx, ids[i]);
        if (id.isSymbol()) continue;
        if (id.isInt()) {
            v.setInt32(id.toInt());
        } else if (!JS_IdToValue(cx, id, &v)) {
            call.Failed();
            return nullptr;
        }
        if (!JS_SetElement(cx, arr, n++, v)) {
            call.Failed();
            return nullptr;
        }
    }
    return LocalObj<Array>(iso, arr);
}

const Value* v8__Object__GetPrototype(const Object* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject obj(cx, ObjOf(self));
    JSAutoRealm ar(cx, obj);
    JS::RootedObject proto(cx);
    if (!JS_GetPrototype(cx, obj, &proto)) {
        OnFailure(iso);
        return nullptr;
    }
    return proto ? LocalObj<Value>(iso, proto) : reinterpret_cast<const Value*>(&iso->null_v);
}

void v8__Object__SetPrototype(const Object* self, const Context* ctx, const Object* prototype, MaybeBool* out) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return SetMaybe(out, false, false);
    JS::RootedObject obj(iso->cx, ObjOf(self));
    JS::RootedObject proto(iso->cx, ObjOf(prototype));
    bool ok = JS_SetPrototype(iso->cx, obj, proto);
    if (!ok) call.Failed();
    SetMaybe(out, ok, ok);
}

int v8__Object__InternalFieldCount(const Object* self) {
    JSObject* o = ObjOf(self);
    if (!o) return 0;
    const JSClass* c = JS::GetClass(o);
    Isolate* iso = Cur();
    for (auto* ot : iso->otemplates) {
        if (ot->clasp == c) return static_cast<int>(JSCLASS_RESERVED_SLOTS(c));
    }
    return 0;
}

const Data* v8__Object__GetInternalField(const Object* self, int index) {
    JSObject* o = ObjOf(self);
    return Local<Data>(Cur(), JS::GetReservedSlot(o, index));
}

void v8__Object__SetInternalField(const Object* self, int index, const Value* value) {
    JS::SetReservedSlot(ObjOf(self), index, *Slot(value));
}

void* v8__Object__GetAlignedPointerFromInternalField(const Object* self, int idx) {
    JS::Value v = JS::GetReservedSlot(ObjOf(self), idx);
    return v.isUndefined() ? nullptr : v.toPrivate();
}

void v8__Object__SetAlignedPointerInInternalField(const Object* self, int idx, void* ptr) {
    JS::SetReservedSlot(ObjOf(self), idx, ptr ? JS::PrivateValue(ptr) : JS::UndefinedValue());
}

String* v8__String__NewFromUtf8(Isolate* iso, const char* data, NewStringType, int length) {
    AutoRealmIfNeeded ar(iso);
    size_t len = length < 0 ? strlen(data) : static_cast<size_t>(length);
    // 不合法的序列換成 U+FFFD（V8 的 NewFromUtf8 也是；JS_NewStringCopyUTF8N 遇到會直接失敗）
    JSString* s;
    if (mozilla::IsUtf8(mozilla::Span(data, len))) {
        s = JS_NewStringCopyUTF8N(iso->cx, JS::UTF8Chars(data, len));
    } else {
        js::Vector<char16_t, 0, js::SystemAllocPolicy> units;
        if (!DecodeUtf8Lossy(data, len, units)) abort();
        s = JS_NewUCStringCopyN(iso->cx, units.begin(), units.length());
    }
    if (!s) {
        JS_ClearPendingException(iso->cx);
        return nullptr;
    }
    return const_cast<String*>(LocalStr<String>(iso, s));
}

String* v8__String__NewFromOneByte(Isolate* iso, const uint8_t* data, NewStringType, int length) {
    AutoRealmIfNeeded ar(iso);
    size_t len = length < 0 ? strlen(reinterpret_cast<const char*>(data)) : static_cast<size_t>(length);
    JSString* s = JS_NewStringCopyN(iso->cx, reinterpret_cast<const char*>(data), len);
    if (!s) {
        JS_ClearPendingException(iso->cx);
        return nullptr;
    }
    return const_cast<String*>(LocalStr<String>(iso, s));
}

int v8__String__Length(const String* str) { return static_cast<int>(JS_GetStringLength(Slot(str)->toString())); }

int v8__String__Utf8Length(const String* str, Isolate* iso) {
    JSLinearString* lin = Linear(iso->cx, Slot(str)->toString());
    if (!lin) return 0;
    return static_cast<int>(JS::GetDeflatedUTF8StringLength(lin));
}

size_t v8__String__WriteUtf8(const String* str, Isolate* iso, const char* buf, size_t len, WriteOptions options) {
    JSContext* cx = iso->cx;
    JS::RootedString s(cx, Slot(str)->toString());
    size_t cap = len;
    bool nul = (options & NULL_TERMINATE) != 0;
    if (nul && cap > 0) cap--;
    char* out = const_cast<char*>(buf);
    auto r = JS_EncodeStringToUTF8BufferPartial(cx, s, mozilla::Span<char>(out, cap));
    if (!r) return 0;
    size_t written = std::get<1>(*r);
    if (nul && written < len) out[written++] = 0;
    return written;
}

bool v8__String__ContainsOnlyOneByte(const String* str) {
    Isolate* iso = Cur();
    JSString* s = Slot(str)->toString();
    if (JS::StringHasLatin1Chars(s)) return true;
    JSLinearString* lin = Linear(iso->cx, s);
    if (!lin) return false;
    JS::AutoCheckCannotGC nogc;
    size_t n = JS::GetLinearStringLength(lin);
    const char16_t* chars = JS::GetTwoByteLinearStringChars(nogc, lin);
    for (size_t i = 0; i < n; i++)
        if (chars[i] > 0xff) return false;
    return true;
}

void v8__String__WriteOneByte(const String* str, Isolate* iso, uint32_t offset, uint32_t length, uint8_t* buffer) {
    JSLinearString* lin = Linear(iso->cx, Slot(str)->toString());
    if (!lin) return;
    JS::AutoCheckCannotGC nogc;
    size_t n = JS::GetLinearStringLength(lin);
    if (offset >= n) return;
    size_t count = length;
    if (count > n - offset) count = n - offset;
    if (JS::LinearStringHasLatin1Chars(lin)) {
        const JS::Latin1Char* chars = JS::GetLatin1LinearStringChars(nogc, lin);
        memcpy(buffer, chars + offset, count);
    } else {
        const char16_t* chars = JS::GetTwoByteLinearStringChars(nogc, lin);
        for (size_t i = 0; i < count; i++) buffer[i] = static_cast<uint8_t>(chars[offset + i]);
    }
}

const Symbol* v8__Symbol__GetIterator(Isolate* iso) {
    JS::Symbol* s = JS::GetWellKnownSymbol(iso->cx, JS::SymbolCode::iterator);
    return Local<Symbol>(iso, JS::SymbolValue(s));
}

const Symbol* v8__Symbol__GetToStringTag(Isolate* iso) {
    JS::Symbol* s = JS::GetWellKnownSymbol(iso->cx, JS::SymbolCode::toStringTag);
    return Local<Symbol>(iso, JS::SymbolValue(s));
}

const Number* v8__Number__New(Isolate* iso, double value) { return Local<Number>(iso, JS::NumberValue(value)); }

const Integer* v8__Integer__New(Isolate* iso, int32_t value) { return Local<Integer>(iso, JS::Int32Value(value)); }

const Boolean* v8__Boolean__New(Isolate* iso, bool value) { return Local<Boolean>(iso, JS::BooleanValue(value)); }

const Array* v8__Array__New(Isolate* iso, int length) {
    AutoRealmIfNeeded ar(iso);
    JSObject* a = JS::NewArrayObject(iso->cx, length > 0 ? static_cast<size_t>(length) : 0);
    return LocalObj<Array>(iso, a);
}

uint32_t v8__Array__Length(const Array* self) {
    Isolate* iso = Cur();
    JS::RootedObject obj(iso->cx, ObjOf(self));
    JSAutoRealm ar(iso->cx, obj);
    uint32_t len = 0;
    if (!JS::GetArrayLength(iso->cx, obj, &len)) {
        JS_ClearPendingException(iso->cx);
        return 0;
    }
    return len;
}

int v8__FixedArray__Length(const FixedArray* self) { return static_cast<int>(v8__Array__Length(reinterpret_cast<const Array*>(self))); }

const Data* v8__FixedArray__Get(const FixedArray* self, int idx) {
    Isolate* iso = Cur();
    JS::RootedObject obj(iso->cx, ObjOf(self));
    JSAutoRealm ar(iso->cx, obj);
    JS::RootedValue v(iso->cx);
    if (!JS_GetElement(iso->cx, obj, static_cast<uint32_t>(idx), &v)) {
        JS_ClearPendingException(iso->cx);
        return nullptr;
    }
    return Local<Data>(iso, v);
}

const Value* v8__Function__Call(const Function* self, const Context* context, const Value* recv, int argc,
                                const Value* const argv[]) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(context));
    if (call.blocked) return nullptr;
    JSContext* cx = iso->cx;
    JS::RootedValueVector args(cx);
    for (int i = 0; i < argc; i++)
        if (!args.append(*Slot(argv[i]))) return nullptr;
    JS::RootedValue rval(cx);
    if (!JS::Call(cx, H(recv), H(self), args, &rval)) {
        call.Failed();
        return nullptr;
    }
    return Local<Value>(iso, rval);
}

const Object* v8__Function__NewInstance(const Function* self, const Context* context, int argc, const Value* const argv[]) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(context));
    if (call.blocked) return nullptr;
    JSContext* cx = iso->cx;
    JS::RootedValueVector args(cx);
    for (int i = 0; i < argc; i++)
        if (!args.append(*Slot(argv[i]))) return nullptr;
    JS::RootedObject obj(cx);
    if (!JS::Construct(cx, H(self), args, &obj)) {
        call.Failed();
        return nullptr;
    }
    return LocalObj<Object>(iso, obj);
}

const PromiseResolver* v8__Promise__Resolver__New(const Context* ctx) {
    Isolate* iso = Cur();
    JSAutoRealm ar(iso->cx, GlobalOf(ctx));
    JSObject* p = JS::NewPromiseObject(iso->cx, nullptr);
    if (!p) {
        JS_ClearPendingException(iso->cx);
        return nullptr;
    }
    return LocalObj<PromiseResolver>(iso, p);
}

const Promise* v8__Promise__Resolver__GetPromise(const PromiseResolver* self) {
    return reinterpret_cast<const Promise*>(self);
}

void v8__Promise__Resolver__Resolve(const PromiseResolver* self, const Context* ctx, const Value* value, MaybeBool* out) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return SetMaybe(out, false, false);
    JS::RootedObject p(iso->cx, ObjOf(self));
    bool ok = JS::ResolvePromise(iso->cx, p, H(value));
    if (!ok) call.Failed();
    SetMaybe(out, ok, ok);
}

void v8__Promise__Resolver__Reject(const PromiseResolver* self, const Context* ctx, const Value* value, MaybeBool* out) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return SetMaybe(out, false, false);
    JS::RootedObject p(iso->cx, ObjOf(self));
    bool ok = JS::RejectPromise(iso->cx, p, H(value));
    if (!ok) call.Failed();
    SetMaybe(out, ok, ok);
}

static const Value* MakeError(JSProtoKey key, const String* message) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    AutoRealmIfNeeded ar(iso);
    JS::RootedObject ctor(cx);
    if (!JS_GetClassObject(cx, key, &ctor)) {
        JS_ClearPendingException(cx);
        return nullptr;
    }
    JS::RootedValueArray<1> args(cx);
    args[0].set(*Slot(message));
    JS::RootedObject err(cx);
    JS::RootedValue ctorv(cx, JS::ObjectValue(*ctor));
    bool had = JS_IsExceptionPending(cx);
    JS::RootedValue saved(cx);
    if (had) {
        JS_GetPendingException(cx, &saved);
        JS_ClearPendingException(cx);
    }
    bool ok = JS::Construct(cx, ctorv, args, &err);
    if (!ok) JS_ClearPendingException(cx);
    if (had) JS_SetPendingException(cx, saved);
    return ok ? LocalObj<Value>(iso, err) : nullptr;
}

const Value* v8__Exception__Error(const String* message) { return MakeError(JSProto_Error, message); }
const Value* v8__Exception__TypeError(const String* message) { return MakeError(JSProto_TypeError, message); }
const Value* v8__Exception__RangeError(const String* message) { return MakeError(JSProto_RangeError, message); }

const Value* v8__JSON__Parse(const Context* ctx, const String* json) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return nullptr;
    JS::RootedString s(iso->cx, Slot(json)->toString());
    JS::RootedValue out(iso->cx);
    if (!JS_ParseJSON(iso->cx, s, &out)) {
        call.Failed();
        return nullptr;
    }
    return Local<Value>(iso, out);
}

// ---------------------------------------------------------------- 二進位資料

const ArrayBuffer* v8__ArrayBuffer__New(Isolate* iso, size_t byte_len) {
    AutoRealmIfNeeded ar(iso);
    JSObject* ab = JS::NewArrayBuffer(iso->cx, byte_len);
    if (!ab) {
        JS_ClearPendingException(iso->cx);
        return nullptr;
    }
    return LocalObj<ArrayBuffer>(iso, ab);
}

size_t v8__ArrayBuffer__ByteLength(const ArrayBuffer* self) { return JS::GetArrayBufferByteLength(ObjOf(self)); }

// SharedPtr：a = 讓 ArrayBuffer 不被回收的 Global 節點，b = 資料位址。取得時先把資料移出物件本體
// （小的 ArrayBuffer 資料放在物件裡，壓縮 GC 時會搬動），之後位址就固定了。
SharedPtr v8__ArrayBuffer__GetBackingStore(const ArrayBuffer* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    SharedPtr sp{0, 0};
    JS::RootedObject obj(cx, ObjOf(self));
    JSAutoRealm ar(cx, obj);
    if (!JS::EnsureNonInlineArrayBufferOrView(cx, obj)) {
        JS_ClearPendingException(cx);
        return sp;
    }
    auto* node = js_new<GlobalNode>();
    node->value = JS::ObjectValue(*obj);
    LinkNode(iso, node);
    bool shared = false;
    JS::AutoCheckCannotGC nogc;
    uint8_t* data = JS::GetArrayBufferData(obj, &shared, nogc);
    sp.a = reinterpret_cast<usize>(node);
    sp.b = reinterpret_cast<usize>(data);
    return sp;
}

BackingStore* std__shared_ptr__v8__BackingStore__get(const SharedPtr* self) {
    return self->a ? reinterpret_cast<BackingStore*>(const_cast<SharedPtr*>(self)) : nullptr;
}

void std__shared_ptr__v8__BackingStore__reset(SharedPtr* self) {
    if (self->a) {
        auto* node = reinterpret_cast<GlobalNode*>(self->a);
        UnlinkNode(node);
        js_delete(node);
    }
    self->a = 0;
    self->b = 0;
}

void* v8__BackingStore__Data(const BackingStore* self) {
    return reinterpret_cast<void*>(reinterpret_cast<const SharedPtr*>(self)->b);
}

const ArrayBuffer* v8__ArrayBufferView__Buffer(const ArrayBufferView* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject view(cx, ObjOf(self));
    JSAutoRealm ar(cx, view);
    bool shared = false;
    JSObject* buf = JS_GetArrayBufferViewBuffer(cx, view, &shared);
    if (!buf) {
        JS_ClearPendingException(cx);
        return nullptr;
    }
    return LocalObj<ArrayBuffer>(iso, buf);
}

size_t v8__ArrayBufferView__ByteLength(const ArrayBufferView* self) { return JS_GetArrayBufferViewByteLength(ObjOf(self)); }

size_t v8__ArrayBufferView__ByteOffset(const ArrayBufferView* self) { return JS_GetArrayBufferViewByteOffset(ObjOf(self)); }

const Uint8Array* v8__Uint8Array__New(const ArrayBuffer* buf, size_t byte_offset, size_t length) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject ab(cx, ObjOf(buf));
    JSAutoRealm ar(cx, ab);
    JSObject* u8 = JS_NewUint8ArrayWithBuffer(cx, ab, byte_offset, static_cast<int64_t>(length));
    if (!u8) {
        JS_ClearPendingException(cx);
        return nullptr;
    }
    return LocalObj<Uint8Array>(iso, u8);
}

// ---------------------------------------------------------------- Global

void v8__Global__New(Isolate* iso, const Data* data, Global* out) {
    auto* node = js_new<GlobalNode>();
    if (IsFunctionTemplate(data) || IsObjectTemplate(data)) {
        node->tmpl = const_cast<Data*>(data);
    } else {
        node->value = *Slot(data);
    }
    LinkNode(iso, node);
    out->data_ptr = reinterpret_cast<uintptr_t>(node);
}

const Data* v8__Global__Get(const Global* self, Isolate* iso) {
    if (!self->data_ptr) return nullptr;
    auto* node = reinterpret_cast<GlobalNode*>(self->data_ptr);
    if (node->tmpl) return reinterpret_cast<const Data*>(node->tmpl);
    if (node->weak) {
        JSObject* o = node->weak_obj.get();
        if (!o || node->pending) return nullptr;
        return LocalObj<Data>(iso, o);
    }
    return Local<Data>(iso, node->value.get());
}

void v8__Global__Reset(Global* self) {
    if (!self->data_ptr) return;
    auto* node = reinterpret_cast<GlobalNode*>(self->data_ptr);
    self->data_ptr = 0;
    if (node->pending) {
        node->reset_while_pending = true;
        return;
    }
    UnlinkNode(node);
    js_delete(node);
}

void v8__Global__SetWeakFinalizer(Global* self, void* finalizer_ctx, WeakCallback finalizer_cb, WeakCallbackType) {
    if (!self->data_ptr) return;
    auto* node = reinterpret_cast<GlobalNode*>(self->data_ptr);
    if (node->tmpl || !node->value.get().isObject()) return;  // 只有物件可以設成弱引用
    node->weak_obj = &node->value.get().toObject();
    node->value = JS::UndefinedValue();
    node->weak = true;
    node->cb = finalizer_cb;
    node->param = finalizer_ctx;
}

void* v8__WeakCallbackInfo__GetParameter(const WeakCallbackInfo* self) {
    return reinterpret_cast<const WeakInfo*>(self)->param;
}

// ---------------------------------------------------------------- 範本與 callback

const FunctionTemplate* v8__FunctionTemplate__New__Config(Isolate* iso, const v8__FunctionTemplateConfig* config) {
    auto* ft = js_new<FunctionTemplateImpl>();
    ft->iso = iso;
    ft->callback = config->callback;
    ft->length = config->length;
    ft->constructor = config->behavior == kConstructorBehavior_Allow;
    ft->cache_id = iso->next_cache_id++;
    if (!iso->ftemplates.append(ft)) abort();
    ft->instance = NewObjectTemplate(iso);
    ft->proto = NewObjectTemplate(iso);
    ft->statics = NewObjectTemplate(iso);
    return reinterpret_cast<const FunctionTemplate*>(ft);
}

void v8__FunctionTemplate__SetClassName(const FunctionTemplate* self, const String* name) {
    auto* ft = reinterpret_cast<FunctionTemplateImpl*>(const_cast<FunctionTemplate*>(self));
    ft->class_name = *Slot(name);
    // 實例類別的名稱（Firefox 的除錯輸出會用到）
    Isolate* iso = ft->iso;
    JS::RootedString s(iso->cx, Slot(name)->toString());
    char* utf8 = DupUtf8(iso->cx, s);
    if (utf8) {
        free(ft->instance->class_name);
        ft->instance->class_name = utf8;
    }
}

const Function* v8__FunctionTemplate__GetFunction(const FunctionTemplate* self, const Context* context) {
    Isolate* iso = Cur();
    auto* ft = reinterpret_cast<FunctionTemplateImpl*>(const_cast<FunctionTemplate*>(self));
    JSAutoRealm ar(iso->cx, GlobalOf(context));
    JSObject* fn = GetTemplateFunction(iso->cx, ft);
    if (!fn) {
        OnFailure(iso);
        return nullptr;
    }
    return LocalObj<Function>(iso, fn);
}

const ObjectTemplate* v8__FunctionTemplate__PrototypeTemplate(const FunctionTemplate* self) {
    auto* ft = reinterpret_cast<const FunctionTemplateImpl*>(self);
    return reinterpret_cast<const ObjectTemplate*>(ft->proto);
}

const ObjectTemplate* v8__FunctionTemplate__InstanceTemplate(const FunctionTemplate* self) {
    auto* ft = reinterpret_cast<const FunctionTemplateImpl*>(self);
    return reinterpret_cast<const ObjectTemplate*>(ft->instance);
}

void v8__ObjectTemplate__SetInternalFieldCount(const ObjectTemplate* self, int value) {
    auto* ot = reinterpret_cast<ObjectTemplateImpl*>(const_cast<ObjectTemplate*>(self));
    ot->internal_fields = value;
}

static ObjectTemplateImpl* TemplateTarget(const Template* self) {
    void* p = const_cast<Template*>(self);
    if (*static_cast<uint32_t*>(p) == kTemplateMagicFunction) return static_cast<FunctionTemplateImpl*>(p)->statics;
    return static_cast<ObjectTemplateImpl*>(p);
}

static TemplateProp* AddProp(ObjectTemplateImpl* ot, PropKind kind, const Name* key, unsigned attrs) {
    auto* p = js_new<TemplateProp>();
    p->kind = kind;
    p->key = *Slot(key);
    p->attrs = attrs;
    if (!ot->props.append(p)) abort();
    return p;
}

void v8__ObjectTemplate__SetNativeDataProperty__DEFAULT(const ObjectTemplate* self, const Name* key,
                                                        AccessorNameGetterCallback getter) {
    v8__ObjectTemplate__SetNativeDataProperty__DEFAULT2(self, key, getter, nullptr);
}

void v8__ObjectTemplate__SetNativeDataProperty__DEFAULT2(const ObjectTemplate* self, const Name* key,
                                                         AccessorNameGetterCallback getter,
                                                         AccessorNameSetterCallback setter) {
    auto* ot = reinterpret_cast<ObjectTemplateImpl*>(const_cast<ObjectTemplate*>(self));
    TemplateProp* p = AddProp(ot, PropKind::kNativeData, key, None);
    p->native_getter = getter;
    p->native_setter = setter;
    p->cache_id = ot->iso->next_cache_id;
    ot->iso->next_cache_id += 2;
}

void v8__Template__Set(const Template* self, const Name* key, const Data* value, PropertyAttribute attr) {
    ObjectTemplateImpl* ot = TemplateTarget(self);
    if (IsFunctionTemplate(value)) {
        TemplateProp* p = AddProp(ot, PropKind::kFunction, key, attr);
        p->ft = reinterpret_cast<FunctionTemplateImpl*>(const_cast<Data*>(value));
    } else {
        TemplateProp* p = AddProp(ot, PropKind::kValue, key, attr);
        p->value = *Slot(value);
    }
}

void v8__Template__SetAccessorProperty(const Template* self, const Name* key, const FunctionTemplate* getter,
                                       const FunctionTemplate* setter, PropertyAttribute attribute) {
    ObjectTemplateImpl* ot = TemplateTarget(self);
    TemplateProp* p = AddProp(ot, PropKind::kAccessor, key, attribute);
    p->getter = reinterpret_cast<FunctionTemplateImpl*>(const_cast<FunctionTemplate*>(getter));
    p->setter = reinterpret_cast<FunctionTemplateImpl*>(const_cast<FunctionTemplate*>(setter));
}

int v8__FunctionCallbackInfo__Length(const FunctionCallbackInfo* self) {
    return static_cast<int>(reinterpret_cast<const FunctionCallbackInfoImpl*>(self)->args->length());
}

const Value* v8__FunctionCallbackInfo__INDEX(const FunctionCallbackInfo* self, int i) {
    auto* info = reinterpret_cast<const FunctionCallbackInfoImpl*>(self);
    if (i < 0 || static_cast<unsigned>(i) >= info->args->length()) {
        return reinterpret_cast<const Value*>(&info->iso->undefined_v);
    }
    return reinterpret_cast<const Value*>((*info->args)[i].address());
}

const Object* v8__FunctionCallbackInfo__This(const FunctionCallbackInfo* self) {
    return reinterpret_cast<const Object*>(reinterpret_cast<const FunctionCallbackInfoImpl*>(self)->this_slot);
}

bool v8__FunctionCallbackInfo__IsConstructCall(const FunctionCallbackInfo* self) {
    return reinterpret_cast<const FunctionCallbackInfoImpl*>(self)->construct;
}

void v8__FunctionCallbackInfo__GetReturnValue(const FunctionCallbackInfo* self, ReturnValue* res) {
    res->addr = reinterpret_cast<uintptr_t>(reinterpret_cast<const FunctionCallbackInfoImpl*>(self)->rv);
}

const Object* v8__PropertyCallbackInfo__This(const PropertyCallbackInfo* self) {
    return reinterpret_cast<const Object*>(reinterpret_cast<const PropertyCallbackInfoImpl*>(self)->this_slot);
}

void v8__PropertyCallbackInfo__GetReturnValue(const PropertyCallbackInfo* self, ReturnValue* res) {
    res->addr = reinterpret_cast<uintptr_t>(reinterpret_cast<const PropertyCallbackInfoImpl*>(self)->rv);
}

void v8__ReturnValue__Set(const ReturnValue self, const Value* value) {
    *reinterpret_cast<JS::Value*>(self.addr) = *Slot(value);
}

// ---------------------------------------------------------------- 腳本

void v8__ScriptOrigin__CONSTRUCT(ScriptOrigin* buf, const Value* resource_name) {
    memset(buf, 0, sizeof(*buf));
    buf->resource_name_ = resource_name;
    buf->script_id_ = -1;
}

void v8__ScriptOrigin__CONSTRUCT2(ScriptOrigin* buf, const Value* resource_name, int resource_line_offset,
                                  int resource_column_offset, bool resource_is_shared_cross_origin, int script_id,
                                  const Value*, bool resource_is_opaque, bool, bool is_module, const Data*) {
    v8__ScriptOrigin__CONSTRUCT(buf, resource_name);
    buf->resource_line_offset_ = resource_line_offset;
    buf->resource_column_offset_ = resource_column_offset;
    buf->is_shared_cross_origin_ = resource_is_shared_cross_origin;
    buf->script_id_ = script_id;
    buf->is_opaque_ = resource_is_opaque;
    buf->is_module_ = is_module;
}

}  // extern "C"

namespace {

// 編好的腳本放在一個持有物件裡：槽位 0 是 JSScript，槽位 1 是 Stencil（用
// code cache 編的腳本才有），槽位 2 是原始碼長度，槽位 3 是原始碼字串（沒有 Stencil 時，要產生 code cache 再編一次）。
void ScriptHolderFinalize(JS::GCContext*, JSObject* obj) {
    JS::Value v = JS::GetReservedSlot(obj, 1);
    if (!v.isUndefined()) JS::StencilRelease(static_cast<JS::Stencil*>(v.toPrivate()));
}

const JSClassOps kScriptHolderOps = {
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, ScriptHolderFinalize, nullptr, nullptr,
};

const JSClass kScriptHolderClass = {
    "SMScript",
    JSCLASS_HAS_RESERVED_SLOTS(4) | JSCLASS_FOREGROUND_FINALIZE,
    &kScriptHolderOps,
};

// code cache 的格式：魔數、版本字串長度與內容、原始碼長度，後面接 SpiderMonkey 的 stencil XDR。
constexpr uint32_t kCacheMagic = 0x534d4343;  // 'SMCC'

struct OriginInfo {
    JS::UniqueChars filename;
    unsigned line = 1;
    unsigned column = 1;
    bool muted = false;
    bool ok = true;
};

OriginInfo ReadOrigin(JSContext* cx, const ScriptOrigin* origin) {
    OriginInfo info;
    if (!origin) return info;
    if (origin->resource_name_) {
        JS::RootedValue name(cx, *Slot(origin->resource_name_));
        if (!name.isNullOrUndefined()) {
            JS::RootedString s(cx, JS::ToString(cx, name));
            if (!s) {
                info.ok = false;
                return info;
            }
            info.filename = JS_EncodeStringToUTF8(cx, s);
        }
    }
    info.line = static_cast<unsigned>(origin->resource_line_offset_ + 1);
    info.column = static_cast<unsigned>(origin->resource_column_offset_ + 1);
    info.muted = origin->is_opaque_;
    return info;
}

// 沒有落單的代理字元
bool IsWellFormedUtf16(const char16_t* c, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if ((c[i] & 0xF800) != 0xD800) continue;
        if ((c[i] & 0xFC00) != 0xD800 || i + 1 >= n || (c[i + 1] & 0xFC00) != 0xDC00) return false;
        i++;
    }
    return true;
}

// 要編譯的原始碼。能用 UTF-8 就用：引擎會留著原始碼（toString、延遲編譯），UTF-8 對一般腳本只要一半的記憶體，
// 解析也快；行、欄的算法兩種編碼相同。含孤立代理字元時 UTF-8 表示不了，改用 UTF-16。
class ScriptSourceText {
  public:
    explicit ScriptSourceText(JSContext* cx) : cx_(cx), two_byte_(cx) {}

    bool Init(const String* src) {
        JS::RootedString s(cx_, Slot(src)->toString());
        length_ = JS_GetStringLength(s);
        JSLinearString* lin = JS_EnsureLinearString(cx_, s);
        if (!lin) return false;
        bool well_formed = true;
        size_t bytes = 0;
        {
            JS::AutoCheckCannotGC nogc;
            if (!JS::LinearStringHasLatin1Chars(lin)) {
                const char16_t* c = JS::GetTwoByteLinearStringChars(nogc, lin);
                well_formed = IsWellFormedUtf16(c, length_);
            }
            bytes = JS::GetDeflatedUTF8StringLength(lin);
        }
        if (!well_formed) {
            if (!two_byte_.initTwoByte(cx_, s)) return false;
            mozilla::Range<const char16_t> r = two_byte_.twoByteRange();
            is_utf8_ = false;
            return utf16.init(cx_, r.begin().get(), r.length(), JS::SourceOwnership::Borrowed);
        }
        // 緩衝區交給引擎保管，不用再複製一次
        char* buf = js_pod_malloc<char>(bytes ? bytes : 1);
        if (!buf) {
            JS_ReportOutOfMemory(cx_);
            return false;
        }
        JS::DeflateStringToUTF8Buffer(lin, mozilla::Span<char>(buf, bytes));
        return utf8.init(cx_, reinterpret_cast<mozilla::Utf8Unit*>(buf), bytes, JS::SourceOwnership::TakeOwnership);
    }

    bool is_utf8() const { return is_utf8_; }
    size_t length() const { return length_; }  // UTF-16 長度

    JS::SourceText<mozilla::Utf8Unit> utf8;
    JS::SourceText<char16_t> utf16;

  private:
    JSContext* cx_;
    JS::AutoStableStringChars two_byte_;
    size_t length_ = 0;
    bool is_utf8_ = true;
};

const char* kVersion = "SpiderMonkey " SM_VERSION_STRING;

bool DecodeCache(JSContext* cx, const JS::CompileOptions& opts, const ScriptCompilerCachedData* cached,
                 size_t source_len, RefPtr<JS::Stencil>* out) {
    const uint8_t* p = cached->data;
    size_t n = static_cast<size_t>(cached->length);
    size_t vlen = strlen(kVersion);
    size_t header = 4 + 4 + vlen + 8;
    if (n < header) return false;
    uint32_t magic, len;
    memcpy(&magic, p, 4);
    memcpy(&len, p + 4, 4);
    if (magic != kCacheMagic || len != vlen || memcmp(p + 8, kVersion, vlen) != 0) return false;
    uint64_t slen;
    memcpy(&slen, p + 8 + vlen, 8);
    if (slen != source_len) return false;
    JS::DecodeOptions dopts(opts);
    JS::TranscodeRange range(p + header, n - header);
    JS::TranscodeResult r = JS::DecodeStencil(cx, dopts, range, getter_AddRefs(*out));
    if (r != JS::TranscodeResult::Ok) {
        if (JS_IsExceptionPending(cx)) JS_ClearPendingException(cx);
        return false;
    }
    return true;
}

JSObject* WrapScript(JSContext* cx, JSScript* script, JS::Stencil* stencil, size_t source_len) {
    JS::RootedScript rs(cx, script);
    JSObject* holder = JS_NewObjectWithGivenProto(cx, &kScriptHolderClass, nullptr);
    if (!holder) return nullptr;
    JS::SetReservedSlot(holder, 0, JS::PrivateGCThingValue(reinterpret_cast<js::gc::Cell*>(rs.get())));
    if (stencil) {
        JS::StencilAddRef(stencil);
        JS::SetReservedSlot(holder, 1, JS::PrivateValue(stencil));
    }
    JS::SetReservedSlot(holder, 2, JS::NumberValue(static_cast<double>(source_len)));
    return holder;
}

JSScript* ScriptOfHolder(JSObject* holder) {
    JS::Value v = JS::GetReservedSlot(holder, 0);
    return reinterpret_cast<JSScript*>(v.toGCThing());
}

// 產生 code cache 用的 Stencil：有就用現成的，沒有就拿原始碼再編一次（全部函式都編好，載入後不用再解析）
RefPtr<JS::Stencil> CacheStencil(JSContext* cx, JSObject* holder_obj) {
    JS::RootedObject holder(cx, holder_obj);
    JS::Value sv = JS::GetReservedSlot(holder, 1);
    if (!sv.isUndefined()) return static_cast<JS::Stencil*>(sv.toPrivate());
    JS::RootedValue src(cx, JS::GetReservedSlot(holder, 3));
    if (!src.isString()) return nullptr;
    JS::RootedScript script(cx, ScriptOfHolder(holder));
    JS::CompileOptions opts(cx);
    opts.setFileAndLine(JS_GetScriptFilename(script), JS_GetScriptBaseLineNumber(cx, script));
    opts.setEagerDelazificationStrategy(JS::DelazificationOption::ParseEverythingEagerly);
    ScriptSourceText text(cx);
    if (!text.Init(reinterpret_cast<const String*>(src.address()))) return nullptr;
    return text.is_utf8() ? JS::CompileGlobalScriptToStencil(cx, opts, text.utf8)
                          : JS::CompileGlobalScriptToStencil(cx, opts, text.utf16);
}

Script* CompileScript(const Context* context, const String* src, const ScriptOrigin* origin,
                      ScriptCompilerCachedData* cached, CompileOptions options, bool keep_source) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(context));
    if (call.blocked) return nullptr;
    JSContext* cx = iso->cx;
    OriginInfo info = ReadOrigin(cx, origin);
    if (!info.ok) {
        call.Failed();
        return nullptr;
    }
    JS::CompileOptions opts(cx);
    opts.setFileAndLine(info.filename ? info.filename.get() : "", info.line);
    opts.setColumn(JS::ColumnNumberOneOrigin(info.column));
    opts.setMutedErrors(info.muted);
    if (options == kEagerCompile) opts.setEagerDelazificationStrategy(JS::DelazificationOption::ParseEverythingEagerly);

    RefPtr<JS::Stencil> stencil;
    if (options == kConsumeCodeCache && cached) {
        size_t length = JS_GetStringLength(Slot(src)->toString());
        if (!DecodeCache(cx, opts, cached, length, &stencil)) cached->rejected = true;
    }
    JS::RootedScript script(cx);
    if (stencil) {
        JS::InstantiateOptions iopts(opts);
        script = JS::InstantiateGlobalStencil(cx, iopts, stencil);
    } else {
        // 一般腳本直接編，不留 Stencil（它跟編好的腳本一樣大，只有產生 code cache 時要用）
        ScriptSourceText text(cx);
        if (!text.Init(src)) {
            call.Failed();
            return nullptr;
        }
        script = text.is_utf8() ? JS::Compile(cx, opts, text.utf8) : JS::Compile(cx, opts, text.utf16);
    }
    if (!script) {
        call.Failed();
        return nullptr;
    }
    // 動態 import() 的 referrer：一般 script 的 private 放檔名（模組放 ModuleInfo）
    if (origin && origin->resource_name_ && Slot(origin->resource_name_)->isString()) {
        JS::SetScriptPrivate(script, *Slot(origin->resource_name_));
    }
    JS::RootedObject holder(cx, WrapScript(cx, script, stencil, JS_GetStringLength(Slot(src)->toString())));
    if (!holder) {
        call.Failed();
        return nullptr;
    }
    // 只有 ScriptCompiler::Compile 編的（呼叫端可能會要 code cache）才留住原始碼
    if (!stencil && keep_source) JS::SetReservedSlot(holder, 3, *Slot(src));
    return const_cast<Script*>(LocalObj<Script>(iso, holder));
}

JSObject* ModuleOf(const void* handle) { return ObjOf(handle); }

}  // namespace

extern "C" {

Script* v8__Script__Compile(const Context* context, const String* src, const ScriptOrigin* origin) {
    return CompileScript(context, src, origin, nullptr, kNoCompileOptions, JS_GetStringLength(Slot(src)->toString()) < 1024);
}

Value* v8__Script__Run(const Script* script, const Context* context) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(context));
    if (call.blocked) return nullptr;
    JSContext* cx = iso->cx;
    JS::RootedScript s(cx, ScriptOfHolder(ObjOf(script)));
    JS::RootedValue rval(cx);
    if (!JS_ExecuteScript(cx, s, &rval)) {
        call.Failed();
        return nullptr;
    }
    return const_cast<Value*>(Local<Value>(iso, rval));
}

const UnboundScript* v8__Script__GetUnboundScript(const Script* script) {
    return reinterpret_cast<const UnboundScript*>(script);
}

ScriptCompilerCachedData* v8__ScriptCompiler__CachedData__NEW(const uint8_t* data, int length) {
    auto* d = js_new<ScriptCompilerCachedData>();
    d->data = data;
    d->length = length;
    d->rejected = false;
    d->buffer_policy = BufferNotOwned;
    return d;
}

void v8__ScriptCompiler__CachedData__DELETE(ScriptCompilerCachedData* self) {
    if (!self) return;
    if (self->buffer_policy == BufferOwned) free(const_cast<uint8_t*>(self->data));
    js_delete(self);
}

ScriptCompilerCachedData* v8__ScriptCompiler__CreateCodeCache(const UnboundScript* unbound) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JSObject* holder = ObjOf(unbound);
    JSAutoRealm ar(cx, iso->first_global.get());
    RefPtr<JS::Stencil> stencil = CacheStencil(cx, holder);
    if (!stencil) {
        if (JS_IsExceptionPending(cx)) JS_ClearPendingException(cx);
        return nullptr;
    }
    JS::TranscodeBuffer buf;
    if (JS::EncodeStencil(cx, stencil.get(), buf) != JS::TranscodeResult::Ok) {
        if (JS_IsExceptionPending(cx)) JS_ClearPendingException(cx);
        return nullptr;
    }
    size_t vlen = strlen(kVersion);
    size_t header = 4 + 4 + vlen + 8;
    size_t total = header + buf.length();
    auto* out = static_cast<uint8_t*>(malloc(total));
    if (!out) return nullptr;
    uint32_t magic = kCacheMagic, len = static_cast<uint32_t>(vlen);
    memcpy(out, &magic, 4);
    memcpy(out + 4, &len, 4);
    memcpy(out + 8, kVersion, vlen);
    uint64_t slen = static_cast<uint64_t>(JS::GetReservedSlot(holder, 2).toNumber());
    memcpy(out + 8 + vlen, &slen, 8);
    memcpy(out + header, buf.begin(), buf.length());
    auto* d = js_new<ScriptCompilerCachedData>();
    d->data = out;
    d->length = static_cast<int>(total);
    d->rejected = false;
    d->buffer_policy = BufferOwned;
    return d;
}

void v8__ScriptCompiler__Source__CONSTRUCT2(const String* src, const ScriptOrigin* origin,
                                            ScriptCompilerCachedData* cached_data, ScriptCompilerSource* out) {
    out->source_string = src;
    if (origin) out->origin = *origin;
    else v8__ScriptOrigin__CONSTRUCT(&out->origin, nullptr);
    out->cached_data = cached_data;
}

void v8__ScriptCompiler__Source__DESTRUCT(ScriptCompilerSource* self) {
    v8__ScriptCompiler__CachedData__DELETE(self->cached_data);
    self->cached_data = nullptr;
}

Script* v8__ScriptCompiler__Compile(const Context* context, ScriptCompilerSource* source, CompileOptions options,
                                    NoCacheReason) {
    return CompileScript(context, source->source_string, &source->origin, source->cached_data, options, true);
}

const Module* v8__ScriptCompiler__CompileModule(Isolate* iso, ScriptCompilerSource* source, CompileOptions,
                                                NoCacheReason) {
    JSContext* cx = iso->cx;
    JSObject* global = JS::CurrentGlobalOrNull(cx);
    if (!global) global = iso->first_global.get();
    JsCall call(iso, global);
    if (call.blocked) return nullptr;
    OriginInfo info = ReadOrigin(cx, &source->origin);
    if (!info.ok) {
        call.Failed();
        return nullptr;
    }
    JS::CompileOptions opts(cx);
    opts.setFileAndLine(info.filename ? info.filename.get() : "", info.line);
    opts.setColumn(JS::ColumnNumberOneOrigin(info.column));
    opts.setMutedErrors(info.muted);
    ScriptSourceText text(cx);
    if (!text.Init(source->source_string)) {
        call.Failed();
        return nullptr;
    }
    JS::RootedObject module(cx, text.is_utf8() ? JS::CompileModule(cx, opts, text.utf8) : JS::CompileModule(cx, opts, text.utf16));
    if (!module) {
        call.Failed();
        return nullptr;
    }
    JSString* fname = nullptr;
    if (source->origin.resource_name_ && Slot(source->origin.resource_name_)->isString())
        fname = Slot(source->origin.resource_name_)->toString();
    RegisterModule(iso, module, fname);
    return LocalObj<Module>(iso, module);
}

int v8__Module__ScriptId(const Module* self) {
    ModuleInfo* info = InfoOfModule(ModuleOf(self));
    return info ? info->id : 0;
}

const FixedArray* v8__Module__GetModuleRequests(const Module* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject module(cx, ModuleOf(self));
    JSAutoRealm ar(cx, module);
    JS::RootedObject arr(cx, JS::NewArrayObject(cx, 0));
    if (!arr) return nullptr;
    // 已經連結過的模組不會再呼叫 hook：記錄模式只對還沒載入的模組有效
    if (!JS::ModuleIsLinked(module)) {
        bool prev = iso->recording;
        iso->recording = true;
        iso->recorded_requests = arr;
        bool ok = JS::LoadRequestedModules(cx, module, JS::UndefinedHandleValue, LoadResolved, LoadRejected);
        iso->recording = prev;
        iso->recorded_requests = nullptr;
        iso->load_failed = false;
        iso->load_error = JS::UndefinedValue();
        if (!ok && JS_IsExceptionPending(cx)) JS_ClearPendingException(cx);
    }
    return LocalObj<FixedArray>(iso, arr);
}

void v8__Module__InstantiateModule(const Module* self, const Context* ctx, ResolveModuleCallback cb, MaybeBool* out) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return SetMaybe(out, false, false);
    JSContext* cx = iso->cx;
    JS::RootedObject module(cx, ModuleOf(self));
    ResolveModuleCallback prev_cb = iso->resolve_cb;
    const Context* prev_ctx = iso->resolve_ctx;
    iso->resolve_cb = cb;
    iso->resolve_ctx = ctx;
    iso->load_failed = false;
    bool ok = JS::LoadRequestedModules(cx, module, JS::UndefinedHandleValue, LoadResolved, LoadRejected);
    if (ok && iso->load_failed) {
        JS::RootedValue err(cx, iso->load_error.get());
        JS_SetPendingException(cx, err);
        ok = false;
    }
    iso->load_failed = false;
    iso->load_error = JS::UndefinedValue();
    if (ok) ok = JS::ModuleLink(cx, module);
    iso->resolve_cb = prev_cb;
    iso->resolve_ctx = prev_ctx;
    if (!ok) call.Failed();
    SetMaybe(out, ok, ok);
}

const Value* v8__Module__Evaluate(const Module* self, const Context* ctx) {
    Isolate* iso = Cur();
    JsCall call(iso, GlobalOf(ctx));
    if (call.blocked) return nullptr;
    JSContext* cx = iso->cx;
    JS::RootedObject module(cx, ModuleOf(self));
    JS::RootedValue rval(cx);
    if (!JS::ModuleEvaluate(cx, module, &rval)) {
        call.Failed();
        return nullptr;
    }
    return Local<Value>(iso, rval);
}

Value* v8__Module__GetModuleNamespace(const Module* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject module(cx, ModuleOf(self));
    JSAutoRealm ar(cx, module);
    JS::RootedObject ns(cx, JS::GetModuleNamespace(cx, module));
    if (!ns) {
        JS_ClearPendingException(cx);
        return nullptr;
    }
    return const_cast<Value*>(LocalObj<Value>(iso, ns));
}

const String* v8__ModuleRequest__GetSpecifier(const ModuleRequest* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject req(cx, ObjOf(self));
    if (!req) return nullptr;
    JSAutoRealm ar(cx, req);
    JSString* s = JS::GetModuleRequestSpecifier(cx, req);
    if (!s) {
        JS_ClearPendingException(cx);
        return nullptr;
    }
    return LocalStr<String>(iso, s);
}

// ---------------------------------------------------------------- 呼叫堆疊

const StackTrace* v8__StackTrace__CurrentStackTrace__STATIC(Isolate* iso, int frame_limit) {
    JSContext* cx = iso->cx;
    AutoRealmIfNeeded ar(iso);
    JS::RootedObject stack(cx);
    unsigned limit = frame_limit > 0 ? static_cast<unsigned>(frame_limit) : 0;
    if (!JS::CaptureCurrentStack(cx, &stack, JS::StackCapture(JS::MaxFrames(limit ? limit : 1)))) {
        JS_ClearPendingException(cx);
        return nullptr;
    }
    JS::RootedObject arr(cx, JS::NewArrayObject(cx, 0));
    if (!arr) return nullptr;
    JS::RootedObject frame(cx, stack);
    uint32_t n = 0;
    while (frame && n < limit) {
        JS::RootedValue fv(cx, JS::ObjectValue(*frame));
        if (!JS_SetElement(cx, arr, n++, fv)) return nullptr;
        JS::RootedObject parent(cx);
        if (JS::GetSavedFrameParent(cx, nullptr, frame, &parent, JS::SavedFrameSelfHosted::Exclude) !=
            JS::SavedFrameResult::Ok)
            break;
        frame = parent;
    }
    return LocalObj<StackTrace>(iso, arr);
}

int v8__StackTrace__GetFrameCount(const StackTrace* self) {
    return static_cast<int>(v8__Array__Length(reinterpret_cast<const Array*>(self)));
}

const StackFrame* v8__StackTrace__GetFrame(const StackTrace* self, Isolate*, uint32_t idx) {
    return reinterpret_cast<const StackFrame*>(v8__FixedArray__Get(reinterpret_cast<const FixedArray*>(self), static_cast<int>(idx)));
}

const String* v8__StackFrame__GetFunctionName(const StackFrame* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject frame(cx, ObjOf(self));
    JSAutoRealm ar(cx, frame);
    JS::RootedString name(cx);
    if (JS::GetSavedFrameFunctionDisplayName(cx, nullptr, frame, &name, JS::SavedFrameSelfHosted::Exclude) !=
            JS::SavedFrameResult::Ok ||
        !name)
        return nullptr;
    return LocalStr<String>(iso, name);
}

const String* v8__StackFrame__GetScriptName(const StackFrame* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject frame(cx, ObjOf(self));
    JSAutoRealm ar(cx, frame);
    JS::RootedString name(cx);
    if (JS::GetSavedFrameSource(cx, nullptr, frame, &name, JS::SavedFrameSelfHosted::Exclude) != JS::SavedFrameResult::Ok ||
        !name || JS_GetStringLength(name) == 0)
        return nullptr;
    return LocalStr<String>(iso, name);
}

int v8__StackFrame__GetScriptId(const StackFrame* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject frame(cx, ObjOf(self));
    JSAutoRealm ar(cx, frame);
    uint32_t id = 0;
    if (JS::GetSavedFrameSourceId(cx, nullptr, frame, &id, JS::SavedFrameSelfHosted::Exclude) != JS::SavedFrameResult::Ok)
        return 0;
    return static_cast<int>(id);
}

int v8__StackFrame__GetLineNumber(const StackFrame* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject frame(cx, ObjOf(self));
    JSAutoRealm ar(cx, frame);
    uint32_t line = 0;
    if (JS::GetSavedFrameLine(cx, nullptr, frame, &line, JS::SavedFrameSelfHosted::Exclude) != JS::SavedFrameResult::Ok)
        return 0;
    return static_cast<int>(line);
}

int v8__StackFrame__GetColumn(const StackFrame* self) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JS::RootedObject frame(cx, ObjOf(self));
    JSAutoRealm ar(cx, frame);
    JS::TaggedColumnNumberOneOrigin col;
    if (JS::GetSavedFrameColumn(cx, nullptr, frame, &col, JS::SavedFrameSelfHosted::Exclude) != JS::SavedFrameResult::Ok)
        return 0;
    return static_cast<int>(col.oneOriginValue());
}

// ---------------------------------------------------------------- inspector（空實作）

int v8__inspector__executionContextId(const Context*) { return 1; }
RemoteObject* v8_inspector__Session__wrapObject(InspectorSession*, Isolate*, const Context*, const Value*, const char*,
                                                usize, bool) {
    return nullptr;
}
void v8_inspector__RemoteObject__DELETE(RemoteObject*) {}
bool v8_inspector__RemoteObject__hasSubtype(RemoteObject*) { return false; }
bool v8_inspector__RemoteObject__hasClassName(RemoteObject*) { return false; }
bool v8_inspector__RemoteObject__hasDescription(RemoteObject*) { return false; }
bool v8_inspector__RemoteObject__hasObjectId(RemoteObject*) { return false; }
bool v8_inspector__RemoteObject__getType(RemoteObject*, const void*, CZigString*) { return false; }
bool v8_inspector__RemoteObject__getSubtype(RemoteObject*, const void*, CZigString*) { return false; }
bool v8_inspector__RemoteObject__getClassName(RemoteObject*, const void*, CZigString*) { return false; }
bool v8_inspector__RemoteObject__getDescription(RemoteObject*, const void*, CZigString*) { return false; }
bool v8_inspector__RemoteObject__getObjectId(RemoteObject*, const void*, CZigString*) { return false; }

// ---------------------------------------------------------------- SpiderMonkey 專用

const char* sm__Version(void) { return kVersion; }

void sm__SetHiddenScriptFilter(sm__ScriptFilter filter) { js::gHiddenScriptFilter = filter; }

const Object* sm__Undetectable__New(const Context* ctx, const char* class_name, const Function* lookup, const Function* keys) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JSAutoRealm ar(cx, GlobalOf(ctx));
    static JSClass clasp = PROXY_CLASS_DEF("HTMLAllCollection", JSCLASS_HAS_RESERVED_SLOTS(2) | JSCLASS_EMULATES_UNDEFINED);
    clasp.name = class_name;  // 呼叫端給靜態字串
    JS::RootedObject expando(cx, JS_NewObjectWithGivenProto(cx, nullptr, nullptr));
    JS::RootedObject proto(cx, JS::GetRealmObjectPrototype(cx));
    if (!expando || !proto) return nullptr;
    JS::RootedValue priv(cx, JS::ObjectValue(*expando));
    js::ProxyOptions options;
    options.setClass(&clasp);
    JS::RootedObject obj(cx, js::NewProxyObject(cx, &kUndetectableHandler, priv, proto, options));
    if (!obj) {
        OnFailure(iso);
        return nullptr;
    }
    js::SetProxyReservedSlot(obj, 0, *Slot(lookup));
    js::SetProxyReservedSlot(obj, 1, keys ? *Slot(keys) : JS::UndefinedValue());
    return LocalObj<Object>(iso, obj);
}

bool sm__Isolate__MarkEvalSource(Isolate* iso, const Object* object, const String* code) {
    JSContext* cx = iso->cx;
    AutoRealmIfNeeded ar(iso);
    if (!iso->eval_sources) iso->eval_sources = JS::NewWeakMapObject(cx);
    JS::RootedObject map(cx, iso->eval_sources.get());
    JS::RootedValue key(cx, *Slot(object)), val(cx, *Slot(code));
    if (map && JS::SetWeakMapEntry(cx, map, key, val)) return true;
    OnFailure(iso);
    return false;
}

bool sm__Error__Location(const Value* error, const Context* ctx, const String** filename, uint32_t* line, uint32_t* column) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    if (!Slot(error)->isObject()) return false;
    JSAutoRealm ar(cx, GlobalOf(ctx));
    JS::RootedObject obj(cx, &Slot(error)->toObject());
    JS::BorrowedErrorReport report(cx);
    if (!JS_ErrorFromException(cx, obj, report)) return false;
    const char* name = report->filename ? report->filename.c_str() : "";
    *filename = v8__String__NewFromUtf8(iso, name, kNormal, -1);
    *line = report->lineno;
    *column = report->column.oneOriginValue();
    return *filename != nullptr;
}

bool sm__Isolate__DumpHeap(Isolate* iso, const char* path) {
    FILE* f = fopen(path, "w");
    if (!f) return false;
    js::DumpHeap(iso->cx, f, js::CollectNurseryBeforeDump);
    fclose(f);
    return true;
}

bool sm__Object__IsSame(const Object* a, const Object* b) { return ObjOf(a) != nullptr && ObjOf(a) == ObjOf(b); }

bool sm__Object__SetImmutablePrototype(const Context* ctx, const Object* object) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JSObject* raw = ObjOf(object);
    if (!raw) return false;
    JSAutoRealm ar(cx, GlobalOf(ctx));
    JS::RootedObject obj(cx, raw);
    bool succeeded = false;
    if (!JS_SetImmutablePrototype(cx, obj, &succeeded)) {
        OnFailure(iso);
        return false;
    }
    return succeeded;
}

void sm__Isolate__SetJobData(Isolate* iso, const Object* data) { iso->job_data = data ? ObjOf(data) : nullptr; }

void sm__Isolate__SetJobCallback(Isolate* iso, sm__JobCallback callback) { iso->job_cb = callback; }

void sm__Isolate__SetPromiseRejectCallback(Isolate* iso, sm__PromiseRejectCallback callback) {
    iso->reject_cb = callback;
    JS::SetPromiseRejectionTrackerCallback(iso->cx, callback ? RejectionTracker : nullptr, iso);
}

void sm__Isolate__GC(Isolate* iso, bool shrinking) {
    if (shrinking) {
        JS::PrepareForFullGC(iso->cx);
        JS::NonIncrementalGC(iso->cx, JS::GCOptions::Shrink, JS::GCReason::API);
    } else {
        JS_GC(iso->cx);
    }
}

// ---- 記錄用的文字
}  // extern "C"

namespace {

// 最多展開這麼深／這麼多個元素
constexpr int kDisplayDepth = 4;
constexpr uint32_t kDisplayItems = 100;

bool AppendUtf8(JSContext* cx, JS::HandleString s, js::Vector<char, 256, js::SystemAllocPolicy>& out) {
    JS::UniqueChars chars = JS_EncodeStringToUTF8(cx, s);
    if (!chars) return false;
    return out.append(chars.get(), strlen(chars.get()));
}

bool AppendText(const char* s, js::Vector<char, 256, js::SystemAllocPolicy>& out) { return out.append(s, strlen(s)); }

// 資料屬性的值；存取器、Proxy 不碰，回傳 undefined
bool PlainData(JSContext* cx, JS::HandleObject obj, const char* name, JS::MutableHandleValue out) {
    out.setUndefined();
    JS::RootedObject o(cx, obj);
    for (int i = 0; o && i < 16; i++) {
        if (js::IsProxy(o)) return true;
        JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(cx);
        if (!JS_GetOwnPropertyDescriptor(cx, o, name, &desc)) return false;
        if (desc.isSome()) {
            if (desc->isDataDescriptor()) out.set(desc->value());
            return true;
        }
        if (!JS_GetPrototype(cx, o, &o)) return false;
    }
    return true;
}

bool Display(JSContext* cx, JS::HandleValue v, int depth, js::Vector<char, 256, js::SystemAllocPolicy>& out) {
    if (!v.isObject()) {
        JS::RootedString s(cx);
        if (v.isSymbol()) {
            JS::RootedSymbol sym(cx, v.toSymbol());
            JS::RootedString desc(cx, JS::GetSymbolDescription(cx, sym));
            return AppendText("Symbol(", out) && (!desc || AppendUtf8(cx, desc, out)) && AppendText(")", out);
        }
        s = JS::ToString(cx, v);
        return s && AppendUtf8(cx, s, out);
    }
    JS::RootedObject obj(cx, &v.toObject());
    if (js::IsProxy(obj)) return AppendText("[object Proxy]", out);
    js::ESClass cls;
    if (!JS::GetBuiltinClass(cx, obj, &cls)) return false;
    JS::RootedString text(cx);
    switch (cls) {
        case js::ESClass::Array: {
            uint32_t n = 0;
            if (!JS::GetArrayLength(cx, obj, &n)) return false;
            if (depth >= kDisplayDepth) return AppendText("[…]", out);
            for (uint32_t i = 0; i < n && i < kDisplayItems; i++) {
                if (i && !AppendText(",", out)) return false;
                JS::RootedId id(cx, JS::PropertyKey::Int(static_cast<int32_t>(i)));
                JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(cx);
                if (!JS_GetOwnPropertyDescriptorById(cx, obj, id, &desc)) return false;
                if (desc.isNothing() || !desc->isDataDescriptor()) continue;
                JS::RootedValue item(cx, desc->value());
                if (!item.isNullOrUndefined() && !Display(cx, item, depth + 1, out)) return false;
            }
            return n <= kDisplayItems || AppendText(",…", out);
        }
        case js::ESClass::Boolean:
        case js::ESClass::Number:
        case js::ESClass::String:
        case js::ESClass::BigInt: {
            JS::RootedValue prim(cx);
            return js::Unbox(cx, obj, &prim) && Display(cx, prim, depth, out);
        }
        case js::ESClass::Error: {
            JS::RootedValue name(cx), msg(cx);
            if (!PlainData(cx, obj, "name", &name) || !PlainData(cx, obj, "message", &msg)) return false;
            JS::RootedString n(cx, name.isString() ? name.toString() : nullptr), m(cx, msg.isString() ? msg.toString() : nullptr);
            if (n ? !AppendUtf8(cx, n, out) : !AppendText("Error", out)) return false;
            return !m || JS_GetStringLength(m) == 0 || (AppendText(": ", out) && AppendUtf8(cx, m, out));
        }
        case js::ESClass::RegExp:
            text = JS::GetRegExpSource(cx, obj);
            return text && AppendText("/", out) && AppendUtf8(cx, text, out) && AppendText("/", out);
        case js::ESClass::Date: {
            double t = 0;
            if (!js::DateGetMsecSinceEpoch(cx, obj, &t)) return false;
            char buf[48];
            snprintf(buf, sizeof(buf), "Date(%.0f)", t);
            return AppendText(buf, out);
        }
        case js::ESClass::Function: {
            JS::RootedFunction fun(cx, JS_GetObjectFunction(obj));
            text = fun ? JS_DecompileFunction(cx, fun) : nullptr;
            return text ? AppendUtf8(cx, text, out) : AppendText("[object Function]", out);
        }
        default: {
            JS::RootedValue tag(cx);
            JS::RootedObject o(cx, obj);
            JS::RootedId id(cx, JS::PropertyKey::Symbol(JS::GetWellKnownSymbol(cx, JS::SymbolCode::toStringTag)));
            for (int i = 0; o && i < 16 && !js::IsProxy(o); i++) {
                JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(cx);
                if (!JS_GetOwnPropertyDescriptorById(cx, o, id, &desc)) return false;
                if (desc.isSome()) {
                    if (desc->isDataDescriptor()) tag = desc->value();
                    break;
                }
                if (!JS_GetPrototype(cx, o, &o)) return false;
            }
            JS::RootedString t(cx, tag.isString() ? tag.toString() : nullptr);
            return AppendText("[object ", out) && (t ? AppendUtf8(cx, t, out) : AppendText("Object", out)) && AppendText("]", out);
        }
    }
}

}  // namespace

extern "C" {

const String* sm__Value__ToDisplayString(const Value* value, const Context* ctx) {
    Isolate* iso = Cur();
    JSContext* cx = iso->cx;
    JSAutoRealm ar(cx, GlobalOf(ctx));
    // 可能在處理例外的途中呼叫：先收起來，做完放回去
    JS::RootedValue saved(cx);
    bool had = JS_IsExceptionPending(cx) && JS_GetPendingException(cx, &saved);
    if (had) JS_ClearPendingException(cx);
    js::Vector<char, 256, js::SystemAllocPolicy> out;
    JS::RootedString s(cx);
    if (Display(cx, H(value), 0, out)) s = JS_NewStringCopyUTF8N(cx, JS::UTF8Chars(out.begin(), out.length()));
    if (JS_IsExceptionPending(cx)) JS_ClearPendingException(cx);
    if (had) JS_SetPendingException(cx, saved);
    return LocalStr<String>(iso, s);
}

size_t sm__Isolate__HandleCount(Isolate* iso) { return iso->arena.Count(); }

}  // extern "C"
