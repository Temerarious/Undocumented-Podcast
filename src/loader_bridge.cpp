#include "loader_bridge.hpp"

#include <vise.hpp>

#include <atomic>
#include <cstring>

namespace ubpod {
namespace {

// Verified the base title 1.0.2.1 native IDs (from VISE SDK vise_natives.hpp / ViceHook natives.h)
constexpr uint64_t kNativePlayerPedId              = 0x6471F11FF69D8A77ULL;
constexpr uint64_t kNativeGetVehiclePedIsUsing     = 0xE5D157829F6B52FEULL;
// The two the game's own On Demand code asks, for the car and the portable radio alike
constexpr uint64_t kNativeGetEntityRadioStation    = 0x383462BD52AD0E50ULL;
constexpr uint64_t kNativeIsEntityRadioOn          = 0x2D6C7D8A73506B74ULL;
// The same two for the player, whatever the radio is
constexpr uint64_t kNativeGetPlayerRadioHash       = 0x0329D4DB2FC4C2D5ULL;
constexpr uint64_t kNativeIsPlayerRadioOn          = 0x5B3F2FC4B516FABCULL;
constexpr uint64_t kNativeSetEntityRadioVolume     = 0x3ABE57D595F9AD3FULL;

// ViceHook dynamic function table (resolved via GetProcAddress on ViceHook.dll)
struct VhPad {
    WORD buttons;
    BYTE leftTrigger, rightTrigger;
    SHORT thumbLX, thumbLY, thumbRX, thumbRY;
};

struct ViceHookApi {
    void (*scriptRegister)(HMODULE, void (*)()) = nullptr;
    void (*scriptUnregister)(HMODULE) = nullptr;
    void (*scriptWait)(DWORD) = nullptr;
    void (*nativeInit)(uint64_t) = nullptr;
    void (*nativePush64)(uint64_t) = nullptr;
    uint64_t* (*nativeCall)() = nullptr;
    BOOL (*nativeExists)(uint64_t) = nullptr;
    void (*logLine)(const char*) = nullptr;
    BOOL (*getPadState)(VhPad*) = nullptr;
    void (*unloadHandlerRegister)(HMODULE, void (*)()) = nullptr;
};

std::atomic<int> g_kind{static_cast<int>(LoaderKind::None)};
const vise_host_api_v1* g_vise = nullptr;
ViceHookApi g_vh{};

uint64_t f32_bits(float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    return static_cast<uint64_t>(u);
}

bool resolve_vicehook(ViceHookApi& out) {
    HMODULE mod = GetModuleHandleW(L"ViceHook.dll");
    if (!mod) return false;

    auto load = [mod](const char* name) -> FARPROC { return GetProcAddress(mod, name); };
    out.scriptRegister        = reinterpret_cast<decltype(out.scriptRegister)>(load("scriptRegister"));
    out.scriptUnregister      = reinterpret_cast<decltype(out.scriptUnregister)>(load("scriptUnregister"));
    out.scriptWait            = reinterpret_cast<decltype(out.scriptWait)>(load("scriptWait"));
    out.nativeInit            = reinterpret_cast<decltype(out.nativeInit)>(load("nativeInit"));
    out.nativePush64          = reinterpret_cast<decltype(out.nativePush64)>(load("nativePush64"));
    out.nativeCall            = reinterpret_cast<decltype(out.nativeCall)>(load("nativeCall"));
    out.nativeExists          = reinterpret_cast<decltype(out.nativeExists)>(load("nativeExists"));
    out.logLine               = reinterpret_cast<decltype(out.logLine)>(load("logLine"));
    out.getPadState           = reinterpret_cast<decltype(out.getPadState)>(load("getPadState"));
    out.unloadHandlerRegister = reinterpret_cast<decltype(out.unloadHandlerRegister)>(load("unloadHandlerRegister"));

    return out.scriptRegister && out.scriptUnregister && out.scriptWait &&
           out.nativeInit && out.nativePush64 && out.nativeCall;
}

} // namespace

bool loader_attach_vise(const vise_host_api_v1* host) {
    if (!host) return false;
    g_vise = host;
    g_kind.store(static_cast<int>(LoaderKind::Vise), std::memory_order_release);
    return true;
}

bool loader_attach_vicehook(HMODULE self, void (*fiber_main)(), void (*unload_cb)()) {
    if (loader_kind() == LoaderKind::Vise) return false;
    ViceHookApi api{};
    if (!resolve_vicehook(api)) return false;
    g_vh = api;
    g_kind.store(static_cast<int>(LoaderKind::ViceHook), std::memory_order_release);
    if (g_vh.unloadHandlerRegister && unload_cb) {
        g_vh.unloadHandlerRegister(self, unload_cb);
    }
    g_vh.scriptRegister(self, fiber_main);
    return true;
}

void loader_detach_vicehook(HMODULE self) {
    if (loader_kind() == LoaderKind::ViceHook && g_vh.scriptUnregister) {
        g_vh.scriptUnregister(self);
    }
    g_vh = {};
    g_kind.store(static_cast<int>(LoaderKind::None), std::memory_order_release);
}

void loader_detach_vise() {
    g_vise = nullptr;
    g_kind.store(static_cast<int>(LoaderKind::None), std::memory_order_release);
}

LoaderKind loader_kind() {
    return static_cast<LoaderKind>(g_kind.load(std::memory_order_acquire));
}

const char* loader_name() {
    switch (loader_kind()) {
        case LoaderKind::Vise:     return "VISE";
        case LoaderKind::ViceHook: return "ViceHook";
        default:                   return "Standalone";
    }
}

void loader_log(const char* msg) {
    if (!msg) return;
    const auto kind = loader_kind();
    if (kind == LoaderKind::Vise && g_vise && g_vise->log) {
        vise_str_view_t view{msg, std::strlen(msg)};
        g_vise->log(g_vise->ctx, VISE_LOG_INFO, view);
    } else if (kind == LoaderKind::ViceHook && g_vh.logLine) {
        g_vh.logLine(msg);
    }
}

void loader_vicehook_wait(DWORD ms) {
    if (loader_kind() == LoaderKind::ViceHook && g_vh.scriptWait) {
        g_vh.scriptWait(ms);
    }
}

EntityHandle native_player_ped_id() {
    const auto kind = loader_kind();
    if (kind == LoaderKind::Vise && g_vise) {
        vise::Host h(g_vise);
        vise::NativeCall call;
        if (h.invoke_native(kNativePlayerPedId, call) == VISE_OK) {
            const auto nh = call.return_handle(0);
            return {nh.lo, nh.hi};
        }
        return {};
    }
    if (kind == LoaderKind::ViceHook && g_vh.nativeInit && g_vh.nativeCall) {
        g_vh.nativeInit(kNativePlayerPedId);
        uint64_t* r = g_vh.nativeCall();
        return r ? EntityHandle{r[0], r[1]} : EntityHandle{};
    }
    return {};
}

EntityHandle native_get_vehicle_ped_is_using(EntityHandle ped) {
    if (!ped.valid()) return {};
    const auto kind = loader_kind();
    if (kind == LoaderKind::Vise && g_vise) {
        vise::Host h(g_vise);
        vise::NativeCall call;
        call.push_handle(vise::NativeHandle{ped.lo, ped.hi});
        if (h.invoke_native(kNativeGetVehiclePedIsUsing, call) == VISE_OK) {
            const auto nh = call.return_handle(0);
            return {nh.lo, nh.hi};
        }
        return {};
    }
    if (kind == LoaderKind::ViceHook && g_vh.nativeInit && g_vh.nativePush64 && g_vh.nativeCall) {
        g_vh.nativeInit(kNativeGetVehiclePedIsUsing);
        g_vh.nativePush64(ped.lo);
        g_vh.nativePush64(ped.hi);
        uint64_t* r = g_vh.nativeCall();
        return r ? EntityHandle{r[0], r[1]} : EntityHandle{};
    }
    return {};
}

namespace {

// Calls a native that takes at most an entity (and one false when it wants a flag) and returns 32 bits.
uint32_t call_u32(uint64_t native, const EntityHandle* entity = nullptr, bool with_flag = false) {
    if (entity && !entity->valid()) return 0;
    const auto kind = loader_kind();
    if (kind == LoaderKind::Vise && g_vise) {
        vise::Host h(g_vise);
        vise::NativeCall call;
        if (entity) call.push_handle(vise::NativeHandle{entity->lo, entity->hi});
        if (with_flag) call.push_bool(false);
        return h.invoke_native(native, call) == VISE_OK ? static_cast<uint32_t>(call.ctx.returns[0]) : 0;
    }
    if (kind == LoaderKind::ViceHook && g_vh.nativeInit && g_vh.nativePush64 && g_vh.nativeCall) {
        if (g_vh.nativeExists && !g_vh.nativeExists(native)) return 0;
        g_vh.nativeInit(native);
        if (entity) {
            g_vh.nativePush64(entity->lo);
            g_vh.nativePush64(entity->hi);
        }
        if (with_flag) g_vh.nativePush64(0);
        const uint64_t* r = g_vh.nativeCall();
        return r ? static_cast<uint32_t>(r[0]) : 0;
    }
    return 0;
}

} // namespace

uint32_t native_entity_radio_station(EntityHandle entity) {
    return call_u32(kNativeGetEntityRadioStation, &entity);
}

bool native_entity_radio_is_on(EntityHandle entity) {
    return call_u32(kNativeIsEntityRadioOn, &entity, true) != 0;
}

bool native_player_radio_plays(uint32_t station) {
    return call_u32(kNativeIsPlayerRadioOn) != 0 && call_u32(kNativeGetPlayerRadioHash) == station;
}

void native_set_entity_radio_volume(EntityHandle entity, float volume, bool flag) {
    if (!entity.valid()) return;
    const auto kind = loader_kind();
    if (kind == LoaderKind::Vise && g_vise) {
        vise::Host h(g_vise);
        vise::NativeCall call;
        call.push_handle(vise::NativeHandle{entity.lo, entity.hi});
        call.push_f32(volume);
        call.push_bool(flag);
        (void)h.invoke_native(kNativeSetEntityRadioVolume, call);
        return;
    }
    if (kind == LoaderKind::ViceHook && g_vh.nativeInit && g_vh.nativePush64 && g_vh.nativeCall) {
        g_vh.nativeInit(kNativeSetEntityRadioVolume);
        g_vh.nativePush64(entity.lo);
        g_vh.nativePush64(entity.hi);
        g_vh.nativePush64(f32_bits(volume));
        g_vh.nativePush64(flag ? 1ULL : 0ULL);
        (void)g_vh.nativeCall();
    }
}

} // namespace ubpod
