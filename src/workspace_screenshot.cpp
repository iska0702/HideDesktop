#include "workspace_screenshot.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
struct Image {
    UINT width = 0, height = 0;
    std::vector<BYTE> pixels;
};
bool activeDesktop(const wchar_t* expected) {
    HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desktop) return false;
    wchar_t name[256]{};
    DWORD needed = 0;
    const BOOL read = GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &needed);
    CloseDesktop(desktop);
    return read && !_wcsicmp(name, expected);
}
bool validSize(UINT width, UINT height) {
    return width && height && width <= 10000 && height <= 10000;
}
bool duplicateMonitor(HMONITOR monitor, Image& image) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(a, &adapter))) break;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(o, &output))) break;
            DXGI_OUTPUT_DESC description{};
            if (FAILED(output->GetDesc(&description)) || description.Monitor != monitor) continue;
            ComPtr<IDXGIOutput1> output1;
            ComPtr<ID3D11Device> device;
            ComPtr<ID3D11DeviceContext> context;
            ComPtr<IDXGIOutputDuplication> duplication;
            if (FAILED(output.As(&output1)) ||
                FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                    &device, nullptr, &context)) ||
                FAILED(output1->DuplicateOutput(device.Get(), &duplication))) return false;
            DXGI_OUTDUPL_FRAME_INFO frame{};
            ComPtr<IDXGIResource> resource;
            if (FAILED(duplication->AcquireNextFrame(250, &frame, &resource))) return false;
            struct FrameGuard {
                IDXGIOutputDuplication* duplication;
                ~FrameGuard() { duplication->ReleaseFrame(); }
            } guard{duplication.Get()};
            ComPtr<ID3D11Texture2D> texture, staging;
            if (FAILED(resource.As(&texture))) return false;
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            if (!validSize(desc.Width, desc.Height) || desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
                return false;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.MiscFlags = 0;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
            context->CopyResource(staging.Get(), texture.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
            struct MapGuard {
                ID3D11DeviceContext* context;
                ID3D11Texture2D* texture;
                ~MapGuard() { context->Unmap(texture, 0); }
            } unmap{context.Get(), staging.Get()};

            DXGI_OUTDUPL_DESC duplicationDesc{};
            duplication->GetDesc(&duplicationDesc);
            const auto rotation = duplicationDesc.Rotation;
            const bool quarterTurn = rotation == DXGI_MODE_ROTATION_ROTATE90 ||
                rotation == DXGI_MODE_ROTATION_ROTATE270;
            image.width = quarterTurn ? desc.Height : desc.Width;
            image.height = quarterTurn ? desc.Width : desc.Height;
            image.pixels.resize(static_cast<size_t>(image.width) * image.height * 4);
            for (UINT y = 0; y < desc.Height; ++y) {
                const auto* row = static_cast<const BYTE*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
                for (UINT x = 0; x < desc.Width; ++x) {
                    UINT dx = x, dy = y;
                    switch (rotation) {
                    case DXGI_MODE_ROTATION_ROTATE90: dx = desc.Height - 1 - y; dy = x; break;
                    case DXGI_MODE_ROTATION_ROTATE180: dx = desc.Width - 1 - x; dy = desc.Height - 1 - y; break;
                    case DXGI_MODE_ROTATION_ROTATE270: dx = y; dy = desc.Width - 1 - x; break;
                    default: break;
                    }
                    BYTE* pixel = image.pixels.data() + (static_cast<size_t>(dy) * image.width + dx) * 4;
                    std::memcpy(pixel, row + static_cast<size_t>(x) * 4, 4);
                    pixel[3] = 255;
                }
            }
            return true;
        }
    }
    return false;
}
bool captureGdi(HMONITOR monitor, Image& image) {
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(monitor, &info)) return false;
    const int width = info.rcMonitor.right - info.rcMonitor.left;
    const int height = info.rcMonitor.bottom - info.rcMonitor.top;
    if (width <= 0 || height <= 0 || !validSize(static_cast<UINT>(width), static_cast<UINT>(height))) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO bitmapInfo{};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = width;
    bitmapInfo.bmiHeader.biHeight = -height;
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bitmap = memory ? CreateDIBSection(screen, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0) : nullptr;
    bool captured = false;
    if (bitmap && pixels) {
        auto old = SelectObject(memory, bitmap);
        if (BitBlt(memory, 0, 0, width, height, screen, info.rcMonitor.left, info.rcMonitor.top,
                SRCCOPY | CAPTUREBLT)) {
            image.width = static_cast<UINT>(width);
            image.height = static_cast<UINT>(height);
            const auto* bytes = static_cast<const BYTE*>(pixels);
            image.pixels.assign(bytes, bytes + static_cast<size_t>(width) * height * 4);
            for (size_t i = 3; i < image.pixels.size(); i += 4) image.pixels[i] = 255;
            captured = true;
        }
        SelectObject(memory, old);
        DeleteObject(bitmap);
    }
    if (memory) DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return captured;
}
bool savePng(const Image& image, const std::filesystem::path& path) {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return false;
    bool saved = false;
    {
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
            SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) &&
            SUCCEEDED(frame->Initialize(nullptr)) &&
            SUCCEEDED(frame->SetSize(image.width, image.height)) &&
            SUCCEEDED(frame->SetPixelFormat(&format)) && IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA) &&
            SUCCEEDED(frame->WritePixels(image.height, image.width * 4,
                static_cast<UINT>(image.pixels.size()), const_cast<BYTE*>(image.pixels.data()))) &&
            SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit())) saved = true;
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return saved;
}
void copyDib(const Image& image, HWND owner) {
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + image.pixels.size());
    if (!data) return;
    auto* memory = static_cast<BYTE*>(GlobalLock(data));
    if (!memory) { GlobalFree(data); return; }
    BITMAPINFOHEADER header{};
    header.biSize = sizeof(header);
    header.biWidth = static_cast<LONG>(image.width);
    header.biHeight = -static_cast<LONG>(image.height);
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biCompression = BI_RGB;
    std::memcpy(memory, &header, sizeof(header));
    std::memcpy(memory + sizeof(header), image.pixels.data(), image.pixels.size());
    GlobalUnlock(data);
    if (OpenClipboard(owner)) {
        if (EmptyClipboard() && SetClipboardData(CF_DIB, data)) data = nullptr;
        CloseClipboard();
    }
    if (data) GlobalFree(data);
}
} // namespace

