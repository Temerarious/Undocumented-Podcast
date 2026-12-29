// channel_art.cpp -- Encodes Undocumented Behavior's profile picture into the base title's 256x256
// Gfx10 S4K tiled BC7 format and registers a single extra texture in ttdb_ui.ttpf at runtime
// via DirectStorage, without modifying any base game files.
// Based on custom_logo.cpp from kunaiss's custom radio station mod (https://github.com/kunaiss, GPL-3.0).

#include "channel_art.hpp"
#include "game_hooks.hpp"

#include <MinHook.h>
#include <vise/game_ui.hpp>
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <thread>

namespace ubpod {
namespace {

using Microsoft::WRL::ComPtr;

constexpr int kSize = 256;
constexpr int kBlocks = kSize / 4; // 64x64 BC7 blocks
constexpr size_t kTexBytes = 65536;

// DirectStorage & ttdb_ui.ttpf constants for the base title 1.0.2.1
struct DsRequest {
    uint64_t options;
    void* destination;
    uint64_t page_offset;
    uint32_t destination_size;
    uint32_t pad0;
    const void* source;
    uint64_t offset;
    uint32_t source_size;
    uint32_t intermediate_size;
    uint64_t tag;
    const char* name;
};
static_assert(sizeof(DsRequest) == 0x48, "DirectStorage request layout");

struct DsQueueDesc {
    uint64_t source_type;
    uint16_t capacity;
    int8_t priority;
    const char* name;
    uint64_t unknown;
};

constexpr uint64_t kZlib            = 1;
constexpr uint64_t kBcpack          = 0xFull << 1;
constexpr uint64_t kPageDestination = 1ull << 21;
constexpr uint64_t kMemorySource    = 1ull << 22;

constexpr uintptr_t kGetFactoryIatRva  = 0x6793FB8;
constexpr uintptr_t kFactoryGlobalRva  = 0x78F5E78; // g_pDStorageFactory
constexpr uint64_t  kLogoOffset        = 0xDE2B600;
constexpr uint32_t  kLogoPacked        = 55167;
constexpr GUID      kFactoryIid        = {0x62959D11, 0xD45F, 0x4884, {0xA0, 0xA3, 0xF7, 0x86, 0x2E, 0xA2, 0x43, 0xAE}};
constexpr GUID      kQueueIid          = {0x3C02CB0C, 0xC050, 0x4195, {0x99, 0xA1, 0xA1, 0xCE, 0x94, 0xBA, 0x33, 0xC5}};
constexpr int       kOpenFileSlot      = 4;
constexpr int       kCreateQueueSlot   = 10;
constexpr int       kEnqueueSlot       = 3;

constexpr uintptr_t kPackOpenRva       = 0xF435F0;
constexpr uint8_t   kPackOpenHead[12]  = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x53, 0x48};
constexpr uintptr_t kAllocRva          = 0x4F97130;
constexpr uintptr_t kCreateFileIatRva  = 0x6793900;
constexpr uintptr_t kReadFileIatRva    = 0x6793970;
constexpr uintptr_t kCloseHandleIatRva = 0x67939E0;
constexpr uintptr_t kPoolCountRva      = 0x929CF18;
constexpr uintptr_t kPoolsRva          = 0x929CF20;
constexpr uint32_t  kUiChunks          = 11912;
constexpr uint64_t  kUiEndPage         = 0x52E74;
constexpr uint32_t  kUiTextures        = 10013;
constexpr uint64_t  kIndexRaw          = 0x17500;
constexpr uint64_t  kTemplateCode      = 0x4565E7460CD71E92ull; // hidden Thrillbilly texture descriptor
constexpr uint64_t  kFakeRaw           = 0x40000000;
constexpr uint64_t  kLogoPages         = kTexBytes / 4096;
constexpr uint64_t  kPodcastLogoCode   = 0x504F444355420001ull; // "PODCUB\x00\x01"

using GetFactoryFn  = HRESULT (*)(const GUID*, void**);
using OpenFileFn    = HRESULT (*)(void*, const wchar_t*, const GUID*, void**);
using CreateQueueFn = HRESULT (*)(void*, const DsQueueDesc*, const GUID*, void**);
using EnqueueFn     = void (*)(void*, const DsRequest*);
using PackOpenFn    = void* (*)(void*, const wchar_t*, void*, void*);

LogFn g_log = nullptr;
void (*g_on_ready)(uint64_t) = nullptr;
std::thread g_thread;
std::atomic<bool> g_stop{false};
std::mutex g_rgba_mx;
std::vector<uint8_t> g_rgba;
std::atomic<bool> g_rgba_ready{false};
std::atomic<bool> g_vise_uploaded{false};
std::vector<uint8_t> g_picture;
uint8_t g_blank[kTexBytes] = {};

std::atomic<OpenFileFn> g_open_file{nullptr};
std::atomic<EnqueueFn>  g_enqueue{nullptr};
void** g_open_file_slot = nullptr;
void** g_enqueue_slot   = nullptr;
std::atomic<void*> g_ui_files[8]{};

PackOpenFn o_pack_open = nullptr;
uint8_t* g_game = nullptr;
std::vector<uint8_t> g_hdr, g_descs, g_codes;
uint64_t g_extra_code = kPodcastLogoCode;
std::atomic<const void*> g_main_ui{nullptr};
std::atomic<bool> g_tried{false};
std::atomic<bool> g_extra_active{false};
std::atomic<int>  g_index_served{0};

bool grd(const void* a, void* out, size_t n) {
    if (reinterpret_cast<uintptr_t>(a) < 0x10000) return false;
    __try { std::memcpy(out, a, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool gwr(void* a, const void* in, size_t n) {
    if (reinterpret_cast<uintptr_t>(a) < 0x10000) return false;
    __try { std::memcpy(a, in, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uint64_t gq(const void* a) { uint64_t v = 0; grd(a, &v, 8); return v; }

// ---- WIC image loader (file or embedded RCDATA) ----------------------------------------------
HRESULT open_picture(IWICImagingFactory* factory, const std::wstring& path, IWICBitmapDecoder** out) {
    if (!path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, out);
    }
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&open_picture), &self)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    const HRSRC info = FindResourceW(self, L"PODCAST_CHANNEL_ART", MAKEINTRESOURCEW(10)); // RCDATA
    if (!info) return HRESULT_FROM_WIN32(GetLastError());
    const HGLOBAL data = LoadResource(self, info);
    auto* bytes = data ? static_cast<BYTE*>(LockResource(data)) : nullptr;
    const DWORD size = SizeofResource(self, info);
    if (!bytes || !size) return E_FAIL;
    ComPtr<IWICStream> stream;
    HRESULT hr = factory->CreateStream(&stream);
    if (FAILED(hr)) return hr;
    hr = stream->InitializeFromMemory(bytes, size);
    if (FAILED(hr)) return hr;
    return factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, out);
}

bool load_rgba(const std::wstring& path, std::vector<uint8_t>& rgba, std::string& error) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> f;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> conv;
        ComPtr<IWICBitmapScaler> scaler;
        UINT w = 0, h = 0;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) {
            error = "WIC imaging factory unavailable";
        } else if (FAILED(open_picture(f.Get(), path, &dec))) {
            error = "cannot open channel_art.png or embedded resource";
        } else if (FAILED(dec->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h) {
            error = "cannot decode image frame";
        } else if (FAILED(f->CreateFormatConverter(&conv)) ||
                   FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                           nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            error = "cannot convert image to RGBA";
        } else {
            IWICBitmapSource* src = conv.Get();
            if (w != kSize || h != kSize) {
                if (SUCCEEDED(f->CreateBitmapScaler(&scaler)) &&
                    SUCCEEDED(scaler->Initialize(conv.Get(), kSize, kSize, WICBitmapInterpolationModeHighQualityCubic))) {
                    src = scaler.Get();
                } else {
                    error = "cannot resize image to 256x256";
                    src = nullptr;
                }
            }
            rgba.assign(size_t(kSize) * kSize * 4, 0);
            if (src && SUCCEEDED(src->CopyPixels(nullptr, kSize * 4, static_cast<UINT>(rgba.size()), rgba.data()))) {
                ok = true;
            } else if (src) {
                error = "cannot copy RGBA pixels";
            }
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return ok;
}

// ---- BC7 Mode 6 + Gfx10 S4K tiling -----------------------------------------------------------
constexpr int kWeights[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

struct Fit {
    long long err = -1;
    int e0[4]{}, e1[4]{}, pb0 = 0, pb1 = 0, idx[16]{};
};

void encode_block(const int p[16][4], uint8_t out[16]) {
    int lo[4], hi[4];
    for (int c = 0; c < 4; ++c) {
        lo[c] = 255;
        hi[c] = 0;
        for (int i = 0; i < 16; ++i) {
            lo[c] = std::min(lo[c], p[i][c]);
            hi[c] = std::max(hi[c], p[i][c]);
        }
    }
    Fit best;
    for (int round = 0; round < 2; ++round) {
        for (int pb0 = 0; pb0 < 2; ++pb0) {
            for (int pb1 = 0; pb1 < 2; ++pb1) {
                Fit f;
                f.pb0 = pb0;
                f.pb1 = pb1;
                int c0[4], c1[4];
                for (int c = 0; c < 4; ++c) {
                    f.e0[c] = std::clamp((lo[c] - pb0 + 1) >> 1, 0, 127);
                    f.e1[c] = std::clamp((hi[c] - pb1 + 1) >> 1, 0, 127);
                    c0[c] = (f.e0[c] << 1) | pb0;
                    c1[c] = (f.e1[c] << 1) | pb1;
                }
                int pal[16][4];
                for (int k = 0; k < 16; ++k)
                    for (int c = 0; c < 4; ++c)
                        pal[k][c] = ((64 - kWeights[k]) * c0[c] + kWeights[k] * c1[c] + 32) >> 6;
                f.err = 0;
                for (int i = 0; i < 16; ++i) {
                    int bk = 0;
                    long long bd = -1;
                    for (int k = 0; k < 16; ++k) {
                        long long d = 0;
                        for (int c = 0; c < 4; ++c) {
                            const long long t = p[i][c] - pal[k][c];
                            d += t * t;
                        }
                        if (bd < 0 || d < bd) { bd = d; bk = k; }
                    }
                    f.idx[i] = bk;
                    f.err += bd;
                }
                if (best.err < 0 || f.err < best.err) best = f;
            }
        }
        double a11 = 0, a12 = 0, a22 = 0;
        for (int i = 0; i < 16; ++i) {
            const double w = kWeights[best.idx[i]] / 64.0;
            a11 += (1 - w) * (1 - w);
            a12 += (1 - w) * w;
            a22 += w * w;
        }
        const double det = a11 * a22 - a12 * a12;
        if (det > 1e-9) {
            for (int c = 0; c < 4; ++c) {
                double b1 = 0, b2 = 0;
                for (int i = 0; i < 16; ++i) {
                    const double w = kWeights[best.idx[i]] / 64.0;
                    b1 += (1 - w) * p[i][c];
                    b2 += w * p[i][c];
                }
                lo[c] = std::clamp(static_cast<int>(std::nearbyint((a22 * b1 - a12 * b2) / det)), 0, 255);
                hi[c] = std::clamp(static_cast<int>(std::nearbyint((a11 * b2 - a12 * b1) / det)), 0, 255);
            }
        }
    }
    if (best.idx[0] >= 8) {
        for (int c = 0; c < 4; ++c) std::swap(best.e0[c], best.e1[c]);
        std::swap(best.pb0, best.pb1);
        for (int& i : best.idx) i = 15 - i;
    }
    std::memset(out, 0, 16);
    int pos = 0;
    auto put = [&](uint32_t v, int bits) {
        for (int b = 0; b < bits; ++b, ++pos)
            if ((v >> b) & 1) out[pos >> 3] |= static_cast<uint8_t>(1u << (pos & 7));
    };
    put(1u << 6, 7);
    for (int c = 0; c < 4; ++c) { put(best.e0[c], 7); put(best.e1[c], 7); }
    put(best.pb0, 1);
    put(best.pb1, 1);
    put(best.idx[0], 3);
    for (int i = 1; i < 16; ++i) put(best.idx[i], 4);
}

size_t tiled_offset(int x, int y) {
    static constexpr struct { bool is_x; int bit; } kEq[8] = {
        {false, 0}, {false, 1}, {true, 0}, {true, 1}, {false, 2}, {true, 2}, {false, 3}, {true, 3}
    };
    unsigned a = 0;
    for (int k = 0; k < 8; ++k) a |= static_cast<unsigned>(((kEq[k].is_x ? x % 16 : y % 16) >> kEq[k].bit) & 1) << k;
    const size_t tile = static_cast<size_t>(y / 16) * (kBlocks / 16) + x / 16;
    return tile * 4096 + a * 16;
}

std::vector<uint8_t> encode_rgba(const std::vector<uint8_t>& rgba) {
    std::vector<uint8_t> tiled(kTexBytes);
    int px[16][4];
    for (int by = 0; by < kBlocks; ++by) {
        for (int bx = 0; bx < kBlocks; ++bx) {
            for (int i = 0; i < 16; ++i) {
                const uint8_t* s = &rgba[(size_t(by * 4 + i / 4) * kSize + bx * 4 + i % 4) * 4];
                for (int c = 0; c < 4; ++c) px[i][c] = s[c];
            }
            encode_block(px, &tiled[tiled_offset(bx, by)]);
        }
    }
    return tiled;
}

// ---- DirectStorage & ttdb_ui.ttpf single-texture runtime extension ---------------------------
bool ends_with_ui_pool(const wchar_t* path) {
    static constexpr wchar_t kName[] = L"ttdb_ui.ttpf";
    constexpr size_t n = sizeof(kName) / sizeof(kName[0]) - 1;
    const size_t len = std::wcslen(path);
    return len >= n && _wcsicmp(path + len - n, kName) == 0 &&
           (len == n || path[len - n - 1] == L'\\' || path[len - n - 1] == L'/');
}

bool is_main_ui(const wchar_t* path) {
    static constexpr wchar_t kTail[] = L"data\\ttdb\\ui\\ttdb_ui.ttpf";
    wchar_t buf[520] = {};
    if (!grd(path, buf, sizeof(buf) - sizeof(wchar_t))) return false;
    const size_t len = std::wcslen(buf), n = std::wcslen(kTail);
    return len >= n && _wcsicmp(buf + len - n, kTail) == 0;
}

bool build_index(const wchar_t* path) {
    using CreateFileFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    using ReadFileFn   = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
    using CloseFn      = BOOL(WINAPI*)(HANDLE);
    const auto create = reinterpret_cast<CreateFileFn>(gq(g_game + kCreateFileIatRva));
    const auto read   = reinterpret_cast<ReadFileFn>(gq(g_game + kReadFileIatRva));
    const auto close  = reinterpret_cast<CloseFn>(gq(g_game + kCloseHandleIatRva));
    if (!create || !read || !close) return false;

    const HANDLE f = create(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE || !f) return false;

    std::vector<uint8_t> idx(16 + size_t(kUiTextures) * 24);
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(kIndexRaw);
    DWORD got = 0;
    const bool ok = read(f, idx.data(), static_cast<DWORD>(idx.size()), &got, &at) && got == idx.size();
    close(f);
    if (!ok) return false;

    uint32_t magic = 0, n = 0;
    std::memcpy(&magic, idx.data(), 4);
    std::memcpy(&n, idx.data() + 8, 4);
    if (magic != 0x46505445 || n != kUiTextures) return false;

    const uint8_t* descs = idx.data() + 16;
    const uint8_t* codes = descs + size_t(n) * 16;
    auto has = [&](uint64_t code) {
        for (uint32_t i = 0; i < n; ++i) {
            uint64_t c = 0;
            std::memcpy(&c, codes + 8ull * i, 8);
            if (c == code) return static_cast<int>(i);
        }
        return -1;
    };

    const int tpl = has(kTemplateCode);
    if (tpl < 0) return false;
    uint64_t lo = 0, hi = 0;
    std::memcpy(&lo, descs + 16ull * tpl, 8);
    std::memcpy(&hi, descs + 16ull * tpl + 8, 8);

    g_hdr.assign(idx.begin(), idx.begin() + 16);
    const uint32_t n2 = n + 1; // exactly 1 extra texture: Undocumented Behavior's avatar
    std::memcpy(g_hdr.data() + 8, &n2, 4);
    g_descs.assign(descs, descs + size_t(n) * 16);
    g_codes.assign(codes, codes + size_t(n) * 8);

    uint64_t code = kPodcastLogoCode;
    while (has(code) >= 0) ++code;
    g_extra_code = code;
    const uint64_t h = (hi & ~0x1FFFFFull) | kUiEndPage;
    g_descs.insert(g_descs.end(), reinterpret_cast<const uint8_t*>(&lo), reinterpret_cast<const uint8_t*>(&lo) + 8);
    g_descs.insert(g_descs.end(), reinterpret_cast<const uint8_t*>(&h), reinterpret_cast<const uint8_t*>(&h) + 8);
    g_codes.insert(g_codes.end(), reinterpret_cast<const uint8_t*>(&code), reinterpret_cast<const uint8_t*>(&code) + 8);
    return true;
}

void extend_pack(void* obj, void* file, const wchar_t* path) {
    uint8_t* o = static_cast<uint8_t*>(obj);
    uint32_t count = 0;
    grd(o + 0x28, &count, 4);
    const uint64_t* tab = reinterpret_cast<const uint64_t*>(gq(o + 0x20));
    const uint64_t size = gq(o + 8);
    const uint64_t last = tab ? gq(tab + count - 1) : 0;
    if (gq(o) != reinterpret_cast<uint64_t>(file) || count != kUiChunks ||
        size != kUiEndPage * 4096 || ((last >> 30) & 0x3FFFFF) != kUiEndPage) {
        return;
    }
    if (!build_index(path)) return;
    auto alloc = reinterpret_cast<void* (*)(size_t)>(g_game + kAllocRva);
    auto* nt = static_cast<uint64_t*>(alloc(size_t(kUiChunks + 1) * 8));
    if (!nt || !grd(tab, nt, size_t(kUiChunks - 1) * 8)) return;
    for (int i = 0; i <= 1; ++i) {
        nt[kUiChunks - 1 + i] =
            ((kUiEndPage + uint64_t(i) * kLogoPages) << 30) |
            (((kFakeRaw + uint64_t(i) * kTexBytes) >> 8) & 0xFFFFFF);
    }
    const uint32_t c2 = kUiChunks + 1;
    const uint64_t s2 = (kUiEndPage + kLogoPages) * 4096;
    if (!gwr(o + 0x20, &nt, 8) || !gwr(o + 0x28, &c2, 4) || !gwr(o + 8, &s2, 8)) return;
    g_main_ui = file;
}

void* d_pack_open(void* file, const wchar_t* path, void* c, void* d) {
    void* obj = o_pack_open(file, path, c, d);
    if (obj && is_main_ui(path) && !g_tried.exchange(true)) extend_pack(obj, file, path);
    return obj;
}

HRESULT hooked_open_file(void* factory, const wchar_t* path, const GUID* iid, void** out) {
    const HRESULT hr = g_open_file.load()(factory, path, iid, out);
    if (SUCCEEDED(hr) && path && out && *out && ends_with_ui_pool(path)) {
        for (auto& slot : g_ui_files) {
            void* expected = nullptr;
            if (slot.compare_exchange_strong(expected, *out)) break;
        }
    }
    return hr;
}

int is_template_logo_req(const DsRequest& r) {
    if (r.offset != kLogoOffset || r.source_size != kLogoPacked || r.destination_size != kTexBytes) return 0;
    if ((r.options & (kMemorySource | kPageDestination | kBcpack)) || !(r.options & kZlib)) return 0;
    bool any_known = false;
    for (auto& slot : g_ui_files) {
        void* f = slot.load();
        if (!f) break;
        any_known = true;
        if (f == r.source) return 1;
    }
    return any_known ? 0 : 2;
}

const uint8_t* extra_answer(const DsRequest& r) {
    const uint64_t off = r.offset, n = r.source_size;
    if (off == kIndexRaw && n == g_hdr.size()) return g_hdr.data();
    if (off == kIndexRaw + 16 && n == g_descs.size()) return g_descs.data();
    if (off == kIndexRaw + 16 + g_descs.size() && n == g_codes.size()) return g_codes.data();
    if (off >= kFakeRaw && off < kFakeRaw + kTexBytes) {
        const uint64_t within = off - kFakeRaw;
        if (within + n > kTexBytes) return nullptr;
        const uint8_t* pic = g_picture.size() == kTexBytes ? g_picture.data() : g_blank;
        return pic + within;
    }
    return nullptr;
}

void hooked_enqueue(void* queue, const DsRequest* request) {
    const EnqueueFn next = g_enqueue.load();
    if (request && request->source == g_main_ui.load() && !(request->options & kMemorySource)) {
        if (const uint8_t* ans = extra_answer(*request)) {
            DsRequest mine = *request;
            mine.options = (request->options & ~kZlib) | kMemorySource;
            mine.source = ans;
            mine.offset = 0;
            mine.intermediate_size = 0;
            if (request->offset < kFakeRaw) g_index_served.fetch_add(1);
            next(queue, &mine);
            return;
        }
    }
    if (request && request->offset == kLogoOffset && !g_extra_active.load() && is_template_logo_req(*request)) {
        DsRequest mine = *request;
        mine.options = (request->options & ~kZlib) | kMemorySource;
        mine.source = g_picture.data();
        mine.offset = 0;
        mine.source_size = static_cast<uint32_t>(kTexBytes);
        mine.intermediate_size = 0;
        next(queue, &mine);
        return;
    }
    next(queue, request);
}

bool check_pool() {
    const uint32_t pools = static_cast<uint32_t>(gq(g_game + kPoolCountRva));
    for (uint32_t i = 0; i < (pools & 0xFF); ++i) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(gq(g_game + kPoolsRva + 8ull * i));
        uint32_t n = 0;
        if (!p || !grd(p + 0x20, &n, 4) || n != kUiTextures + 1) continue;
        const uint8_t* codes = reinterpret_cast<const uint8_t*>(gq(p + 0x10));
        uint32_t lo = 0, hi = n;
        while (lo < hi) {
            const uint32_t m = (lo + hi) / 2;
            if (gq(codes + 8ull * m) < g_extra_code) lo = m + 1;
            else hi = m;
        }
        if (lo < n && gq(codes + 8ull * lo) == g_extra_code) return true;
    }
    return false;
}

bool readable_ptr(const void* p, size_t n, bool exec) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
        return false;
    }
    if (exec && !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
        return false;
    }
    return static_cast<const uint8_t*>(p) + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

HRESULT seh_get_factory(GetFactoryFn fn, void** out) {
    __try { return fn(&kFactoryIid, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return E_FAIL; }
}

HRESULT seh_create_queue(CreateQueueFn fn, void* factory, const DsQueueDesc* desc, void** out) {
    __try {
        // VIbe 2.0's VIbe_runtime.dll requires the real IDStorageQueueX GUID; fall back to nullptr for other runners.
        HRESULT hr = fn(factory, desc, &kQueueIid, out);
        if (SUCCEEDED(hr) && out && *out) return hr;
        return fn(factory, desc, nullptr, out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return E_FAIL; }
}

bool patch_slot(void** slot, void* fn, void** old) {
    DWORD prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) return false;
    *old = InterlockedExchangePointer(slot, fn);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), prot, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return true;
}

void install_pack_hook() {
    static std::atomic<bool> installed{false};
    if (installed.load(std::memory_order_acquire)) return;
    if (!g_game) g_game = find_game_base();
    if (!g_game) return;
    uint8_t head[12] = {};
    if (!grd(g_game + kPackOpenRva, head, 12) || std::memcmp(head, kPackOpenHead, 12) != 0) return;
    const MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return;
    void* t = g_game + kPackOpenRva;
    if (MH_CreateHook(t, reinterpret_cast<void*>(&d_pack_open), reinterpret_cast<void**>(&o_pack_open)) == MH_OK) {
        if (MH_EnableHook(t) == MH_OK) {
            installed.store(true, std::memory_order_release);
        }
    }
}

std::string install_ds_hooks() {
    uint8_t* const game = g_game ? g_game : find_game_base();
    if (!game) return "game image not found";
    g_game = game;

    void* factory = nullptr;
    auto** const iat = reinterpret_cast<void**>(game + kGetFactoryIatRva);
    if (readable_ptr(iat, sizeof(void*), false)) {
        auto* const get_factory = reinterpret_cast<GetFactoryFn>(*iat);
        if (readable_ptr(reinterpret_cast<void*>(get_factory), 1, true)) {
            if (FAILED(seh_get_factory(get_factory, &factory)) || !readable_ptr(factory, sizeof(void*), false)) {
                factory = nullptr;
            }
        }
    }
    // Fallback: read the game's global IDStorageFactoryX singleton directly (g_pDStorageFactory)
    if (!factory) {
        void* const global_factory = reinterpret_cast<void*>(gq(game + kFactoryGlobalRva));
        if (readable_ptr(global_factory, sizeof(void*), false)) {
            factory = global_factory;
        }
    }
    if (!factory) return "DirectStorage factory unavailable";
    auto** const fm = *static_cast<void***>(factory);
    if (!readable_ptr(fm, sizeof(void*) * (kCreateQueueSlot + 1), false)) return "factory vtable unexpected";

    const DsQueueDesc desc{0, 128, 0, "ub-podcast-art", 1};
    void* queue = nullptr;
    auto* const create_queue = reinterpret_cast<CreateQueueFn>(fm[kCreateQueueSlot]);
    if (!readable_ptr(reinterpret_cast<void*>(create_queue), 1, true) ||
        FAILED(seh_create_queue(create_queue, factory, &desc, &queue)) || !readable_ptr(queue, sizeof(void*), false)) {
        return "DirectStorage queue creation failed";
    }
    auto** const qm = *static_cast<void***>(queue);
    if (!readable_ptr(qm, sizeof(void*) * (kEnqueueSlot + 1), false)) return "queue vtable unexpected";

    g_enqueue = reinterpret_cast<EnqueueFn>(qm[kEnqueueSlot]);
    g_open_file = reinterpret_cast<OpenFileFn>(fm[kOpenFileSlot]);
    void* old = nullptr;
    if (!patch_slot(&fm[kOpenFileSlot], reinterpret_cast<void*>(&hooked_open_file), &old)) return "open_file patch failed";
    g_open_file_slot = &fm[kOpenFileSlot];
    if (!patch_slot(&qm[kEnqueueSlot], reinterpret_cast<void*>(&hooked_enqueue), &old)) {
        patch_slot(g_open_file_slot, reinterpret_cast<void*>(g_open_file.load()), &old);
        g_open_file_slot = nullptr;
        return "enqueue patch failed";
    }
    g_enqueue_slot = &qm[kEnqueueSlot];
    return {};
}

void remove_ds_hooks() {
    void* old = nullptr;
    if (g_enqueue_slot) patch_slot(g_enqueue_slot, reinterpret_cast<void*>(g_enqueue.load()), &old);
    if (g_open_file_slot) patch_slot(g_open_file_slot, reinterpret_cast<void*>(g_open_file.load()), &old);
    g_enqueue_slot = g_open_file_slot = nullptr;
}

void sleep_ms(int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!g_stop.load() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void worker(std::wstring path) {
    std::string err;
    std::vector<uint8_t> rgba;
    if (!load_rgba(path, rgba, err)) {
        if (g_log) g_log("podcast-art: decode failed (%s)", err.c_str());
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_rgba_mx);
        g_rgba = rgba;
    }
    g_rgba_ready.store(true, std::memory_order_release);

    // If running under VISE, channel_art_tick_vise() uploads RGBA directly via vise_core_get_gameui_api.
    // Still encode BC7 and run the DirectStorage path as fallback for ViceHook or if VISE gameui is unavailable.
    g_picture = encode_rgba(rgba);
    if (g_picture.empty()) {
        if (g_log) g_log("podcast-art: BC7 encode failed");
        return;
    }
    for (int tries = 0; !g_stop.load() && !g_vise_uploaded.load(std::memory_order_acquire) && tries < 60; ++tries) {
        err = install_ds_hooks();
        if (err.empty()) {
            if (g_log) g_log("podcast-art: BC7 channel art ready (%zu bytes)", g_picture.size());
            for (int t = 0; !g_stop.load() && !g_vise_uploaded.load(std::memory_order_acquire) && t < 1200; ++t) {
                if (g_main_ui.load() && g_index_served.load() >= 3 && check_pool()) {
                    g_extra_active = true;
                    if (g_on_ready) g_on_ready(g_extra_code);
                    if (g_log) g_log("podcast-art: registered custom UI texture %016llX", static_cast<unsigned long long>(g_extra_code));
                    return;
                }
                sleep_ms(250);
            }
            return;
        }
        if (tries == 0 || tries == 59) {
            if (g_log) g_log("podcast-art: DirectStorage hook pending (try %d: %s)", tries + 1, err.c_str());
        }
        sleep_ms(1000);
    }
}

} // namespace

void channel_art_install_pack_hook_early(uint8_t* game_base) {
    if (game_base && !g_game) g_game = game_base;
    install_pack_hook();
}

std::vector<uint8_t> channel_art_encode(const std::wstring& image_path, std::string& error) {
    std::vector<uint8_t> rgba;
    if (!load_rgba(image_path, rgba, error)) return {};
    return encode_rgba(rgba);
}

bool channel_art_start(LogFn log, const std::wstring& image_path, void (*on_ready)(uint64_t code)) {
    if (g_thread.joinable()) return false;
    g_log = log;
    g_on_ready = on_ready;
    g_stop = false;
    g_vise_uploaded.store(false, std::memory_order_release);
    install_pack_hook();
    g_thread = std::thread(worker, image_path);
    return true;
}

void channel_art_tick_vise(LogFn log) {
    if (g_vise_uploaded.load(std::memory_order_acquire) || !g_rgba_ready.load(std::memory_order_acquire)) {
        return;
    }
    static ULONGLONG next_try = 0;
    static int attempts = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < next_try || attempts >= 60) return;
    next_try = now + 500;
    ++attempts;

    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    if (!core) return;
    using GetGameUiFn = int(VISE_CALL*)(void* out_api, uint32_t api_size);
    auto get_ui = reinterpret_cast<GetGameUiFn>(GetProcAddress(core, "vise_core_get_gameui_api"));
    if (!get_ui) return;

