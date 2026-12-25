// binding.h - SpiderMonkey 的 C 介面，函式名稱與型別沿用 Zig 生態常見的 V8 C binding（`v8__*`）。
//
// 目的：透過這組 `v8__*` 函式使用 JS 引擎的程式，換成這份標頭與 libc_sm 歸檔就能改跑
// SpiderMonkey，不用改呼叫端。只收常用的子集，再加幾個 SpiderMonkey 專用的 `sm__*` 函式（版本、GC）。
//
// 跟 V8 的差異（實作見 binding.cpp 開頭的說明）：
// - handle 是指向 isolate 內 handle 區的 JS::Value 槽位；FunctionTemplate／ObjectTemplate 是 C++ 物件指標。
// - HandleScope、TryCatch、ScriptOrigin、ScriptCompilerSource 的欄位是本實作自己的，
//   呼叫端只能原地建立、不能讀寫內部欄位（ScriptCompilerCachedData 的 data／length／rejected 例外）。

#ifndef ZIG_SPIDERMONKEY_BINDING_H
#define ZIG_SPIDERMONKEY_BINDING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uintptr_t usize;

// ---------------------------------------------------------------- 型別
typedef struct Data Data;
typedef struct ArrayBufferAllocator ArrayBufferAllocator;
typedef struct Isolate Isolate;
typedef struct StackTrace StackTrace;
typedef struct StackFrame StackFrame;
typedef struct FixedArray FixedArray;
typedef struct Data Module;
typedef struct Data ModuleRequest;
typedef struct FunctionTemplate FunctionTemplate;
typedef struct ObjectTemplate ObjectTemplate;
typedef struct Template Template;
typedef struct Data Context;
typedef struct Data Signature;
typedef struct Data Script;
typedef struct Data UnboundScript;
typedef struct MicrotaskQueue MicrotaskQueue;
typedef struct Platform Platform;
typedef struct BackingStore BackingStore;

typedef Data Value;
typedef Value Object;
typedef Value String;
typedef Value Function;
typedef Value Number;
typedef Value Primitive;
typedef Value Integer;
typedef Value BigInt;
typedef Value Array;
typedef Value Uint8Array;
typedef Value ArrayBuffer;
typedef Value ArrayBufferView;
typedef Value Symbol;
typedef Value Boolean;
typedef Value Promise;
typedef Value Name;
typedef Value PromiseResolver;

typedef enum CompileOptions {
    kNoCompileOptions = 0,
    kConsumeCodeCache = 1,
    kEagerCompile = 2,
} CompileOptions;

typedef enum NoCacheReason {
    kNoCacheNoReason = 0,
} NoCacheReason;

typedef enum PropertyAttribute {
    None = 0,
    ReadOnly = 1 << 0,
    DontEnum = 1 << 1,
    DontDelete = 1 << 2,
} PropertyAttribute;

typedef enum MicrotasksPolicy { kExplicit, kScoped, kAuto } MicrotasksPolicy;

typedef enum NewStringType { kNormal, kInternalized } NewStringType;

// String::WriteUtf8 的旗標（同 V8 14 的 String::WriteFlags）
typedef enum WriteOptions {
    NO_OPTIONS = 0,
    NULL_TERMINATE = 1,
    REPLACE_INVALID_UTF8 = 2,
} WriteOptions;

typedef struct SharedPtr {
    usize a;
    usize b;
} SharedPtr;

typedef struct MaybeF64 {
    bool has_value;
    double value;
} MaybeF64;

typedef struct MaybeBool {
    bool has_value;
    bool value;
} MaybeBool;

typedef struct CZigString {
    const char* ptr;
    uint64_t len;
} CZigString;

typedef struct HeapStatistics {
    size_t total_heap_size;
    size_t total_heap_size_executable;
    size_t total_physical_size;
    size_t total_available_size;
    size_t used_heap_size;
    size_t heap_size_limit;
    size_t malloced_memory;
    size_t external_memory;
    size_t peak_malloced_memory;
    bool does_zap_garbage;
    size_t number_of_native_contexts;
    size_t number_of_detached_contexts;
    size_t total_global_handles_size;
    size_t used_global_handles_size;
    uint64_t total_allocated_bytes;
} HeapStatistics;

