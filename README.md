# Riceport Window Manager

This repository currently builds the layout engine for Dwindle, Master and Scrolling. It uses Qt Core and builds without Quickshell. The engine and its existing tests were imported from the Riceport Quickshell fork at commit 2204a0e0d1ef3dab73bbcdc308794acd623f2faf. See LICENSE and LICENSE-GPL.

Run from a Visual Studio Developer PowerShell with CMake, Ninja and Qt 6.11 or newer:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=<Qt-SDK>
cmake --build build
ctest --test-dir build --output-on-failure
```

The Quickshell integration uses the Riceport::WindowLayout CMake target. Set RICEPORT_WINDOW_MANAGER_SOURCE_DIR to the checkout of this repository when configuring Quickshell.

The native window controller, workspace visibility, animations and QML compatibility adapter still live in the Quickshell fork. The next extraction boundary is the native window controller and workspace state, with the QML adapter calling into the manager.

## riceport-wm.exe

`riceport-wm.exe` is the process that will own window management. For now it hosts the IPC endpoints and forwards between Quickshell and other clients; the window logic still runs inside the shell.

It speaks the Hyprland socket protocol over named pipes that only the current user (and SYSTEM) can open. `<base>` is `\\.\pipe\riceport-wm.<user SID>.<session id>`:
iceport-wm.<user SID>.<session id>`:

- `<base>.socket`: one request per connection, like Hyprland's `.socket.sock`. `dispatch <args>` (optionally with a `j/`-style flag prefix) is forwarded to the shell and answered with `ok`. Other requests answer `unknown request`.
- `<base>.socket2`: event stream, like `.socket2.sock`, one `name>>data` line per event.
- `<base>.provider` and `<base>.provider-in`: the shell's connection. The shell writes `E name>>data` events and `R <id> <reply>` answers to `.provider`, and reads `D <id> <request>` dispatches from `.provider-in`. Two one-way pipes avoid synchronous reads blocking writes on the same handle.

Usage:

```powershell
riceport-wm.exe                          # host the endpoints
riceport-wm.exe --shell <command line>   # host them and run the shell, restarting it after a crash
riceport-wm.exe msg dispatch workspace 2 # like hyprctl dispatch
riceport-wm.exe events                   # print the event stream
```

Only one instance runs per session. With `--shell`, a crash restarts the shell after a short backoff, at most five times a minute; a clean exit ends the manager.
