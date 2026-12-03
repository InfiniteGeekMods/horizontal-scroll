# Horizontal Scroll

A native DLL (not a pak mod) for Baldur's Gate 3. It passes the mouse's horizontal wheel, such as an MX Master's thumb
wheel or a tilt wheel, to the game's UI. A panel that scrolls sideways, such as the party panel, moves under the cursor
the way the main wheel moves a list up and down. A mouse with one wheel gets the same with Shift held.

Download it from [Nexus Mods](https://www.nexusmods.com/baldursgate3/mods/26777). What changed in each version is in the
[changelog](CHANGELOG.md).

## Install

1. Install [Native Mod Loader](https://www.nexusmods.com/baldursgate3/mods/944), which loads every DLL in the game's
   `bin\NativeMods\`.
2. Install Horizontal Scroll with Vortex, or put `BG3HorizontalWheel.dll` in the game's `bin\NativeMods\` yourself.

It works with both `bg3.exe` and `bg3_dx11.exe`, and writes `BG3HorizontalWheel.log` and
[`BG3HorizontalWheel.ini`](#settings) beside itself.

To remove it, uninstall it in Vortex or delete the DLL. To turn it off and keep it installed, set `Enabled=0`.

## Settings

The DLL makes `BG3HorizontalWheel.ini` the first time the game runs with it, and never writes over one that exists. A
change takes effect the next time the game starts.

| Setting | Default | What it does |
|---|---|---|
| `Enabled` | `1` | `0` turns the mod off without removing it. |
| `Invert` | `0` | `1` reverses the direction, for when panels scroll the opposite way from the wheel. |
| `ModifierWheel` | `Shift` | The key to hold so the main wheel scrolls sideways: `Shift`, `Ctrl`, `Alt`, or `Off`. |
| `SpeedPercent` | `200` | How far one wheel step scrolls sideways. `100` matches one step of the main wheel. |
| `LogEvents` | `0` | How many wheel events to write to the log. |

## Known limits

- The hotbar moves one slot for each step of the side wheel, whatever `SpeedPercent` says.
- An occasional Shift + wheel step over an inventory list scrolls the list up and down as well. It happens when the
  game's UI is busy at that moment ("Main wheel with a key held", below).
- A game patch that changes the code the DLL looks for turns off the part that needs it, or the whole mod. The log says
  which.

## Why a DLL

The game feeds only the main wheel to its UI, which is made with Noesis: it calls `IView::MouseWheel`, and nothing calls
`IView::MouseHWheel`. A Script Extender mod can't fill the gap:

- Writing a ScrollViewer's `HorizontalOffset` from Lua moves the scroll bar but not the content.
- The hotbar scrolls sideways through a setting of its own, `ls:ScrollViewerHelper.MouseWheelScrollsHorizontally`. Script
  Extender finds no such property to read or set on another panel.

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
- **The hotbar.** Its `ScrollViewerHelper` takes the wheel before any ScrollViewer sees it and goes by the main wheel's
  sign, where wheel down means right. The side wheel's sign is the other way around, so the hotbar reads a sideways step
  backward. It also moves one slot on any step, even a step of 1. So the first step sent is a step of 1 the other way. If
  a list kept it, the rest follows, and the list ends where the whole step would have put it. If no list kept it, nothing
  more is sent, and the hotbar moves one slot, the right way. Without the pass-on wrapper, the whole step goes as it is.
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
- **Main wheel with a key held.** Right after adding the watch, the DLL sets an SDL event filter (`SDL_SetEventFilter`). It
  first reads any filter already set (`SDL_GetEventFilter`), and calls it for every event it passes on. SDL runs the filter
  before the watch and the queue, on the same thread.
  - For a main-wheel event with `ModifierWheel`'s key held (`SDL_GetModState`), it turns
    −`preciseY` × 120 × `SpeedPercent` / 100 into a sideways step, so wheel down scrolls right.
  - It sends a step of 1 to slot 28 the way the watch does, and counts whether the pass-on wrapper kept it for a
    ScrollViewer. If one did, it sends the rest of the step and drops the up-and-down event.
  - Otherwise the event goes on unchanged, as over the hotbar or open ground. So the hotbar scrolls and the camera zooms as
    they do without the mod.
  - A first step that finds the UI lock busy gets no answer, so its notch passes on as a plain wheel notch, which over an
    inventory list scrolls the list. To make that rare, each step waits up to 12 ms more for the lock, giving its time slice
    away between tries (`TakeUiLock`). It never blocks on the lock, which could freeze the game.
  - The hotbar moves on each step of 1 too, which would make it shake when the wheel is rolled fast. So a notch within
    100 ms and 8 pixels of one whose first step was handled but kept by no list sends no step, and passes on. A notch that
    found the lock busy, or one that a list kept, never starts this skipping.
  - If the pass-on wrapper isn't installed, the view's answer to the whole step decides instead.

## Risks

- If slot 28 isn't MouseHWheel yet passes the self-check, the call goes to the wrong function: likely a crash on the first
  side-wheel step. The log's two byte lines are there to rule that out first.
- The SDL watch and filter run on the thread that pumps SDL events. If that thread already held the UI lock when it pumps,
  the call would re-enter the view during a UI update. Nothing in the code read does this.
- Setting the filter discards the SDL events queued at that moment (SDL 2.30.6 source). It happens once, when the game first
  sends UI input. In theory, a key released in that instant could stay held in the game until it is pressed again.
- If the view reports "handled" over open ground while the pass-on wrapper isn't installed, Shift + wheel stops zooming the
  camera. `ModifierWheel=Off` turns it off.
- A mod that sets its own SDL filter after this DLL replaces this one's: Shift + wheel stops, and the side wheel keeps
  working.

## Build

Needs Visual Studio 2022 with C++ and CMake. From this folder:

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The DLL is `build/Release/BG3HorizontalWheel.dll`. It uses the static runtime (/MT), so it needs no redistributable. Its
version is set in one place, `project(... VERSION ...)` in `CMakeLists.txt`.

## Test in game

1. Start the game, load a save, and roll the side wheel over the party panel when it overflows.
2. Open the inventory and roll the side wheel over its item slots: the party panel should move. Then check that the main
   wheel still scrolls the inventory up and down.
3. Hold Shift and roll the main wheel over the inventory's item slots, then in the spellbook and the character sheet: the
   party panel should move, and wheel down should move it right. Then hold Shift and roll it over open ground: the camera
   should zoom as it does without Shift.
4. Close the game and read `bin\NativeMods\BG3HorizontalWheel.log`. Set `LogEvents=20` first to get the per-event lines
   below:
   - "Horizontal Scroll x.y.z.n": the DLL loaded, and which build it is.
   - "ini: none found, wrote the default": a first run wrote the ini. There is no line when one exists. An ini from 1.0 has
     no `ModifierWheel` line and gets Shift; the settings line says which.
   - "1 vtable slot(s) patched" and "direct call 0 ... -> pass-on wrapper": the pass-on is in.
   - "viewer ... can=0 ...: passed on": a list handed the side wheel on. "kept" lines show viewers that reported room to
     scroll sideways.
   - "call site 0/1 ... -> stub" and "SDL event watch added": the DLL loaded in time.
   - "self-check: N of 48 bytes match; on/off", with both slots' bytes: whether slot 28 looked right.
   - "SDL event filter set (previous: none)": Shift + wheel is in. It reads "ModifierWheel=Off; no SDL event filter" when the
     ini turns it off.
   - "SDL wheel ..." lines: what the wheel sent. "SDL wheel with the key held" is the main wheel. "hwheel rotation ... from
     the side wheel" or "from the main wheel", then "handled" or "not handled", says whether Noesis acted. Over open ground,
     Shift + wheel should read "not handled".
5. If panels move the wrong way, set `Invert=1`. If something else uses Shift + wheel, set `ModifierWheel` to `Ctrl`, `Alt`,
   or `Off`.

## Credits

- The Nexus page's icon is by Delapouite, [game-icons.net](https://game-icons.net), CC BY 3.0.

## License

[MIT](LICENSE).
