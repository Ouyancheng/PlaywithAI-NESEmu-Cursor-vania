#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <commdlg.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <dsound.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include "core/Nes.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dsound.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

using Microsoft::WRL::ComPtr;

namespace {

// -----------------------------------------------------------------------------
// DirectSound notify streamer (macOS AudioQueue shape: 3 x 2048).
// -----------------------------------------------------------------------------
class AudioPlayer {
public:
    static constexpr int kSampleRate = 44100;
    static constexpr int kChunkFrames = 2048;
    static constexpr int kChunks = 3;

    ~AudioPlayer() { stop(); }

    bool start(HWND hwnd) {
        if (started_) {
            return true;
        }
        if (FAILED(DirectSoundCreate8(nullptr, &ds_, nullptr)) ||
            FAILED(ds_->SetCooperativeLevel(hwnd, DSSCL_PRIORITY))) {
            return false;
        }

        WAVEFORMATEX fmt{};
        fmt.wFormatTag = WAVE_FORMAT_PCM;
        fmt.nChannels = 1;
        fmt.nSamplesPerSec = kSampleRate;
        fmt.wBitsPerSample = 16;
        fmt.nBlockAlign = 2;
        fmt.nAvgBytesPerSec = kSampleRate * 2;

        DSBUFFERDESC primaryDesc{sizeof(primaryDesc)};
        primaryDesc.dwFlags = DSBCAPS_PRIMARYBUFFER;
        if (FAILED(ds_->CreateSoundBuffer(&primaryDesc, &primary_, nullptr))) {
            return false;
        }
        primary_->SetFormat(&fmt);

        chunkBytes_ = kChunkFrames * 2;
        bufferBytes_ = chunkBytes_ * kChunks;

        DSBUFFERDESC secDesc{sizeof(secDesc)};
        secDesc.dwFlags =
            DSBCAPS_CTRLPOSITIONNOTIFY | DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_GLOBALFOCUS | DSBCAPS_LOCSOFTWARE;
        secDesc.dwBufferBytes = bufferBytes_;
        secDesc.lpwfxFormat = &fmt;
        if (FAILED(ds_->CreateSoundBuffer(&secDesc, &secondary_, nullptr))) {
            return false;
        }

        void* p1 = nullptr;
        DWORD b1 = 0;
        if (SUCCEEDED(secondary_->Lock(0, bufferBytes_, &p1, &b1, nullptr, nullptr, 0))) {
            std::memset(p1, 0, b1);
            secondary_->Unlock(p1, b1, nullptr, 0);
        }

        ComPtr<IDirectSoundNotify> notify;
        if (FAILED(secondary_->QueryInterface(IID_IDirectSoundNotify, reinterpret_cast<void**>(notify.GetAddressOf())))) {
            return false;
        }
        DSBPOSITIONNOTIFY positions[kChunks]{};
        for (int i = 0; i < kChunks; ++i) {
            events_[i] = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!events_[i]) {
                return false;
            }
            positions[i].dwOffset = static_cast<DWORD>((i + 1) * chunkBytes_ - 1);
            positions[i].hEventNotify = events_[i];
        }
        if (FAILED(notify->SetNotificationPositions(kChunks, positions))) {
            return false;
        }

        for (int i = 0; i < kChunks; ++i) {
            fillChunk(i);
        }
        stop_ = false;
        thread_ = std::thread([this] { notifyLoop(); });
        if (FAILED(secondary_->Play(0, 0, DSBPLAY_LOOPING))) {
            stop();
            return false;
        }
        started_ = true;
        return true;
    }