typedef struct CreateParams {
    ArrayBufferAllocator* array_buffer_allocator;
    // GC heap 的上限；0 表示不設限
    size_t max_heap_bytes;
    void* reserved[6];
} CreateParams;

// 以下幾個結構只能原地建立，欄位是實作內部用的
typedef struct HandleScope {
    Isolate* isolate_;
    usize mark_[3];
} HandleScope;

typedef struct TryCatch {
    Isolate* isolate_;
    struct TryCatch* prev_;
    usize flags_;
    usize reserved_[3];
} TryCatch;

typedef struct ScriptOrigin {
    const Value* resource_name_;
    int resource_line_offset_;
    int resource_column_offset_;
    int script_id_;
    bool is_module_;
    bool is_opaque_;
    bool is_shared_cross_origin_;
} ScriptOrigin;

typedef enum BufferPolicy { BufferNotOwned, BufferOwned } BufferPolicy;

typedef struct ScriptCompilerCachedData {
    const uint8_t* data;
    int length;
    bool rejected;
    BufferPolicy buffer_policy;
} ScriptCompilerCachedData;

typedef struct ScriptCompilerSource {
    const String* source_string;
    ScriptOrigin origin;
    ScriptCompilerCachedData* cached_data;
} ScriptCompilerSource;

typedef struct ReturnValue {
    uintptr_t addr;
} ReturnValue;

typedef struct Global {
    uintptr_t data_ptr;
} Global;

typedef struct v8__ContextConfig {
    const ObjectTemplate* global_template;
    const Value* global_object;
    MicrotaskQueue* microtask_queue;
} v8__ContextConfig;

typedef struct FunctionCallbackInfo FunctionCallbackInfo;
typedef struct PropertyCallbackInfo PropertyCallbackInfo;
typedef void (*FunctionCallback)(const FunctionCallbackInfo*);
typedef void (*AccessorNameGetterCallback)(const Name*, const PropertyCallbackInfo*);
typedef void (*AccessorNameSetterCallback)(const Name*, const Value*, const PropertyCallbackInfo*);

typedef enum SideEffectType {
    kSideEffectType_HasSideEffect = 0,
    kSideEffectType_HasNoSideEffect = 1,
    kSideEffectType_HasSideEffectToReceiver = 2,
} SideEffectType;

typedef enum ConstructorBehavior {
    kConstructorBehavior_Throw = 0,
    kConstructorBehavior_Allow = 1,
} ConstructorBehavior;

typedef struct v8__FunctionTemplateConfig {
    FunctionCallback callback;
    const Value* data;
    const Signature* signature;
    int length;
    ConstructorBehavior behavior;
    SideEffectType side_effect_type;
} v8__FunctionTemplateConfig;

typedef struct WeakCallbackInfo WeakCallbackInfo;
typedef void (*WeakCallback)(const WeakCallbackInfo*);
typedef enum WeakCallbackType { kParameter, kInternalFields, kFinalizer } WeakCallbackType;

typedef Promise* (*HostImportModuleDynamicallyCallback)(Context*, Data*, Value*, String*, FixedArray*);
typedef void (*HostInitializeImportMetaObjectCallback)(Context*, Module*, Data*);
typedef const Module* (*ResolveModuleCallback)(const Context*, const String*, const FixedArray*, const Module*);

// ---------------------------------------------------------------- 引擎
void v8__V8__SetFlagsFromString(const char* str, size_t length);
bool v8__V8__InitializeICU(void);
void v8__V8__InitializePlatform(Platform* platform);
void v8__V8__Initialize(void);
int v8__V8__Dispose(void);
void v8__V8__DisposePlatform(void);

