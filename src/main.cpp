#define SDL_MAIN_USE_CALLBACKS 1

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_sdl3.h>
#include <implot3d.h>

#include <array>
#include <cmath>
#include <vector>

using Microsoft::WRL::ComPtr;

constexpr int WIN_WIDTH = 640;
constexpr int WIN_HEIGHT = 480;
constexpr UINT FRAME_COUNT = 2;
constexpr UINT SRV_HEAP_SIZE = 64;

struct DescriptorHeapAllocator
{
    ID3D12DescriptorHeap *heap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE heap_start_cpu {};
    D3D12_GPU_DESCRIPTOR_HANDLE heap_start_gpu {};
    UINT heap_handle_increment = 0;
    std::vector<int> free_indices;

    void create(ID3D12Device *device, ID3D12DescriptorHeap *target_heap)
    {
        heap = target_heap;
        D3D12_DESCRIPTOR_HEAP_DESC desc = heap->GetDesc();
        heap_start_cpu = heap->GetCPUDescriptorHandleForHeapStart();
        heap_start_gpu = heap->GetGPUDescriptorHandleForHeapStart();
        heap_handle_increment = device->GetDescriptorHandleIncrementSize(desc.Type);
        free_indices.reserve(desc.NumDescriptors);
        for (int n = static_cast<int>(desc.NumDescriptors); n > 0; --n)
        {
            free_indices.push_back(n - 1);
        }
    }

    void destroy()
    {
        heap = nullptr;
        free_indices.clear();
    }

    void alloc(D3D12_CPU_DESCRIPTOR_HANDLE *out_cpu_handle, D3D12_GPU_DESCRIPTOR_HANDLE *out_gpu_handle)
    {
        if (free_indices.empty())
        {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SRV descriptor heap exhausted");
            out_cpu_handle->ptr = 0;
            out_gpu_handle->ptr = 0;
            return;
        }

        const int idx = free_indices.back();
        free_indices.pop_back();
        out_cpu_handle->ptr = heap_start_cpu.ptr + static_cast<SIZE_T>(idx) * heap_handle_increment;
        out_gpu_handle->ptr = heap_start_gpu.ptr + static_cast<UINT64>(idx) * heap_handle_increment;
    }

    void free(D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle, D3D12_GPU_DESCRIPTOR_HANDLE /*gpu_handle*/)
    {
        const int cpu_idx = static_cast<int>((cpu_handle.ptr - heap_start_cpu.ptr) / heap_handle_increment);
        free_indices.push_back(cpu_idx);
    }
};

struct AppState
{
    SDL_Window *window = nullptr;
    HANDLE fence_event = nullptr;

    UINT rtv_descriptor_size = 0;
    UINT frame_index = 0;
    UINT width = 0;
    UINT height = 0;

    UINT64 next_fence_value = 0;
    std::array<UINT64, FRAME_COUNT> fence_values {};

    bool imgui_initialized = false;
    bool implot3d_initialized = false;
    bool sdl3_backend_initialized = false;
    bool dx12_backend_initialized = false;

    Uint64 last_ticks = 0;
    float phase = 0.0f;

    DescriptorHeapAllocator srv_desc_heap_alloc;

    // Declared before dependent GPU objects so ComPtr releases them before the device
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> command_queue;
    ComPtr<IDXGISwapChain3> swap_chain;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12DescriptorHeap> srv_heap;
    std::array<ComPtr<ID3D12Resource>, FRAME_COUNT> render_targets;
    std::array<ComPtr<ID3D12CommandAllocator>, FRAME_COUNT> command_allocators;
    ComPtr<ID3D12GraphicsCommandList> command_list;
    ComPtr<ID3D12Fence> fence;
};

static void wait_for_gpu(AppState *state)
{
    if (!state || !state->command_queue || !state->fence || !state->fence_event)
    {
        return;
    }

    const UINT64 fence_value = ++state->next_fence_value;
    if (SUCCEEDED(state->command_queue->Signal(state->fence.Get(), fence_value)))
    {
        if (state->fence->GetCompletedValue() < fence_value)
        {
            if (SUCCEEDED(state->fence->SetEventOnCompletion(fence_value, state->fence_event)))
            {
                WaitForSingleObjectEx(state->fence_event, INFINITE, FALSE);
            }
        }
    }
}

