#include <cstddef>
#include "dwg_kernel.h"

extern "C" __declspec(dllexport) const char* ApexDwgVersion() {
    return dwg_kernel_version();
}

extern "C" __declspec(dllexport) char* ApexDwgDecode(const void* data, size_t len, size_t* outLen) {
    return dwg_kernel_json_from_memory(data, len, outLen);
}

extern "C" __declspec(dllexport) void ApexDwgFree(char* ptr, size_t len) {
    dwg_kernel_free(ptr, len);
}

extern "C" __declspec(dllexport) const char* ApexDwgLastError() {
    return dwg_kernel_last_error();
}
