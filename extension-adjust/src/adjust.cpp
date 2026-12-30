#define DLIB_LOG_DOMAIN "Adjust"
#include "adjust_private.h"
#include <string>
#include <vector>
#include <string.h>
#include "adjust_process.h"
#if defined(DM_PLATFORM_ANDROID)
#include <time.h>
#elif defined(DM_PLATFORM_IOS)
#include <mach/mach_time.h>
#endif

namespace dmAdjust {

#if defined(DM_PLATFORM_ANDROID) || defined(DM_PLATFORM_IOS)
struct Event {
    std::string name;
    std::string json;
    uint32_t generation;
};
static AdjustProcess g_Process;
// Process lifetime: a late SDK callback may arrive after extension finalization.
static dmMutex::HMutex g_Mutex = 0;
static std::vector<Event> g_Events;
static bool g_Active = false;
static dmScript::LuaCallbackInfo* g_Callback = 0;
static dmScript::LuaCallbackInfo* g_Invoking = 0;
static uint32_t g_Contexts = 0;
static bool g_PlatformReady = false;
static double Elapsed()
{
#if defined(DM_PLATFORM_ANDROID)
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
#else
    mach_timebase_info_data_t scale;
    mach_timebase_info(&scale);
    return (double)mach_continuous_time() * scale.numer / scale.denom * 1e-9;
#endif
}

bool RevenueTransition(const char* command, const char* state)
{
    DM_MUTEX_SCOPED_LOCK(g_Mutex);
    return g_Process.revenues.Transition(command, state, Elapsed());
}

static int RevenueClock(lua_State* L)
{
    lua_pushnumber(L, Elapsed());
    return 1;
}

// Read the Lua table outside the mutex. Revoke only this owner's attempts
// in a single critical section shared with the UI thread's calling claim.
static int CancelRevenues(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    std::map<std::string, int> attempts;
    lua_pushnil(L);
    while (lua_next(L, 1)) {
        if (attempts.size() >= 256 || lua_type(L, -2) != LUA_TSTRING ||
            lua_objlen(L, -2) != 32 || lua_type(L, -1) != LUA_TNUMBER) {
            lua_pop(L, 2);
            lua_pushboolean(L, false);
            return 1;
        }
        attempts[lua_tostring(L, -2)] = (int)lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    {
        DM_MUTEX_SCOPED_LOCK(g_Mutex);
        g_Process.revenues.CancelQueued(attempts);
    }
    lua_pushboolean(L, true);
    return 1;
}

static int RevenueStatus(lua_State* L)
{
    const char* id = luaL_checkstring(L, 1);
    int attempt = luaL_checkint(L, 2);
    bool cancel = lua_toboolean(L, 3) != 0;
    std::string state;
    unsigned revision;
    {
        DM_MUTEX_SCOPED_LOCK(g_Mutex);
        state = g_Process.revenues.Status(id, attempt, cancel);
        revision = g_Process.revenues.Revision();
    }
    lua_pushstring(L, state.c_str());
    lua_pushnumber(L, revision);
    return 2;
}

void QueueEvent(const char* name, const char* json)
{
    if (!g_Mutex) return;
    DM_MUTEX_SCOPED_LOCK(g_Mutex);
    // A pending process initialization can finish between Lua contexts.
    g_Process.Observe(name, Elapsed());
    if (!g_Active || !g_Process.hasCallback) return;
    if (g_Events.size() >= 256) {
        dmLogWarning("Callback queue full; dropping %s", name);
        return;
    }
    Event event = {name, json ? json : "{}", g_Process.generation};
    g_Events.push_back(event);
}

static void ReplaceCallback(dmScript::LuaCallbackInfo* next)
{
    dmScript::LuaCallbackInfo* previous = g_Callback;
    g_Callback = next;
    {
        DM_MUTEX_SCOPED_LOCK(g_Mutex);
        g_Process.ReplaceCallback(next != 0);
        g_Events.clear();
    }
    // set_callback(nil) or replacement from inside the callback must not free
    // its context until TeardownCallback has restored the current script.
    if (previous && previous != g_Invoking) dmScript::DestroyCallback(previous);
}

static int SetCallback(lua_State* L)
{
    dmScript::LuaCallbackInfo* next = 0;
    if (!lua_isnoneornil(L, 1)) {
        luaL_checktype(L, 1, LUA_TFUNCTION);
        next = dmScript::CreateCallback(L, 1);
    }
    ReplaceCallback(next);
    return 0;
}

static int RevenueReadyAt(lua_State* L)
{
    DM_MUTEX_SCOPED_LOCK(g_Mutex);
    if (!g_Process.Ready()) return 0;
    lua_pushnumber(L, g_Process.readySince);
    return 1;
}

static int IsInitialized(lua_State* L)
{
    DM_MUTEX_SCOPED_LOCK(g_Mutex);
    lua_pushboolean(L, g_Process.Ready());
    return 1;
}

static int Failure(lua_State* L, const char* reason)
{
    lua_pushboolean(L, false);
    lua_pushstring(L, reason);
    return 2;
}

static int SubmitRevenue(lua_State* L)
{
    const char* id = luaL_checkstring(L, 1);
    int attempt = luaL_checkint(L, 2);
    const char* json = luaL_checkstring(L, 3);
    const double deadline = luaL_optnumber(L, 4, 0);
    if (strlen(id) != 32 || strspn(id, "0123456789abcdef") != 32 || attempt < 1)
        return Failure(L, "invalid_payload");
    if (!g_PlatformReady) return Failure(L, "native_bridge_unavailable");
    RevenueLedger::Result result;
    {
        DM_MUTEX_SCOPED_LOCK(g_Mutex);
        result = g_Process.Ready() ? g_Process.revenues.Reserve(id, attempt, Elapsed(), deadline, strlen(json)) : RevenueLedger::FULL;
    }
    if (result == RevenueLedger::EXPIRED) return Failure(L, "expired");
    if (result == RevenueLedger::QUEUE_FULL) return Failure(L, "native_queue_full");
    if (result == RevenueLedger::FULL) return Failure(L, "native_unavailable");
    if (result == RevenueLedger::SEND) {
        std::string command = RevenueLedger::Command(id, attempt);
        // Only a still-unclaimed command can be retried after dispatch failure.
        if (!PlatformExecute(command.c_str(), json) && RevenueTransition(command.c_str(), "retry"))
            return Failure(L, "native_dispatch_failed");
    }
    lua_pushboolean(L, true);
    return 1;
}

static int Execute(lua_State* L)
{
    const char* command = luaL_checkstring(L, 1);
    const char* json = luaL_checkstring(L, 2);
    if (!g_PlatformReady) return Failure(L, "native_bridge_unavailable");
    const bool init = strcmp(command, "initialize") == 0;
    const bool att = strcmp(command, "request_tracking_authorization") == 0;
    size_t keySize = 0;
    const char* key = init ? luaL_optlstring(L, 3, "", &keySize) : "";
    AdjustProcess::Result binding = AdjustProcess::START;
    bool available;
    double startedAt;
    {
        DM_MUTEX_SCOPED_LOCK(g_Mutex);
        if (init) binding = g_Process.Begin(std::string(key, keySize), Elapsed());
        available = g_Process.Started();
        startedAt = g_Process.startedAt;
    }
    if (binding == AdjustProcess::DUPLICATE) return Failure(L, "already_initialized_or_initializing");
    if (binding == AdjustProcess::MISMATCH || binding == AdjustProcess::FAILED)
        return Failure(L, "process_restart_required");
    if (binding == AdjustProcess::ATTACH_READY || binding == AdjustProcess::ATTACH_STARTING) {
        lua_pushboolean(L, true);
        lua_pushstring(L, binding == AdjustProcess::ATTACH_READY ? "attached_ready" : "attached_starting");
        lua_pushnumber(L, startedAt);
        return 3;
    }
    if (!init && !att && !available) return Failure(L, "not_initialized");
    const bool accepted = PlatformExecute(command, json);
    if (!accepted) {
        if (init) {
            DM_MUTEX_SCOPED_LOCK(g_Mutex);
            g_Process.DispatchFailed();
        }
        return Failure(L, "native_dispatch_failed");
    }
    lua_pushboolean(L, true);
    return 1;
}

static dmExtension::Result Update(dmExtension::Params* params)
{
    (void)params;
    std::vector<Event> pending;
    {
        DM_MUTEX_SCOPED_LOCK(g_Mutex);
        pending.swap(g_Events);
    }
    for (size_t i = 0; i < pending.size(); ++i) {
        const Event& event = pending[i];
        // Generation changes only on the engine thread during registration.
        if (!g_Callback || event.generation != g_Process.generation) continue;
        dmScript::LuaCallbackInfo* callback = g_Callback;
        if (!dmScript::IsCallbackValid(callback)) {
            ReplaceCallback(0);
            continue;
        }
        lua_State* L = dmScript::GetCallbackLuaContext(callback);
        const int top = lua_gettop(L);
        if (!dmScript::SetupCallback(callback)) continue;
        lua_pushstring(L, event.name.c_str());
        const int json_top = lua_gettop(L);
        if (dmScript::JsonToLua(L, event.json.c_str(), event.json.size()) != 1 || !lua_istable(L, -1)) {
            lua_settop(L, json_top);
            lua_newtable(L);
        }
        g_Invoking = callback;
        dmScript::PCall(L, 3, 0);
        dmScript::TeardownCallback(callback);
        g_Invoking = 0;
        if (callback != g_Callback) dmScript::DestroyCallback(callback);
        assert(lua_gettop(L) == top);
    }
    return dmExtension::RESULT_OK;
}

static dmExtension::Result Initialize(dmExtension::Params* params)
{
    if (!g_Mutex) g_Mutex = dmMutex::New();
    if (g_Contexts++ == 0) {
        { DM_MUTEX_SCOPED_LOCK(g_Mutex); g_Active = true; }
        g_PlatformReady = PlatformCreate();
        if (!g_PlatformReady) dmLogError("Native bridge could not be created");
    }
    const luaL_reg methods[] = {
        {"execute", Execute}, {"set_callback", SetCallback},
        {"revenue_ready_at", RevenueReadyAt}, {"revenue_clock", RevenueClock}, {"submit_revenue", SubmitRevenue},
        {"revenue_status", RevenueStatus}, {"cancel_revenues", CancelRevenues},
        {"is_initialized", IsInitialized}, {0, 0}
    };
    luaL_register(params->m_L, "adjust_native", methods);
    lua_pop(params->m_L, 1);
    return dmExtension::RESULT_OK;
}

static dmExtension::Result Finalize(dmExtension::Params* params)
{
    if (g_Callback && dmScript::GetCallbackLuaContext(g_Callback) == params->m_L) ReplaceCallback(0);
    if (--g_Contexts == 0) {
        bool clearParameters;
        {
            DM_MUTEX_SCOPED_LOCK(g_Mutex);
            g_Active = false;
            clearParameters = g_Process.Detach();
            g_Events.clear();
        }
        ReplaceCallback(0);
        PlatformDestroy(clearParameters);
        g_PlatformReady = false;
        // Adjust is a process singleton; do not pretend teardown resets the SDK.
    }
    return dmExtension::RESULT_OK;
}
#else
// The public Lua module implements all non-mobile calls as logging no-ops.
static dmExtension::Result Initialize(dmExtension::Params*) { return dmExtension::RESULT_OK; }
static dmExtension::Result Finalize(dmExtension::Params*) { return dmExtension::RESULT_OK; }
static dmExtension::Result Update(dmExtension::Params*) { return dmExtension::RESULT_OK; }
#endif
}

DM_DECLARE_EXTENSION(AdjustExt, "Adjust", 0, 0, dmAdjust::Initialize, dmAdjust::Update, 0, dmAdjust::Finalize)
