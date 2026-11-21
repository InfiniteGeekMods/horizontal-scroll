// BG3 Horizontal Wheel: passes the mouse's horizontal wheel (tilt or thumb wheel) to the game's UI,
// so a panel that scrolls sideways moves under the cursor the way the main wheel moves it up and down.
//
// How it works, all found in bg3.exe (hwheel/README.md, "How it works", has the addresses):
//   - The game feeds mouse input to its Noesis view in one function (the "input function" below). It
//     takes the UI manager's lock (a CRITICAL_SECTION at mgr+0x198, the same lock the UI update
//     holds around its view calls), reads the cursor from a global, and calls view->MouseWheel
//     (vtable slot 27) for the main wheel only. Nothing in the game calls the horizontal one.
//   - We point the game's two calls to the input function at a small stub that records the manager
//     pointer, then jumps on to the input function unchanged.
//   - An SDL event watch sees every SDL_MOUSEWHEEL. For a horizontal one it takes the same lock the
//     way the game does (try up to 4000 times, else drop the event), and calls view->MouseHWheel
//     (slot 28, which follows MouseWheel in Noesis's IView).
//   - Before the first call it checks that slot 28 looks like slot 27's twin, and turns itself off
//     if not, logging both so a game patch that moves things can be diagnosed offline.
//   - A list that can't scroll sideways passes the side wheel on instead of swallowing it ("Letting a
//     list that can't scroll sideways pass the side wheel on", below).

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <share.h>