Platform* v8__Platform__NewDefaultPlatform(int thread_pool_size, int idle_task_support);
void v8__Platform__DELETE(Platform* platform);
bool v8__Platform__PumpMessageLoop(Platform* platform, Isolate* isolate, bool wait_for_work);

ArrayBufferAllocator* v8__ArrayBuffer__Allocator__NewDefaultAllocator(void);
void v8__ArrayBuffer__Allocator__DELETE(ArrayBufferAllocator* self);

void v8__Isolate__CreateParams__CONSTRUCT(CreateParams* buf);
Isolate* v8__Isolate__New(CreateParams* params);
void v8__Isolate__Dispose(Isolate* isolate);
void v8__Isolate__Enter(Isolate* isolate);
void v8__Isolate__Exit(Isolate* isolate);
void v8__Isolate__SetMicrotasksPolicy(Isolate* self, MicrotasksPolicy policy);
void v8__Isolate__PerformMicrotaskCheckpoint(Isolate* self);
void v8__Isolate__TerminateExecution(Isolate* self);
const Value* v8__Isolate__ThrowException(Isolate* isolate, const Value* exception);
void v8__Isolate__GetHeapStatistics(Isolate* self, HeapStatistics* stats);
void v8__Isolate__SetHostImportModuleDynamicallyCallback(Isolate* isolate, HostImportModuleDynamicallyCallback callback);
void v8__Isolate__SetHostInitializeImportMetaObjectCallback(Isolate* isolate, HostInitializeImportMetaObjectCallback callback);
const Primitive* v8__Undefined(Isolate* isolate);
const Primitive* v8__Null(Isolate* isolate);

MicrotaskQueue* v8__MicrotaskQueue__New(Isolate* isolate, MicrotasksPolicy policy);
void v8__MicrotaskQueue__EnqueueMicrotaskFunc(MicrotaskQueue* queue, Isolate* isolate, const Function* function);
void v8__MicrotaskQueue__PerformCheckpoint(MicrotaskQueue* queue, Isolate* isolate);

// ---------------------------------------------------------------- context 與 scope
Context* v8__Context__New(Isolate* isolate, const ObjectTemplate* global_tmpl, const Value* global_obj);
Context* v8__Context__New__Config(Isolate* isolate, const v8__ContextConfig* config);
void v8__Context__Enter(const Context* context);
void v8__Context__Exit(const Context* context);
const Object* v8__Context__Global(const Context* self);

void v8__HandleScope__CONSTRUCT(HandleScope* buf, Isolate* isolate);
void v8__HandleScope__DESTRUCT(HandleScope* scope);

void v8__TryCatch__CONSTRUCT(TryCatch* buf, Isolate* isolate);
void v8__TryCatch__DESTRUCT(TryCatch* self);
bool v8__TryCatch__HasCaught(const TryCatch* self);
const Value* v8__TryCatch__Exception(const TryCatch* self);

// ---------------------------------------------------------------- 值
bool v8__Value__IsUndefined(const Value* self);
bool v8__Value__IsNull(const Value* self);
bool v8__Value__IsNullOrUndefined(const Value* self);
bool v8__Value__IsBoolean(const Value* self);
bool v8__Value__IsNumber(const Value* self);
bool v8__Value__IsBigInt(const Value* self);
bool v8__Value__IsString(const Value* self);
bool v8__Value__IsSymbol(const Value* self);
bool v8__Value__IsObject(const Value* self);
bool v8__Value__IsFunction(const Value* self);
bool v8__Value__IsArray(const Value* self);
bool v8__Value__IsArrayBuffer(const Value* self);
bool v8__Value__IsArrayBufferView(const Value* self);
bool v8__Value__IsPromise(const Value* self);
bool v8__Value__BooleanValue(const Value* self, Isolate* isolate);
void v8__Value__NumberValue(const Value* self, const Context* context, MaybeF64* out);
String* v8__Value__ToString(const Value* self, const Context* ctx);

