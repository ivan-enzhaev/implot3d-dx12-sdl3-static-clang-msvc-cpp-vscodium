# ImPlot3D with DirectX 12 (Static SDL3 + Clang/LLD)

Interactive, animated 3D helix plot built with **ImPlot3D 0.5**, **Dear ImGui 1.93.1** (`imgui_impl_dx12` + `imgui_impl_sdl3`), and **DirectX 12** in C++20 using static **SDL3 3.4.22** (SDL3 callbacks and native Win32 `HWND` via `SDL_GetWindowProperties()`), double-buffered flip-model swap chain, and Clang/LLD (`clang-cl` / `lld-link`, MSVC, static `/MT` runtime with zero external DLL dependencies) in VSCodium (CMake Presets + Ninja + clangd + CodeLLDB) on Windows.

Step-by-step [Guide](https://ivan-enzhaev.github.io/tutorials/sdl3-dx12/windows/implot3d-dx12-sdl3-static-clang-msvc-cpp-vscodium).

![Screenshot](screenshots/implot3d-dx12-sdl3-static-clang-msvc-cpp-vscodium.png)
