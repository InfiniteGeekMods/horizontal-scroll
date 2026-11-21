# BG3 Horizontal Wheel

A native DLL (not a pak mod) for Baldur's Gate 3. It passes the mouse's horizontal wheel, such as an MX Master's thumb
wheel or a tilt wheel, to the game's UI. A panel that scrolls sideways, such as the party panel, moves under the cursor
the way the main wheel moves a list up and down.

Later versions are named Horizontal Scroll. Download it from [Nexus Mods](https://www.nexusmods.com/baldursgate3/mods/26777).

## Install

1. Install [Native Mod Loader](https://www.nexusmods.com/baldursgate3/mods/944), which loads every DLL in the game's
   `bin\NativeMods\`.
2. Install the mod with Vortex, or put `BG3HorizontalWheel.dll` and `BG3HorizontalWheel.ini` in the game's
   `bin\NativeMods\` yourself.

It writes `BG3HorizontalWheel.log` beside itself. To remove it, uninstall it in Vortex or delete both files. To turn it off
and keep it installed, set `Enabled=0`.

## Settings

They are in [`BG3HorizontalWheel.ini`](BG3HorizontalWheel.ini). An update replaces that file, so keep a copy of your changes.

| Setting | Shipped as | What it does |
|---|---|---|
| `Enabled` | `1` | `0` turns the mod off without removing it. |
| `Invert` | `0` | `1` reverses the direction, for when panels scroll the opposite way from the wheel. |
| `SpeedPercent` | `200` | How far one step of the side wheel scrolls. `100` matches one step of the main wheel. |
| `LogEvents` | `0` | How many side-wheel events to write to the log. |

## Known limits

- The side wheel moves the hotbar the opposite way. The hotbar scrolls sideways through a setting of its own,
  `ls:ScrollViewerHelper.MouseWheelScrollsHorizontally`, which goes by the main wheel's sign, where wheel down means right.
  The side wheel's sign is the other way around.
- A game patch that changes the code the DLL looks for turns off the part that needs it, or the whole mod. The log says
  which.

## Why a DLL

The game feeds only the main wheel to its UI, which is made with Noesis: it calls `IView::MouseWheel`, and nothing calls
`IView::MouseHWheel`. A Script Extender mod can't fill the gap: writing a ScrollViewer's `HorizontalOffset` from Lua moves
the scroll bar but not the content.

## How it works

Addresses are from the `bg3.exe` of November 20, 2026, except where `bg3_dx11.exe` is named. They move with every game
patch and differ between the two executables, so the DLL finds everything by byte pattern. If a pattern that it can't do
without isn't found once, it logs that and turns itself off.

- **The input function** (`0x1420c4480`) sends mouse input to the view. It takes the UI manager's lock (a
  CRITICAL_SECTION at mgr+0x198: up to 4000 `TryEnterCriticalSection` tries, else it drops the event), reads the cursor
  from a global (`0x1463d93e0`, a pointer to two floats), and calls view (mgr+0x70) vtable slot 27, MouseWheel, with
  notches × 120. The UI update takes the same lock around its own view calls, so a call made under it follows the game's
  own locking.
- **Capture.** The game calls the input function from two places (`0x1412151dd`, `0x141215990`). The DLL points both calls
  at a 13-byte stub that saves the manager pointer and jumps on to the input function. It patches them while it loads,
  before the game runs them. If SDL has already started, it doesn't patch.
- **Delivery.** An SDL event watch (`SDL_AddEventWatch`, SDL2.dll 2.30.6) sees each `SDL_MOUSEWHEEL` with a non-zero
  `preciseX`. It scales that by 120 × `SpeedPercent` / 100 and keeps leftover fractions for smooth-scrolling wheels. Then
  it does what the input function does: the same flag check, the same lock tries, the same cursor read, and a call to
  vtable slot 28.
- **Self-check.** Slot 28 should be MouseHWheel by the order of Noesis's `IView` (slots 23 to 27 match ButtonDown,
  ButtonUp, DoubleClick, Move, and Wheel), but nothing in the game names it. Before its first call, the DLL compares the
  first 48 bytes of slots 27 and 28, logs both, and turns itself off unless at least 32 match.
- **Pass-on.** Over the inventory's slots, the wheel event reaches the list's own ScrollViewer first. That one can't scroll
  sideways, but it marks the event handled anyway, so the party panel behind it never sees it. The cause is Noesis's
  `ScrollViewer::OnMouseWheel` (`0x14467d840`):
  - It returns early if the event is handled, and takes the IScrollInfo at viewer+0x288.
  - It reads the rotation (args+0x38) and the orientation (args+0x3c, where 0 is horizontal), then calls one of
    IScrollInfo's four wheel methods (vtable +0xd0 to +0xe8).
  - It sets handled (args+0x10) whatever the outcome.

  The DLL finds the method by its whole 176 bytes, with call targets left out, and points every `.rdata` entry that holds
  it at a wrapper: one entry, slot 63 of the ScrollViewer vtable (`0x145336ab8`). For a horizontal event, the wrapper asks
  the IScrollInfo for CanHorizontallyScroll (+0x30), ExtentWidth (+0x50), and ViewportWidth (+0x60). If the viewer can't
  scroll, or has under half a pixel to scroll, the wrapper returns without marking the event handled, so it goes on to the
  next viewer out. Everything else goes to the original. A viewer at its edge still keeps the event. If the method isn't
  found once, the DLL logs it, and the rest keeps working.
- **Direct call.** The game's own ScrollViewer subclass (its override is at `0x142123990` in `bg3_dx11.exe`) checks two
  conditions and a flag at +0x342, then calls the base method directly, past the vtable. The DLL points every such call
  (one in each executable) at a 14-byte stub, allocated near the executable, that jumps to the same wrapper.

## Risks

- If slot 28 isn't MouseHWheel yet passes the self-check, the call goes to the wrong function: likely a crash on the first
  side-wheel step. The log's two byte lines are there to rule that out first.
- The SDL watch runs on the thread that pumps SDL events. If that thread already held the UI lock when it pumps, the call
  would re-enter the view during a UI update. Nothing in the code read does this.

## Build

Needs Visual Studio 2022 with C++ and CMake. From this folder:

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The DLL is `build/Release/BG3HorizontalWheel.dll`. It uses the static runtime (/MT), so it needs no redistributable.

## License

[MIT](LICENSE).