    void stop() {
        stop_ = true;
        for (HANDLE& ev : events_) {
            if (ev) {
                SetEvent(ev);
            }
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        if (secondary_) {
            secondary_->Stop();
            secondary_.Reset();
        }
        primary_.Reset();
        ds_.Reset();
        for (HANDLE& ev : events_) {
            if (ev) {
                CloseHandle(ev);
                ev = nullptr;
            }
        }
        started_ = false;
        std::lock_guard<std::mutex> lock(mutex_);
        fifoRead_ = fifoWrite_ = fifoSize_ = 0;
    }

    void push(const std::vector<float>& samples) {
        if (samples.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (float sample : samples) {
            if (fifoSize_ == fifo_.size()) {
                fifoRead_ = (fifoRead_ + 1) % fifo_.size();
                --fifoSize_;
            }
            fifo_[fifoWrite_] = sample;
            fifoWrite_ = (fifoWrite_ + 1) % fifo_.size();
            ++fifoSize_;
        }
    }

private:
    void notifyLoop() {
        while (!stop_) {
            const DWORD wait = WaitForMultipleObjects(kChunks, events_, FALSE, 200);
            if (stop_) {
                break;
            }
            if (wait < WAIT_OBJECT_0 || wait >= WAIT_OBJECT_0 + kChunks) {
                continue;
            }
            fillChunk(static_cast<int>(wait - WAIT_OBJECT_0));
        }
    }

    void fillChunk(int chunk) {
        if (!secondary_) {
            return;
        }
        // Pull a local block under lock, convert outside - avoids stalling the emu thread.
        std::array<float, kChunkFrames> local{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (int i = 0; i < kChunkFrames; ++i) {
                if (fifoSize_ > 0) {
                    local[i] = fifo_[fifoRead_];
                    fifoRead_ = (fifoRead_ + 1) % fifo_.size();
                    --fifoSize_;
                    if (underrunRecovery_ > 0) {
                        const float t = static_cast<float>(kRecoverySamples - underrunRecovery_ + 1) /
                                        static_cast<float>(kRecoverySamples);
                        local[i] = recoveryStart_ + (local[i] - recoveryStart_) * t;
                        --underrunRecovery_;
                    }
                    lastSample_ = local[i];
                } else {
                    lastSample_ *= 0.999f;
                    local[i] = lastSample_;
                    underrunRecovery_ = kRecoverySamples;
                    recoveryStart_ = lastSample_;
                }
            }
        }

        const DWORD offset = static_cast<DWORD>(chunk * chunkBytes_);
        void* ptr = nullptr;
        DWORD bytes = 0;
        if (FAILED(secondary_->Lock(offset, chunkBytes_, &ptr, &bytes, nullptr, nullptr, 0))) {
            secondary_->Restore();
            return;
        }
        auto* out = static_cast<std::int16_t*>(ptr);
        const int frames = static_cast<int>(bytes / 2);
        for (int i = 0; i < frames; ++i) {
            out[i] = static_cast<std::int16_t>(std::clamp(local[i], -1.0f, 1.0f) * 32767.0f);
        }
        secondary_->Unlock(ptr, bytes, nullptr, 0);
    }

    ComPtr<IDirectSound8> ds_;
    ComPtr<IDirectSoundBuffer> primary_;
    ComPtr<IDirectSoundBuffer> secondary_;
    HANDLE events_[kChunks]{};
    DWORD chunkBytes_ = 0;
    DWORD bufferBytes_ = 0;
    std::thread thread_;
    std::atomic_bool stop_{false};
    bool started_ = false;

    std::mutex mutex_;
    std::array<float, 44100> fifo_{};
    std::size_t fifoRead_ = 0;
    std::size_t fifoWrite_ = 0;
    std::size_t fifoSize_ = 0;
    float lastSample_ = 0.0f;
    static constexpr int kRecoverySamples = 64;
    int underrunRecovery_ = 0;
    float recoveryStart_ = 0.0f;
};

// -----------------------------------------------------------------------------
// D3D11 view - Present does not block; host timer paces like a game loop.
// -----------------------------------------------------------------------------
class D3DView {
public:
    bool create(HWND hwnd) {
        hwnd_ = hwnd;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        width_ = std::max(1L, rc.right - rc.left);
        height_ = std::max(1L, rc.bottom - rc.top);

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED;
        D3D_FEATURE_LEVEL level{};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION,
                                     &device_, &level, &context_))) {
            return false;
        }

        ComPtr<IDXGIDevice> dxgiDevice;
        device_.As(&dxgiDevice);
        ComPtr<IDXGIAdapter> adapter;
        dxgiDevice->GetAdapter(&adapter);
        ComPtr<IDXGIFactory2> factory;
        adapter->GetParent(IID_PPV_ARGS(&factory));

