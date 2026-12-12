#include <windows.h>
#include <wincodec.h>
#include <cstdio>
#include <cwchar>

int wmain() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IWICImagingFactory* factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory)))) {
        wprintf(L"no factory\n");
        return 1;
    }

    IEnumUnknown* en = nullptr;
    factory->CreateComponentEnumerator(WICDecoder, WICComponentEnumerateDefault, &en);
    IUnknown* u = nullptr;
    ULONG n = 0;
    while (en->Next(1, &u, &n) == S_OK && n == 1) {
        IWICBitmapDecoderInfo* info = nullptr;
        if (SUCCEEDED(u->QueryInterface(IID_PPV_ARGS(&info)))) {
            UINT c = 0;
            info->GetFileExtensions(0, nullptr, &c);
            wchar_t* ext = new wchar_t[c + 1];
            info->GetFileExtensions(c, ext, &c);
            ext[c] = 0;

            UINT nc = 0;
            info->GetFriendlyName(0, nullptr, &nc);
            wchar_t* name = new wchar_t[nc + 1];
            info->GetFriendlyName(nc, name, &nc);
            name[nc] = 0;

            wprintf(L"%-32ls | %ls\n", name, ext);
            delete[] name;
            delete[] ext;
            info->Release();
        }
        u->Release();
    }
    en->Release();
    factory->Release();
    CoUninitialize();
    return 0;
}