namespace {

// ---------------------------------------------------------------------------------------------
// Log and settings

HMODULE g_self = nullptr;
wchar_t g_dir[MAX_PATH] = {};
FILE* g_log = nullptr;
SRWLOCK g_logLock = SRWLOCK_INIT;

void Log(const char* fmt, ...)
{
    AcquireSRWLockExclusive(&g_logLock);
    if (g_log) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(g_log, "%02d:%02d:%02d.%03d [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                GetCurrentThreadId());
        va_list a;
        va_start(a, fmt);
        vfprintf(g_log, fmt, a);
        va_end(a);
        fputc('\n', g_log);
        fflush(g_log);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void OpenLog()
{
    GetModuleFileNameW(g_self, g_dir, MAX_PATH);
    wchar_t* slash = wcsrchr(g_dir, L'\\');
    if (slash) slash[1] = 0;
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sBG3HorizontalWheel.log", g_dir);
    g_log = _wfsopen(path, L"w", _SH_DENYWR);
}

struct Settings {
    bool enabled = true;
    bool invert = false;
    // 120 per notch is Windows' WHEEL_DELTA, the unit the game itself uses for the main wheel (it
    // multiplies SDL's notch count by 120), so 100 percent scrolls as far as one main-wheel notch.
    int speedPercent = 100;
    // How many wheel events to log, so a test run shows what arrived without growing the log.
    int logEvents = 20;
} g_set;

void ReadSettings()
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sBG3HorizontalWheel.ini", g_dir);
    g_set.enabled = GetPrivateProfileIntW(L"HorizontalWheel", L"Enabled", 1, path) != 0;
    g_set.invert = GetPrivateProfileIntW(L"HorizontalWheel", L"Invert", 0, path) != 0;
    int s = (int)GetPrivateProfileIntW(L"HorizontalWheel", L"SpeedPercent", 100, path);
    g_set.speedPercent = s < 10 ? 10 : (s > 1000 ? 1000 : s);
    g_set.logEvents = (int)GetPrivateProfileIntW(L"HorizontalWheel", L"LogEvents", 20, path);
    Log("settings: Enabled=%d Invert=%d SpeedPercent=%d LogEvents=%d", g_set.enabled, g_set.invert,
        g_set.speedPercent, g_set.logEvents);
}

// ---------------------------------------------------------------------------------------------
// bg3.exe image and pattern search

uint8_t* g_text = nullptr;
size_t g_textSize = 0;

// The exe's first section called `name`.
bool FindSection(const char* name, uint8_t** start, size_t* size)
{
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (memcmp(sec->Name, name, strlen(name) + 1) == 0) {
            *start = base + sec->VirtualAddress;
            *size = sec->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

bool InText(const void* p, size_t n = 1)
{
    auto b = (const uint8_t*)p;
    return b >= g_text && b + n <= g_text + g_textSize;
}

uintptr_t Rva(const void* p) { return (uintptr_t)p - (uintptr_t)GetModuleHandleW(nullptr); }

// A byte pattern in hex, "??" for any byte.
struct Pattern {
    uint8_t bytes[192] = {};
    bool any[192] = {};
    size_t len = 0;
    explicit Pattern(const char* s)
    {
        while (*s && len < sizeof(bytes)) {
            if (*s == ' ') {
                s++;
                continue;
            }
            if (s[0] == '?') {
                any[len++] = true;
            } else {
                char h[3] = {s[0], s[1], 0};
                bytes[len++] = (uint8_t)strtoul(h, nullptr, 16);
            }
            s += 2;
        }
    }
    bool At(const uint8_t* p) const
    {
        for (size_t i = 0; i < len; i++)
            if (!any[i] && p[i] != bytes[i]) return false;
        return true;
    }
};

// Every match in [from, from+size). Returns the count, stores up to `max` hits.
int FindAll(const Pattern& pat, const uint8_t* from, size_t size, const uint8_t** hits, int max)
{
    int n = 0;
    if (size < pat.len) return 0;
    const uint8_t* end = from + size - pat.len;
    for (const uint8_t* p = from; p <= end; p++) {
        p = (const uint8_t*)memchr(p, pat.bytes[0], end - p + 1);
        if (!p) break;
        if (pat.At(p)) {
            if (n < max) hits[n] = p;
            n++;
        }
    }
    return n;
}

const uint8_t* RipTarget(const uint8_t* insn, int dispOffset, int insnLen)
{
    int32_t d;
    memcpy(&d, insn + dispOffset, 4);
    return insn + insnLen + d;
}

// Every E8 call in .text to `fn`. Returns the count, stores up to `max` sites.
int FindCalls(const uint8_t* fn, uint8_t** sites, int max)
{
    int n = 0;
    for (uint8_t* p = g_text; p + 5 <= g_text + g_textSize; p++) {
        p = (uint8_t*)memchr(p, 0xE8, g_text + g_textSize - 5 - p + 1);
        if (!p) break;
        if (RipTarget(p, 1, 5) == fn) {
            if (n < max) sites[n] = p;
            n++;
        }
    }
    return n;
}

// The game's input function, from its first 64 bytes (unique in bg3.exe 2026-11-20).
const Pattern kInputFn(
    "48 89 5c 24 08 55 56 57 41 54 41 55 41 56 41 57 48 83 ec 40 4d 8b f8 4c 8b f2 48 8b f9 41 8b 30"
    "f2 41 0f 10 40 14 f2 0f 11 44 24 30 41 8b 40 1c 89 44 24 38 66 c7 02 00 00 0f b6 91 c0 01 00 00");
// Inside it: the lock at mgr+0x198 ...
const Pattern kLock("48 8d 81 98 01 00 00 48 89 84 24 98 00 00 00");
// ... the cursor read (mov rax,[rip+X]; cvttss2si r13d,[rax]; cvttss2si r12d,[rax+4]; cmp esi,4Eh) ...
const Pattern kCursor("48 8b 05 ?? ?? ?? ?? f3 44 0f 2c 28 f3 44 0f 2c 60 04 83 fe 4e");
// ... and the main wheel call: view = mgr->[0x70]; view->vt[0xD8](x, y, value * 120).
const Pattern kWheel(
    "48 8b 4f 70 48 8b 01 f3 0f 10 44 24 34 f3 0f 59 c1 f3 44 0f 2c c8 45 8b c4 41 8b d5 ff 90 d8 00 00 00");

constexpr size_t kInputFnSpan = 0x500;  // the function is 0x4BE bytes long
constexpr ptrdiff_t kMgrView = 0x70;
constexpr ptrdiff_t kMgrViewGate = 0x78;  // must be set when flag 0x10 is, or the game skips input
constexpr ptrdiff_t kMgrLock = 0x198;
constexpr ptrdiff_t kMgrFlags = 0x1C0;
constexpr int kSlotWheel = 0xD8 / 8;   // 27, the one the game calls
constexpr int kSlotHWheel = 0xE0 / 8;  // 28
constexpr int kLockTries = 4000;       // the game's own count (cmp ebx, 0FA0h)

// ---------------------------------------------------------------------------------------------
// Capturing the UI manager

// One stub per call site, allocated within 2 GB of bg3.exe so a rel32 call can reach it:
//   mov [rip+14], rcx     48 89 0D 0E 00 00 00
//   jmp [rip+0]           FF 25 00 00 00 00
//   dq  input function
//   dq  captured manager  (written by the stub)
struct alignas(8) Stub {
    uint8_t code[13];
    uint8_t pad[3];  // keeps the two qwords 8-aligned: the mov writes at +21, see Build
    uint64_t target;
    void* mgr;
};

Stub* g_stubs = nullptr;
int g_stubCount = 0;

void* AllocNear(const void* near_, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    uintptr_t start = ((uintptr_t)near_ & ~(gran - 1));
    // Search downward then upward, staying well inside rel32 reach.
    for (uintptr_t d = gran; d < 0x70000000; d += gran) {
        for (int dir = -1; dir <= 1; dir += 2) {
            uintptr_t a = dir < 0 ? start - d : start + d;
            void* p = VirtualAlloc((void*)a, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
    }
    return nullptr;
}

void BuildStub(Stub* s, const uint8_t* target)
{
    // The mov stores rcx at the 'mgr' field: rip after the mov is s+7, the field is at s+24.
    static_assert(offsetof(Stub, mgr) == 24, "stub layout");
    static_assert(offsetof(Stub, target) == 16, "stub layout");
    // mov [rip+disp32], rcx: disp = 24 - 7 = 17. jmp [rip+disp32]: rip after it is s+13, target at
    // s+16, so disp = 3.
    const uint8_t code[13] = {0x48, 0x89, 0x0D, 0x11, 0x00, 0x00, 0x00, 0xFF, 0x25, 0x03, 0x00, 0x00, 0x00};
    memcpy(s->code, code, sizeof(code));
    memset(s->pad, 0xCC, sizeof(s->pad));
    s->target = (uint64_t)target;
    s->mgr = nullptr;
}

// Points the E8 call at `site` at `target`, which must be within rel32 reach.
bool PatchCall(uint8_t* site, const void* target)
{
    int64_t rel = (int64_t)((const uint8_t*)target - (site + 5));
    if (rel < INT32_MIN || rel > INT32_MAX) return false;
    int32_t r = (int32_t)rel;
    DWORD old;
    if (!VirtualProtect(site + 1, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(site + 1, &r, 4);
    VirtualProtect(site + 1, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

const float* const* g_cursor = nullptr;  // the game's global pointer to {x, y} in floats

bool InstallCapture()
{
    if (!FindSection(".text", &g_text, &g_textSize)) {
        Log("no .text section");
        return false;
    }
    const uint8_t* hits[4];
    int n = FindAll(kInputFn, g_text, g_textSize, hits, 4);
    if (n != 1) {
        Log("input function: %d matches, want 1; this game version is not supported", n);
        return false;
    }
    const uint8_t* fn = hits[0];
    Log("input function at +0x%llx", (unsigned long long)Rva(fn));

    // Check the parts we rely on are where this build expects them.
    const uint8_t* h;
    if (FindAll(kLock, fn, kInputFnSpan, &h, 1) != 1 || FindAll(kWheel, fn, kInputFnSpan, &h, 1) != 1) {
        Log("input function changed: lock or wheel call not found; this game version is not supported");
        return false;
    }
    if (FindAll(kCursor, fn, kInputFnSpan, &h, 1) != 1) {
        Log("cursor read not found; this game version is not supported");
        return false;
    }
    g_cursor = (const float* const*)RipTarget(h, 3, 7);

    uint8_t* sites[4];
    int ns = FindCalls(fn, sites, 4);
    if (ns < 1 || ns > 4) {
        Log("calls to the input function: %d, want 1-4; this game version is not supported", ns);
        return false;
    }
    g_stubs = (Stub*)AllocNear(fn, sizeof(Stub) * ns);
    if (!g_stubs) {
        Log("could not allocate stubs near bg3.exe");
        return false;
    }
    for (int i = 0; i < ns; i++) {
        BuildStub(&g_stubs[i], fn);
        if (!PatchCall(sites[i], &g_stubs[i])) {
            Log("could not patch call site %d at +0x%llx", i, (unsigned long long)Rva(sites[i]));
            return false;  // earlier sites stay patched; their stubs only record and jump on
        }
        Log("call site %d at +0x%llx -> stub", i, (unsigned long long)Rva(sites[i]));
    }
    g_stubCount = ns;
    return true;
}

// The manager the game passed most recently through the first call site that has one.
uint8_t* CapturedMgr()
{
    for (int i = 0; i < g_stubCount; i++) {
        void* m = *(void* volatile*)&g_stubs[i].mgr;
        if (m) return (uint8_t*)m;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------------------------
// Self-check: is slot 28 MouseHWheel?

std::atomic<int> g_state{0};  // 0 not checked yet, 1 on, -1 off

const uint8_t* FollowJumps(const uint8_t* f)
{
    for (int i = 0; i < 4 && InText(f, 5); i++) {
        if (f[0] == 0xE9) f = RipTarget(f, 1, 5);
        else if (f[0] == 0xEB) f = f + 2 + (int8_t)f[1];
        else break;
    }
    return f;
}

void HexLine(const uint8_t* p, size_t n, char* out, size_t cap)
{
    size_t k = 0;
    for (size_t i = 0; i < n && k + 4 < cap; i++) k += sprintf_s(out + k, cap - k, "%02x ", p[i]);
}

// Noesis's MouseWheel and MouseHWheel do the same thing on different axes, so their code should
// match except for call targets and constants. Count equal bytes over the start of each.
bool CheckSlots(void* view)
{
    auto vt = *(const uint8_t* const**)view;
    const uint8_t* w = vt[kSlotWheel];
    const uint8_t* hw = vt[kSlotHWheel];
    Log("view vtable at +0x%llx; slot %d +0x%llx, slot %d +0x%llx", (unsigned long long)Rva(vt), kSlotWheel,
        (unsigned long long)Rva(w), kSlotHWheel, (unsigned long long)Rva(hw));
    if (!InText(w, 64) || !InText(hw, 64)) {
        Log("self-check: a slot is outside bg3.exe code; off");
        return false;
    }
    const uint8_t* a = FollowJumps(w);
    const uint8_t* b = FollowJumps(hw);
    constexpr size_t kN = 48;
    int same = 0;
    for (size_t i = 0; i < kN; i++) same += a[i] == b[i];
    char ha[200], hb[200];
    HexLine(a, kN, ha, sizeof(ha));
    HexLine(b, kN, hb, sizeof(hb));
    Log("slot %d code (+0x%llx): %s", kSlotWheel, (unsigned long long)Rva(a), ha);
    Log("slot %d code (+0x%llx): %s", kSlotHWheel, (unsigned long long)Rva(b), hb);
    // Two copies of one function differ only in rel32 call targets and a constant or two, so most
    // of 48 bytes match; unrelated functions share the prologue at most (about 10-15 bytes).
    bool ok = a != b && same >= 32;
    Log("self-check: %d of %zu bytes match; %s", same, kN, ok ? "on" : "off");
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Letting a list that can't scroll sideways pass the side wheel on
//
// Noesis's ScrollViewer::OnMouseWheel scrolls its content and then marks the event handled whatever
// happened, as WPF's does. So a list that only scrolls up and down, such as the inventory grid,
// swallows the side wheel and the party panel behind it never sees it. We put a wrapper in that
// method's vtable slot: for a horizontal event over a viewer that can't scroll sideways, it returns
// without touching the event, so the event goes on to the next viewer out. Everything else goes to
// the original unchanged.

// The whole method (0x14467d840 in bg3.exe 2026-11-20), rel32 call targets wildcarded. It pins every
// offset the wrapper uses: handled at args+0x10, rotation at args+0x38, orientation at args+0x3c (0 =
// horizontal: the side wheel arrived as 0 in the 0.2.2 run, 2026-11-20), the IScrollInfo at
// viewer+0x288, and IScrollInfo's wheel methods at +0xd0 to +0xe8, which fixes that interface's layout
// for the getters below.
const Pattern kSvWheel(
    "40 57 b8 20 00 00 00 e8 ?? ?? ?? ?? 48 2b e0 80 7a 10 00 48 8b fa 0f 85 8e 00 00 00 84 81 90 02"
    "00 00 0f 85 82 00 00 00 48 89 5c 24 30 48 8b 99 88 02 00 00 48 85 db 74 68 83 7a 3c 01 8b 4a 38"
    "48 89 74 24 38 48 8b 33 75 2a 85 c9 79 13 e8 ?? ?? ?? ?? 0f 28 c8 48 8b cb ff 96 e8 00 00 00 eb"
    "3b e8 ?? ?? ?? ?? 0f 28 c8 48 8b cb ff 96 e0 00 00 00 eb 28 85 c9 79 13 e8 ?? ?? ?? ?? 0f 28 c8"
    "48 8b cb ff 96 d0 00 00 00 eb 11 e8 ?? ?? ?? ?? 0f 28 c8 48 8b cb ff 96 d8 00 00 00 48 8b 74 24"
    "38 48 8b 5c 24 30 c6 47 10 01 48 83 c4 20 5f c3");

constexpr ptrdiff_t kArgsHandled = 0x10;
constexpr ptrdiff_t kArgsOrientation = 0x3c;
constexpr int kHorizontal = 0;
constexpr ptrdiff_t kSvScrollInfo = 0x288;
// IScrollInfo slots, read from ScrollContentPresenter's implementation (bg3.exe 2026-11-20): +0x30
// returns the CanHorizontallyScroll byte, +0x50 the extent width, +0x60 the viewport width. Slots
// +0xd0 to +0xe8 are the four MouseWheel methods the original calls.
constexpr int kSiCanHScroll = 0x30 / 8;
constexpr int kSiExtentWidth = 0x50 / 8;
constexpr int kSiViewportWidth = 0x60 / 8;

using SvWheelFn = void (*)(void* viewer, void* args);
SvWheelFn g_svWheelOrig = nullptr;
std::atomic<int> g_passLogged{0};

void SvWheel(void* viewer, void* args)
{
    auto a = (uint8_t*)args;
    if (!a[kArgsHandled] && *(int32_t*)(a + kArgsOrientation) == kHorizontal) {
        void* si = *(void**)((uint8_t*)viewer + kSvScrollInfo);
        if (si) {
            auto vt = *(void***)si;
            bool canH = ((bool (*)(void*))vt[kSiCanHScroll])(si);
            float extent = ((float (*)(void*))vt[kSiExtentWidth])(si);
            float viewport = ((float (*)(void*))vt[kSiViewportWidth])(si);
            // Half a pixel of slack: a list that fits exactly can report a hair more than it shows.
            bool pass = !canH || extent - viewport < 0.5f;
            if (g_passLogged.load() < g_set.logEvents) {
                g_passLogged++;
                Log("viewer %p (vtable +0x%llx) can=%d extent=%.1f viewport=%.1f: %s", viewer,
                    (unsigned long long)Rva(*(void**)viewer), canH, extent, viewport, pass ? "passed on" : "kept");
            }
            if (pass) return;
        } else if (g_passLogged.load() < g_set.logEvents) {
            g_passLogged++;
            Log("viewer %p has no scroll info: kept", viewer);
        }
    }
    g_svWheelOrig(viewer, args);
}

// Points every vtable entry that holds ScrollViewer::OnMouseWheel at SvWheel. Failing leaves the rest
// of the DLL working: only lists that can't scroll sideways keep swallowing the side wheel.
void InstallPassOn()
{
    const uint8_t* hits[2];
    int n = FindAll(kSvWheel, g_text, g_textSize, hits, 2);
    if (n != 1) {
        Log("ScrollViewer wheel method: %d matches, want 1; lists keep the side wheel", n);
        return;
    }
    const uint8_t* fn = hits[0];
    g_svWheelOrig = (SvWheelFn)fn;
    uint8_t* rdata;
    size_t rdataSize;
    int patched = 0;
    if (FindSection(".rdata", &rdata, &rdataSize)) {
        auto q = (const void**)rdata;
        for (size_t k = 0; k < rdataSize / sizeof(void*); k++) {
            if (q[k] != fn) continue;
            DWORD old;
            if (!VirtualProtect((void*)&q[k], sizeof(void*), PAGE_READWRITE, &old)) continue;
            // One aligned 8-byte store, so a UI thread reading the slot sees the old or the new value.
            InterlockedExchangePointer((void* volatile*)&q[k], (void*)&SvWheel);
            VirtualProtect((void*)&q[k], sizeof(void*), old, &old);
            Log("ScrollViewer wheel slot at +0x%llx -> pass-on wrapper", (unsigned long long)Rva(&q[k]));
            patched++;
        }
    }
    Log("ScrollViewer wheel method at +0x%llx; %d vtable slot(s) patched", (unsigned long long)Rva(fn), patched);

    // The game's own ScrollViewer subclass, which the inventory uses, overrides the method and calls
    // the base one directly (one E8 call in bg3.exe and bg3_dx11.exe, 2026-11-20), so the slot above
    // never sees it. Point each direct call at a stub that jumps to SvWheel. This runs while the DLL
    // loads, before the UI exists, like the call-site capture.
    uint8_t* sites[4];
    int ns = FindCalls(fn, sites, 4);
    if (ns > 4) {
        Log("direct calls to the ScrollViewer wheel method: %d, want 0-4; left alone", ns);
        return;
    }
    if (ns == 0) {
        Log("no direct calls to the ScrollViewer wheel method");
        return;
    }
    // jmp [rip+0]; dq SvWheel. 14 bytes, padded to 16.
    auto stubs = (uint8_t*)AllocNear(fn, 16 * ns);
    if (!stubs) {
        Log("could not allocate jump stubs near bg3.exe; direct calls left alone");
        return;
    }
    for (int i = 0; i < ns; i++) {
        uint8_t* s = stubs + 16 * i;
        const uint8_t jmp[6] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
        memcpy(s, jmp, sizeof(jmp));
        void* target = (void*)&SvWheel;
        memcpy(s + 6, &target, sizeof(target));
        s[14] = s[15] = 0xCC;
        if (!PatchCall(sites[i], s)) {
            Log("could not patch direct call %d at +0x%llx", i, (unsigned long long)Rva(sites[i]));
            continue;
        }
        Log("direct call %d at +0x%llx -> pass-on wrapper", i, (unsigned long long)Rva(sites[i]));
    }
}

// ---------------------------------------------------------------------------------------------
// Sending the horizontal wheel to the view

using WheelFn = bool (*)(void* view, int x, int y, int rotation);

std::atomic<int> g_logged{0};

void Deliver(int rotation)
{
    uint8_t* mgr = CapturedMgr();
    if (!mgr) return;  // the game hasn't sent any input yet
    uint8_t flags = *(volatile uint8_t*)(mgr + kMgrFlags);
    if ((flags & 0x10) && *(void* volatile*)(mgr + kMgrViewGate) == nullptr) return;  // as the game

    auto cs = (CRITICAL_SECTION*)(mgr + kMgrLock);
    int tries = 0;
    while (!TryEnterCriticalSection(cs)) {
        if (++tries >= kLockTries) return;  // the game drops the event too
        YieldProcessor();
    }
    void* view = *(void**)(mgr + kMgrView);
    bool handled = false;
    int x = 0, y = 0;
    if (view) {
        int st = g_state.load();
        if (st == 0) {
            st = CheckSlots(view) ? 1 : -1;
            g_state.store(st);
        }
        if (st == 1) {
            const float* pos = *g_cursor;
            x = (int)pos[0];  // truncation, as the game's cvttss2si
            y = (int)pos[1];
            auto fn = (WheelFn)(*(void***)view)[kSlotHWheel];
            handled = fn(view, x, y, rotation);
        }
    }
    LeaveCriticalSection(cs);
    if (view && g_state.load() == 1 && g_logged.load() < g_set.logEvents) {
        g_logged++;
        Log("hwheel rotation %d at (%d, %d): %s", rotation, x, y, handled ? "handled" : "not handled");
    }
}

// SDL2's SDL_MouseWheelEvent, version 2.30 (the game ships SDL2.dll 2.30.6).
constexpr uint32_t kSDL_MOUSEWHEEL = 0x403;
constexpr uint32_t kSDL_TOUCH_MOUSEID = 0xFFFFFFFFu;
struct SdlWheel {
    uint32_t type, timestamp, windowID, which;
    int32_t x, y;
    uint32_t direction;  // 1 = SDL_MOUSEWHEEL_FLIPPED
    float preciseX, preciseY;
    int32_t mouseX, mouseY;
};

float g_carry = 0;  // fractions of a step left over, so smooth-scrolling wheels add up
std::atomic<int> g_seen{0};

int __cdecl OnSdlEvent(void*, void* ev)
{
    auto e = (const SdlWheel*)ev;
    if (e->type != kSDL_MOUSEWHEEL || e->which == kSDL_TOUCH_MOUSEID) return 1;
    if (e->preciseX == 0.0f) return 1;
    if (g_seen.load() < g_set.logEvents) {
        g_seen++;
        Log("SDL wheel x=%d y=%d preciseX=%.3f preciseY=%.3f direction=%u", e->x, e->y, e->preciseX,
            e->preciseY, e->direction);
    }
    if (g_state.load() < 0) return 1;
    float v = e->preciseX * (e->direction == 1 ? -1.0f : 1.0f) * (g_set.invert ? -1.0f : 1.0f);
    // Called from the thread that pumps SDL events; one thread, so g_carry needs no lock.
    g_carry += v * 120.0f * (float)g_set.speedPercent / 100.0f;
    int rot = (int)g_carry;
    if (rot == 0) return 1;
    g_carry -= (float)rot;
    Deliver(rot);
    return 1;
}

// ---------------------------------------------------------------------------------------------
// Start-up

DWORD WINAPI Init(void*)
{
    // Wait for the game to start sending UI input; by then SDL is up and its event watch list exists.
    for (int i = 0; i < 20 * 60 * 10 && !CapturedMgr(); i++) Sleep(50);
    if (!CapturedMgr()) {
        Log("no UI input after 10 minutes; giving up");
        return 0;
    }
    HMODULE sdl = GetModuleHandleW(L"SDL2.dll");
    using AddWatch = void(__cdecl*)(int(__cdecl*)(void*, void*), void*);
    auto add = sdl ? (AddWatch)GetProcAddress(sdl, "SDL_AddEventWatch") : nullptr;
    if (!add) {
        Log("SDL2.dll or SDL_AddEventWatch not found");
        return 0;
    }
    add(&OnSdlEvent, nullptr);
    Log("UI manager at %p; SDL event watch added", CapturedMgr());
    return 0;
}

void Start()
{
    OpenLog();
    Log("BG3 Horizontal Wheel 1.0.0");
    ReadSettings();
    if (!g_set.enabled) {
        Log("Enabled=0; doing nothing");
        return;
    }
    // Patching the call sites must happen before the game runs them: their rel32 fields cross an
    // 8-byte boundary, so the write can't be atomic. SDL not loaded or not started means the game
    // hasn't begun.
    if (HMODULE sdl = GetModuleHandleW(L"SDL2.dll")) {
        using WasInit = uint32_t(__cdecl*)(uint32_t);
        auto wi = (WasInit)GetProcAddress(sdl, "SDL_WasInit");
        if (wi && wi(0) != 0) {
            Log("loaded after the game started SDL; not patching (load this DLL with the native mod loader)");
            return;
        }
    }
    if (!InstallCapture()) return;
    InstallPassOn();
    if (HANDLE t = CreateThread(nullptr, 0, &Init, nullptr, 0, nullptr)) CloseHandle(t);
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void*)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        Start();
    }
    return TRUE;
}
