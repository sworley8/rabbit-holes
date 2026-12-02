// random gpu related tests
#include <windows.h>
#include <iostream>
#include <winternl.h>
#include <d3d12.h>
#include <shlobj.h>
#include <d3dcompiler.h>
#include <gdiplus.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment( lib, "gdiplus.lib" )
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "d3dcompiler.lib")

#ifndef PROPER_USE_GPU_SECONDS
#define PROPER_USE_GPU_SECONDS 360
#endif

static const char kGpuLoadShader[] =
"RWStructuredBuffer<float> buf : register(u0);\n"
"[numthreads(256, 1, 1)]\n"
"void main(uint3 id : SV_DispatchThreadID)\n"
"{\n"
"    float x = buf[id.x] + (float)id.x * 0.001f;\n"
"    for (int i = 0; i < 1024; ++i)\n"
"        x = sin(x) * 1.0001f + cos(x) * 0.9999f;\n"
"    buf[id.x] = x;\n"
"}\n";

template <class T> static void ReleaseCom(T*& p)
{
    if (p) { p->Release(); p = nullptr; }
}

// Everything the load creates; the destructor releases it in reverse order of dependency.
struct GpuLoadCtx
{
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12Resource* buf = nullptr;
    ID3D12RootSignature* rootSig = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3DBlob* sigBlob = nullptr;
    ID3DBlob* shader = nullptr;
    ID3DBlob* errBlob = nullptr;
    HANDLE                     evt = nullptr;

    ~GpuLoadCtx()
    {
        ReleaseCom(list);
        ReleaseCom(alloc);
        ReleaseCom(pso);
        ReleaseCom(rootSig);
        ReleaseCom(buf);
        ReleaseCom(fence);
        ReleaseCom(queue);
        ReleaseCom(dev);
        ReleaseCom(sigBlob);
        ReleaseCom(shader);
        ReleaseCom(errBlob);
        if (evt) CloseHandle(evt);
    }
};

static bool GpuLoadFail(const wchar_t* what, HRESULT hr)
{
    wprintf(L"GPU load: %ls failed (0x%08lX)\n", what, (DWORD)hr);
    return false;
}