const Object* v8__Object__New(Isolate* isolate);
const Value* v8__Object__Get(const Object* self, const Context* ctx, const Value* key);
const Value* v8__Object__GetIndex(const Object* self, const Context* ctx, uint32_t idx);
void v8__Object__Set(const Object* self, const Context* ctx, const Value* key, const Value* value, MaybeBool* out);
void v8__Object__SetAtIndex(const Object* self, const Context* ctx, uint32_t idx, const Value* value, MaybeBool* out);
void v8__Object__Delete(const Object* self, const Context* ctx, const Value* key, MaybeBool* out);
void v8__Object__DefineOwnProperty(const Object* self, const Context* ctx, const Name* key, const Value* value, PropertyAttribute attr, MaybeBool* out);
const Array* v8__Object__GetOwnPropertyNames(const Object* self, const Context* ctx);
const Value* v8__Object__GetPrototype(const Object* self);
void v8__Object__SetPrototype(const Object* self, const Context* ctx, const Object* prototype, MaybeBool* out);
int v8__Object__InternalFieldCount(const Object* self);
const Data* v8__Object__GetInternalField(const Object* self, int index);
void v8__Object__SetInternalField(const Object* self, int index, const Value* value);
void* v8__Object__GetAlignedPointerFromInternalField(const Object* self, int idx);
void v8__Object__SetAlignedPointerInInternalField(const Object* self, int idx, void* ptr);

String* v8__String__NewFromUtf8(Isolate* isolate, const char* data, NewStringType type, int length);
String* v8__String__NewFromOneByte(Isolate* isolate, const uint8_t* data, NewStringType type, int length);
int v8__String__Length(const String* str);
int v8__String__Utf8Length(const String* str, Isolate* isolate);
size_t v8__String__WriteUtf8(const String* str, Isolate* isolate, const char* buf, size_t len, WriteOptions options);
bool v8__String__ContainsOnlyOneByte(const String* str);
void v8__String__WriteOneByte(const String* str, Isolate* isolate, uint32_t offset, uint32_t length, uint8_t* buffer);

const Symbol* v8__Symbol__GetIterator(Isolate* isolate);
const Symbol* v8__Symbol__GetToStringTag(Isolate* isolate);
const Number* v8__Number__New(Isolate* isolate, double value);
const Integer* v8__Integer__New(Isolate* isolate, int32_t value);
const Boolean* v8__Boolean__New(Isolate* isolate, bool value);

const Array* v8__Array__New(Isolate* isolate, int length);
uint32_t v8__Array__Length(const Array* self);
int v8__FixedArray__Length(const FixedArray* self);
const Data* v8__FixedArray__Get(const FixedArray* self, int idx);

const Value* v8__Function__Call(const Function* self, const Context* context, const Value* recv, int argc, const Value* const argv[]);
const Object* v8__Function__NewInstance(const Function* self, const Context* context, int argc, const Value* const argv[]);

const PromiseResolver* v8__Promise__Resolver__New(const Context* ctx);
const Promise* v8__Promise__Resolver__GetPromise(const PromiseResolver* self);
void v8__Promise__Resolver__Resolve(const PromiseResolver* self, const Context* ctx, const Value* value, MaybeBool* out);
void v8__Promise__Resolver__Reject(const PromiseResolver* self, const Context* ctx, const Value* value, MaybeBool* out);

const Value* v8__Exception__Error(const String* message);
const Value* v8__Exception__TypeError(const String* message);
const Value* v8__Exception__RangeError(const String* message);
const Value* v8__JSON__Parse(const Context* ctx, const String* json);

// ---------------------------------------------------------------- 二進位資料
const ArrayBuffer* v8__ArrayBuffer__New(Isolate* isolate, size_t byte_len);
size_t v8__ArrayBuffer__ByteLength(const ArrayBuffer* self);
SharedPtr v8__ArrayBuffer__GetBackingStore(const ArrayBuffer* self);
BackingStore* std__shared_ptr__v8__BackingStore__get(const SharedPtr* self);
void std__shared_ptr__v8__BackingStore__reset(SharedPtr* self);
void* v8__BackingStore__Data(const BackingStore* self);
const ArrayBuffer* v8__ArrayBufferView__Buffer(const ArrayBufferView* self);
size_t v8__ArrayBufferView__ByteLength(const ArrayBufferView* self);
size_t v8__ArrayBufferView__ByteOffset(const ArrayBufferView* self);
const Uint8Array* v8__Uint8Array__New(const ArrayBuffer* buf, size_t byte_offset, size_t length);