        BOOL allowTearing = FALSE;
        ComPtr<IDXGIFactory5> factory5;
        if (SUCCEEDED(factory.As(&factory5))) {
            factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
        }
        allowTearing_ = allowTearing == TRUE;

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width_;
        desc.Height = height_;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        desc.Flags = allowTearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
        if (FAILED(factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &desc, nullptr, nullptr, &swap_))) {
            desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            desc.BufferCount = 1;
            desc.Flags = 0;
            allowTearing_ = false;
            if (FAILED(factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &desc, nullptr, nullptr, &swap_))) {
                return false;
            }
        }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        ComPtr<IDXGIDevice1> dev1;
        if (SUCCEEDED(dxgiDevice.As(&dev1))) {
            // Keep DWM queue short so Contra jumps feel responsive.
            dev1->SetMaximumFrameLatency(1);
        }
        return createTargets() && createPipeline();
    }

    void resize() {
        if (!swap_) {
            return;
        }
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const UINT w = static_cast<UINT>(std::max(1L, rc.right - rc.left));
        const UINT h = static_cast<UINT>(std::max(1L, rc.bottom - rc.top));
        if (w == width_ && h == height_) {
            return;
        }
        width_ = w;
        height_ = h;
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        rtv_.Reset();
        context_->Flush();
        const UINT flags = allowTearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
        swap_->ResizeBuffers(0, width_, height_, DXGI_FORMAT_UNKNOWN, flags);
        createTargets();
    }

    void draw(const nes::Framebuffer* framebuffer) {
        if (!rtv_) {
            return;
        }
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
        context_->ClearRenderTargetView(rtv_.Get(), clear);

        if (framebuffer && texture_) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context_->Map(texture_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                const UINT pitch = nes::kScreenWidth * sizeof(nes::Rgb);
                auto* dst = static_cast<std::uint8_t*>(mapped.pData);
                const auto* src = reinterpret_cast<const std::uint8_t*>(framebuffer->data());
                if (mapped.RowPitch == pitch) {
                    std::memcpy(dst, src, pitch * nes::kScreenHeight);
                } else {
                    for (int y = 0; y < nes::kScreenHeight; ++y) {
                        std::memcpy(dst + y * mapped.RowPitch, src + y * pitch, pitch);
                    }
                }
                context_->Unmap(texture_.Get(), 0);
            }

            const float cw = static_cast<float>(width_);
            const float ch = static_cast<float>(height_);
            const float aspect = static_cast<float>(nes::kScreenWidth) / static_cast<float>(nes::kScreenHeight);
            float vw = cw;
            float vh = vw / aspect;
            if (vh > ch) {
                vh = ch;
                vw = vh * aspect;
            }
            D3D11_VIEWPORT vp{};
            vp.TopLeftX = (cw - vw) * 0.5f;
            vp.TopLeftY = (ch - vh) * 0.5f;
            vp.Width = vw;
            vp.Height = vh;
            vp.MaxDepth = 1.0f;
            context_->RSSetViewports(1, &vp);
            context_->RSSetState(raster_.Get());
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            context_->VSSetShader(vs_.Get(), nullptr, 0);
            context_->PSSetShader(ps_.Get(), nullptr, 0);
            ID3D11ShaderResourceView* srv = srv_.Get();
            ID3D11SamplerState* smp = sampler_.Get();
            context_->PSSetShaderResources(0, 1, &srv);
            context_->PSSetSamplers(0, 1, &smp);
            context_->Draw(4, 0);
            ID3D11ShaderResourceView* nullSrv = nullptr;
            context_->PSSetShaderResources(0, 1, &nullSrv);
        }

        // Non-blocking present - host timer paces emulation (avoids input stall in Present).
        const UINT flags = allowTearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0;
        swap_->Present(0, flags);
    }

private:
    bool createTargets() {
        ComPtr<ID3D11Texture2D> bb;
        if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
            return false;
        }
        return SUCCEEDED(device_->CreateRenderTargetView(bb.Get(), nullptr, &rtv_));
    }

    bool createPipeline() {
        static constexpr char kShader[] = R"(
            struct VSOut { float4 pos:SV_Position; float2 uv:TEXCOORD0; };
            VSOut VSMain(uint id:SV_VertexID) {
                float2 p[4]={float2(-1,1),float2(1,1),float2(-1,-1),float2(1,-1)};
                float2 u[4]={float2(0,0),float2(1,0),float2(0,1),float2(1,1)};
                VSOut o; o.pos=float4(p[id],0,1); o.uv=u[id]; return o;
            }
            Texture2D tex:register(t0); SamplerState smp:register(s0);
            float4 PSMain(VSOut i):SV_Target { return tex.Sample(smp,i.uv); }
        )";
        ComPtr<ID3DBlob> vsBlob;
        ComPtr<ID3DBlob> psBlob;
        if (FAILED(D3DCompile(kShader, sizeof(kShader), nullptr, nullptr, nullptr, "VSMain", "vs_4_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, nullptr)) ||
            FAILED(D3DCompile(kShader, sizeof(kShader), nullptr, nullptr, nullptr, "PSMain", "ps_4_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, nullptr))) {
            return false;
        }
        if (FAILED(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs_)) ||
            FAILED(device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps_))) {
            return false;
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width = nes::kScreenWidth;
        td.Height = nes::kScreenHeight;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &texture_)) ||
            FAILED(device_->CreateShaderResourceView(texture_.Get(), nullptr, &srv_))) {
            return false;
        }

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&sd, &sampler_))) {
            return false;
        }
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        return SUCCEEDED(device_->CreateRasterizerState(&rd, &raster_));
    }

    HWND hwnd_ = nullptr;
    UINT width_ = 1;
    UINT height_ = 1;
    bool allowTearing_ = false;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain1> swap_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<ID3D11ShaderResourceView> srv_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11RasterizerState> raster_;
};