static bool RunGpuLoad(UINT32 seconds)
{
    const UINT32 kElems = (UINT32)1 << 20;
    const UINT32 kGroups = kElems / 256;
    const UINT32 kDispatchesPerSubmit = 16;

    GpuLoadCtx c;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&c.dev));
    if (FAILED(hr)) return GpuLoadFail(L"D3D12CreateDevice", hr);

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    hr = c.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&c.queue));
    if (FAILED(hr)) return GpuLoadFail(L"CreateCommandQueue", hr);

    hr = c.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&c.alloc));
    if (FAILED(hr)) return GpuLoadFail(L"CreateCommandAllocator", hr);

    hr = c.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.fence));
    if (FAILED(hr)) return GpuLoadFail(L"CreateFence", hr);
    c.evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!c.evt) return GpuLoadFail(L"CreateEvent", HRESULT_FROM_WIN32(GetLastError()));

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (UINT64)kElems * sizeof(float);
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    hr = c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&c.buf));
    if (FAILED(hr)) return GpuLoadFail(L"CreateCommittedResource", hr);

    // One root UAV (u0)
    D3D12_ROOT_PARAMETER rp = {};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp.Descriptor.ShaderRegister = 0;
    rp.Descriptor.RegisterSpace = 0;
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 1;
    rsd.pParameters = &rp;
    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &c.sigBlob, &c.errBlob);
    if (FAILED(hr)) return GpuLoadFail(L"D3D12SerializeRootSignature", hr);
    hr = c.dev->CreateRootSignature(0, c.sigBlob->GetBufferPointer(), c.sigBlob->GetBufferSize(),
        IID_PPV_ARGS(&c.rootSig));
    if (FAILED(hr)) return GpuLoadFail(L"CreateRootSignature", hr);

    ReleaseCom(c.errBlob);
    hr = D3DCompile(kGpuLoadShader, sizeof(kGpuLoadShader) - 1, nullptr, nullptr, nullptr,
        "main", "cs_5_0", 0, 0, &c.shader, &c.errBlob);
    if (FAILED(hr))
    {
        if (c.errBlob) wprintf(L"GPU load: shader error: %hs\n", (const char*)c.errBlob->GetBufferPointer());
        return GpuLoadFail(L"D3DCompile", hr);
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = c.rootSig;
    pd.CS.pShaderBytecode = c.shader->GetBufferPointer();
    pd.CS.BytecodeLength = c.shader->GetBufferSize();
    hr = c.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&c.pso));
    if (FAILED(hr)) return GpuLoadFail(L"CreateComputePipelineState", hr);

    // The list is recorded once and then submitted again and again
    hr = c.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, c.alloc, c.pso, IID_PPV_ARGS(&c.list));
    if (FAILED(hr)) return GpuLoadFail(L"CreateCommandList", hr);
    c.list->SetComputeRootSignature(c.rootSig);
    c.list->SetComputeRootUnorderedAccessView(0, c.buf->GetGPUVirtualAddress());
    for (UINT32 i = 0; i < kDispatchesPerSubmit; ++i) c.list->Dispatch(kGroups, 1, 1);
    hr = c.list->Close();
    if (FAILED(hr)) return GpuLoadFail(L"Close", hr);

    const ULONGLONG endTick = GetTickCount64() + (ULONGLONG)seconds * (UINT64)1000;
    UINT64 fenceVal = 0;
    while (GetTickCount64() < endTick)
    {
        ID3D12CommandList* lists[1] = { c.list };
        c.queue->ExecuteCommandLists(1, lists);
        ++fenceVal;
        hr = c.queue->Signal(c.fence, fenceVal);
        if (FAILED(hr)) return GpuLoadFail(L"Signal", hr);
        if (c.fence->GetCompletedValue() < fenceVal)
        {
            hr = c.fence->SetEventOnCompletion(fenceVal, c.evt);
            if (FAILED(hr)) return GpuLoadFail(L"SetEventOnCompletion", hr);
            WaitForSingleObject(c.evt, INFINITE);
        }
    }
    return true;
}

static DWORD WINAPI GpuLoadThread(LPVOID)
{
    wprintf(L"GPU load: running compute work for %u s (pid %lu)\n", (UINT32)PROPER_USE_GPU_SECONDS, GetCurrentProcessId());
    if (RunGpuLoad((UINT32)PROPER_USE_GPU_SECONDS)) wprintf(L"GPU load: finished\n");
    return 0;
}

static bool GetJpegEncoderClsid(CLSID* clsid)
{
    UINT num = 0;
    UINT size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0)
        return false;

    Gdiplus::ImageCodecInfo* codecs = (Gdiplus::ImageCodecInfo*)new BYTE[size];
    Gdiplus::GetImageEncoders(num, size, codecs);

    for (UINT i = 0; i < num; i++)
    {
        if (wcscmp(codecs[i].MimeType, L"image/jpeg") == 0)
        {
            *clsid = codecs[i].Clsid;
            delete[](BYTE*)codecs;
            return true;
        }
    }

    delete[](BYTE*)codecs;
    return false;
}