// ---------------------------------------------------------------- Global
void v8__Global__New(Isolate* isolate, const Data* data, Global* out);
const Data* v8__Global__Get(const Global* self, Isolate* isolate);
void v8__Global__Reset(Global* self);
void v8__Global__SetWeakFinalizer(Global* self, void* finalizer_ctx, WeakCallback finalizer_cb, WeakCallbackType type);
void* v8__WeakCallbackInfo__GetParameter(const WeakCallbackInfo* self);

// ---------------------------------------------------------------- 範本與 callback
const FunctionTemplate* v8__FunctionTemplate__New__Config(Isolate* isolate, const v8__FunctionTemplateConfig* config);
void v8__FunctionTemplate__SetClassName(const FunctionTemplate* self, const String* name);
const Function* v8__FunctionTemplate__GetFunction(const FunctionTemplate* self, const Context* context);
const ObjectTemplate* v8__FunctionTemplate__PrototypeTemplate(const FunctionTemplate* self);
const ObjectTemplate* v8__FunctionTemplate__InstanceTemplate(const FunctionTemplate* self);
void v8__ObjectTemplate__SetInternalFieldCount(const ObjectTemplate* self, int value);
void v8__ObjectTemplate__SetNativeDataProperty__DEFAULT(const ObjectTemplate* self, const Name* key, AccessorNameGetterCallback getter);
void v8__ObjectTemplate__SetNativeDataProperty__DEFAULT2(const ObjectTemplate* self, const Name* key, AccessorNameGetterCallback getter, AccessorNameSetterCallback setter);
void v8__Template__Set(const Template* self, const Name* key, const Data* value, PropertyAttribute attr);
void v8__Template__SetAccessorProperty(const Template* self, const Name* key, const FunctionTemplate* getter, const FunctionTemplate* setter, PropertyAttribute attribute);

int v8__FunctionCallbackInfo__Length(const FunctionCallbackInfo* self);
const Value* v8__FunctionCallbackInfo__INDEX(const FunctionCallbackInfo* self, int i);
const Object* v8__FunctionCallbackInfo__This(const FunctionCallbackInfo* self);
bool v8__FunctionCallbackInfo__IsConstructCall(const FunctionCallbackInfo* self);
void v8__FunctionCallbackInfo__GetReturnValue(const FunctionCallbackInfo* self, ReturnValue* res);
const Object* v8__PropertyCallbackInfo__This(const PropertyCallbackInfo* self);
void v8__PropertyCallbackInfo__GetReturnValue(const PropertyCallbackInfo* self, ReturnValue* res);
void v8__ReturnValue__Set(const ReturnValue self, const Value* value);

// ---------------------------------------------------------------- 腳本與模組
void v8__ScriptOrigin__CONSTRUCT(ScriptOrigin* buf, const Value* resource_name);
void v8__ScriptOrigin__CONSTRUCT2(ScriptOrigin* buf, const Value* resource_name, int resource_line_offset,
                                  int resource_column_offset, bool resource_is_shared_cross_origin, int script_id,
                                  const Value* source_map_url, bool resource_is_opaque, bool is_wasm, bool is_module,
                                  const Data* host_defined_options);
Script* v8__Script__Compile(const Context* context, const String* src, const ScriptOrigin* origin);
Value* v8__Script__Run(const Script* script, const Context* context);
const UnboundScript* v8__Script__GetUnboundScript(const Script* script);