static void move_to_next_frame(AppState *state)
{
    const UINT64 current_fence_value = ++state->next_fence_value;
    if (FAILED(state->command_queue->Signal(state->fence.Get(), current_fence_value)))
    {
        return;
    }

    state->fence_values[state->frame_index] = current_fence_value;
    state->frame_index = state->swap_chain->GetCurrentBackBufferIndex();

    if (state->fence->GetCompletedValue() < state->fence_values[state->frame_index])
    {
        if (SUCCEEDED(state->fence->SetEventOnCompletion(state->fence_values[state->frame_index], state->fence_event)))
        {
            WaitForSingleObjectEx(state->fence_event, INFINITE, FALSE);
        }
    }
}

static bool create_device(IDXGIFactory4 *factory, ComPtr<ID3D12Device> &device)
{
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 desc {};
        adapter->GetDesc1(&desc);

        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
        {
            continue;
        }

        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        {
            char name[256] {};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, static_cast<int>(sizeof(name)), nullptr, nullptr);
            SDL_Log("DirectX 12 Adapter: %s", name);
            return true;
        }
    }

    if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf()))))
    {
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        {
            SDL_Log("DirectX 12 Adapter: WARP (software fallback)");
            return true;
        }
    }

    return false;
}

static bool create_render_targets(AppState *state)
{
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = state->rtv_heap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < FRAME_COUNT; ++i)
    {
        if (FAILED(state->swap_chain->GetBuffer(i, IID_PPV_ARGS(&state->render_targets[i]))))
        {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "IDXGISwapChain3::GetBuffer(%u) failed", i);
            return false;
        }

        state->device->CreateRenderTargetView(state->render_targets[i].Get(), nullptr, rtv_handle);
        rtv_handle.ptr += state->rtv_descriptor_size;
    }

    return true;
}

static bool resize_swap_chain(AppState *state, UINT new_width, UINT new_height)
{
    if (new_width == 0 || new_height == 0)
    {
        return true;
    }

    if (new_width == state->width && new_height == state->height)
    {
        return true;
    }

    wait_for_gpu(state);

    for (auto &rt : state->render_targets)
    {
        rt.Reset();
    }

    if (FAILED(state->swap_chain->ResizeBuffers(
            FRAME_COUNT,
            new_width,
            new_height,
            DXGI_FORMAT_R8G8B8A8_UNORM,
            0)))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "IDXGISwapChain3::ResizeBuffers failed");
        return false;
    }

    state->width = new_width;
    state->height = new_height;
    state->frame_index = state->swap_chain->GetCurrentBackBufferIndex();

    return create_render_targets(state);
}

static bool init_imgui_and_implot3d(AppState *state)
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    state->imgui_initialized = true;

    ImPlot3D::CreateContext();
    state->implot3d_initialized = true;

    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ImGui::StyleColorsDark();

    if (!ImGui_ImplSDL3_InitForD3D(state->window))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "ImGui_ImplSDL3_InitForD3D failed");
        return false;
    }
    state->sdl3_backend_initialized = true;

    ImGui_ImplDX12_InitInfo init_info {};
    init_info.Device = state->device.Get();
    init_info.CommandQueue = state->command_queue.Get();
    init_info.NumFramesInFlight = static_cast<int>(FRAME_COUNT);
    init_info.RTVFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    init_info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    init_info.UserData = &state->srv_desc_heap_alloc;
    init_info.SrvDescriptorHeap = state->srv_heap.Get();
    init_info.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo *info,
                                         D3D12_CPU_DESCRIPTOR_HANDLE *out_cpu_handle,
                                         D3D12_GPU_DESCRIPTOR_HANDLE *out_gpu_handle) {
        auto *allocator = static_cast<DescriptorHeapAllocator *>(info->UserData);
        allocator->alloc(out_cpu_handle, out_gpu_handle);
    };
    init_info.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo *info,
                                        D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle,
                                        D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle) {
        auto *allocator = static_cast<DescriptorHeapAllocator *>(info->UserData);
        allocator->free(cpu_handle, gpu_handle);
    };

    if (!ImGui_ImplDX12_Init(&init_info))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "ImGui_ImplDX12_Init failed");
        return false;
    }
    state->dx12_backend_initialized = true;

    return true;
}

SDL_AppResult SDL_AppInit(void **appstate, [[maybe_unused]] int argc, [[maybe_unused]] char *argv[])
{
    auto *state = new AppState {};
    *appstate = state;

    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_Init failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    state->window = SDL_CreateWindow("SDL3 Static + ImPlot3D + DirectX 12",
        WIN_WIDTH, WIN_HEIGHT,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!state->window)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateWindow failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    SDL_PropertiesID props = SDL_GetWindowProperties(state->window);
    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to get Win32 HWND from SDL window");
        return SDL_APP_FAILURE;
    }

    UINT dxgi_factory_flags = 0;