bool TakeScreenshot(bool foreground_only, const wchar_t* window_class = nullptr)
{
    // Init GDI+
    Gdiplus::GdiplusStartupInput gdip_input;
    ULONG_PTR gdip_token;
    if (Gdiplus::GdiplusStartup(&gdip_token, &gdip_input, NULL) != Gdiplus::Ok)
        return false;

    bool success = false;

    int src_x = 0;
    int src_y = 0;
    int src_w = 0;
    int src_h = 0;
    HDC hdc_screen = NULL;
    HDC hdc_mem = NULL;
    HBITMAP hbm = NULL;

    // Screen dc first for getdevicecaps
    hdc_screen = GetDC(NULL);
    if (!hdc_screen)
        goto cleanup_gdip;

    if (foreground_only)
    {
        HWND hwnd_fg = GetForegroundWindow();
        if (!hwnd_fg)
            goto cleanup_gdip;

        POINT pt_origin = { 0, 0 };
        ClientToScreen(hwnd_fg, &pt_origin);

        RECT client_rect;
        GetClientRect(hwnd_fg, &client_rect);

        src_x = pt_origin.x;
        src_y = pt_origin.y;
        src_w = client_rect.right - client_rect.left;
        src_h = client_rect.bottom - client_rect.top;
    }
    else if (window_class != NULL)
    {
        HWND hwnd = FindWindowW(window_class, NULL);
        if (!hwnd)
            hwnd = FindWindowW(NULL, window_class);
        if (!hwnd)
            goto cleanup_gdip;

        POINT pt_origin = { 0, 0 };
        ClientToScreen(hwnd, &pt_origin);

        RECT client_rect;
        GetClientRect(hwnd, &client_rect);

        src_x = pt_origin.x;
        src_y = pt_origin.y;
        src_w = client_rect.right - client_rect.left;
        src_h = client_rect.bottom - client_rect.top;
    }
    else
    {
        src_x = 0;
        src_y = 0;
        src_w = GetDeviceCaps(hdc_screen, HORZRES);
        src_h = GetDeviceCaps(hdc_screen, VERTRES);
    }

    if (src_w <= 0 || src_h <= 0)
        goto cleanup_gdip;

    hdc_mem = CreateCompatibleDC(hdc_screen);
    if (!hdc_mem)
    {
        ReleaseDC(NULL, hdc_screen);
        goto cleanup_gdip;
    }

    hbm = CreateCompatibleBitmap(hdc_screen, src_w, src_h);
    if (!hbm)
    {
        DeleteDC(hdc_mem);
        ReleaseDC(NULL, hdc_screen);
        goto cleanup_gdip;
    }

    {
        HBITMAP hbm_old = (HBITMAP)SelectObject(hdc_mem, hbm);

        SetStretchBltMode(hdc_mem, HALFTONE);
        SetBrushOrgEx(hdc_mem, 0, 0, NULL);

        // Capture only the foreground
        StretchBlt(hdc_mem, 0, 0, src_w, src_h,
            hdc_screen, src_x, src_y, src_w, src_h,
            SRCCOPY);

        SelectObject(hdc_mem, hbm_old);
    }

    DeleteDC(hdc_mem);
    ReleaseDC(NULL, hdc_screen);

    {
        // Build output path
        wchar_t pictures_path[MAX_PATH];
        if (FAILED(SHGetFolderPathW(NULL, CSIDL_MYPICTURES, NULL, SHGFP_TYPE_CURRENT, pictures_path)))
        {
            DeleteObject(hbm);
            goto cleanup_gdip;
        }

        wchar_t out_path[MAX_PATH];
        SYSTEMTIME st;
        GetLocalTime(&st);
        _snwprintf_s(out_path, MAX_PATH, _TRUNCATE,
            L"%s\\screenshot_%04u%02u%02u_%02u%02u%02u_%03u.jpg",
            pictures_path,
            st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

        // now save as JPEG
        Gdiplus::Bitmap* bitmap = Gdiplus::Bitmap::FromHBITMAP(hbm, NULL);
        DeleteObject(hbm);

        if (bitmap && bitmap->GetLastStatus() == Gdiplus::Ok)
        {
            CLSID jpeg_clsid;
            if (GetJpegEncoderClsid(&jpeg_clsid))
            {
                // JPEG quality will be 85
                Gdiplus::EncoderParameters encoder_params;
                encoder_params.Count = 1;
                encoder_params.Parameter[0].Guid = Gdiplus::EncoderQuality;
                encoder_params.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
                encoder_params.Parameter[0].NumberOfValues = 1;
                ULONG quality = 85;
                encoder_params.Parameter[0].Value = &quality;

                success = (bitmap->Save(out_path, &jpeg_clsid, &encoder_params) == Gdiplus::Ok);
            }
        }

        delete bitmap;
    }

cleanup_gdip:
    Gdiplus::GdiplusShutdown(gdip_token);
    return success;
}

bool WaitAndCaptureWindow(const wchar_t* window_class, DWORD poll_interval_ms, DWORD settle_ms, DWORD timeout_ms)
{
    DWORD elapsed = 0;

    while (true)
    {
        // Find the window
        HWND hwnd = FindWindowW(window_class, NULL);
        if (!hwnd)
            hwnd = FindWindowW(NULL, window_class);

        // Check if exists
        if (hwnd)
        {
            // Wait for it to settle
            Sleep(settle_ms);
            return TakeScreenshot(false);
        }

        Sleep(poll_interval_ms);
        elapsed += poll_interval_ms;

        if (timeout_ms > 0 && elapsed >= timeout_ms)
            return false;
    }
}

uint64_t Base10ToUint64(const std::string& s) {
    uint64_t value = 0;

    for (char c : s) {
        if (c < '0' || c > '9') {
            // handle error however you want
            return 0;
        }

        value = value * 10 + (c - '0');
    }

    return value;
}

uint64_t HexToUint64(const std::string& s) {
    uint64_t value = 0;

    for (size_t i = 2; i < s.size(); ++i) {
        uint8_t digit = 0;
        char c = s[i];

        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else
            return 0; // invalid character, handle however you want

        value = (value << 4) | digit;  // multiply by 16 and add digit
    }

    return value;
}

void SetWDA(uint32_t argc, char** argv)
{
    if (argc != 3)
    {
        return;
    }
    std::string arg1 = argv[1];
    std::string arg2 = argv[2];
    printf("Set Display Affinity %s.\n", arg1.c_str());
    uint64_t hwnd = 0;
    uint64_t display_affinity = 0;
    if (arg1.size() >= 2 && std::tolower(arg1[0]) == '0' && std::tolower(arg1[1]) == 'x') {
        hwnd = HexToUint64(arg1);
    }
    else
    {
        hwnd = Base10ToUint64(arg1);
    }

    if (arg2.size() >= 2 && std::tolower(arg2[0]) == '0' && std::tolower(arg2[1]) == 'x') {
        display_affinity = HexToUint64(arg2);
    }
    else
    {
        display_affinity = Base10ToUint64(arg2);
    }

    if (!IsWindow((HWND)hwnd)) {
        printf("hwnd %llu not real.\n", hwnd);
        return;
    }

    bool res = SetWindowDisplayAffinity((HWND)hwnd, (DWORD)display_affinity);;
    if (res)
    {
        printf("hwnd %llu display_affinity set to 0x% 016llX.\n", hwnd, display_affinity);
    }
    else
    {
        printf("SetWindowDisplayAffinity failed %d.\n", GetLastError());
    }
}

void GetWDA(uint32_t argc, char** argv)
{
    if (argc != 3)
    {
        return;
    }
    std::string arg1 = argv[1];
    printf("Get Display Affinity %s.\n", arg1.c_str());
    uint64_t hwnd = 0;
    DWORD display_affinity = 0;
    if (arg1.size() >= 2 && std::tolower(arg1[0]) == '0' && std::tolower(arg1[1]) == 'x') {
        hwnd = HexToUint64(arg1);
    }
    else
    {
        hwnd = Base10ToUint64(arg1);
    }

    if (!IsWindow((HWND)hwnd)) {
        printf("hwnd %llu not real.\n", hwnd);
        return;
    }

    bool res = GetWindowDisplayAffinity((HWND)hwnd, &display_affinity);
    if (res)
    {
        printf("hwnd %llu display_affinity is 0x%08X.\n", hwnd, display_affinity);
    }
    else
    {
        printf("SetWindowDisplayAffinity failed %d.\n", GetLastError());
    }
}

int main(uint32_t argc, char** argv) {
    GetWDA(argc, argv);
    SetWDA(argc, argv);

    HANDLE gpuThread = CreateThread(nullptr, 0, GpuLoadThread, nullptr, 0, nullptr);
    if (!gpuThread) {
        printf("GPU load: could not start the thread (%lu)\n", GetLastError());
    }

    // Keep the process alive until the GPU load has finished.
    if (gpuThread)
    {
        WaitForSingleObject(gpuThread, INFINITE);
        CloseHandle(gpuThread);
    }

    WaitAndCaptureWindow(L"Notepad", 1000, 5000, 0);

    std::cout << "Hello World!\n";
    return 0;
}
