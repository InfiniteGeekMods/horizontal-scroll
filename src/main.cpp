// Horizontal Scroll: passes the mouse's horizontal wheel (tilt or thumb wheel) to the game's UI,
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
//   - The side wheel's first step is a reversed step of 1, which the hotbar, reading sideways steps
//     backward, takes the right way; a list that keeps it gets the rest (OnSdlEvent).
//   - For a mouse with one wheel, an SDL event filter turns the main wheel into the side wheel while a
//     key (ModifierWheel, Shift by default) is held, and drops the up-and-down event only if a list
//     kept the first sideways step ("The main wheel with a key held", below).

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
    // 200 is what the ini has always shipped with.
    int speedPercent = 200;
    // How many wheel events to log, so a test run shows what arrived without growing the log.
    int logEvents = 0;
    // SDL_Keymod bits that turn the main wheel sideways while any is held; 0 for none. Shift by
    // default, the Windows convention for sideways scrolling with one wheel.
    uint16_t modifier = kModShift;
    static constexpr uint16_t kModShift = 0x0003;  // KMOD_LSHIFT | KMOD_RSHIFT
    static constexpr uint16_t kModCtrl = 0x00C0;   // KMOD_LCTRL | KMOD_RCTRL
    static constexpr uint16_t kModAlt = 0x0300;    // KMOD_LALT | KMOD_RALT
} g_set;

// The ini a player gets on first run. The zip ships no ini: a file the DLL writes isn't one Vortex
// installed, so an update or a purge leaves the player's edits alone. Values match g_set's defaults.
const char kDefaultIni[] =
    "[HorizontalWheel]\r\n"
    "; 0 turns the mod off without removing it.\r\n"
    "Enabled=1\r\n"
    "; 1 if panels scroll the opposite way from the wheel.\r\n"
    "Invert=0\r\n"
    "; Hold this key and roll the main wheel to scroll sideways: Shift, Ctrl, Alt, or Off.\r\n"
    "ModifierWheel=Shift\r\n"
    "; How far one wheel step scrolls sideways; 100 matches one step of the main wheel.\r\n"
    "SpeedPercent=200\r\n"
    "; How many wheel events to write to BG3HorizontalWheel.log; 0 for none.\r\n"
    "LogEvents=0\r\n";

// Writes the default ini if there is none. CREATE_NEW never touches an existing file.
void WriteDefaultIni(const wchar_t* path)
{
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS) Log("ini: none found, and writing the default failed (error %lu)", err);
        return;
    }
    DWORD wrote = 0;
    BOOL ok = WriteFile(f, kDefaultIni, (DWORD)(sizeof(kDefaultIni) - 1), &wrote, nullptr);
    CloseHandle(f);
    Log(ok ? "ini: none found, wrote the default" : "ini: none found, writing the default failed");
}

void ReadSettings()
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sBG3HorizontalWheel.ini", g_dir);
    WriteDefaultIni(path);
    const Settings def;
    g_set.enabled = GetPrivateProfileIntW(L"HorizontalWheel", L"Enabled", def.enabled, path) != 0;
    g_set.invert = GetPrivateProfileIntW(L"HorizontalWheel", L"Invert", def.invert, path) != 0;
    int s = (int)GetPrivateProfileIntW(L"HorizontalWheel", L"SpeedPercent", def.speedPercent, path);
    g_set.speedPercent = s < 10 ? 10 : (s > 1000 ? 1000 : s);
    g_set.logEvents = (int)GetPrivateProfileIntW(L"HorizontalWheel", L"LogEvents", def.logEvents, path);
    // An ini from 1.0.1 or earlier has no ModifierWheel line, so it gets the default.
    wchar_t mod[16];
    GetPrivateProfileStringW(L"HorizontalWheel", L"ModifierWheel", L"Shift", mod, 16, path);
    const char* modName = "Shift";
    if (_wcsicmp(mod, L"Shift") == 0) {
        g_set.modifier = Settings::kModShift;
    } else if (_wcsicmp(mod, L"Ctrl") == 0) {
        g_set.modifier = Settings::kModCtrl;
        modName = "Ctrl";
    } else if (_wcsicmp(mod, L"Alt") == 0) {
        g_set.modifier = Settings::kModAlt;
        modName = "Alt";
    } else if (_wcsicmp(mod, L"Off") == 0) {
        g_set.modifier = 0;
        modName = "Off";
    } else {
        Log("ini: ModifierWheel=%ls is not Shift, Ctrl, Alt, or Off; using Shift", mod);
    }
    Log("settings: Enabled=%d Invert=%d ModifierWheel=%s SpeedPercent=%d LogEvents=%d", g_set.enabled,
        g_set.invert, modName, g_set.speedPercent, g_set.logEvents);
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
// Sideways steps a ScrollViewer kept for itself. The main wheel's filter reads it around its first
// step to learn whether a list, rather than a preview helper such as the hotbar's, took that step.
std::atomic<int> g_svKept{0};
// True once any ScrollViewer path runs through SvWheel. Set while the DLL loads, before the UI exists.
bool g_svHooked = false;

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
        g_svKept++;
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
            g_svHooked = true;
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
        g_svHooked = true;
    }
}