constexpr wchar_t kClassName[] = L"TestAiNESWindow";
enum : UINT { CmdOpen = 1001, CmdReset = 1002, CmdExit = 1003 };

class App {
public:
    bool create(HINSTANCE instance, int show, const std::filesystem::path& startupRom) {
        instance_ = instance;
        WNDCLASSW wc{};
        wc.lpfnWndProc = &App::wndProcSetup;
        wc.hInstance = instance;
        wc.lpszClassName = kClassName;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        RegisterClassW(&wc);

        RECT rc{0, 0, nes::kScreenWidth * 3, nes::kScreenHeight * 3};
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, TRUE);
        hwnd_ = CreateWindowExW(0, kClassName, L"TestAiNES", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                rc.right - rc.left, rc.bottom - rc.top, nullptr, createMenu(), instance, this);
        if (!hwnd_ || !gpu_.create(hwnd_)) {
            return false;
        }
        if (!audio_.start(hwnd_)) {
            MessageBoxW(hwnd_, L"DirectSound failed; continuing muted.", L"Audio", MB_ICONWARNING | MB_OK);
        }

        ACCEL accels[2] = {
            {FVIRTKEY | FCONTROL, 'O', static_cast<WORD>(CmdOpen)},
            {FVIRTKEY | FCONTROL, 'R', static_cast<WORD>(CmdReset)},
        };
        accel_ = CreateAcceleratorTableW(accels, 2);

        QueryPerformanceFrequency(&qpcFreq_);
        QueryPerformanceCounter(&lastTickQpc_);
        frameAccum_ = 1.0 / nes::kFrameRateNtsc;

        ShowWindow(hwnd_, show);
        if (!startupRom.empty()) {
            loadRomPath(startupRom);
        }
        return true;
    }

    int run() {
        MSG msg{};
        running_ = true;
        while (running_) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    running_ = false;
                    break;
                }
                if (!(accel_ && TranslateAcceleratorW(hwnd_, accel_, &msg))) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
            if (!running_) {
                break;
            }
            tick();
        }
        return static_cast<int>(msg.wParam);
    }

