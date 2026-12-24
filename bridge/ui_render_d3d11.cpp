#define NOMINMAX
#include <d3d11.h>
#include <wrl/client.h>

#define GLFW_INCLUDE_NONE
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_glfw.h>

#include "ui_render.hpp"

using Microsoft::WRL::ComPtr;

namespace {
ComPtr<ID3D11Device> g_device;
ComPtr<ID3D11DeviceContext> g_context;
ComPtr<IDXGISwapChain> g_chain;
int g_width = 0, g_height = 0;

bool create(HWND window)
{
    DXGI_SWAP_CHAIN_DESC d{};
    d.BufferCount = 2;
    d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.OutputWindow = window;
    d.SampleDesc.Count = 1;
    d.Windowed = TRUE;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const D3D_DRIVER_TYPE types[] = {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}; // WARP: in software
    for (const D3D_DRIVER_TYPE type : types) {
        if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                                    &g_chain, &g_device, nullptr, &g_context)))
            return true;
    }
    return false;
}
} // namespace

void render_hints() { glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API); }

bool render_start(GLFWwindow* window)
{
    return create(glfwGetWin32Window(window)) && ImGui_ImplGlfw_InitForOther(window, true) &&
           ImGui_ImplDX11_Init(g_device.Get(), g_context.Get());
}

void render_new_frame() { ImGui_ImplDX11_NewFrame(); }

void render_present(GLFWwindow* window)
{
    int w = 0, h = 0;
    glfwGetFramebufferSize(window, &w, &h);
    if (!w || !h) return; // minimized
    if (w != g_width || h != g_height) {
        g_chain->ResizeBuffers(0, UINT(w), UINT(h), DXGI_FORMAT_UNKNOWN, 0);
        g_width = w;
        g_height = h;
    }
    ComPtr<ID3D11Texture2D> buffer;
    ComPtr<ID3D11RenderTargetView> view;
    if (SUCCEEDED(g_chain->GetBuffer(0, IID_PPV_ARGS(&buffer))) &&
        SUCCEEDED(g_device->CreateRenderTargetView(buffer.Get(), nullptr, &view))) {
        const float black[4] = {0, 0, 0, 1};
        g_context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
        g_context->ClearRenderTargetView(view.Get(), black);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_context->OMSetRenderTargets(0, nullptr, nullptr);
    }
    const HRESULT hr = g_chain->Present(1, 0);
    if (hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET) return;

    // The graphics driver was updated or restarted: start over with a new device.
    ImGui_ImplDX11_Shutdown();
    g_context.Reset();
    g_chain.Reset();
    g_device.Reset();
    g_width = g_height = 0;
    if (!create(glfwGetWin32Window(window)) || !ImGui_ImplDX11_Init(g_device.Get(), g_context.Get()))
        glfwSetWindowShouldClose(window, GLFW_TRUE);
}

void render_stop()
{
    ImGui_ImplDX11_Shutdown();
    g_context.Reset();
    g_chain.Reset();
    g_device.Reset();
}