// ---------------------------------------------------------------------------------------------
// Sending the horizontal wheel to the view

using WheelFn = bool (*)(void* view, int x, int y, int rotation);

std::atomic<int> g_logged{0};

// Logs why a step never reached the view, while LogEvents lasts. Always false, for Deliver to return.
bool NotSent(int rotation, const char* from, const char* why)
{
    if (g_logged.load() < g_set.logEvents) {
        g_logged++;
        Log("hwheel rotation %d from the %s: not sent (%s)", rotation, from, why);
    }
    return false;
}

// Takes the UI lock, waiting up to kLockWaitUs for it. The game's own input function spins kLockTries
// times (microseconds) and then drops the event. That was too short for a sideways step: in 1.1.0.6's
// run, with the inventory open, 44% of Shift + wheel first steps found the lock busy, and a step with no
// answer passes on as a plain notch that scrolls the list under the panel. The game's UI update holds the
// lock for part of each frame, so after the spin this gives up the thread and tries again, for at most
// one frame. Never EnterCriticalSection: a holder that waits on this thread would freeze the game.
// `waitedUs` gets the time spent past the spin, for the log.
constexpr int64_t kLockWaitUs = 12000;  // one frame at the engine's ~94 Hz is 10.6 ms, plus margin
bool TakeUiLock(CRITICAL_SECTION* cs, int64_t* waitedUs)
{
    *waitedUs = 0;
    for (int tries = 0; tries < kLockTries; tries++) {
        if (TryEnterCriticalSection(cs)) return true;
        YieldProcessor();
    }
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    for (;;) {
        SwitchToThread();
        bool got = TryEnterCriticalSection(cs) != 0;
        QueryPerformanceCounter(&t);
        *waitedUs = (t.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart;
        if (got) return true;
        if (*waitedUs >= kLockWaitUs) return false;
    }
}

// Sends one sideways step to the view. True only when the view says it acted on it; false when it
// didn't, or the call never happened (no manager yet, the game's gate, the lock not taken, no view, or
// the self-check off). `from` names the wheel in the log.
bool Deliver(int rotation, const char* from)
{
    uint8_t* mgr = CapturedMgr();
    if (!mgr) return NotSent(rotation, from, "no UI input yet");
    uint8_t flags = *(volatile uint8_t*)(mgr + kMgrFlags);
    if ((flags & 0x10) && *(void* volatile*)(mgr + kMgrViewGate) == nullptr)
        return NotSent(rotation, from, "the game's view gate is shut");  // the game skips the view here too

    auto cs = (CRITICAL_SECTION*)(mgr + kMgrLock);
    int64_t waitedUs = 0;
    if (!TakeUiLock(cs, &waitedUs)) return NotSent(rotation, from, "UI lock busy for 12 ms");
    void* view = *(void**)(mgr + kMgrView);
    if (!view) {
        LeaveCriticalSection(cs);
        return NotSent(rotation, from, "no view");
    }
    bool handled = false;
    int x = 0, y = 0;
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
    LeaveCriticalSection(cs);
    if (st == 1 && g_logged.load() < g_set.logEvents) {
        g_logged++;
        Log("hwheel rotation %d at (%d, %d) from the %s: %s (lock wait %lld us)", rotation, x, y, from,
            handled ? "handled" : "not handled", (long long)waitedUs);
    }
    return handled;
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
    // Without SvWheel there is nothing to count, so the whole step goes as it is.
    if (!g_svHooked) {
        Deliver(rot, "side wheel");
        return 1;
    }
    // The hotbar's helper reads a sideways step backward and moves one slot on any step, even a step of
    // 1 (README, "Known gaps"; the 1.1.0.7 shaking). So the first step is a step of 1 the other way. If a
    // list kept it, the rest follows, and the list ends up where the whole step would have put it. If it
    // was handled but no list kept it, the hotbar took it and has already moved the right way, so nothing
    // more is sent: one slot per event, which is one notch for 62 of 63 hotbar events in the 1.1.0.8 run.
    int back = rot > 0 ? -1 : 1;
    int kept0 = g_svKept.load();
    Deliver(back, "side wheel, first (reversed)");
    if (g_svKept.load() != kept0) Deliver(rot - back, "side wheel, rest");
    return 1;
}

// ---------------------------------------------------------------------------------------------
// The main wheel with a key held
//
// A mouse with one wheel has no side wheel to send. While ModifierWheel's key is held, an SDL event
// filter sends each main-wheel step to the view as a sideways one. SDL runs the filter inside
// SDL_PushEvent before any watch and before the queue, on the same thread as the watch above, and a
// filter that returns 0 drops the event (SDL 2.30.6, SDL_events.c). The side wheel stays in the
// watch, so it keeps working if another mod replaces this filter later.
//
// The view's "handled" can't decide alone: over the hotbar a preview helper takes a sideways step
// before any ScrollViewer sees it and runs it the wrong way, while the plain wheel already scrolls
// the hotbar right. So the filter sends a step of 1 (1/120 of a notch) first, and counts whether a
// ScrollViewer kept it (g_svKept, in SvWheel). If one did, such as the party panel's, the rest of
// the step goes sideways too and the game never sees the up-and-down event. Otherwise (the hotbar,
// open ground, or the step never sent) the event goes on unchanged, so the hotbar scrolls and the
// camera zooms as before. Probe 1.1.0.4 ran this (docs/hwheel analysis, 4.4): over the hotbar 52
// first steps read "handled" with no ScrollViewer run, at the inventory the party panel kept 20, and
// over open ground 8 read "not handled".
//
// A first step that finds the UI lock busy gets no answer and passes on as a plain notch, which
// scrolls an inventory list up and down under the party panel. Deliver waits up to a frame for the
// lock (TakeUiLock) so that this is rare.
//
// The hotbar's helper moves on each step of 1 as well, and with the passed-on notch behind it, the
// hotbar shook back and forth when rolled fast (owner, 1.1.0.7; Shift + wheel with the mod off doesn't).
// So a notch that comes soon after one whose first step was handled but kept by no list, at the same
// spot, sends no step and passes on. Nothing is held back, and a notch that found the lock busy, or a
// list's answer, never starts the skipping.
constexpr uint32_t kSkipMs = 100;  // 248 of 257 hotbar gaps in the 1.1.0.7 run; a slower notch asks again
constexpr int32_t kSkipPx = 8;     // all 248 of those notches were within 8 px of the one before
bool g_skipping = false;           // the last notch's step was handled and kept by no list, or skipped
uint32_t g_lastMs = 0;
int32_t g_lastX = 0, g_lastY = 0;

using SdlFilter = int(__cdecl*)(void* userdata, void* event);
SdlFilter g_prevFilter = nullptr;  // the filter set before ours, if any; called for what we pass on
void* g_prevUserdata = nullptr;
using GetModStateFn = int(__cdecl*)();
GetModStateFn g_getModState = nullptr;
float g_mainCarry = 0;  // as g_carry, for the main wheel
std::atomic<int> g_mainLogged{0};

int PassOn(void* ev) { return g_prevFilter ? g_prevFilter(g_prevUserdata, ev) : 1; }

int __cdecl OnSdlFilter(void*, void* ev)
{
    auto e = (const SdlWheel*)ev;
    if (e->type != kSDL_MOUSEWHEEL || e->which == kSDL_TOUCH_MOUSEID) return PassOn(ev);
    if (e->preciseX != 0.0f || e->preciseY == 0.0f) return PassOn(ev);
    if ((g_getModState() & g_set.modifier) == 0) return PassOn(ev);
    if (g_seen.load() < g_set.logEvents) {
        g_seen++;
        Log("SDL wheel with the key held: y=%d preciseY=%.3f direction=%u", e->y, e->preciseY, e->direction);
    }
    if (g_state.load() < 0) return PassOn(ev);
    // Minus: SDL counts wheel up as positive, and wheel down scrolls right, as the hotbar does and as
    // Windows apps do with Shift.
    float v = -e->preciseY * (e->direction == 1 ? -1.0f : 1.0f) * (g_set.invert ? -1.0f : 1.0f);
    g_mainCarry += v * 120.0f * (float)g_set.speedPercent / 100.0f;
    int rot = (int)g_mainCarry;
    if (rot == 0) return PassOn(ev);
    g_mainCarry -= (float)rot;
    // Without SvWheel there is nothing to count, so the view's answer to the whole step decides.
    if (!g_svHooked) return Deliver(rot, "main wheel") ? 0 : PassOn(ev);
    bool nearby = std::abs(e->mouseX - g_lastX) <= kSkipPx && std::abs(e->mouseY - g_lastY) <= kSkipPx;
    bool skip = g_skipping && e->timestamp - g_lastMs <= kSkipMs && nearby;
    g_lastMs = e->timestamp;
    g_lastX = e->mouseX;
    g_lastY = e->mouseY;
    bool kept = false;
    const char* what = "no step sent (a helper took the last notch's here), passed on";
    if (!skip) {
        int first = rot > 0 ? 1 : -1;
        int kept0 = g_svKept.load();
        bool handled = Deliver(first, "main wheel, first");
        kept = g_svKept.load() != kept0;
        g_skipping = handled && !kept;
        if (kept && rot != first) Deliver(rot - first, "main wheel, rest");
        what = kept ? "a list kept the first step; sent the rest, dropped the event" : "passed on";
    }
    if (g_mainLogged.load() < g_set.logEvents) {
        g_mainLogged++;
        Log("main wheel rotation %d: %s", rot, what);
    }
    return kept ? 0 : PassOn(ev);
}

// Sets the filter, keeping any earlier one to call. SDL_SetEventFilter also discards the events
// queued at that moment (SDL_events.c); this runs once, as the game starts sending UI input.
void InstallFilter(HMODULE sdl)
{
    if (g_set.modifier == 0) {
        Log("ModifierWheel=Off; no SDL event filter");
        return;
    }
    using GetFilter = int(__cdecl*)(SdlFilter* filter, void** userdata);
    using SetFilter = void(__cdecl*)(SdlFilter filter, void* userdata);
    auto get = (GetFilter)GetProcAddress(sdl, "SDL_GetEventFilter");
    auto set = (SetFilter)GetProcAddress(sdl, "SDL_SetEventFilter");
    g_getModState = (GetModStateFn)GetProcAddress(sdl, "SDL_GetModState");
    if (!get || !set || !g_getModState) {
        Log("SDL_GetEventFilter, SDL_SetEventFilter, or SDL_GetModState not found; no main-wheel scrolling");
        return;
    }
    get(&g_prevFilter, &g_prevUserdata);
    set(&OnSdlFilter, nullptr);
    if (g_prevFilter) Log("SDL event filter set (previous: %p, called after ours)", (void*)g_prevFilter);
    else Log("SDL event filter set (previous: none)");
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
    InstallFilter(sdl);
    return 0;
}

void Start()
{
    OpenLog();
    Log("Horizontal Scroll " HW_VERSION);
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