private:
    HMENU createMenu() {
        HMENU menu = CreateMenu();
        HMENU file = CreatePopupMenu();
        AppendMenuW(file, MF_STRING, CmdOpen, L"&Open ROM...\tCtrl+O");
        AppendMenuW(file, MF_STRING, CmdReset, L"&Reset\tCtrl+R");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, CmdExit, L"E&xit");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(file), L"&File");
        return menu;
    }

    // Poll hardware key state each frame - does not depend on the message pump,
    // so Contra jump timing stays tight even around presents.
    void pollKeys() {
        if (!emu_.hasCartridge()) {
            return;
        }
        const auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
        emu_.setButton(0, nes::Button::A, down('Z'));
        emu_.setButton(0, nes::Button::B, down('X'));
        emu_.setButton(0, nes::Button::Select, down('A'));
        emu_.setButton(0, nes::Button::Start, down('S'));
        emu_.setButton(0, nes::Button::Up, down(VK_UP));
        emu_.setButton(0, nes::Button::Down, down(VK_DOWN));
        emu_.setButton(0, nes::Button::Left, down(VK_LEFT));
        emu_.setButton(0, nes::Button::Right, down(VK_RIGHT));
    }

    void tick() {
        // Same model as macOS MTKView: accumulate host time, catch up to 3 NES frames.
        constexpr double frameSecs = 1.0 / nes::kFrameRateNtsc;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const double elapsed =
            std::min(0.1, static_cast<double>(now.QuadPart - lastTickQpc_.QuadPart) / static_cast<double>(qpcFreq_.QuadPart));
        lastTickQpc_ = now;
        frameAccum_ += elapsed;

        pollKeys();

        int framesRun = 0;
        if (emu_.hasCartridge() && !sizing_) {
            while (frameAccum_ >= frameSecs && framesRun < 3) {
                emu_.stepFrame();
                audio_.push(emu_.takeAudioSamples());
                frameAccum_ -= frameSecs;
                ++framesRun;
            }
            if (framesRun == 3 && frameAccum_ >= frameSecs) {
                frameAccum_ = 0.0;
            }
            if (framesRun > 0) {
                gpu_.draw(&emu_.framebuffer());
            }
        } else {
            frameAccum_ = frameSecs;
            gpu_.draw(nullptr);
        }

        // Wait for the next NES frame deadline without blocking the message pump.
        const double remaining = frameSecs - frameAccum_;
        if (remaining > 0.001) {
            DWORD ms = static_cast<DWORD>(remaining * 1000.0);
            if (ms < 1) {
                ms = 1;
            }
            MsgWaitForMultipleObjects(0, nullptr, FALSE, ms, QS_ALLINPUT);
        }
    }

    void loadRomPath(const std::filesystem::path& path) {
        std::string error;
        if (!emu_.loadRom(path, error)) {
            MessageBoxA(hwnd_, error.c_str(), "Could not load ROM", MB_ICONERROR | MB_OK);
            return;
        }
        frameAccum_ = 1.0 / nes::kFrameRateNtsc;
        QueryPerformanceCounter(&lastTickQpc_);
        std::wstring title = L"TestAiNES - ";
        title += path.filename().wstring();
        title += L" (";
        title += std::wstring(emu_.mapperName().begin(), emu_.mapperName().end());
        title += L")";
        SetWindowTextW(hwnd_, title.c_str());
    }

    void openRom() {
        wchar_t path[MAX_PATH]{};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd_;
        ofn.lpstrFilter = L"NES ROMs (*.nes)\0*.nes\0All files (*.*)\0*.*\0";
        ofn.lpstrFile = path;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
        ofn.lpstrDefExt = L"nes";
        if (!GetOpenFileNameW(&ofn)) {
            return;
        }
        loadRomPath(path);
    }

    static LRESULT CALLBACK wndProcSetup(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
            auto* app = static_cast<App*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&App::wndProcThunk));
            return app->wndProc(hwnd, msg, wparam, lparam);
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    static LRESULT CALLBACK wndProcThunk(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        return app ? app->wndProc(hwnd, msg, wparam, lparam) : DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    LRESULT wndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
            case CmdOpen: openRom(); break;
            case CmdReset: if (emu_.hasCartridge()) emu_.reset(); break;
            case CmdExit: DestroyWindow(hwnd); break;
            default: break;
            }
            return 0;
        case WM_SIZE:
            if (wparam != SIZE_MINIMIZED) {
                gpu_.resize();
            }
            return 0;
        case WM_ENTERSIZEMOVE:
            sizing_ = true;
            return 0;
        case WM_EXITSIZEMOVE:
            sizing_ = false;
            gpu_.resize();
            QueryPerformanceCounter(&lastTickQpc_);
            frameAccum_ = 1.0 / nes::kFrameRateNtsc;
            return 0;
        case WM_DESTROY:
            audio_.stop();
            if (accel_) {
                DestroyAcceleratorTable(accel_);
                accel_ = nullptr;
            }
            PostQuitMessage(0);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
    }

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HACCEL accel_ = nullptr;
    bool running_ = false;
    bool sizing_ = false;
    nes::Nes emu_;
    AudioPlayer audio_;
    D3DView gpu_;
    LARGE_INTEGER qpcFreq_{};
    LARGE_INTEGER lastTickQpc_{};
    double frameAccum_ = 0.0;
};

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmdline, int show) {
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        using Fn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        if (auto* setDpi = reinterpret_cast<Fn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"))) {
            setDpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    timeBeginPeriod(1);

    std::filesystem::path startupRom;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        if (argc >= 2) {
            startupRom = argv[1];
        }
        LocalFree(argv);
    }
    (void)cmdline;

    App app;
    const int result = app.create(instance, show, startupRom) ? app.run() : 1;

    timeEndPeriod(1);
    CoUninitialize();
    return result;
}