#ifndef NDEBUG
    {
        ComPtr<ID3D12Debug> debug_controller;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug_controller))))
        {
            debug_controller->EnableDebugLayer();
            dxgi_factory_flags |= DXGI_CREATE_FACTORY_DEBUG;
            SDL_Log("DirectX 12 debug layer enabled");
        }
    }
#endif

    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory2(dxgi_factory_flags, IID_PPV_ARGS(&factory))))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateDXGIFactory2 failed");
        return SDL_APP_FAILURE;
    }

    if (!create_device(factory.Get(), state->device))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to create DirectX 12 device");
        return SDL_APP_FAILURE;
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc {};
    queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(state->device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&state->command_queue))))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateCommandQueue failed");
        return SDL_APP_FAILURE;
    }

    int w = 0;
    int h = 0;
    SDL_GetWindowSizeInPixels(state->window, &w, &h);
    state->width = (w > 0) ? static_cast<UINT>(w) : static_cast<UINT>(WIN_WIDTH);
    state->height = (h > 0) ? static_cast<UINT>(h) : static_cast<UINT>(WIN_HEIGHT);

    DXGI_SWAP_CHAIN_DESC1 swap_chain_desc {};
    swap_chain_desc.BufferCount = FRAME_COUNT;
    swap_chain_desc.Width = state->width;
    swap_chain_desc.Height = state->height;
    swap_chain_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swap_chain_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap_chain_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swap_chain_desc.SampleDesc.Count = 1;

    ComPtr<IDXGISwapChain1> swap_chain1;
    if (FAILED(factory->CreateSwapChainForHwnd(
            state->command_queue.Get(),
            hwnd,
            &swap_chain_desc,
            nullptr,
            nullptr,
            &swap_chain1)))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateSwapChainForHwnd failed");
        return SDL_APP_FAILURE;
    }

    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    if (FAILED(swap_chain1.As(&state->swap_chain)))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to query IDXGISwapChain3");
        return SDL_APP_FAILURE;
    }

    state->frame_index = state->swap_chain->GetCurrentBackBufferIndex();

    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc {};
    rtv_heap_desc.NumDescriptors = FRAME_COUNT;
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(state->device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&state->rtv_heap))))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateDescriptorHeap (RTV) failed");
        return SDL_APP_FAILURE;
    }

    state->rtv_descriptor_size = state->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_DESCRIPTOR_HEAP_DESC srv_heap_desc {};
    srv_heap_desc.NumDescriptors = SRV_HEAP_SIZE;
    srv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(state->device->CreateDescriptorHeap(&srv_heap_desc, IID_PPV_ARGS(&state->srv_heap))))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateDescriptorHeap (SRV) failed");
        return SDL_APP_FAILURE;
    }

    state->srv_desc_heap_alloc.create(state->device.Get(), state->srv_heap.Get());

    if (!create_render_targets(state))
    {
        return SDL_APP_FAILURE;
    }

    for (UINT i = 0; i < FRAME_COUNT; ++i)
    {
        if (FAILED(state->device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&state->command_allocators[i]))))
        {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateCommandAllocator(%u) failed", i);
            return SDL_APP_FAILURE;
        }
    }

    if (FAILED(state->device->CreateCommandList(
            0,
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            state->command_allocators[state->frame_index].Get(),
            nullptr,
            IID_PPV_ARGS(&state->command_list))))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateCommandList failed");
        return SDL_APP_FAILURE;
    }

    if (FAILED(state->command_list->Close()))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Initial ID3D12GraphicsCommandList::Close failed");
        return SDL_APP_FAILURE;
    }

    if (FAILED(state->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence))))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateFence failed");
        return SDL_APP_FAILURE;
    }

    state->fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!state->fence_event)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CreateEventW failed");
        return SDL_APP_FAILURE;
    }

    if (!init_imgui_and_implot3d(state))
    {
        return SDL_APP_FAILURE;
    }

    state->last_ticks = SDL_GetTicksNS();

    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    auto *state = static_cast<AppState *>(appstate);
    if (state && state->sdl3_backend_initialized)
    {
        ImGui_ImplSDL3_ProcessEvent(event);
    }

    if (event->type == SDL_EVENT_QUIT)
    {
        return SDL_APP_SUCCESS;
    }

    if (event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
    {
        if (state && state->swap_chain && event->window.data1 > 0 && event->window.data2 > 0)
        {
            if (!resize_swap_chain(state, static_cast<UINT>(event->window.data1), static_cast<UINT>(event->window.data2)))
            {
                return SDL_APP_FAILURE;
            }
        }
    }

    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    auto *state = static_cast<AppState *>(appstate);
    if (!state || !state->swap_chain || !state->command_list || !state->dx12_backend_initialized)
    {
        return SDL_APP_CONTINUE;
    }

    if (SDL_GetWindowFlags(state->window) & SDL_WINDOW_MINIMIZED)
    {
        SDL_Delay(16);
        return SDL_APP_CONTINUE;
    }

    const Uint64 now = SDL_GetTicksNS();
    const float dt = (state->last_ticks > 0 && now > state->last_ticks)
                         ? static_cast<float>(now - state->last_ticks) / 1'000'000'000.0f
                         : (1.0f / 60.0f);
    state->last_ticks = now;

    // Clamp dt so dragging the window never jumps the animation
    const float clamped_dt = dt < 0.1f ? dt : 0.1f;
    state->phase += clamped_dt * 1.5f;

    // Update dynamic 3D helix data
    constexpr int N = 200;
    constexpr float kTwoPi = 2.0f * 3.14159265358979323846f;
    std::array<float, N> xs {};
    std::array<float, N> ys {};
    std::array<float, N> zs {};
    for (int i = 0; i < N; ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(N - 1);
        const float angle = t * 3.0f * kTwoPi + state->phase;
        xs[i] = 0.5f + 0.35f * std::cos(angle);
        ys[i] = 0.5f + 0.35f * std::sin(angle);
        zs[i] = t;
    }

    ImGui_ImplDX12_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    // Fill the window cleanly with the ImPlot3D panel
    const ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
    ImGui::Begin("ImPlot3D", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);

    if (ImPlot3D::BeginPlot("Dynamic 3D Helix", ImVec2(-1.0f, -1.0f)))
    {
        ImPlot3D::PlotLine("Helix", xs.data(), ys.data(), zs.data(), N);
        ImPlot3D::EndPlot();
    }

    ImGui::End();
    ImGui::Render();

    if (FAILED(state->command_allocators[state->frame_index]->Reset()))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CommandAllocator::Reset failed");
        return SDL_APP_FAILURE;
    }

    if (FAILED(state->command_list->Reset(state->command_allocators[state->frame_index].Get(), nullptr)))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CommandList::Reset failed");
        return SDL_APP_FAILURE;
    }

    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = state->render_targets[state->frame_index].Get();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    state->command_list->ResourceBarrier(1, &barrier);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = state->rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rtv_handle.ptr += static_cast<SIZE_T>(state->frame_index) * state->rtv_descriptor_size;

    const float clear_color[4] = { 0.12f, 0.12f, 0.14f, 1.0f };
    state->command_list->ClearRenderTargetView(rtv_handle, clear_color, 0, nullptr);
    state->command_list->OMSetRenderTargets(1, &rtv_handle, FALSE, nullptr);

    ID3D12DescriptorHeap *heaps[] = { state->srv_heap.Get() };
    state->command_list->SetDescriptorHeaps(1, heaps);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), state->command_list.Get());

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    state->command_list->ResourceBarrier(1, &barrier);

    if (FAILED(state->command_list->Close()))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "CommandList::Close failed");
        return SDL_APP_FAILURE;
    }

    ID3D12CommandList *command_lists[] = { state->command_list.Get() };
    state->command_queue->ExecuteCommandLists(1, command_lists);

    if (FAILED(state->swap_chain->Present(1, 0)))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "IDXGISwapChain3::Present failed");
        return SDL_APP_FAILURE;
    }

    move_to_next_frame(state);

    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, [[maybe_unused]] SDL_AppResult result)
{
    if (auto *state = static_cast<AppState *>(appstate))
    {
        wait_for_gpu(state);

        if (state->dx12_backend_initialized)
        {
            ImGui_ImplDX12_Shutdown();
        }
        if (state->sdl3_backend_initialized)
        {
            ImGui_ImplSDL3_Shutdown();
        }
        if (state->implot3d_initialized)
        {
            ImPlot3D::DestroyContext();
        }
        if (state->imgui_initialized)
        {
            ImGui::DestroyContext();
        }

        state->srv_desc_heap_alloc.destroy();

        if (state->fence_event)
        {
            CloseHandle(state->fence_event);
            state->fence_event = nullptr;
        }

        if (state->window)
        {
            SDL_DestroyWindow(state->window);
            state->window = nullptr;
        }

        delete state;
    }

    SDL_Quit();
}
