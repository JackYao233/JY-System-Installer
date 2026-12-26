#include <windows.h>
#include <cstdio>

int main() {
    SYSTEM_INFO info{};
    GetNativeSystemInfo(&info);
    if (info.dwNumberOfProcessors == 0) return 1;
    std::printf("JY Win32 environment OK (%zu-bit executable)\n", sizeof(void*) * 8);
    return 0;
}
