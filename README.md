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