bool saveWorkspaceScreenshot(const wchar_t* expectedDesktop, HWND clipboardOwner,
        std::filesystem::path& savedPath, const std::filesystem::path& outputDirectory,
        bool copyToClipboard) {
    if (!activeDesktop(expectedDesktop)) return false;
    const HMONITOR monitor = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
    Image image;
    if (!duplicateMonitor(monitor, image) && !captureGdi(monitor, image)) return false;
    if (!activeDesktop(expectedDesktop)) return false;
    auto directory = outputDirectory;
    if (directory.empty()) {
        PWSTR pictures = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pictures))) return false;
        directory = std::filesystem::path(pictures) / L"HideDesktop" / L"Screenshots";
        CoTaskMemFree(pictures);
    }
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) return false;
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t filename[100]{};
    swprintf_s(filename, L"%04u-%02u-%02u_%02u-%02u-%02u-%03u.png",
        static_cast<unsigned>(time.wYear), static_cast<unsigned>(time.wMonth),
        static_cast<unsigned>(time.wDay), static_cast<unsigned>(time.wHour),
        static_cast<unsigned>(time.wMinute), static_cast<unsigned>(time.wSecond),
        static_cast<unsigned>(time.wMilliseconds));
    savedPath = directory / filename;
    if (!savePng(image, savedPath)) return false;
    if (copyToClipboard && activeDesktop(expectedDesktop)) copyDib(image, clipboardOwner);
    return true;
}