ScriptCompilerCachedData* v8__ScriptCompiler__CachedData__NEW(const uint8_t* data, int length);
void v8__ScriptCompiler__CachedData__DELETE(ScriptCompilerCachedData* self);
ScriptCompilerCachedData* v8__ScriptCompiler__CreateCodeCache(const UnboundScript* unbound_script);
void v8__ScriptCompiler__Source__CONSTRUCT2(const String* src, const ScriptOrigin* origin,
                                            ScriptCompilerCachedData* cached_data, ScriptCompilerSource* out);
void v8__ScriptCompiler__Source__DESTRUCT(ScriptCompilerSource* self);
Script* v8__ScriptCompiler__Compile(const Context* context, ScriptCompilerSource* source, CompileOptions options,
                                    NoCacheReason reason);
const Module* v8__ScriptCompiler__CompileModule(Isolate* isolate, ScriptCompilerSource* source,
                                                CompileOptions options, NoCacheReason reason);

int v8__Module__ScriptId(const Module* self);
const FixedArray* v8__Module__GetModuleRequests(const Module* self);
void v8__Module__InstantiateModule(const Module* self, const Context* ctx, ResolveModuleCallback cb, MaybeBool* out);
const Value* v8__Module__Evaluate(const Module* self, const Context* ctx);
Value* v8__Module__GetModuleNamespace(const Module* self);
const String* v8__ModuleRequest__GetSpecifier(const ModuleRequest* self);

// ---------------------------------------------------------------- 呼叫堆疊
const StackTrace* v8__StackTrace__CurrentStackTrace__STATIC(Isolate* isolate, int frame_limit);
int v8__StackTrace__GetFrameCount(const StackTrace* self);
const StackFrame* v8__StackTrace__GetFrame(const StackTrace* self, Isolate* isolate, uint32_t idx);
const String* v8__StackFrame__GetFunctionName(const StackFrame* self);
const String* v8__StackFrame__GetScriptName(const StackFrame* self);
int v8__StackFrame__GetScriptId(const StackFrame* self);
int v8__StackFrame__GetLineNumber(const StackFrame* self);
int v8__StackFrame__GetColumn(const StackFrame* self);

// ---------------------------------------------------------------- inspector（SpiderMonkey 沒有 V8 inspector，全部是空實作）
typedef struct InspectorSession InspectorSession;
typedef struct RemoteObject RemoteObject;
int v8__inspector__executionContextId(const Context* context);
RemoteObject* v8_inspector__Session__wrapObject(InspectorSession* session, Isolate* isolate, const Context* ctx,
                                                const Value* val, const char* grpname, usize grpname_len,
                                                bool generatepreview);
void v8_inspector__RemoteObject__DELETE(RemoteObject* self);
bool v8_inspector__RemoteObject__hasSubtype(RemoteObject* self);
bool v8_inspector__RemoteObject__hasClassName(RemoteObject* self);
bool v8_inspector__RemoteObject__hasDescription(RemoteObject* self);
bool v8_inspector__RemoteObject__hasObjectId(RemoteObject* self);
bool v8_inspector__RemoteObject__getType(RemoteObject* self, const void* allocator, CZigString* out);
bool v8_inspector__RemoteObject__getSubtype(RemoteObject* self, const void* allocator, CZigString* out);
bool v8_inspector__RemoteObject__getClassName(RemoteObject* self, const void* allocator, CZigString* out);
bool v8_inspector__RemoteObject__getDescription(RemoteObject* self, const void* allocator, CZigString* out);
bool v8_inspector__RemoteObject__getObjectId(RemoteObject* self, const void* allocator, CZigString* out);

// ---------------------------------------------------------------- SpiderMonkey 專用
// 引擎名稱與版本，例如 "SpiderMonkey 162.0"（靜態字串）
const char* sm__Version(void);
// 立刻做一次完整 GC（含 shrinking 時會壓縮 heap）
void sm__Isolate__GC(Isolate* isolate, bool shrinking);
// ---- 給「用 JS 實作平台 API」的嵌入端（瀏覽器環境之類）

