#pragma once

#include <vise.h>

#include <windows.h>
#include <xinput.h>

#include <cstdint>
#include <string>

namespace ubpod {

enum class LoaderKind {
    None = 0,
    Vise,
    ViceHook,
};

using LogFn = void (*)(const char* fmt, ...);

// Initializes the loader bridge for VISE (called from VISE_PLUGIN_ENTRY).
bool loader_attach_vise(const vise_host_api_v1* host);

// Attempts to attach dynamically to ViceHook.dll (called from DllMain when not loaded by VISE).
// Uses GetModuleHandleW + GetProcAddress so the .asi has zero hard import dependency on ViceHook.dll.
bool loader_attach_vicehook(HMODULE self, void (*fiber_main)(), void (*unload_cb)());

void loader_detach_vicehook(HMODULE self);
void loader_detach_vise();

LoaderKind loader_kind();
const char* loader_name();

// Safe cross-loader logging (writes to VISE log or ViceHook.log).
void loader_log(const char* msg);

// Yields the ViceHook script fiber (no-op under VISE).
void loader_vicehook_wait(DWORD ms);

// the base title 1.0.2.1 16-byte entity/ped/vehicle handle (2x u64 cells).
struct EntityHandle {
    uint64_t lo = 0;
    uint64_t hi = 0;
    bool valid() const noexcept { return lo != 0 || hi != 0; }
};

// Game native helpers (verified the base title 1.0.2.1 native IDs).
EntityHandle native_player_ped_id();
EntityHandle native_get_vehicle_ped_is_using(EntityHandle ped);
uint32_t native_get_player_radio_station_hash();
// Returns 1 if local player's radio (car or portable) is on, 0 if explicitly off, -1 if unavailable.
int native_get_local_player_radio_is_on();
void native_set_entity_radio_volume(EntityHandle entity, float volume, bool flag);

// Unified gamepad state (uses ViceHook's merged SDL3/XInput pad when available, falls back to XInput).
bool loader_get_pad_state(WORD& buttons, BYTE& lt, BYTE& rt);

} // namespace ubpod