    vise_gameui_api_v1 ui{};
    if (!get_ui(&ui, sizeof(ui)) || !ui.available) return;
    if (ui.size < offsetof(vise_gameui_api_v1, picture_rgba) + sizeof(ui.picture_rgba) || !ui.picture_rgba) {
        if (attempts == 1 && log) log("podcast-art: VISE gameui picture_rgba unavailable (api size=%u)", ui.size);
        return;
    }

    std::vector<uint8_t> pixels;
    {
        std::lock_guard<std::mutex> lk(g_rgba_mx);
        pixels = g_rgba;
    }
    if (pixels.size() != static_cast<size_t>(kSize) * kSize * 4u) return;

    uint64_t key = 0;
    const vise_status_t st = ui.picture_rgba(ui.ctx, "ub_podcast_channel_art", kSize, kSize,
                                             pixels.data(), pixels.size(), &key);
    if (st == VISE_OK && key != 0) {
        g_vise_uploaded.store(true, std::memory_order_release);
        if (g_on_ready) g_on_ready(key);
        if (log) {
            log("podcast-art: uploaded 256x256 profile art via VISE gameui (key %016llX)",
                static_cast<unsigned long long>(key));
        }
    } else if (attempts == 1 || attempts == 20) {
        if (log) log("podcast-art: VISE picture_rgba try %d -> %s", attempts, vise_status_name(st));
    }
}

void channel_art_stop() {
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
    remove_ds_hooks();
}

} // namespace ubpod