// 檔名符合的腳本不出現在 error.stack、fileName／lineNumber、Function.caller 裡（跟引擎的 self-hosted 腳本一樣）；
// 回傳 true 表示隱藏。filename 不以 0 結尾，超過 256 個字元的部分不給。傳 null 取消。
typedef bool (*sm__ScriptFilter)(const char* filename, size_t length);
void sm__SetHiddenScriptFilter(sm__ScriptFilter filter);

// 不可偵測的物件（規格的 [[IsHTMLDDA]]，document.all）：typeof 是 "undefined"、== null 為真、轉布林是 false，
// 但可以索引、可以呼叫。lookup(key, isCall) 回答索引／具名存取與呼叫，回傳 undefined 表示沒有這個成員；
// keys()（可以是 null）回傳 [長度, 名稱…]，給 Object.getOwnPropertyNames 等用。其他屬性跟一般物件一樣可以加。
const Object* sm__Undetectable__New(const Context* ctx, const char* class_name, const Function* lookup, const Function* keys);

// eval(object) 時改成執行 code（TrustedScript 之類）；沒標記的物件照規格原樣回傳
bool sm__Isolate__MarkEvalSource(Isolate* isolate, const Object* object, const String* code);

// Promise 的後續工作（then、await）帶著建立它時設定的「工作資料」（規格的 HostMakeJobCallback）：
// SetJobData 設定目前的資料（null 表示沒有），執行每個工作之前呼叫 callback，data 是那個工作的資料（沒有時是 null）。
typedef void (*sm__JobCallback)(Isolate* isolate, const Object* data);
void sm__Isolate__SetJobData(Isolate* isolate, const Object* data);
void sm__Isolate__SetJobCallback(Isolate* isolate, sm__JobCallback callback);

// Promise 拒絕追蹤：event 0 = 被拒絕時沒有處理函式、1 = 拒絕之後才加上處理函式；data 是當下的工作資料（或 null）。
// callback 裡不能執行 JS。
typedef void (*sm__PromiseRejectCallback)(Isolate* isolate, int event, const Promise* promise, const Value* reason,
                                          const Object* data);
void sm__Isolate__SetPromiseRejectCallback(Isolate* isolate, sm__PromiseRejectCallback callback);

// 兩個 handle 是不是同一個物件
bool sm__Object__IsSame(const Object* a, const Object* b);

// 物件的 [[Prototype]] 改成不可變（規格的 immutable prototype exotic object：Location、WindowProxy、Window 的原型鏈）：
// 之後換成別的原型會失敗（Object.setPrototypeOf 丟「can't set prototype of this object」、Reflect.setPrototypeOf 回傳
// false），設成同一個原型照樣成功，可擴充性不變。腳本建立的 Proxy 鎖的是它的 target（SpiderMonkey 的
// ScriptedProxyHandler::setImmutablePrototype）。回傳是否設定成功。
bool sm__Object__SetImmutablePrototype(const Context* ctx, const Object* object);

// 錯誤物件的引擎報告：檔名與 1 起算的行、欄（語法錯誤是出錯的位置）；不是錯誤物件回傳 false。
// 不讀物件的屬性，頁面改掉 fileName、stack 也不影響。filename 沒有時是空字串。
bool sm__Error__Location(const Value* error, const Context* ctx, const String** filename, uint32_t* line, uint32_t* column);

// 記錄用的文字：不執行任何頁面程式碼（不呼叫 toString、getter、Proxy 的 trap）。失敗回傳 null。
const String* sm__Value__ToDisplayString(const Value* value, const Context* ctx);

// 把整個 heap 的物件圖寫進檔案（SpiderMonkey 的 DumpHeap 格式：先是根，再是每個物件與它的邊），查記憶體洩漏用
bool sm__Isolate__DumpHeap(Isolate* isolate, const char* path);
// 目前 handle 區用了幾個槽位（測試用：確認 HandleScope 有釋放）
size_t sm__Isolate__HandleCount(Isolate* isolate);

#ifdef __cplusplus
}
#endif

#endif
